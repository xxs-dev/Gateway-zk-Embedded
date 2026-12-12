#pragma once
#include "edge_gateway/station_dispatch_types.hpp"
#include "edge_gateway/station_ccu_egress_gate.hpp"
namespace edge_gateway {
// All absolute expiry times except the signed schedule window are CCU-local monotonic ms.
struct StationSourceGrant {
    CcuAuthority authority;
    std::string subject, session;
    CcuId sessionEpoch = 0;
    StationSoftMode mode = StationSoftMode::None;
};
struct StationRemoteTarget {
    std::string subject, session;
    CcuId sessionEpoch = 0, sequence = 0, term = 0, leaseEpoch = 0;
    std::int64_t receivedMs = -1, deadlineMs = 0;
    StationPq target;
};
struct StationScheduleSegment {
    CcuId version = 0;
    std::int64_t validFromMs = 0, validToMs = 0;
    std::string pUnit, qUnit;
    StationPq target;
    std::string digest;
};
std::string stationScheduleDigest(const StationScheduleSegment &);
struct StationDispatchInputs {
    StationHardSwitch position = StationHardSwitch::Invalid;
    bool protectionClear = false, terminalKnown = false, isolated = true, qualityGood = false;
    bool interlocksAllow = false, safeStandby = false, conflict = true;
    bool exclusiveHolder = false, remoteRevoked = false, remoteSourceLost = false;
    bool lossRampCcuApproved = false;
    StationSourceGrant grant;
    StationRemoteTarget remote;
    StationScheduleSegment local;
    // Read from the independently verified commissioning manifest, not from the incoming schedule.
    std::set<std::string> approvedScheduleDigests;
    StationClockGuard *clock = nullptr;
    ClockUsagePermit clockPermit;
    std::int64_t nowMs = -1, wallMs = -1, feedbackUntilMs = 0, rampUntilMs = 0;
    // Optional PI host supplies its present proportional contribution, in output units.
    StationPq proportional{0, 0};
    StationPq actual, ratePerSecond; // authenticated feedback and approved per-component slew limits
};
// Read-only, non-transferable cycle fence. Only the arbiter can mint it after the CCU drain/open.
class StationDispatchSeal {
  public:
    std::int64_t deadline() const { return until_; }
    bool permits(const StationDispatchInputs &live, const CcuAuthority &, const std::string &subject,
                 const std::string &session, const StationTarget &allocationRequest) const;

  private:
    friend class StationDispatchArbiter;
    StationDispatchSeal() = default;
    StationSourceGrant grant_;
    StationTarget effective_;
    StationPq raw_;
    std::string scheduleDigest_;
    std::weak_ptr<const std::atomic<CcuId>> fence_;
    CcuId revision_ = 0, sequence_ = 0;
    std::int64_t issued_ = 0, until_ = 0, received_ = 0, remoteDeadline_ = 0;
};
struct StationDispatchDecision {
    StationDispatchSourceState state = StationDispatchSourceState::Failsafe;
    int row = 1;
    bool writable = false;
    StationPq target;
    StationTarget effective;
    std::shared_ptr<const StationDispatchSeal> seal = nullptr;
    StationPq integralTrackingBias{};
};
// One serialized CCU policy loop; owns gate lifecycle, never owns a physical adapter.
class StationDispatchArbiter {
  public:
    explicit StationDispatchArbiter(StationCcuEgressGate &gate) : gate_(gate) {}
    StationDispatchArbiter(const StationDispatchArbiter &) = delete;
    StationDispatchDecision step(const StationDispatchInputs &);

  private:
    StationCcuEgressGate &gate_;
    std::shared_ptr<std::atomic<CcuId>> revision_ = std::make_shared<std::atomic<CcuId>>(0);
    std::optional<StationSourceGrant> active_;
    bool drained_ = false;
    std::map<std::tuple<std::string, std::string, CcuId>, CcuId> consumed_;
    std::map<CcuId, CcuId> highestPlanVersion_;
    StationRemoteTarget lastRemote_;
    StationPq previous_, frozenRate_;
    std::int64_t lastMs_ = -1, frozenUntil_ = 0;
};
} // namespace edge_gateway
