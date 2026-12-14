#include "edge_gateway/station_role_policy.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include "edge_gateway/agc_rt_bootstrap.hpp"
#ifdef __linux__
#include "edge_gateway/station_ccu_client_bridge.hpp"
#include "edge_gateway/station_coord_dispatch_ingress.hpp"
#endif
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#ifndef _WIN32
#include <sys/prctl.h>
#endif

#include "edge_gateway/agc_avc_service.hpp"
#include "edge_gateway/config_loader.hpp"
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/point_store_router.hpp"

namespace {

static_assert(std::atomic<bool>::is_always_lock_free, "signal handler needs lock-free store");
std::atomic<bool> g_running{true};

void handleSignal(int) {
    g_running.store(false, std::memory_order_relaxed);
}

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

void addUnique(std::vector<std::string>& values, std::unordered_set<std::string>& seen, const std::string& value) {
    if (!value.empty() && seen.insert(value).second) {
        values.push_back(value);
    }
}

void setProcessName() {
#ifndef _WIN32
    prctl(PR_SET_NAME, "gateway-agcavc", 0, 0, 0);
#endif
}

// P0 has no authenticated dispatch/lease endpoint. Never synthesize targets, clock grants or write authority.
class Uncommissioned final : public edge_gateway::AgcDispatchIngress, public edge_gateway::AgcRtBus {
    edge_gateway::AgcRtCommand command() override { return {}; }
    edge_gateway::ClockUsagePermit permit() override { return {}; }
    bool authorized(const edge_gateway::AgcRtCommand &) override { return false; }
    edge_gateway::AgcRealtimeSnapshot read() override { return {}; }
    bool current(const edge_gateway::AgcRealtimeSnapshot &, edge_gateway::AgcNs) const noexcept override {
        return false;
    }
    bool outletPermitted(const edge_gateway::AgcRealtimeSnapshot &, edge_gateway::AgcNs) override { return false; }
};
int coord(const edge_gateway::AppConfig &app, const std::string &witnessed, bool validate, bool once) {
    const auto &cfg = app.agcAvc;
    using namespace edge_gateway;
    Uncommissioned disconnected;
    AgcSystemClock clk;
    AgcRtOutlet *outlet = nullptr;
    const StationCoordDispatchIngress *commissioned = nullptr;
    AgcDispatchIngress *ingress = &disconnected;
    std::shared_ptr<StationClockGuard> guard;
#ifdef __linux__
    std::unique_ptr<StationCoordCcuBridge> bridge;
    std::unique_ptr<StationCoordDispatchIngress> dispatch;
    const auto root = witnessed.empty() ? json::JsonValue{} : json::JsonParser(witnessed).parse();
    const auto *agc = root.find("agcAvc");
    const auto *station = agc ? agc->find("stationRt") : nullptr;
    const bool writing = !cfg.shadowMode || cfg.submitWrites;
    if (StationCoordDispatchIngress::enabled(station, writing)) {
        try {
            bridge = std::make_unique<StationCoordCcuBridge>(root, app.nodeDeployment.stationId, cfg,
                                                             validate || !writing);
            dispatch = std::make_unique<StationCoordDispatchIngress>(*station, app.nodeDeployment.stationId,
                                                                      bridge->mappingEpoch());
            if (writing) {
                outlet = bridge.get();
                commissioned = dispatch.get();
            }
            ingress = dispatch.get();
        } catch (...) {
            if (station->find("boardQualificationFile"))
                throw std::invalid_argument("P0 coord write forbidden: invalid commissioning or boardQualificationFile");
            throw std::invalid_argument("P0 coord write forbidden");
        }
    }
#else
    (void)witnessed;
    if (!cfg.shadowMode || cfg.submitWrites) throw std::invalid_argument("P0 coord write forbidden");
#endif
    std::unique_ptr<StationAtomicSampleRing> ring;
    std::unique_ptr<AgcRingAdapter> adapter;
    const auto &rt = cfg.stationRt;
    if (!rt.sampleRing.empty()) {
        StationSourceId id{};
        if (rt.authenticatedNode.empty() || rt.authenticatedNode.size() >= sizeof id.authenticatedNode ||
            rt.logicalDevice.empty() || rt.logicalDevice.size() >= sizeof id.logicalDevice)
            throw std::invalid_argument("invalid commissioned SAS1 source");
        std::strcpy(id.authenticatedNode, rt.authenticatedNode.c_str());
        std::strcpy(id.logicalDevice, rt.logicalDevice.c_str());
        if (validate) {
            (void)AgcRingAdapter::bindings(cfg);
            AgcAvcRealtimeEngine check(cfg, disconnected, clk, rt.missLimit);
            return 0; // validation must never claim/fence a running reader
        }
        ring = StationAtomicSampleRing::openReader(rt.sampleRing, id);
#ifdef __linux__
        if (dispatch) {
            dispatch->start();
            guard = dispatch->clockGuard();
        }
#endif
        if (!guard) guard = std::make_shared<StationClockGuard>(0);
        adapter = std::make_unique<AgcRingAdapter>(*ring, guard, *ingress, cfg, clk, 0, 0);
#ifdef __linux__
        if (bridge) adapter->bindMapping(bridge->mappingEpoch());
#endif
    }
    AgcRtBus &bus = adapter ? static_cast<AgcRtBus &>(*adapter) : static_cast<AgcRtBus &>(disconnected);
    if (validate) {
        AgcAvcRealtimeEngine check(cfg, bus, clk, rt.missLimit);
        return 0;
    }
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    return runStationAgc(cfg, bus, clk, once, [] { return g_running.load(std::memory_order_relaxed); },
                         nullptr, outlet, commissioned);
}
} // namespace

