#pragma once
#include "edge_gateway/station_dispatch_types.hpp"
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>
namespace edge_gateway {
enum class AgcAvcRuntimeState;
struct StationDispatchDecision;
struct StationDispatchInputs;
struct StationAllocation;
enum class StationConfirmationStatus { Executed, Rejected, Unknown };
struct StationConfirmation {
    std::uint64_t correlationId;
    StationConfirmationStatus status;
    std::int64_t timestampMs;
};
struct StationLoopEvidence {
    StationPq pccError;
    std::optional<std::int64_t> stableWindowMs;
    std::optional<bool> stable;
    std::optional<std::uint64_t> unknownCount;
    std::optional<StationConfirmation> recent;
    // Last completed cycle: measured elapsed time, not command deadline or estimated network delay.
    std::array<std::optional<std::uint64_t>, 4> latencyUs{};
};
struct StationClusterProjection {
    std::string clusterId, pcsGroupId;
    double chargeKw, dischargeKw, reactiveKvar;
    bool excluded;
    std::string reason;
};
struct StationAgcAvcSnapshot {
    std::int64_t sampledMs = -1, validUntilMs = 0;
    StationDispatchSourceState sourceState = StationDispatchSourceState::Failsafe;
    std::optional<AgcAvcRuntimeState> runtimeState;
    StationHardSwitch position = StationHardSwitch::Invalid;
    StationSoftMode mode = StationSoftMode::None;
    std::uint64_t sessionEpoch = 0, mappingEpoch = 0;
    StationPq raw, effective, unserved;
    std::string unservedReason;
    std::vector<StationClusterProjection> clusters;
    StationLoopEvidence evidence;
};
StationAgcAvcSnapshot stationAgcProjection(const StationDispatchInputs &, const StationDispatchDecision &,
                                           AgcAvcRuntimeState, const StationAllocation &, StationLoopEvidence,
                                           std::int64_t validUntilMs);
// Single trusted policy publisher; readers get immutable snapshots, never an intent port.
class StationAgcReadModel {
  public:
    void publish(StationAgcAvcSnapshot s) {
        std::atomic_store(&latest_, std::make_shared<const StationAgcAvcSnapshot>(std::move(s)));
    }
    std::shared_ptr<const StationAgcAvcSnapshot> read(std::int64_t now) const {
        auto s = std::atomic_load(&latest_);
        return s && s->sampledMs >= 0 && s->sampledMs <= now && now < s->validUntilMs ? s : nullptr;
    }

  private:
    std::shared_ptr<const StationAgcAvcSnapshot> latest_;
};
// Same allowlisted bytes for maintenance and station SCADA; no parser or mutation path.
std::string stationAgcDiagnostic(const StationAgcAvcSnapshot *, std::int64_t nowMonoMs);
} // namespace edge_gateway
