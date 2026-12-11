#include "src/station_time_witness.hpp"
#include <csignal>
#include <iostream>
namespace {
volatile std::sig_atomic_t active = 1;
void stop(int) { active = 0; }
} // namespace
int main() {
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
    try {
        edge_gateway::runStationTimeWitness({}, [] { return active != 0; });
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "station time witness stopped: " << e.what() << '\n';
        return 1;
    }
}
