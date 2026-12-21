#include "../linux/transport_fixture.hpp"
#include "edge_gateway/hal/bridge/serial.hpp"
#include "edge_gateway/hal/bridge/can.hpp"
#include "edge_gateway/hal/bridge/digital_io.hpp"
#include "edge_gateway/hal/bridge/ota.hpp"
#include "edge_gateway/hal/linux/locks.hpp"
#include "edge_gateway/posix_serial_port.hpp"
#include "edge_gateway/sysfs_gpio_port.hpp"
#include "edge_gateway/modbus_rtu_client.hpp"
#include "edge_gateway/dio_command_executor.hpp"
#include "edge_gateway/ota_service.hpp"
#include "chip.hpp"
#include "edge_gateway/dlt645_client.hpp"
#include "edge_gateway/dlt645_mock_serial_port.hpp"
#include "edge_gateway/dlt645_time_sync.hpp"
#include "../../../src/hal/bridge/binding.hpp"
#include "edge_gateway/hal/bridge/driver_main.hpp"
#include <linux/gpio.h>
#include <cstring>

namespace hal_test {
void relayChain();
void frameChain();
void serialChain();
namespace {
using namespace edge_gateway::hal::bridge;

StartupHalBridge site(Rig& rig) {
    rig.state->time = ClockSource::now();
    return {checked(rig.bound()), rig.manager, {}, {}};
}

void startupFailures() {
    Fixture fixture;
    Inspection site;
    site.evidence = fixture.evidence;
    site.record = fixture.record;
    site.binding = fixture.binding;
    site.state = fixture.state;
    site.binding.approvedSerial["S1"] = {"dev:240:16"};
    auto& locations = site.evidence.mappings.emplace();
    locations.serial = {{"/dev/ttyAS0", {"dev:240:0"}}, {"/dev/ttyAS16", {"dev:240:16"}},
                        {"/dev/ttySP1", {"dev:240:16"}}};
    locations.network = {{"eth0", "mac0"}, {"eth1", "mac1"}};
    auto identify = [&](Generation first, Generation next, int expected) {
        unsigned reads = 0;
        fixture.state->duringGeneration = [&] { fixture.state->current = reads++ ? next : first; };
        const auto code = driverMain([&] { site.detectBoard(); return 0; });
        fixture.state->duringGeneration = {};
        CHECK(code == expected && reads == 1);
    };
    identify(3, 3, 0);
    identify(0, 0, EXIT_FAILURE);
    identify(0, 3, EXIT_FAILURE);
    identify(3, 3, 0);
    locations.serial["/dev/ttySP1"] = {"dev:240:15"};
    identify(3, 3, EX_CONFIG);

    // 分别在保留口、别名和签发许可时出错。失败不能占用设备，原配置重试应成功。
    struct FlakyManager : Manager {
        mutable std::string failedPath;
        mutable bool changed = false;
        Result<Keys> resolve(const std::string& name) const override {
            if (failedPath != name) return Manager::resolve(name);
            failedPath.clear();
            return Error{ErrorCode::ReadbackFailed, name, "临时读取失败"};
        }
        Result<std::unique_ptr<AccessGuard>> grant(const Endpoint& port, Action action) const override {
            if (std::exchange(changed, false))
                return Error{ErrorCode::StaleManifest, port.terminal, "授权时换代"};
            return Manager::grant(port, action);
        }
    };
    Startup rig;
    auto manager = std::make_shared<FlakyManager>();
    manager->board = rig.binding.board;
    manager->aliases = rig.manager->aliases;
    manager->revision = 3;
    manager->actions = {Action::Configure};
    rig.manager = manager;
    rig.memory = std::make_shared<MemoryResources>(manager, rig.state);
    rig.registry = {{BackendKind::Serial, rig.memory}};
    rig.plan.required = {"S1"};
    auto attempt = [&] {
        auto assembly = checked(rig.start());
        checked(assembly.leases.at("S1").request(Action::Configure, rig.state->time + 1s));
        return 0;
    };
    for (auto path : {"/dev/ttyAS0", "/dev/ttySP1"}) {
        manager->failedPath = path;
        auto attempts = rig.memory->attempts;
        CHECK(driverMain(attempt) == EXIT_FAILURE && manager->failedPath.empty());
        CHECK(rig.memory->attempts == attempts && driverMain(attempt) == 0);
    }
    manager->changed = true;
    CHECK(driverMain(attempt) == EXIT_FAILURE && !manager->changed);
    CHECK(driverMain(attempt) == 0);
    manager->actions.clear();
    CHECK(driverMain(attempt) == EX_CONFIG && !rig.memory->writes);
}

void syncErrors() {
    using namespace edge_gateway;
    // 只在模拟端口抛出异常。分别覆盖发送前失败与写入结果不明，检查日志和落盘状态。
    struct Port : Dlt645MockSerialPort {
        bool beforeWrite = true;
        void open() override {
            if (beforeWrite) throw std::runtime_error("PRIVATE_OPEN");
            Dlt645MockSerialPort::open();
        }
        void write(const std::vector<uint8_t>&) override { throw std::runtime_error("PRIVATE_WRITE"); }
    };
    setenv("EDGE_GATEWAY_HAL", "1", 1);
    setenv("TZ", "UTC", 1);
    tzset();
    Temporary folder;
    auto path = folder.path / "PRIVATE_STATUS";
    for (bool before : {true, false}) {
        auto port = std::make_shared<Port>();
        port->beforeWrite = before;
        auto client = std::make_shared<Dlt645Client>(port, SerialPortOptions{});
        std::string log;
        Dlt645TimeSync sync({true, 3600000}, client, path.string(),
            [](std::int64_t) { Dlt645ClockState clock; clock.trusted = true; return clock; },
            [] { return 1735732800000LL; }, [&](const std::string& line) { log += line; });
        CHECK(!sync.tick(1000));
        const std::string reason = before ? "send_failed" : "send_uncertain";
        const auto saved = get(path);
        CHECK(sync.status().reason == reason && log.find(reason) != std::string::npos);
        CHECK(saved.find(reason) != std::string::npos && (saved + log).find("PRIVATE_") == std::string::npos);
    }
}

void driverExit() {
    CHECK(driverMain([] { return 9; }) == 9);
    auto reject = [](ErrorCode code) {
        return driverMain([&] {
            checked(Result<void>(Error{code, "私有端子", "内部错误"}));
            return 0;
        });
    };
    for (auto code : {ErrorCode::Busy, ErrorCode::ReadbackFailed, ErrorCode::Timeout, ErrorCode::InsufficientSpace})
        CHECK(reject(code) == EXIT_FAILURE);
    for (auto code : {ErrorCode::PermissionDenied, ErrorCode::WrongBoard, ErrorCode::InvalidProfile})
        CHECK(reject(code) == EX_CONFIG);
    // 用本地套接字对模拟一次绑定失败，再用同一份授权重新启动。
    struct FlakyCan : Pair {
        bool unavailable = true;
        int bindIndex(int fd, int index) const override {
            return unavailable ? -1 : Pair::bindIndex(fd, index);
        }
    };
    Bus bus(true);
    bus.manager->positions["CAN1"] = bus.keys;
    edge_gateway::CanProtocolConfig config;
    config.fdEnabled = true;
    config.interfaceName = "CAN1";
    auto ops = std::make_shared<FlakyCan>();
    auto start = [&] {
        CanHalBridge bridge(site(bus), config, ops);
        bridge.bind();
        return 0;
    };
    CHECK(driverMain(start) == EXIT_FAILURE);
    ops->unavailable = false;
    CHECK(driverMain(start) == 0);
    CHECK(driverMain([]() -> int { throw BridgeError("不能写入日志的配置值"); }) == EX_CONFIG);
    CHECK(driverMain([]() -> int { throw std::runtime_error("临时资源故障"); }) == EXIT_FAILURE);
}

void legacy() {
    unsetenv("EDGE_GATEWAY_HAL");
    CHECK(!enabled());
    CHECK(dynamic_cast<edge_gateway::PosixSerialPort*>(serialPortFor({}).get()));
    CHECK(dynamic_cast<edge_gateway::SysfsGpioPort*>(digitalPortFor({}).get()));
    setenv("EDGE_GATEWAY_HAL", "0", 1);
    CHECK(!enabled() && dynamic_cast<edge_gateway::PosixSerialPort*>(serialPortFor({}).get()));
    CHECK(dynamic_cast<edge_gateway::SysfsGpioPort*>(digitalPortFor({}).get()));
    setenv("EDGE_GATEWAY_HAL", "invalid", 1);
    rejects([] { serialPortFor({}); });
    setenv("EDGE_GATEWAY_HAL", "1", 1);
    CHECK(enabled());
    rejects([] { serialPortFor({}); });
    rejects([] { digitalPortFor({}); });
    edge_gateway::OtaConfig config;
    config.enabled = true;
    config.requireSignature = false;
    rejects([&] { OtaHalBridge::validateEntry(config, {}); });
}

void startup() {
    SerialRig rig;
    rig.manager->positions["S1"] = rig.keys;
    edge_gateway::SerialPortOptions options;
    options.device = "S1";
    rig.evidence.device.clear();
    rejects([&] { site(rig); });
    rig.evidence.device = rig.binding.device;
    rig.profile.commissioned = false;
    rejects([&] { site(rig); });
    rig.profile.commissioned = true;
    rig.manager->aliases["/dev/ttyAS0"] = rig.keys;
    auto probe = [&] { SerialHalBridge(site(rig), options, rig.pty).open(); };
    rejects(probe);
    rig.manager->aliases["/dev/ttyAS0"] = {"dev:240:0"};
    rig.manager->aliases["/dev/ttySP1"] = {"dev:188:2"};
    rejects(probe);
    CHECK(!rig.manager->locks.calls && rig.pty->opened == -1 && !rig.pty->sets);
}

void serial() {
    for (bool driver : {false, true}) {
        SerialRig rig(driver);
        rig.manager->positions["S1"] = rig.keys;
        edge_gateway::SerialPortOptions options;
        options.device = "/dev/ttySP1";
        options.baudRate = 115200;
        options.timeoutMs = 800;
        auto port = std::make_shared<SerialHalBridge>(site(rig), options, rig.pty);
        edge_gateway::ModbusRtuClient client(port, options);
        auto responder = std::async(std::launch::async, [&] {
            Bytes query(8);
            pollfd ready{rig.pty->master.number, POLLIN, 0};
            CHECK(poll(&ready, 1, 2000) == 1);
            CHECK(read(ready.fd, query.data(), 8) == 8 && query[1] == 6 && query[5] == 42);
            CHECK(write(ready.fd, query.data(), 8) == 8);
        });
        unsigned checkedWrites = 0;
        client.writeSingleRegister(1, 0, 42, [&] { ++checkedWrites; });
        responder.get();
        CHECK(checkedWrites >= 2 && rig.pty->sets == int(driver) && rig.pty->gets >= 2);
        CHECK(write(rig.pty->master.number, "abcd", 4) == 4);
        CHECK(port->read(2, 100) == Bytes({'a','b'}));
        CHECK(port->read(2, 100) == Bytes({'c','d'}));
        CHECK(port->read(1, 5).empty());
        rejects([&] { port->write({8}, [] { throw std::runtime_error("业务已撤权"); }); });
        CHECK(!port->isOpen() && quiet(rig.pty->master.number));
    }
}

void can() {
    const bool actual = std::getenv("HAL_TEST_VCAN") && std::string(std::getenv("HAL_TEST_VCAN")) == "vcan0";
    unsigned index = actual ? if_nametoindex("vcan0") : 0;
    CHECK(!actual || index);
    Bus bus(true, index);
    bus.manager->positions["CAN1"] = bus.keys;
    edge_gateway::CanProtocolConfig config;
    config.fdEnabled = true;
    config.interfaceName = "CAN0";
    rejects([&] { CanHalBridge denied(site(bus), config, bus.pair); });
    config.interfaceName = "CAN1";
    auto ops = actual ? std::make_shared<VirtualCan>() : std::shared_ptr<CanOps>(bus.pair);
    File peer;
    if (actual) {
        peer = File(ops->create());
        int enable = 1;
        CHECK(peer && !ops->option(peer.number, CAN_RAW_FD_FRAMES, &enable, sizeof enable));
        CHECK(!ops->bindIndex(peer.number, index));
    }
    CanHalBridge bridge(site(bus), config, ops);
    bridge.bind();
    int other = actual ? peer.number : bus.pair->peer.number;
    CHECK(!bridge.startupWrites() && quiet(other));
    rejects([&] { bridge.send({1, true, false, false, Bytes(9)}, false); });
    CHECK(quiet(other));
    Frame packet{123, true, false, false, Bytes(12, 42)};
    bridge.send(packet, false);
    canfd_frame wire{};
    CHECK(!quiet(other) && read(other, &wire, sizeof wire) == CANFD_MTU && wire.len == 12);
    CHECK(write(other, &wire, sizeof wire) == CANFD_MTU);
    auto answer = bridge.receive(500);
    CHECK(answer && answer->fd && answer->id == 123 && answer->bytes == packet.bytes);
    if (!actual) {
        can_frame fault{};
        fault.can_id = CAN_ERR_FLAG | CAN_ERR_BUSOFF;
        fault.can_dlc = CAN_ERR_DLC;
        CHECK(write(other, &fault, sizeof fault) == CAN_MTU);
        auto error = bridge.receive(500);
        CHECK(error && error->error);
        CHECK(write(other, &wire, sizeof wire) == CANFD_MTU && !bridge.receive(500));
        bridge.bind();
        CHECK(bridge.state() == BusState::BusOff);
        rejects([&] { bridge.send(packet, false); });
        CHECK(quiet(other));
        bus.pair->up = false;
        CHECK(bridge.state() == BusState::Down);
        bus.pair->up = true;
        bridge.bind();
        CHECK(bridge.state() == BusState::BusOff);
        rejects([&] { bridge.send(packet, false); });
        CHECK(quiet(bus.pair->peer.number));
    }
}

void digital() {
    Rig rig;
    auto& input = rig.profile.digital.front();
    input = {};
    input.terminal = "DI1";
    input.backend = DigitalBackend::GpioChip;
    input.chipLabel = "mock-chip";
    input.offset = 3;
    input.activeHigh = true;
    input.verified = true;
    rig.manager->positions["DI1"] = {"gpio:mock-chip:3"};
    auto installation = site(rig);
    installation.points = {{10, "DI1"}, {11, "DO1"}};
    for (const auto& item : installation.points)
        installation.lines[item.second] = {"/dev/gpiochip1", {"dev:240:7"}, 16, {}, {}};
    edge_gateway::DeviceConfig config;
    for (int gpio : {10, 11}) {
        edge_gateway::PointDefinition point;
        point.enabled = true;
        point.read.gpio = gpio;
        point.read.dataType = gpio == 10 ? "digital_input" : "digital_output";
        point.read.activeHigh = gpio == 10;
        point.write.enable = gpio == 11;
        point.write.dataType = point.read.dataType;
        config.points.push_back(point);
    }
    auto chip = std::make_shared<Chip>();
    {
        DigitalIoHalBridge port(installation, config, chip);
        CHECK(port.readValue(10) && chip->levels.empty());
        rejects([&] { port.writeValue(10, true); });
        rejects([&] { port.writeValue(12, true); });
        CHECK(edge_gateway::applyDioStartupOutputs(config, port).empty());
        CHECK(port.readValue(11));
        port.setOutputDirection(11, false);
        CHECK(!port.readValue(11));
    }
    CHECK(chip->levels == std::vector<bool>({true, true, false, true}));
    rig.v11();
    DigitalLine reserved;
    reserved.terminal = "DO_1";
    reserved.backend = DigitalBackend::Pca9555;
    reserved.expander = Expander::Nca9555;
    reserved.activeHigh = reserved.verified = reserved.writable = true;
    reserved.feedback = "external";
    reserved.safeValue = false;
    for (const auto& label : {"PA", "PJ", "4-0021"}) {
        reserved.chipLabel = label;
        reserved.offset = label == std::string("PA") ? 9 : 10;
        rig.profile.digital = {reserved};
        rejects([&] { site(rig); });
    }
}

void faults() {
    FaultLog log;
    auto time = ClockSource::now();
    CHECK(!log.observe("占用", time).empty());
    for (int i = 0; i < 100000; ++i) CHECK(log.observe("占用", time + 1s).empty());
    CHECK(log.observe("占用", time + 60s).find("100001") != std::string::npos);
    CHECK(log.observe("占用", time + 61s).empty());
    CHECK(log.observe("", time + 62s).find("已恢复") != std::string::npos);
    CHECK(log.observe("", time + 63s).empty());
    CHECK(!log.observe("占用", time + 64s).empty());
}

void ota() {
    Temporary folder;
    LinuxLedger ledger{folder.path, [] { return std::chrono::system_clock::now(); }, 1024 * 1024, true};
    checked(ledger.initialize());
    auto locks = LinuxFlockLocks::forTesting(folder.path);
    Fixture fixture;
    fixture.record.profile.board.vendor = "Zhongke";
    fixture.binding.board = fixture.record.profile.board;
    fixture.evidence.manufacturer = fixture.binding.board;
    ReleaseSample sample;
    sample.evidence = fixture.evidence;
    sample.records = {fixture.record};
    sample.binding = fixture.binding;
    sample.revision = 1;
    auto& request = sample.request;
    request.detected = checked(fixture.bound());
    request.task = "job1";
    request.stage = Stage::OtaUpdate;
    request.entry = Entry::LegacyUpdater;
    request.installedMode = ReleaseMode::AllInOne;
    request.deployment = deployment(request.installedMode);
    request.trustedEntry = request.privilegedChannelBlocked = request.preservesGuard = true;
    request.legacyInventoryApproved = true;
    auto& approval = request.approval;
    approval.stage = request.stage;
    approval.mode = request.installedMode;
    approval.role = Role::Legacy;
    approval.device = request.detected.device;
    approval.profileDigest = request.detected.digest;
    approval.generation = request.detected.generation;
    approval.board = request.detected.board;
    approval.approvalId = "approval1";
    approval.trusted = approval.independent = approval.originalLegacyPackage = true;
    approval.packageDigest = request.material.digest = "approved-digest";
    approval.target = request.material.target = {"1.1", 2};
    approval.source = request.running = {"1.0", 1};
    approval.layout = request.layout = "legacy";
    request.material.protectedHandle = std::make_shared<ProtectedMaterial>();
    auto dispatch = [&] { OtaHalBridge::commitDispatch([&] { return sample; }, locks, ledger); };
    rejects(dispatch);
    request.material.signatureVerified = true;
    request.legacyInventoryApproved = false;
    rejects(dispatch);
    request.legacyInventoryApproved = true;
    request.material.digest = "other";
    rejects(dispatch);
    request.material.digest = approval.packageDigest;
    dispatch();
    rejects(dispatch);
    auto count = LinuxAuditJournal(ledger).events().size();
    OtaHalBridge::recover({approval, request.task}, ledger);
    CHECK(LinuxAuditJournal(ledger).events().size() == count);
    request.task = "job2";
    CHECK(LinuxReleaseStore(ledger).commitOnce({approval, request.task}));
    OtaHalBridge::recover({approval, request.task}, ledger);
    CHECK(LinuxAuditJournal(ledger).events().size() == count + 1);
    Rig other;
    other.v11();
    request.detected = checked(other.bound());
    request.task = "job3";
    rejects(dispatch);
    CHECK(!LinuxReleaseStore(ledger).lookup({approval.device, request.stage, request.task}));
}

void health() {
    // 同一份旧脚本成功文件，运行开关打开后不能再单凭文件报成功。
    Temporary staging;
    edge_gateway::OtaConfig config;
    config.stagingDir = staging.path;
    config.enabled = true;
    const std::string token = "12345678-1234-1234-1234-123456789abc";
    put(staging.path / "ota_job_old.json",
        R"({"format":"ota-job-v1","jobId":"old","machineCode":"GW","version":"1.1","artifactPath":"a","previousVersion":"1.0","token":")" +
        token + "\"}\n");
    put(staging.path / "ota_final_old.txt", "jobId=old\ntoken=" + token + "\nstatus=completed\n");
    put(staging.path / "health_old.txt",
        R"({"format":"ota-health-v1","jobId":"old","version":"1.1","status":"healthy","rollback":"none","ts":"1","token":")" +
        token + "\"}\n");
    unsetenv("EDGE_GATEWAY_HAL");
    edge_gateway::OtaService service(config);
    auto statuses = service.loadFinalStatuses();
    CHECK(statuses.size() == 1 && statuses.front().stage == "completed");
    setenv("EDGE_GATEWAY_HAL", "1", 1);
    CHECK(service.loadFinalStatuses().empty());
    edge_gateway::OtaRequest attempt;
    attempt.jobId = "new";
    attempt.machineCode = "GW";
    attempt.version = "1.2";
    attempt.size = 12;
    attempt.signature = "YWJj";
    attempt.sha256 = std::string(64, '0');
    attempt.artifactUrl = "/tmp/source";
    std::string reason;
    CHECK(!service.validateRequest(attempt, &reason) && reason.find("安装根目录不可信") != std::string::npos);
    const std::string unit = "can-driver@bus.service", invocation(32, 'a');
    auto show = [&](const ServiceId&) -> Result<std::string> {
        return "LoadState=loaded\nActiveState=active\nSubState=running\nUnitFileState=enabled\nInvocationID=" +
               invocation + "\n";
    };
    auto credential = std::make_shared<LaunchCredential>(invocation);
    LinuxSystemdProbe ready(show, [&](const ServiceId& name) {
        return ServiceWitness{name, invocation, 3, credential};
    });
    auto check = [&](const std::string& manifest, const LinuxSystemdProbe& probe) {
        OtaHalBridge::checkServices(manifest, {unit}, 3, probe);
    };
    rejects([&] { check("", ready); });
    rejects([&] { check("\n\n", ready); });
    rejects([&] { check("other.service", ready); });
    for (const std::string skipped : {"other.service", "other@a.service", "can-driver@.service"})
        rejects([&] { OtaHalBridge::checkServices(skipped, {skipped}, 3, ready); });
    rejects([&] { check(unit + "\n" + unit + "\n", ready); });
    rejects([&] { check(unit, ready); });
    rejects([&] { check(unit + "\n\n", ready); });
    rejects([&] { check(unit + "\n", LinuxSystemdProbe(show)); });
    rejects([&] { check(unit + "\n", LinuxSystemdProbe::forTesting("/missing/systemctl", 1s)); });
    check(unit + "\n", ready);
    credential->revoke();
    rejects([&] { check(unit + "\n", ready); });
}
}
}

int main(int argc, char** argv) {
    using namespace hal_test;
    const Cases tests{{"sync_errors", syncErrors}, {"startup_failures", startupFailures}, {"relay_chain", relayChain}, {"frame_chain", frameChain}, {"serial_chain", serialChain}, {"driver_exit_code", driverExit}, {"legacy", legacy}, {"startup", startup}, {"serial", serial}, {"can", can},
                      {"digital", digital}, {"faults", faults}, {"ota", ota}, {"health", health}};
    try {
        CHECK(argc == 2 && tests.count(argv[1]));
        tests.at(argv[1])();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
