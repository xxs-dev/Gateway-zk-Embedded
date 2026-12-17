#include "../linux/transport_fixture.hpp"
#include "edge_gateway/hal/bridge/can.hpp"
#include "edge_gateway/can_driver_service.hpp"

namespace hal_test {
using namespace edge_gateway::hal::bridge;

void frameChain() {
    Temporary temporary;
    const auto folder = temporary.path.string();
    edge_gateway::DeviceConfig config;
    config.protocol.type = "can_socketcan";
    auto& settings = config.protocol.can;
    settings.fdEnabled = true;
    settings.interfaceName = "CAN1";
    settings.frameStateFile = folder + "/frame.json";
    config.machineCode = "GW";
    config.meterCode = "BUS";
    config.mqttDriver.powerControlOwnershipFile = folder + "/owner";
    config.mqttDriver.priorityControlLeaseFile = folder + "/priority";
    auto& memory = config.memoryStore;
    memory.maxLatestPoints = memory.maxPendingWrites = memory.maxPersistentSamples = 64;
    memory.sqlitePath.clear();
    memory.controlDedupPath = folder + "/dedup.db";
    memory.sharedMemoryName = "hal_can_" + std::to_string(getpid());
    for (unsigned i : {0,1}) {
        edge_gateway::PointDefinition point;
        point.index = i + 101;
        point.pointCode = "bit" + std::to_string(i);
        point.enabled = point.write.enable = true;
        point.read.enable = false;
        point.write.dataType = "uint8";
        point.write.can.frameId = "0x321";
        point.write.can.dlc = point.write.can.bitLength = 8;
        point.write.can.byteOffset = i;
        point.write.can.templateSafe = true;
        config.points.push_back(point);
    }
    std::string first;
    config.startupWrites.push_back({"bit0","BUS",55.0});
    config.collect.receiveWaitMs = 5;
    for (int generation : {3,4}) {
        Bus bus;
        bus.state->current = bus.binding.generation = generation;
        bus.manager->positions["CAN1"] = bus.keys;
        bus.state->time = ClockSource::now();
        StartupHalBridge site{checked(bus.bound()), bus.manager, {}, {}};
        auto bridge = std::make_shared<CanHalBridge>(site, settings, bus.pair);
        bridge->bind();
        auto path = settings.frameStateFile + "." + bridge->partition();
        if (generation == 4) {
            CHECK(first != path);
            fs::copy_file(first, path);
            fs::copy_file(first, settings.frameStateFile);
        }
        edge_gateway::MemoryPointStore store(memory);
        edge_gateway::CanDriverService driver(config, store, nullptr, bridge);
        driver.start();
        driver.stop();
        CHECK(quiet(bus.pair->peer.number));
        auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        driver.checkInterfaceOnce(now, driver.steadyNowMs() + config.collect.interfaceCheckIntervalMs + 1);
        CHECK(driver.interfaceOnline());
        auto send = [&](int index, int value) {
            edge_gateway::PendingWriteCommand cmd;
            cmd.cmdId = "send" + std::to_string(index) + std::to_string(generation);
            cmd.index = index;
            cmd.source = "compute-engine";
            cmd.value = value;
            cmd.ts = cmd.acceptedAt = now;
            store.submitWriteCommand(cmd);
        };
        send(101, 42);
        if (generation == 3) send(102, 99);
        driver.processWritebackOnce(now);
        auto receipt = store.getWritebackResult("send101" + std::to_string(generation));
        if (generation == 3) {
            can_frame wire{};
            CHECK(!quiet(bus.pair->peer.number) && read(bus.pair->peer.number, &wire, sizeof wire) == CAN_MTU);
            CHECK(wire.data[0] == 42 && wire.data[1] == 99 && receipt && receipt->success);
            first = path;
        } else {
            CHECK(quiet(bus.pair->peer.number) && receipt && !receipt->success &&
                  receipt->message.find("no trusted state") != std::string::npos);
        }
    }
    edge_gateway::MemoryPointStore::cleanupOrphanedSegment(memory.sharedMemoryName);
    for (int test = 0; test < 7; ++test) {
        Bus bus;
        bus.manager->positions["CAN1"] = bus.keys;
        bus.state->time = ClockSource::now();
        auto& controller = bus.pair->live;
        if (test == 0) controller.state = BusState::Unknown;
        if (test == 1) controller.state = BusState::BusOff;
        if (test == 2) controller.bitrate = 250000;
        if (test == 3) controller.dataBitrate = 1000000;
        if (test == 4) controller.physicalKey = "net:other";
        if (test == 5) controller.mode |= CAN_CTRLMODE_LISTENONLY;
        if (test == 6) {
            bus.v11();
            bus.profile.can.front().terminal = settings.interfaceName = "CAN0_H-L";
            bus.manager->positions["CAN0_H-L"] = bus.keys;
            controller.location = "4541000.can";
        }
        CanHalBridge port({checked(bus.bound()), bus.manager, {}, {}}, settings, bus.pair);
        port.bind();
        rejects([&] { port.send({42, true, false, false, Bytes(8)}, false); });
        CHECK(quiet(bus.pair->peer.number));
        can_frame observed{};
        observed.can_id = 42;
        observed.can_dlc = 8;
        CHECK(write(bus.pair->peer.number, &observed, sizeof observed) == CAN_MTU && !port.receive(500));
    }
}
}
