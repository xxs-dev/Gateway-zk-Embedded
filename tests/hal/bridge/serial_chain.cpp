#include "../linux/transport_fixture.hpp"
#include "edge_gateway/hal/bridge/serial.hpp"
#include "edge_gateway/modbus_error.hpp"
#include "edge_gateway/gateway_daemon.hpp"
#include "edge_gateway/control_dedup_store.hpp"
#include <filesystem>
#include "edge_gateway/modbus_rtu_client.hpp"

namespace {
int target = -1, fault = 0, flushes = 0, writes = 0;
}

extern "C" ssize_t __real_write(int, const void*, size_t);
extern "C" ssize_t __wrap_write(int fd, const void* bytes, size_t count) {
    if (fd == target && fd >= 0) {
        ++writes;
        if (fault == 2) count = 1;
    }
    return __real_write(fd, bytes, count);
}
extern "C" int __real_tcdrain(int);
extern "C" int __wrap_tcdrain(int fd) {
    if (fd == target && fault == 3) { errno = EIO; return -1; }
    return __real_tcdrain(fd);
}
extern "C" int __real_tcflush(int, int);
extern "C" int __wrap_tcflush(int fd, int how) {
    if (how == TCOFLUSH) ++flushes;
    return __real_tcflush(fd, how);
}

namespace {
int expireOn = 0, clockReads = 0;
std::uint32_t accepted = 0;
}
extern "C" std::uint32_t __real__ZN12edge_gateway26pendingWriteMonotonicNowMsEv();
extern "C" std::uint32_t __wrap__ZN12edge_gateway26pendingWriteMonotonicNowMsEv() {
    if (expireOn) return accepted + (++clockReads >= expireOn ? 6000 : 0);
    return __real__ZN12edge_gateway26pendingWriteMonotonicNowMsEv();
}

