#include "edge_gateway/station_mpst_bridge.hpp"
#include "src/station_daemon.hpp"
int main(int argc, char **argv) {
    return edge_gateway::daemon::launch(argc, argv, [](const auto &o) {
        edge_gateway::runStationMpstBridge(o.path, o.validate, o.once);
    }, true);
}
