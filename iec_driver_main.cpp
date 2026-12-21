#include <chrono>
#include <csignal>
#include <algorithm>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#ifndef _WIN32
#include <sys/prctl.h>
#endif

#include "edge_gateway/common/command_executor_interface.hpp"
#include "edge_gateway/am5se_iec103_client.hpp"
#include "edge_gateway/config_loader.hpp"
#include "edge_gateway/channel_trace.hpp"
#include "edge_gateway/timing_policy.hpp"
#include "edge_gateway/gateway_daemon.hpp"
#include "edge_gateway/iec_client.hpp"
#include "edge_gateway/iec_ft12_client.hpp"
#include "edge_gateway/iec103_recording_command.hpp"
#include "edge_gateway/iec_collector.hpp"
#include "edge_gateway/soe_store.hpp"
#include "edge_gateway/iec_command_executor.hpp"
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/mock_serial_port.hpp"
#ifndef _WIN32
#include "edge_gateway/posix_serial_port.hpp"
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
#include "edge_gateway/hal/bridge/serial.hpp"
#endif
#endif

namespace {

volatile std::sig_atomic_t g_running = 1;

void handleSignal(int) {
    g_running = 0;
}

std::string basenameOf(const std::string& path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

std::string sanitizeProcessToken(std::string value) {
    for (auto& ch : value) {
        if (ch == '/' || ch == '\\' || ch == '.' || ch == '-' || ch == ' ') {
            ch = '_';
        }
    }
    return value;
}

void setProcessName(const std::string& name) {
#ifndef _WIN32
    prctl(PR_SET_NAME, name.substr(0, 15).c_str(), 0, 0, 0);
#else
    (void)name;
#endif
}

bool isTcpIecMode(const edge_gateway::DeviceConfig& config) {
    const auto type = config.protocol.type;
    return type == "iec104" || type == "iec103_tcp" ||
        (type == "iec103" &&
            (config.protocol.iec.transportMode == "tcp" ||
             config.protocol.iec.transportMode == "am5se_passive_tcp" ||
             config.protocol.iec.transportMode == "am5se_active_tcp"));
}

std::int64_t currentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

std::int64_t steadyTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

}  // namespace

#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
#include "edge_gateway/hal/bridge/driver_main.hpp"

static int runDriver(int argc, char* argv[]);
int main(int argc, char* argv[]) {
    return edge_gateway::hal::bridge::driverMain([&] { return runDriver(argc, argv); });
}

static int runDriver(int argc, char* argv[]) {
#else
int main(int argc, char* argv[]) {
#endif
    using namespace edge_gateway;

    std::string configPath = "config/runtime/devices/device_iec104_example.json";
    std::string appConfigPath = "config/runtime/apps/mqtt-service.json";
    bool useMock = false;
    bool once = false;
    bool listRecordings = false;
    int pullRecordingFan = -1;
    std::string recordingOutputDirectory;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--mock") {
            useMock = true;
        } else if (arg == "--once") {
            once = true;
        } else if (arg == "--list-recordings") {
            listRecordings = true;
        } else if (arg == "--pull-recording" && i + 1 < argc) {
            pullRecordingFan = std::stoi(argv[++i]);
        } else if (arg == "--recording-output" && i + 1 < argc) {
            recordingOutputDirectory = argv[++i];
        } else if (arg == "--config" && i + 1 < argc) {
            configPath = argv[++i];
        } else if (arg == "--app-config" && i + 1 < argc) {
            appConfigPath = argv[++i];
        }
    }

    const auto appConfig = ConfigLoader::loadAppConfigFromFile(appConfigPath);
    DeviceIdentity identity;
    if (!appConfig.identityConfigFile.empty()) {
        identity = ConfigLoader::loadDeviceIdentityFromFile(appConfig.identityConfigFile);
    }
    auto config = ConfigLoader::loadFromFile(configPath, identity);
    edge_gateway::setTraceChannel(configPath);
    TimingPolicyResolver::apply(config, &appConfig.timingPolicy);
    config.memoryStore.historyRetentionDays = appConfig.pointHistory.retentionDays;
    config.mqttDriver = appConfig.mqttDriver;
    config.emsCluster = appConfig.emsCluster;
    if (config.protocol.type != "iec104" && config.protocol.type != "iec101" &&
        config.protocol.type != "iec103" && config.protocol.type != "iec103_tcp" &&
        config.protocol.type != "iec103_serial") {
        throw std::invalid_argument("IecDriver requires protocol.type=iec104, iec101, iec103, iec103_tcp or iec103_serial");
    }

