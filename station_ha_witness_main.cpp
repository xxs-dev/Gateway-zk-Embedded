#include "edge_gateway/station_ha_ipc.hpp"
#include "src/station_daemon.hpp"
int main(int argc, char **argv) {
    return edge_gateway::daemon::launch(argc, argv, [](const auto &o) {
        edge_gateway::runStationHaWitness(o.path, o.validate);
    });
}
