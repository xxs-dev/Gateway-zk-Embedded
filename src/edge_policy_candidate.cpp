#include "edge_gateway/edge_policy_candidate.hpp"
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>
#ifndef _WIN32
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace edge_gateway {
namespace {
std::int64_t clockUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
CandidateRunner::CandidateRunner(PairSink sink,void* context):sink_(sink),context_(context) {}
CandidateRunner::~CandidateRunner() { stop(); }
void CandidateRunner::stop() {
    running_.store(false);
    while (writers_.load()) std::this_thread::yield();
    if (worker_.joinable()) worker_.join();
    full_.store(false);
    version_.store(0);
    covered_.store(false);
}
bool CandidateRunner::replace(const std::string& root,const std::string& machine,unsigned publisher) {
    stop();
#ifndef _WIN32
    EdgePolicyModelStore::loadVerified(model_,root,"candidate",machine,publisher);
    if (model_.schema()!=kPolicySchemaV2) throw std::runtime_error("候选仅接受站级合同");
    config_.clear();
    state_={};
    version_.store(model_.modelVersion());
    running_.store(true);
    worker_=std::thread(&CandidateRunner::loop,this);
    return true;
#else
    (void)root; (void)machine; (void)publisher;
    return false;
#endif
}
bool CandidateRunner::dispatch(const CandidateTick& t) noexcept {
    auto record=encodeTelemetry(t.limits,t.sample,t.rule,t.baseline,t.sequence,t.monotonicMs);
    record.candidate=version_.load();
    telemetry.push(record);
    writers_.fetch_add(1);
    const bool deliver=running_.load() && !full_.load(std::memory_order_acquire);
    if (deliver) {
        mailbox_=t;
        queued_=clockUs();
        full_.store(true,std::memory_order_release);
    } else if (running_.load()) {
        dropped_.fetch_add(1);
        covered_.store(false);
    }
    writers_.fetch_sub(1);
    return deliver;
}
void CandidateRunner::loop() {
#ifndef _WIN32
    if (setpriority(PRIO_PROCESS,0,10)) { running_.store(false); return; }
#endif
    while (running_.load()) {
        if (!full_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        try { score(); }
        catch (const std::exception&) { running_.store(false); covered_.store(false); }
        full_.store(false,std::memory_order_release);
    }
}
void CandidateRunner::score() {
    const auto& t=mailbox_;
    const auto begin=clockUs();
    if (!t.limits.periodMs || begin-queued_>1000LL*t.limits.periodMs) {
        ++dropped_;
        return;
    }
    const auto gap=t.monotonicMs-last_;
    if (config_.empty() || config_!=t.limits.sha || std::memcmp(&t.identity,&identity_,sizeof(identity_)) ||
        gap<=0 || gap>300000 || std::abs(t.wallMs-wall_-gap)>300000) {
        ++windows_;
        config_=t.limits.sha;
        identity_=t.identity;
        start_=t.monotonicMs;
        first_=t.sequence;
        state_={};
        paired_.store(0);
        healthy_.store(0);
        failures_.store(0);
        violations_.store(0);
        slow_.store(0);
        covered_.store(false);
    }
    last_=t.monotonicMs;
    wall_=t.wallMs;
    const auto elapsed=last_-start_;
    const bool valid=t.sample.valid && t.sample.authorized && !t.sample.gap &&
                     t.rule.status==SiteStatus::RULE_ONLY && !t.rule.box.physicalOnly;
    PolicyV2Result b{};
    b.reason=t.rule.box.physicalOnly ? PolicyFallbackReason::None : PolicyFallbackReason::InvalidLimits;
    b.steps=t.rule.steps;
    if (valid) {
        b=inferSiteV2(model_,version_.load(),t.limits,t.sample,t.safety,t.rule,state_);
        ++healthy_;
        if (b.reason!=PolicyFallbackReason::None) ++failures_;
        if (!verifySiteSteps(t.limits,t.rule.box,b.steps)) ++violations_;
    }
    const auto chain=clockUs()-begin;
    if (chain>20000) ++slow_;
    if (t.sample.valid && !t.sample.gap) ++paired_;
    const std::uint64_t expected=std::max<std::uint64_t>(t.sequence-first_+1,1+elapsed/t.limits.periodMs);
    covered_.store(elapsed>=86400000 && elapsed<=7LL*86400000 && paired_*100>=99*expected && healthy_*100>=95*expected);
    if (sink_) sink_({t.sequence,windows_,elapsed,begin-queued_,chain,t.baseline,b,valid},context_);
}
} // namespace edge_gateway