int main(int argc, char *argv[]) {
    using namespace edge_gateway;

    std::string appConfigPath = "config/runtime/apps/agc-avc-service.json";
    bool once = false;
    bool validateOnly = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--app-config" && i + 1 < argc) {
            appConfigPath = argv[++i];
        } else if (arg == "--once") {
            once = true;
        } else if (arg == "--validate") {
            validateOnly = true;
        }
    }

    try {
        setProcessName();
        std::string witnessed;
        const auto appConfig = edge_gateway::enforceProcessRoleAdmission("AgcAvcController", appConfigPath, "", &witnessed);
        if (appConfig.runtimeMode != "agc_avc") {
            throw std::invalid_argument("AgcAvcController requires runtimeMode=agc_avc");
        }
        if (appConfig.nodeDeployment.profile == NodeProfile::Coord) return coord(appConfig, witnessed, validateOnly, once);
        DeviceIdentity identity;
        if (!appConfig.identityConfigFile.empty()) {
            identity = ConfigLoader::loadDeviceIdentityFromFile(appConfig.identityConfigFile);
        }
        const auto deviceConfigs = ConfigLoader::loadMany(appConfig.deviceConfigFiles, identity);

        std::vector<std::string> sharedMemoryNames;
        std::unordered_set<std::string> seen;
        for (const auto& name : appConfig.agcAvc.sharedMemoryNames) {
            addUnique(sharedMemoryNames, seen, name);
        }
        for (const auto& config : deviceConfigs) {
            addUnique(sharedMemoryNames, seen, config.memoryStore.sharedMemoryName);
        }
        addUnique(sharedMemoryNames, seen, appConfig.agcAvc.outputSharedMemoryName);
        if (sharedMemoryNames.empty()) {
            sharedMemoryNames.push_back("gateway_point_store");
        }

        PointStoreRouter router;
        router.setPowerControlOwnershipFile(appConfig.agcAvc.ownership.leaseFile, "agc-avc");
        std::vector<std::unique_ptr<MemoryPointStore>> stores;
        stores.reserve(sharedMemoryNames.size());
        for (const auto& name : sharedMemoryNames) {
            stores.emplace_back(new MemoryPointStore(name));
            router.addStore(name, *stores.back());
        }
        router.addRoutesFromDeviceConfigs(deviceConfigs, "gateway_point_store");

        PointStoreAgcAvcBus pointBus(router);
        AgcAvcService service(appConfig.agcAvc, pointBus);
        const auto issues = service.validate();
        bool hasErrors = false;
        for (const auto& issue : issues) {
            std::cerr << "[agc-avc] " << issue.severity << " " << issue.path << ": " << issue.message << std::endl;
            hasErrors = hasErrors || issue.severity == "error";
        }
        if (hasErrors) {
            return 2;
        }
        if (validateOnly) {
            std::cout << "[agc-avc] validation passed" << std::endl;
            return 0;
        }
        if (!appConfig.agcAvc.enabled) {
            std::cout << "[agc-avc] module disabled" << std::endl;
            return 0;
        }

        std::signal(SIGINT, handleSignal);
        std::signal(SIGTERM, handleSignal);
        auto previousState = AgcAvcRuntimeState::Disabled;
        edge_gateway::finishProcessRoleAdmission();
        do {
            const auto output = service.tick(nowMs());
            if (output.state != previousState) {
                std::cout << "[agc-avc] state=" << agcAvcRuntimeStateName(output.state)
                          << " reason=" << output.reason << std::endl;
                previousState = output.state;
            }
            if (once) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max(50, appConfig.agcAvc.cycleMs)));
        } while (g_running.load(std::memory_order_relaxed));
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[agc-avc] fatal: " << ex.what() << std::endl;
        return 1;
    }
}
