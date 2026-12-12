#include "edge_gateway/station_dispatch_arbiter.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
namespace edge_gateway {
namespace {
using State = StationDispatchSourceState;
bool finite(StationPq v) { return std::isfinite(v.p) && std::isfinite(v.q); }
bool same(const StationSourceGrant &a, const StationSourceGrant &b) {
    const auto &x = a.authority, &y = b.authority;
    return a.subject == b.subject && a.session == b.session && a.sessionEpoch == b.sessionEpoch &&
           a.mode == b.mode && x.ownerId == y.ownerId && x.term == y.term && x.leaseEpoch == y.leaseEpoch &&
           x.clockEpoch == y.clockEpoch && x.mappingEpoch == y.mappingEpoch &&
           x.mappingDigest == y.mappingDigest && x.leaseToken == y.leaseToken &&
           x.leaseUntilMonoMs == y.leaseUntilMonoMs;
}
double approach(double from, double to, double amount) {
    return std::clamp(to, from - amount, from + amount);
}
} // namespace
std::string stationScheduleDigest(const StationScheduleSegment &s) {
    std::ostringstream b;
    b.imbue(std::locale::classic());
    b << "station-plan-v1:" << s.version << ':' << s.validFromMs << ':' << s.validToMs << ':' << s.pUnit
      << ':' << s.qUnit << ':' << std::hexfloat << s.target.p << ':' << s.target.q;
    return ota_query_detail::sha256Hex(b.str());
}
bool StationDispatchSeal::permits(const StationDispatchInputs &i, const CcuAuthority &a,
                                  const std::string &subject, const std::string &session,
                                  const StationTarget &request) const {
    const auto fence = fence_.lock();
    auto expected = i.grant;
    expected.authority = a;
    if (!fence || fence->load() != revision_ || !same(grant_, expected) || !same(grant_, i.grant) ||
        subject != grant_.subject || session != grant_.session || request.p != effective_.p ||
        request.q != effective_.q || request.ramp != effective_.ramp || i.nowMs < issued_ || i.nowMs >= until_ || i.nowMs >= i.feedbackUntilMs ||
        !finite(i.actual) || !i.protectionClear || !i.terminalKnown || i.isolated || !i.qualityGood ||
        !i.exclusiveHolder || !i.interlocksAllow || i.conflict)
        return false;
    const auto &r = i.remote;
    const auto &s = i.local;
    if (grant_.mode == StationSoftMode::Dispatch)
        return i.position == StationHardSwitch::Remote && !i.remoteRevoked && !i.remoteSourceLost &&
               r.subject == subject && r.session == session && r.sessionEpoch == grant_.sessionEpoch &&
               r.term == a.term && r.leaseEpoch == a.leaseEpoch && r.sequence == sequence_ &&
               r.receivedMs == received_ && r.deadlineMs == remoteDeadline_ &&
               r.target.p == raw_.p && r.target.q == raw_.q && i.nowMs < r.deadlineMs;
    if (grant_.mode == StationSoftMode::LossRamp) {
        if (!request.ramp || !finite(i.ratePerSecond) || i.ratePerSecond.p < 0 || i.ratePerSecond.q < 0)
            return false;
        const auto &window = *request.ramp;
        const auto dt = window.intervalMs / 1000.;
        return i.position == StationHardSwitch::Remote && i.remoteRevoked && i.remoteSourceLost &&
               i.lossRampCcuApproved && i.nowMs < i.rampUntilMs &&
               towardZero(window.from, i.actual) && towardZero(i.actual, request) &&
               std::abs(window.from.p - request.p) <= i.ratePerSecond.p * dt + 1e-10 &&
               std::abs(window.from.q - request.q) <= i.ratePerSecond.q * dt + 1e-10;
    }
    return grant_.mode == StationSoftMode::Schedule && i.position == StationHardSwitch::Local &&
           i.remoteRevoked && s.digest == scheduleDigest_ && s.digest == stationScheduleDigest(s) &&
           i.approvedScheduleDigests.count(s.digest) && i.wallMs >= s.validFromMs && i.wallMs < s.validToMs &&
           i.clock && i.clock->snapshot().state == StationTimeState::Normal &&
           i.clock->usable(i.clockPermit, a.clockEpoch);
}
StationDispatchDecision StationDispatchArbiter::step(const StationDispatchInputs &i) {
    auto revision = revision_->load();
    StationDispatchDecision d;
    const auto &g = i.grant;
    const auto &r = i.remote;
    const auto &s = i.local;
    const bool remote = i.position == StationHardSwitch::Remote,
               local = i.position == StationHardSwitch::Local;
    const bool switched = !active_ || !same(*active_, g);
    auto stop = [&](int row, bool standby) {
        if (!drained_ || gate_.isOpen())
            drained_ = gate_.revoke();
        active_.reset();
        lastMs_ = -1;
        return StationDispatchDecision{
            standby && drained_ ? State::StandbyNoWrite : State::Failsafe, row, false, {}, {}};
    };
    const bool safe = revision < UINT64_MAX && (remote || local) && i.protectionClear && i.terminalKnown &&
                      !i.isolated && i.qualityGood && i.nowMs >= 0 && i.nowMs >= lastMs_;
    const bool held = i.exclusiveHolder && !i.conflict && i.interlocksAllow && !g.subject.empty() &&
                      !g.session.empty() && g.sessionEpoch && i.nowMs < g.authority.leaseUntilMonoMs;
    const auto key = std::make_tuple(g.subject, g.session, g.sessionEpoch);
    auto it = consumed_.find(key);
    const bool validRemote = held && !i.remoteRevoked && !i.remoteSourceLost && r.subject == g.subject &&
                       r.session == g.session && r.term == g.authority.term &&
                       r.leaseEpoch == g.authority.leaseEpoch && r.sessionEpoch == g.sessionEpoch &&
                       r.sequence &&
                       r.receivedMs >= 0 && r.receivedMs <= i.nowMs && i.nowMs < r.deadlineMs &&
                       finite(r.target);
    const bool fresh = validRemote && (it == consumed_.end() || r.sequence > it->second);
    if (safe && remote && !switched && g.mode == StationSoftMode::Dispatch && validRemote && !fresh &&
        r.sequence == it->second && r.receivedMs == lastRemote_.receivedMs &&
        r.deadlineMs == lastRemote_.deadlineMs && r.target.p == lastRemote_.target.p &&
        r.target.q == lastRemote_.target.q && finite(i.actual) && i.nowMs < i.feedbackUntilMs &&
        finite(i.proportional) && finite(i.ratePerSecond) && i.ratePerSecond.p >= 0 &&
        i.ratePerSecond.q >= 0 && gate_.permits(g.authority)) {
        // No new seal or change to the original deadline, slew origin, or high-water mark.
        return {State::RemoteTracking, 2, false, r.target, {previous_.p, previous_.q}};
    }
    // Only the exact live poll above is not a new policy cycle. Invalidate before drain/open.
    if (revision < UINT64_MAX)
        ++revision;
    revision_->store(revision);
    if (!safe || revision == UINT64_MAX)
        return stop(1, false);
    const bool ramp = held && i.remoteRevoked && i.remoteSourceLost && g.mode == StationSoftMode::LossRamp &&
                      i.lossRampCcuApproved && i.nowMs < i.rampUntilMs &&
                      (switched || i.nowMs < frozenUntil_);
    if (remote && g.mode == StationSoftMode::Dispatch && fresh) {
        d.state = State::RemoteTracking;
        d.row = 2;
        d.target = r.target;
    } else if (remote && (i.remoteRevoked || !i.exclusiveHolder || i.nowMs >= g.authority.leaseUntilMonoMs) &&
               !ramp) {
        return stop(3, i.safeStandby);
    } else if (remote && ramp) {
        d.state = State::RampToZero;
        d.row = 4;
        d.target = {0, 0};
    } else if (local && held && i.remoteRevoked && g.mode == StationSoftMode::Schedule && s.version &&
               s.version >= highestPlanVersion_[g.authority.mappingEpoch] && s.validFromMs >= 0 &&
               s.validFromMs <= i.wallMs && i.wallMs < s.validToMs && s.pUnit == "kW" && s.qUnit == "kvar" &&
               finite(s.target) && i.approvedScheduleDigests.count(s.digest) &&
               s.digest == stationScheduleDigest(s) && i.clock &&
               i.clock->snapshot().state == StationTimeState::Normal &&
               i.clock->usable(i.clockPermit, g.authority.clockEpoch)) {
        d.state = State::LocalScheduleTracking;
        d.row = 5;
        d.target = s.target;
    } else
        return stop(6, i.safeStandby);
    if (!finite(i.proportional) || !finite(i.actual) || i.nowMs >= i.feedbackUntilMs ||
        !finite(i.ratePerSecond) || i.ratePerSecond.p < 0 || i.ratePerSecond.q < 0)
        return stop(1, false);
    if (switched) {
        drained_ = gate_.revoke();
        active_.reset();
        if (!drained_ || !gate_.open(g.authority))
            return stop(1, false);
        drained_ = false;
        active_ = g;
        previous_ = i.actual;
        lastMs_ = i.nowMs;
        frozenRate_ = i.ratePerSecond;
        frozenUntil_ = i.rampUntilMs;
    } else if (!gate_.permits(g.authority))
        return stop(1, false);
    auto rate = i.ratePerSecond;
    if (d.state == State::RampToZero) {
        rate.p = std::min(rate.p, frozenRate_.p);
        rate.q = std::min(rate.q, frozenRate_.q);
    }
    const double dt = static_cast<double>(i.nowMs - lastMs_) / 1000;
    d.effective = {approach(previous_.p, d.target.p, rate.p * dt),
                   approach(previous_.q, d.target.q, rate.q * dt)};
    if (d.state == State::RampToZero) {
        d.effective.p = std::clamp(d.effective.p, std::min(0., i.actual.p), std::max(0., i.actual.p));
        d.effective.q = std::clamp(d.effective.q, std::min(0., i.actual.q), std::max(0., i.actual.q));
    }
    auto seal = std::shared_ptr<StationDispatchSeal>(new StationDispatchSeal);
    seal->fence_ = revision_;
    seal->revision_ = revision;
    seal->grant_ = g;
    seal->raw_ = d.target;
    seal->sequence_ = r.sequence;
    seal->received_ = r.receivedMs;
    seal->remoteDeadline_ = r.deadlineMs;
    seal->scheduleDigest_ = s.digest;
    seal->issued_ = i.nowMs;
    seal->until_ = std::min(g.authority.leaseUntilMonoMs, i.feedbackUntilMs);
    if (d.row == 2)
        seal->until_ = std::min(seal->until_, r.deadlineMs);
    if (d.row == 4)
        seal->until_ = std::min({seal->until_, frozenUntil_, i.rampUntilMs});
    if (d.row == 5)
        seal->until_ = std::min(seal->until_, i.clockPermit.deadline());
    if (d.row == 4) {
        const StationPq change{rate.p * dt, rate.q * dt};
        if (!finite(change))
            return stop(1, false);
        // Lagging actual output cannot authorize catching up in one oversized step.
        d.effective.p = approach(i.actual.p, d.effective.p, change.p);
        d.effective.q = approach(i.actual.q, d.effective.q, change.q);
        d.effective.ramp = std::make_shared<const StationRampWindow>(
            StationRampWindow{i.actual, change, i.nowMs - lastMs_, seal->until_});
    }
    // External-reset tracking: PI output = proportional + integral. Feed back the constrained
    // output every cycle; on transfer the first output and PI bias are both seeded from actual.
    d.integralTrackingBias = {d.effective.p - i.proportional.p, d.effective.q - i.proportional.q};
    if (!finite(d.integralTrackingBias))
        return stop(1, false);
    if (d.row == 5)
        highestPlanVersion_[g.authority.mappingEpoch] = s.version;
    if (d.row == 2) {
        consumed_[key] = r.sequence;
        lastRemote_ = r;
    }
    seal->effective_ = d.effective;
    d.seal = std::move(seal);
    d.writable = true;
    previous_ = d.effective;
    lastMs_ = i.nowMs;
    return d;
}
} // namespace edge_gateway
