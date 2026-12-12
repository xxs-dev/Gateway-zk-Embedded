#pragma once
#include "edge_gateway/station_dispatch_types.hpp"
#include <array>
#include <deque>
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
    std::array<std::optional<std::uint64_t>, 4> latencyUs{}, latencyLimitUs{};
};
struct StationLatencySummary {
    std::uint64_t count = 0, exceededCount = 0, missingCount = 0;
    std::optional<std::uint64_t> lastUs, p50Us, p95Us, p999Us, maxUs;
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
    std::array<StationLatencySummary, 4> latency{};
};
StationAgcAvcSnapshot stationAgcProjection(const StationDispatchInputs &, const StationDispatchDecision &,
                                           AgcAvcRuntimeState, const StationAllocation &, StationLoopEvidence,
                                           std::int64_t validUntilMs);
// Single trusted policy publisher; readers get immutable snapshots, never an intent port.
class StationAgcReadModel {
  public:
    static constexpr size_t windowSize = 1024;
    void publish(StationAgcAvcSnapshot);
    std::string diagnostic(std::int64_t now) const;
    // Health serialization needs the original sample window to distinguish missing from expired.
    std::shared_ptr<const StationAgcAvcSnapshot> diagnosticSnapshot() const {
        return std::atomic_load(&latest_);
    }
    std::shared_ptr<const StationAgcAvcSnapshot> read(std::int64_t now) const {
        auto s = std::atomic_load(&latest_);
        return s && s->sampledMs >= 0 && s->sampledMs <= now && now < s->validUntilMs ? s : nullptr;
    }

  private:
    std::deque<StationLoopEvidence> window_;
    std::shared_ptr<const StationAgcAvcSnapshot> latest_;
};
// Same allowlisted bytes for maintenance and station SCADA; no parser or mutation path.
std::string stationAgcDiagnostic(const StationAgcAvcSnapshot *, std::int64_t nowMonoMs);
} // namespace edge_gateway
