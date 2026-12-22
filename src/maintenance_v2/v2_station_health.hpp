#pragma once
#include "v2_service.hpp"
#include "v2_json.hpp"
#include "edge_gateway/station_time_sync.hpp"
#include "edge_gateway/station_safety_runtime.hpp"
namespace edge_gateway::maintenance_v2 {
inline void writeStationHealth(Writer &w, const Options &options_) {
    if (options_.stationTimeDiagnostic)
        w.key("stationTime").raw(options_.stationTimeDiagnostic());
    {
        const auto h = options_.stationSafety ? options_.stationSafety() : StationSafetyHealth{};
        w.key("stationAgcAvc").raw(stationAgcDiagnostic(h.stationAgcAvc.get(), stationMonotonicMs()));
        w.key("stationNetwork")
            .beginObject()
            .field("state", name(h.network.state))
            .field("activePath", name(h.network.active))
            .fieldInt("switchCount", h.network.switches)
            .fieldBool("allowNewCommands", h.network.allowNewCommands)
            .fieldBool("dataStale", h.network.dataStale)
            .field("reason", name(h.network.reason))
            .endObject();
        w.key("stationUps")
            .beginObject()
            .field("state", name(h.ups.state))
            .field("reason", name(h.ups.reason))
            .fieldBool("telemetryMeasured", h.ups.telemetryMeasured)
            .field("outageTimingBasis", name(h.ups.outageTimingBasis))
            .fieldBool("watchdogBlocked", h.ups.watchdogBlocked)
            .fieldBool("allowNewDispatch", h.ups.allowNewDispatch)
            .key("outageSeconds");
        if (h.ups.outageSeconds)
            w.integer(*h.ups.outageSeconds);
        else
            w.null();
        w.endObject();
    }
}
} // namespace edge_gateway::maintenance_v2
