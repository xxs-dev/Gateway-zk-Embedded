#pragma once
#include <cstdint>
#include <limits>
#include <memory>
namespace edge_gateway {
inline constexpr double stationMissing = std::numeric_limits<double>::quiet_NaN();
struct StationPq {
    double p = stationMissing, q = stationMissing;
};
struct StationRampWindow {
    StationPq from, maxChange;
    std::int64_t intervalMs, untilMs;
};
// Copying a decision into the allocation request also transfers its immutable loss-ramp fence.
struct StationTarget : StationPq {
    StationTarget() = default;
    StationTarget(double active, double reactive) : StationPq{active, reactive} {}
    std::shared_ptr<const StationRampWindow> ramp;
};
inline bool towardZero(double from, double to) {
    return from >= 0 ? to >= 0 && to <= from : to <= 0 && to >= from;
}
inline bool towardZero(StationPq from, StationPq to) {
    return towardZero(from.p, to.p) && towardZero(from.q, to.q);
}
enum class StationHardSwitch { Invalid, Remote, Local };
enum class StationSoftMode { None, Dispatch, LossRamp, Schedule };
enum class StationDispatchSourceState {
    Failsafe,
    RemoteTracking,
    StandbyNoWrite,
    RampToZero,
    LocalScheduleTracking
};
} // namespace edge_gateway
