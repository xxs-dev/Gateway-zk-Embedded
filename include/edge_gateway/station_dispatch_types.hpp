#pragma once
#include <cstdint>
#include <limits>
namespace edge_gateway {
inline constexpr double stationMissing = std::numeric_limits<double>::quiet_NaN();
struct StationPq {
    double p = stationMissing, q = stationMissing;
};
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