    const auto tcpMode = isTcpIecMode(config);
    auto processToken = tcpMode
        ? (config.protocol.type + "_" + std::to_string(config.protocol.tcp.port))
        : basenameOf(config.protocol.transport.serialPort);
    if (processToken.empty()) {
        processToken = basenameOf(configPath);
    }
    setProcessName("iec-" + sanitizeProcessToken(processToken));

    std::shared_ptr<IecClient> iecClient;
    if (tcpMode) {
        if (useMock) {
            throw std::invalid_argument("--mock is not supported for IEC TCP");
        }
        if (config.protocol.iec.transportMode == "am5se_passive_tcp" ||
            config.protocol.iec.transportMode == "am5se_active_tcp") {
            iecClient = std::make_shared<Am5seIec103Client>(
                config.protocol.iec,
                config.protocol.tcp);
        } else if (config.protocol.type == "iec104") {
            iecClient = std::make_shared<Iec104Client>(config.protocol.tcp, config.protocol.iec);
        } else {
            iecClient = std::make_shared<IecFt12Client>(config.protocol.type, config.protocol.tcp, config.protocol.iec);
        }
    } else {
        SerialPortOptions serialOptions;
        serialOptions.device = config.protocol.transport.serialPort;
        serialOptions.baudRate = config.protocol.transport.baudRate;
        serialOptions.dataBits = config.protocol.transport.dataBits;
        serialOptions.stopBits = config.protocol.transport.stopBits;
        serialOptions.parity = config.protocol.transport.parity;
        serialOptions.timeoutMs = config.protocol.transport.timeoutMs;
        serialOptions.frameIntervalMs = std::max(0, config.protocol.transport.frameIntervalMs);
        serialOptions.readRetryCount = std::max(0, config.protocol.transport.readRetryCount);
        serialOptions.rs485 = config.protocol.transport.rs485;

        std::shared_ptr<ISerialPort> serialPort;
#ifdef _WIN32
        useMock = true;
#endif
        if (useMock) {
            serialPort = std::make_shared<MockSerialPort>();
        }
#ifndef _WIN32
        else {
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
            serialPort = edge_gateway::hal::bridge::serialPortFor(serialOptions);
#else
            serialPort = std::make_shared<PosixSerialPort>(serialOptions);
#endif
        }
#endif
        iecClient = std::make_shared<IecFt12Client>(config.protocol.type, serialPort, config.protocol.iec);
    }

    if (config.protocol.iec.soe.enabled) {
        if (config.protocol.iec.soe.recordingLinkEnabled &&
            (config.machineCode.empty() || config.meterCode.empty()))
            throw std::invalid_argument("SOE recording association requires machineCode and meterCode");
        auto am5 = std::dynamic_pointer_cast<Am5seIec103Client>(iecClient);
        if (!am5) throw std::runtime_error("SOE requires an AM5SE client");
        auto history = std::make_shared<SoeStore>(config.protocol.iec.soe.sqlitePath);
        am5->setSoeSink([history, config](const std::vector<Iec103SoeEvent>& incoming) {
            auto events = incoming;
            for (auto& event : events) describeIec103Soe(event, config);
            history->append(events);
        });
        if(config.protocol.iec.soe.recordingLinkEnabled) {
            am5->setSoeRecordingSinks(
                [history,config](const std::vector<Iec103DisturbanceRecord>& records,bool complete,bool success,std::int64_t checked) {
                    history->recordDirectory(config,records,complete,success,checked);
                },
                [history,config](const Iec103DisturbanceRecord& record,const Iec103ComtradeFiles& files,std::int64_t downloaded) {
                    history->recordDownload(config,record,files,downloaded);
                });
        }
    }

