#include "chip.hpp"
#include "edge_gateway/hal/bridge/digital_io.hpp"
#include "edge_gateway/dio_collector.hpp"
#include "edge_gateway/dio_command_executor.hpp"
#include "edge_gateway/gateway_daemon.hpp"
#include <sstream>

namespace hal_test {
void relayChain() {
    using namespace edge_gateway::hal::bridge;
    Rig rig;
    rig.state->time = ClockSource::now();
    StartupHalBridge site{checked(rig.bound()), rig.manager, {{11,"DO1"}}, {}};
    site.lines["DO1"] = {"/dev/gpiochip1", {"dev:240:7"}, 16, {}, {}};
    edge_gateway::DeviceConfig config;
    config.protocol.type = "local_dio";
    config.machineCode = "GW";
    config.meterCode = "OUT";
    auto& point = config.points.emplace_back();
    point.pointCode = "relay";
    point.index = 420001;
    point.enabled = point.read.enable = point.write.enable = true;
    point.read.gpio = 11;
    point.read.activeHigh = false;
    point.write.dataType = point.read.dataType = "digital_output";
    auto chip = std::make_shared<Chip>();
    point.write.startupValue = 1;
    rejects([&] { DigitalIoHalBridge invalid(site, config, chip); });
    CHECK(chip->levels.empty());
    point.write.startupValue = 0;
    auto& memory = config.memoryStore;
    memory.maxLatestPoints = memory.maxPendingWrites = memory.maxPersistentSamples = 64;
    memory.sharedMemoryName = "hal_dio_" + std::to_string(getpid());
    memory.sqlitePath.clear();
    {
        edge_gateway::MemoryPointStore store(memory);
        for (int failure : {0,1,2,3}) {
            chip = std::make_shared<Chip>();
            auto port = std::make_shared<DigitalIoHalBridge>(site, config, chip);
            edge_gateway::DioCommandExecutor executor(config, store, port);
            edge_gateway::DioCollector collector(config, store, port);
            chip->fault = failure == 3 ? 1 : 0;
            CHECK(edge_gateway::applyDioStartupOutputs(config, *port).empty() == (failure != 3));
            const auto count = chip->levels.size();
            chip->fault = failure == 3 ? 0 : failure;
            if (failure == 0) CHECK(collector.collectOnce(1000).values.size() == 1);
            const auto result = executor.executeByIndex("write", point.index, 1.0, 1100);
            CHECK(result.success == (failure == 0) && result.submittedOnly == (failure == 0));
            CHECK(result.feedbackMismatch == (failure == 2) && result.outcomeUnknown == (failure == 1));
            CHECK(chip->levels.size() == count + (failure != 3));
            if (failure) continue;
            edge_gateway::GatewayDaemon daemon(config, store,
                [port](const auto& device, auto& points) {
                    return std::make_unique<edge_gateway::DioCollector>(device, points, port);
                },
                [port](const auto& device, auto& points) {
                    return std::make_unique<edge_gateway::DioCommandExecutor>(device, points, port);
                }, {});
            std::ostringstream log;
            auto old = std::cerr.rdbuf(log.rdbuf());
            chip->fault = 1;
            for (int i = 1; i <= 20; ++i) daemon.collectOnce(i * 10000);
            chip->fault = 0;
            std::cerr.rdbuf(old);
            auto errors = log.str();
            CHECK(errors.find("HAL 数字量 11") != std::string::npos &&
                  errors.find("collect failed") == std::string::npos &&
                  std::count(errors.begin(), errors.end(), '\n') == 1);
            port->observe(11, "");
            log.str("");
            old = std::cerr.rdbuf(log.rdbuf());
            std::vector<std::thread> threads;
            for (int worker = 0; worker < 4; ++worker) threads.emplace_back([&,worker] {
                for (int i = 0; i < 5000; ++i) {
                    port->observe(1000 + ((i * 4999 + worker) % 50021), std::string(500, 'x'));
                    port->observe(11, i % 2 ? "A" : "B");
                }
            });
            for (auto& thread : threads) thread.join();
            port->observe(11, "");
            port->observe(11, "first-after-recovery");
            std::cerr.rdbuf(old);
            auto bytes = log.str();
            CHECK(std::count(bytes.begin(), bytes.end(), '\n') == 4 && bytes.size() < 512 &&
                  bytes.find("first-after-recovery") != std::string::npos);
        }
    }
    edge_gateway::MemoryPointStore::cleanupOrphanedSegment(memory.sharedMemoryName);
}
}
