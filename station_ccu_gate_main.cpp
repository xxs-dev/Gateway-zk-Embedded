#include "edge_gateway/station_ccu_ipc.hpp"
#include <cstdio>
#include <sys/stat.h>

namespace {
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }
} // namespace
int main(int argc, char **argv) {
    umask(0077);
    std::string config;
    bool validate = false, once = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && config.empty() && i + 1 < argc)
            config = argv[++i];
        else if (arg == "--validate" && !validate)
            validate = true;
        else if (arg == "--once" && !once)
            once = true;
        else
            return 2;
    }
    if (config.empty() || std::signal(SIGINT, stop) == SIG_ERR || std::signal(SIGTERM, stop) == SIG_ERR)
        return 2;
    try {
        return edge_gateway::runStationCcuGate(config, validate, once, stopping);
    } catch (...) {
        std::fputs("StationCcuGate healthy=false: configuration, storage or IPC unavailable\n", stderr);
        return 1;
    }
}