namespace hal_test {
void receipts(bool durable, int step) {
    using namespace edge_gateway;
    using namespace edge_gateway::hal::bridge;
    SerialRig rig;
    rig.manager->positions["S1"] = rig.keys;
    rig.state->time = ClockSource::now();
    SerialPortOptions options;
    options.device = "S1";
    options.baudRate = 115200;
    options.timeoutMs = 500;
    auto bridge = std::make_shared<SerialHalBridge>(StartupHalBridge{checked(rig.bound()), rig.manager, {}, {}},
                                                    options, rig.pty);
    bridge->open();
    auto client = std::make_shared<ModbusRtuClient>(bridge, options);
    DeviceConfig config;
    config.machineCode = "GW";
    config.meterCode = "RTU";
    config.protocol.type = "modbus_rtu";
    config.protocol.slave = 1;
    auto& point = config.points.emplace_back();
    point.index = 1001;
    point.pointCode = "command";
    point.address = 3;
    point.enabled = point.write.enable = true;
    point.write.function = 6;
    point.write.length = 1;
    point.write.dataType = "uint16";
    point.write.verifyAfterWrite = false;
    auto& memory = config.memoryStore;
    memory.sharedMemoryName = "rtu_" + std::to_string(getpid()) + std::to_string(step) + std::to_string(durable);
    memory.maxLatestPoints = memory.maxPersistentSamples = memory.maxPendingWrites = 64;
    memory.sqlitePath.clear();
    memory.pendingWriteMaxAgeMs = 5000;
    memory.controlDedupPath = "/tmp/" + memory.sharedMemoryName + ".db";
    memory.emsControlModeFile = memory.controlDedupPath + ".mode";
    {
        MemoryPointStore store(memory);
        GatewayDaemon daemon(config, store, client);
        PendingWriteCommand command;
        command.index = point.index;
        command.value = 42;
        command.cmdId = "expiry";
        command.source = "test";
        command.durableControl = durable;
        if (durable) CHECK(!ControlDedupStore(memory.controlDedupPath).bind("GW", "RTU", command));
        store.submitWriteCommand(command);
        accepted = store.peekPendingWriteCommands().at(0).acceptedMonotonicMs;
        target = rig.pty->opened;
        fault = step;
        writes = clockReads = 0;
        expireOn = step == 1 ? 2 : 3;
        CHECK(!daemon.processWritebackOnce(100));
        expireOn = 0;
        auto receipt = store.getWritebackResult(command.cmdId);
        CHECK(receipt && receipt->stage == (step == 1 ? "expired" : "writeback-timeout"));
        CHECK(receipt->outcomeUnknown == (step != 1) && !receipt->success);
        if (durable) {
            auto saved = ControlDedupStore(memory.controlDedupPath).result("GW", "RTU", command.cmdId);
            CHECK(saved && saved->stage == receipt->stage && saved->outcomeUnknown == receipt->outcomeUnknown);
            store.submitWriteCommand(command);
        }
        CHECK(!daemon.processWritebackOnce(101) && writes == (step == 1 ? 0 : 1));
        CHECK(store.peekPendingWriteCommands().empty());
        target = -1;
    }
    MemoryPointStore::cleanupOrphanedSegment(memory.sharedMemoryName);
    std::filesystem::remove(memory.controlDedupPath);
}

void serialChain() {
    for (bool durable : {false, true}) for (int step : {1,2,4}) receipts(durable, step);
    using namespace edge_gateway::hal::bridge;
    int line = 0;
    for (int uart : {16,7,3,8,2,11}) {
        SerialRig rig;
        auto& port = rig.profile.serial.front();
        port.terminal = "RS485_" + std::to_string(++line);
        port.candidate = "/dev/ttyAS" + std::to_string(uart);
        port.aliases.clear();
        rig.keys = {deviceKey(rig.pty->slave.number), "controller:uart" + std::to_string(uart)};
        rig.manager->positions[port.terminal] = rig.manager->aliases[port.candidate] = rig.keys;
        rig.state->time = ClockSource::now();
        edge_gateway::SerialPortOptions options;
        options.device = port.terminal;
        options.baudRate = 115200;
        options.timeoutMs = 300;
        SerialHalBridge bridge({checked(rig.bound()), rig.manager, {}, {}}, options, rig.pty);
        bridge.open();
        CHECK(write(rig.pty->master.number, "abcd", 4) == 4);
        CHECK(bridge.read(1, 100) == Bytes({'a'}));
        CHECK(bridge.read(4, 0) == Bytes({'b','c','d'}));
        CHECK(write(rig.pty->master.number, "z", 1) == 1 && !quiet(rig.pty->opened));
        CHECK(bridge.read(1, 0) == Bytes({'z'}));
        const auto start = ClockSource::now();
        for (int n = 0; n < 100; ++n) CHECK(bridge.read(1, 0).empty());
        CHECK(ClockSource::now() - start < 95ms);
        bridge.write({42});
        CHECK(!quiet(rig.pty->master.number) && !rig.pty->sets);
    }
    for (fault = 1; fault <= 5; ++fault) {
        SerialRig rig;
        rig.manager->positions["S1"] = rig.keys;
        rig.state->time = ClockSource::now();
        edge_gateway::SerialPortOptions options;
        options.device = "S1";
        options.baudRate = 115200;
        options.timeoutMs = 100;
        auto bridge = std::make_shared<SerialHalBridge>(StartupHalBridge{checked(rig.bound()), rig.manager, {}, {}},
                                                         options, rig.pty);
        bridge->open();
        target = rig.pty->opened;
        writes = flushes = 0;
        int callbacks = 0;
        bool failed = false;
        try {
            if (fault == 5) {
                edge_gateway::ModbusRtuClient client(bridge, options);
                // 下发前必须排掉上一轮残留，不能将旧响应误判为本次成功。
                CHECK(write(rig.pty->master.number, "old", 3) == 3 && !quiet(target));
                client.writeSingleRegister(1, 3, 42);
            } else bridge->write({1,2,3}, [&] {
                ++callbacks;
                if (fault == 1 || ((fault == 2 || fault == 4) && callbacks == 2))
                    throw std::system_error(EPERM, std::generic_category());
            });
        } catch (const edge_gateway::ModbusError& ex) {
            CHECK(ex.requestSent() == (fault != 1) && edge_gateway::isWriteOutcomeUnknown(ex) == (fault != 1));
            if (fault == 2) CHECK(std::string(ex.what()).find("部分") != std::string::npos);
            failed = true;
        }
        target = -1;
        CHECK(failed && writes == (fault == 1 ? 0 : 1));
        CHECK(flushes == (fault >= 2 && fault <= 4 ? 1 : 0));
    }
}
}
