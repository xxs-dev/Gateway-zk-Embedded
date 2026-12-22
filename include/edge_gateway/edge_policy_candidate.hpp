#pragma once
#include "edge_gateway/edge_policy_model_store.hpp"
#include "edge_gateway/edge_policy_telemetry.hpp"
#include <thread>

namespace edge_gateway {
struct CandidateIdentity {
    std::uint64_t baseline, gain, mapping, program, domain;
};
struct CandidateTick {
    SiteLimits limits;
    SiteObservation sample;
    SiteSafetyState safety;
    SiteResult rule;
    PolicyV2Result baseline;
    CandidateIdentity identity;
    std::int64_t monotonicMs, wallMs;
    std::uint64_t sequence;
};
static_assert(std::is_pod<CandidateTick>::value,"后台只接收同一拍的值副本");
struct CandidatePair {
    std::uint64_t sequence, window;
    std::int64_t elapsedMs, queueUs, chainUs;
    PolicyV2Result a, b;
    bool healthy;
};
using PairSink=void (*)(const CandidatePair&,void*);
class CandidateRunner {
public:
    explicit CandidateRunner(PairSink sink=nullptr,void* context=nullptr);
    ~CandidateRunner();
    // 加载线程独占替换和停止。换代时先关入口，再等已进入的读写者退出。
    bool replace(const std::string& root,const std::string& machine,unsigned publisher=0);
    void stop();
    bool dispatch(const CandidateTick&) noexcept;
    std::uint64_t paired() const noexcept { return paired_.load(); }
    std::uint64_t dropped() const noexcept { return dropped_.load(); }
    std::uint64_t windows() const noexcept { return windows_.load(); }
    std::uint64_t healthy() const noexcept { return healthy_.load(); }
    std::uint64_t failures() const noexcept { return failures_.load(); }
    std::uint64_t violations() const noexcept { return violations_.load(); }
    std::uint64_t slow() const noexcept { return slow_.load(); }
    bool covered() const noexcept { return covered_.load(); }
    TelemetryRing telemetry;
private:
    void loop();
    void score();
    EbdtModel model_;
    CandidateTick mailbox_{};
    PolicyV2State state_{};
    CandidateIdentity identity_{};
    std::string config_;
    std::int64_t start_=0, last_=0, wall_=0, queued_=0;
    std::uint64_t first_=0;
    std::atomic<std::uint64_t> paired_{0}, dropped_{0}, windows_{0}, healthy_{0};
    std::atomic<std::uint64_t> failures_{0}, violations_{0}, slow_{0};
    std::atomic<bool> covered_{false}, running_{false}, full_{false};
    std::atomic<unsigned> writers_{0}, version_{0};
    std::thread worker_;
    PairSink sink_;
    void* context_;
};
static_assert(sizeof(EbdtModel)<195*1024 && sizeof(EdgePolicyModelStore)<512*1024,
              "候选树只占一槽，正式模型仍为双槽");
} // namespace edge_gateway