    if (listRecordings) {
        const auto records = iecClient->listDisturbanceRecords(config.protocol.iec.recordingTimeoutMs);
        for (const auto& record : records) {
            std::cout << "fan=" << record.fan
                      << " state=" << record.state
                      << " timestampMs=" << record.timestampMs
                      << " rawTime=" << record.rawTimeHex
                      << std::endl;
        }
        return 0;
    }
    if (pullRecordingFan >= 0) {
        const auto files = iecClient->pullComtradeRecording(
            pullRecordingFan,
            recordingOutputDirectory,
            config.protocol.iec.recordingTimeoutMs);
        std::cout << "fan=" << files.fan
                  << " cfg=" << files.cfgPath
                  << " cfgBytes=" << files.cfgBytes
                  << " dat=" << files.datPath
                  << " datBytes=" << files.datBytes
                  << std::endl;
        return 0;
    }

    // Reattach in place: an ownerless segment can contain offline-migrated history.
    MemoryPointStore store(config.memoryStore);
    GatewayDaemon daemon(
        config,
        store,
        [iecClient](const DeviceConfig& runtimeConfig, MemoryPointStore& runtimeStore) {
            return std::unique_ptr<ICollector>(
                new IecCollector(runtimeConfig, runtimeStore, iecClient)
            );
        },
        [iecClient](const DeviceConfig& runtimeConfig, MemoryPointStore& runtimeStore) {
            return std::unique_ptr<ICommandExecutor>(
                new IecCommandExecutor(runtimeConfig, runtimeStore, iecClient)
            );
        },
        nullptr,
        nullptr,
        appConfig.systemMonitor.realtimeMeterLeaseFile
    );

    if (once) {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()
        ).count();
        daemon.collectOnce(now);
        daemon.flushPersistentOnce();
        return 0;
    }

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
#ifdef SIGPIPE
    // A peer resetting a TCP connection must fail the send, not kill the driver.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    std::unique_ptr<Iec103RecordingCommandServer> recordingCommandServer;
    if (config.protocol.iec.transportMode == "am5se_passive_tcp" ||
        config.protocol.iec.transportMode == "am5se_active_tcp") {
        recordingCommandServer.reset(new Iec103RecordingCommandServer(
            iecClient,
            config.protocol.iec.recordingCommandSocket.empty()
                ? defaultIec103RecordingSocketPath(configPath)
                : config.protocol.iec.recordingCommandSocket,
            config.protocol.iec.recordingDirectory,
            config.protocol.iec.recordingTimeoutMs));
        recordingCommandServer->start();
    }
    daemon.start();
    const auto runtimeMeterCount = config.meters.empty() ? 1 : config.meters.size();
    std::cout << "iec driver started"
              << " config=" << configPath
              << " appConfig=" << appConfigPath
              << " protocol=" << config.protocol.type
              << " transportMode=" << (tcpMode ? "tcp" : "serial")
              << " meters=" << runtimeMeterCount
              << " sharedMemory=" << config.memoryStore.sharedMemoryName
              << " sqlite=" << config.memoryStore.sqlitePath
              << " recordingSocket=" << (recordingCommandServer
                    ? recordingCommandServer->socketPath()
                    : "disabled")
              << " mqtt=disabled"
              << std::endl;

    // Interval measured on the steady clock: a wall-clock step must not stall or flood clock sync.
    std::int64_t lastClockSyncMs = 0;
    bool clockSynced = false;
    while (g_running) {
        if (config.protocol.type == "iec104" && config.protocol.iec.clockSyncIntervalSec > 0) {
            const auto now = steadyTimeMs();
            const auto intervalMs = static_cast<std::int64_t>(config.protocol.iec.clockSyncIntervalSec) * 1000;
            if (!clockSynced || now - lastClockSyncMs >= intervalMs) {
                clockSynced = true;
                lastClockSyncMs = now;
                try {
                    iecClient->synchronizeClock(currentTimeMs());
                } catch (const std::exception& ex) {
                    std::cerr << "IEC104 clock sync failed: " << ex.what() << std::endl;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    daemon.stop();
    if (recordingCommandServer) {
        recordingCommandServer->stop();
    }
    std::cout << "iec driver stopped" << std::endl;
    return 0;
}
