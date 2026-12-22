#include "v2_station_health.hpp"
#include "v2_files.hpp"

namespace edge_gateway {
namespace maintenance_v2 {
Response Service::health() {
    Writer w;
    w.beginObject().fieldBool("success", true).field("status", "ok").field("apiVersion", "2").field("maintenanceApi", "v2").fieldInt("ts", nowMs())
        .field("message", "SystemMonitor maintenance v2 is running");
    if (options_.stationPolicy.station()) writeStationHealth(w, options_);
    w.endObject();
    return jsonResponse(200, w.text());
}

}
}
