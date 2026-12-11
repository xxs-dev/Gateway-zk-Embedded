#pragma once
#include "edge_gateway/station_time_sync.hpp"
namespace edge_gateway {
#ifdef __linux__
struct StationWitnessPaths {
    std::string hardware = "/run/gateway-time-hardware-events", output = "/run/gateway-station-time-events",
                ledger = "/var/lib/gateway-station/time-witness-epoch", chronyc = "/usr/bin/chronyc",
                pmc = "/usr/sbin/pmc";
};
StationEventWatermark readStationWitness(const std::string &path, std::int64_t now, unsigned owner);
// Production main uses only fixed paths. Tests fork this same event loop with isolated mock tools.
void runStationTimeWitness(const StationWitnessPaths &, const std::function<bool()> &running);
#endif
} // namespace edge_gateway
