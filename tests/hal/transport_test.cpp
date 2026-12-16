#include "resources_fixture.hpp"
#include <future>

namespace hal_test {
namespace {

struct MemorySerial : Serial, MemoryResources {
    std::shared_ptr<State> clock;
    Rs485State observed;
    unsigned configurations = 0, ioctlRequests = 0;
    bool readbackFailed = false;
    mutable unsigned readbacks = 0;
    std::function<void()> duringConfiguration;
    std::function<void(const HeldResource&)> duringReadback;

    explicit MemorySerial(const Startup& fixture)
        : MemoryResources(fixture.manager, fixture.state), clock(fixture.state) {}
private:
    Result<void> configure(HeldResource&, const SerialSettings& settings) override {
        if (duringConfiguration) duringConfiguration();
        ++configurations;
        if (settings.requested.direction == Rs485Mode::Ioctl) ++ioctlRequests;
        return {};
    }
    Result<Rs485State> readback(const HeldResource& handle) const override {
        ++readbacks;
        if (duringReadback) duringReadback(handle);
        if (readbackFailed) return Error{ErrorCode::ReadbackFailed, "S1", "驱动未确认换向"};
        return observed;
    }
public:
    Result<std::vector<std::uint8_t>> read(Lease&, Deadline deadline) override {
        if (auto valid = checkDeadline(*clock, deadline); !valid) return valid.error();
        return std::vector<std::uint8_t>{1};
    }
    Result<void> write(Lease& lease, const std::vector<std::uint8_t>&, const WritePermit& permit) override {
        return MemoryResources::write(lease, permit, "S1", Action::Transmit);
    }
};

void serial() {
    Startup fixture;
    auto backend = std::make_shared<MemorySerial>(fixture);
    fixture.registry[BackendKind::Serial] = backend;
    fixture.plan.required = {"S1"};
    fixture.manager->actions = {Action::Transmit, Action::Configure};
    fixture.manager->revision = 1;
    const auto end = fixture.state->time + 1s;
    SerialSettings settings;
    settings.baud = 9600;
    settings.requested = fixture.record.profile.serial.front().rs485;
    backend->observed = settings.requested;
    auto session = fixture.start();
    auto& lease = session.value().leases.at("S1");
    auto config = lease.request(Action::Configure, end + 1s).value();
    auto send = lease.request(Action::Transmit, end).value();
    fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
    fails(backend->open(lease, settings, send), ErrorCode::PermissionDenied);
    fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
    CHECK(!backend->configurations && !backend->writes);
    CHECK(backend->open(lease, settings, config));
    CHECK(backend->configurations == 1 && !backend->ioctlRequests);
    fails(fixture.start(), ErrorCode::Busy);
    CHECK(backend->read(lease, end));
    CHECK(backend->write(lease, {1}, send));
    auto wrong = settings;
    wrong.requested = {Rs485Mode::Ioctl, true, false, 5, 10, false};
    backend->observed = wrong.requested;
    fails(backend->open(lease, wrong, config), ErrorCode::PermissionDenied);
    fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
    CHECK(backend->configurations == 1 && !backend->ioctlRequests && backend->writes == 1);
    backend->observed = settings.requested;
    CHECK(backend->open(lease, settings, config));
    fixture.state->time = end;
    fails(backend->read(lease, end), ErrorCode::Timeout);
    fails(backend->write(lease, {1}, send), ErrorCode::StaleManifest);
    // 再次只读预占同一端子时，旧租约和旧许可不能用于新句柄。
    { auto released = std::move(lease); CHECK(released.holds("S1")); }
    unsigned attempts = 0;
    backend->afterReserve = [&](Resource&) {
        ++attempts;
        fails(backend->open(lease, settings, config), ErrorCode::PermissionDenied);
    };
    CHECK(fixture.start());
    CHECK(attempts == 1 && backend->configurations == 2 && !backend->ioctlRequests && backend->writes == 1);
}

void ioctlDirection() {
    Startup fixture;
    auto& port = fixture.record.profile.serial.front();
    port.candidate = "/dev/ttyUSB3";
    port.aliases.clear();
    port.rs485 = {Rs485Mode::Ioctl, true, false, 5, 10, false};
    auto& manager = *fixture.manager;
    manager.positions["S1"] = manager.aliases[port.candidate] = {"dev:188:3"};
    manager.actions = {Action::Configure, Action::Transmit};
    manager.revision = 1;
    auto backend = std::make_shared<MemorySerial>(fixture);
    fixture.registry[BackendKind::Serial] = backend;
    fixture.plan.required = {"S1"};
    fails(fixture.reload(), ErrorCode::PermissionDenied);
    CHECK(!backend->attempts && !backend->configurations && !backend->writes);
    manager.approvedIoctl = port.rs485;
    auto session = fixture.reload();
    auto& lease = session.value().leases.at("S1");
    const auto end = fixture.state->time + 1s;
    auto config = lease.request(Action::Configure, end).value();
    auto send = lease.request(Action::Transmit, end).value();
    SerialSettings settings;
    settings.baud = 9600;
    settings.requested = port.rs485;
    manager.actions.erase(Action::Configure);
    fails(backend->open(lease, settings, config), ErrorCode::PermissionDenied);
    fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
    CHECK(!backend->configurations && !backend->ioctlRequests && !backend->writes);
    manager.actions.insert(Action::Configure);
    ++manager.revision;
    config = lease.request(Action::Configure, end).value();
    send = lease.request(Action::Transmit, end).value();
    auto reject = [&] {
        fails(backend->open(lease, settings, config), ErrorCode::ReadbackFailed);
        fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
        CHECK(!backend->writes);
    };
    backend->readbackFailed = true;
    reject();
    backend->readbackFailed = false;
    for (const auto& observed : std::vector<Rs485State>{
             {Rs485Mode::None, true, false, 5, 10, false},
             {Rs485Mode::Ioctl, false, true, 5, 10, false},
             {Rs485Mode::Ioctl, true, false, 6, 10, false},
             {Rs485Mode::Ioctl, true, false, 5, 11, false},
             {Rs485Mode::Ioctl, true, false, 5, 10, true}}) {
        backend->observed = observed;
        reject();
    }
    backend->observed = port.rs485;
    CHECK(backend->open(lease, settings, config) && backend->ioctlRequests == 7);
    CHECK(backend->write(lease, {1}, send) && backend->writes == 1);
    // 保留通用配置和发送动作，只撤销专项批准。换修订重新申请也不能绕过。
    manager.changeIoctl({});
    fails(lease.request(Action::Configure, end), ErrorCode::PermissionDenied);
    fails(lease.request(Action::Transmit, end), ErrorCode::PermissionDenied);
    fails(backend->open(lease, settings, config), ErrorCode::PermissionDenied);
    CHECK(backend->configurations == 7 && backend->ioctlRequests == 7 && backend->writes == 1);
    manager.changeIoctl(port.rs485);
    config = lease.request(Action::Configure, end).value();
    send = lease.request(Action::Transmit, end).value();
    fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
    CHECK(backend->open(lease, settings, config) && backend->configurations == 8);
    CHECK(backend->write(lease, {1}, send) && backend->writes == 2);
    ++settings.requested.afterMs;
    fails(backend->open(lease, settings, config), ErrorCode::PermissionDenied);
    fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
    CHECK(backend->configurations == 8 && backend->writes == 2);
}

struct SerialFixture : Startup {
    std::shared_ptr<MemorySerial> serial;
    SerialSettings settings;
    Deadline end = state->time + 1s;

    SerialFixture() {
        manager->revision = 1;
        manager->actions = {Action::Configure, Action::Transmit};
        plan.required = {"S1"};
        serial = std::make_shared<MemorySerial>(*this);
        registry[BackendKind::Serial] = serial;
        settings.baud = 9600;
        serial->observed = settings.requested = record.profile.serial.front().rs485;
    }
};

void groupRevocation() {
    for (const std::string phase : {"request", "configure", "send"}) {
        SerialFixture fixture;
        auto& locks = fixture.manager->locks;
        auto& backend = *fixture.serial;
        auto session = fixture.start();
        auto& lease = session.value().leases.at("S1");
        const auto config = lease.request(Action::Configure, fixture.end).value();
        const auto send = lease.request(Action::Transmit, fixture.end).value();
        if (phase == "send") CHECK(backend.open(lease, fixture.settings, config));
        const auto before = backend.configurations;
        unsigned checks = 0;
        locks.duringCheck = [&] {
            if (++checks == 2) {
                std::async(std::launch::async, [&] { locks.active->revoke("controller:uart16"); }).get();
            }
        };
        if (phase == "request") fails(lease.request(Action::Transmit, fixture.end), ErrorCode::StaleManifest);
        if (phase == "configure") fails(backend.open(lease, fixture.settings, config), ErrorCode::StaleManifest);
        if (phase == "send") fails(backend.write(lease, {1}, send), ErrorCode::StaleManifest);
        CHECK(checks == 2 && locks.active->empty());
        CHECK(backend.configurations == before && !backend.ioctlRequests && !backend.writes);
        locks.duringCheck = {};
        auto takeover = fixture.start();
        CHECK(takeover && !lease.holds("S1"));
        session.value().leases.clear();
        CHECK(takeover.value().leases.at("S1").holds("S1"));
    }
}

void serialCallbacks() {
    SerialFixture fixture;
    auto& backend = *fixture.serial;
    auto session = fixture.start();
    auto& lease = session.value().leases.at("S1");
    const auto config = lease.request(Action::Configure, fixture.end).value();
    unsigned grants = 0, checks = 0;
    fixture.manager->duringGrant = [&] {
        CHECK(++grants == 1);
        CHECK(!lease.holds("S1"));
        fails(lease.request(Action::Configure, fixture.end), ErrorCode::Busy);
    };
    fixture.manager->locks.duringCheck = [&] { CHECK(++checks <= 2); };
    backend.duringConfiguration = [&] {
        CHECK(lease.holds("S1") && !lease.holds("S2"));
        fails(lease.request(Action::Transmit, fixture.end), ErrorCode::Busy);
        auto other = std::async(std::launch::async, [&] {
            CHECK(!lease.holds("S1"));
            fails(lease.request(Action::Configure, fixture.end), ErrorCode::Busy);
        });
        CHECK(other.wait_for(2s) == std::future_status::ready);
        other.get();
    };
    backend.duringReadback = [&](const HeldResource& handle) {
        CHECK(handle.inspectHandle().value().terminal == "S1" && lease.holds("S1"));
        fails(lease.request(Action::Transmit, fixture.end), ErrorCode::Busy);
    };
    CHECK(backend.open(lease, fixture.settings, config));
    CHECK(grants == 1 && checks == 2 && backend.configurations == 1 && backend.readbacks == 1);
    fixture.manager->duringGrant = {};
    fixture.manager->locks.duringCheck = {};
    CHECK(!backend.writes && lease.holds("S1"));
    const auto send = lease.request(Action::Transmit, fixture.end);
    CHECK(send && backend.write(lease, {1}, send.value()) && backend.writes == 1);
}

void serialReentry() {
    for (bool concurrent : {false, true}) {
        SerialFixture fixture;
        auto& backend = *fixture.serial;
        auto session = fixture.start();
        auto& lease = session.value().leases.at("S1");
        const auto config = lease.request(Action::Configure, fixture.end).value();
        const auto send = lease.request(Action::Transmit, fixture.end).value();
        auto verifyProtection = [&] {
            std::async(std::launch::async, [&] {
                std::unique_lock policy(fixture.manager->policyMutex, std::try_to_lock);
                std::unique_lock group(fixture.manager->locks.active->mutex, std::try_to_lock);
                CHECK(!policy.owns_lock() && !group.owns_lock());
            }).get();
        };
        backend.duringConfiguration = verifyProtection;
        auto open = [&] { return backend.open(lease, fixture.settings, config); };
        auto write = [&] { return backend.write(lease, {1}, send); };
        bool attempted = false;
        fixture.state->duringTime = [&] {
            if (!backend.readbacks || std::exchange(attempted, true)) return;
            backend.readbackFailed = true;
            auto nested = [&] {
                fails(open(), ErrorCode::Busy);
                fails(write(), ErrorCode::Busy);
            };
            if (concurrent) std::async(std::launch::async, nested).get();
            else nested();
        };
        fails(open(), ErrorCode::StaleManifest);
        fixture.state->duringTime = {};
        CHECK(attempted && backend.configurations == 1 && backend.readbacks == 1);
        fails(write(), ErrorCode::ReadbackFailed);
        // 被挡住的第二次配置在退出后重试，真实进入模拟驱动并回读失败。
        fails(open(), ErrorCode::ReadbackFailed);
        fails(write(), ErrorCode::ReadbackFailed);
        CHECK(backend.configurations == 2 && backend.readbacks == 2 && !backend.writes);
        backend.readbackFailed = false;
        CHECK(open());
        backend.duringWrite = [&] {
            verifyProtection();
            fails(open(), ErrorCode::Busy);
        };
        CHECK(write() && backend.writes == 1 && backend.configurations == 3);
        backend.duringWrite = {};
        fails(write(), ErrorCode::ReadbackFailed);
        CHECK(open() && write() && backend.writes == 2);
    }
}

void serialAliases() {
    unsigned index = 0;
    for (auto uart : {16, 7, 3, 8, 2, 11}) {
        const auto path = "/dev/ttySP" + std::to_string(++index);
        const auto number = std::to_string(uart);
        for (auto mode : {Rs485Mode::None, Rs485Mode::Ioctl, Rs485Mode::HardwareAuto}) {
            SerialFixture fixture;
            auto& profile = fixture.record.profile;
            fixture.binding.board.carrierRevision = "V1.1";
            auto& manager = *fixture.manager;
            manager.board = profile.board = fixture.binding.board;
            fixture.evidence.manufacturer = profile.board;
            profile.digital.clear();
            auto& port = profile.serial.front();
            port.candidate = path;
            port.aliases.clear();
            port.mode = mode == Rs485Mode::None ? "rs232" : "rs485";
            port.rs485.direction = mode;
            if (mode == Rs485Mode::Ioctl) port.rs485 = {mode, true, false, 5, 10, false};
            auto& backend = *fixture.serial;
            const Keys keys{"dev:240:" + number, "controller:uart" + number};
            manager.positions["S1"] = manager.aliases[path] = manager.aliases["/dev/ttyAS" + number] = keys;
            backend.resources.at("S1").physicalKeys = keys;
            backend.observed = fixture.settings.requested = port.rs485;
            auto session = fixture.reload();
            if (mode != Rs485Mode::HardwareAuto) {
                fails(session, ErrorCode::PermissionDenied);
                CHECK(manager.locationChecks == 1 && !backend.attempts && !backend.configurations &&
                      !backend.ioctlRequests && !backend.writes);
                continue;
            }
            CHECK(session && manager.locationChecks == 2);
            auto& lease = session.value().leases.at("S1");
            CHECK(backend.open(lease, fixture.settings, lease.request(Action::Configure, fixture.end).value()));
            CHECK(backend.write(lease, {1}, lease.request(Action::Transmit, fixture.end).value()));
            CHECK(backend.configurations == 1 && !backend.ioctlRequests && backend.writes == 1);
            session.value().leases.clear();
            // 两次核验之间失去可信位置证据，也必须拒绝交付租约。
            backend.afterReserve = [&](Resource&) { manager.board = {}; };
            fails(fixture.reload(), ErrorCode::PermissionDenied);
            CHECK(manager.locationChecks == 4 && manager.locks.active->empty() && !*backend.held);
            CHECK(backend.configurations == 1 && backend.writes == 1);
        }
    }
}

struct MemoryCan : CanBus, MemoryResources {
    std::shared_ptr<State> clock;
    CanSettings settings;
    unsigned changes = 0;
    explicit MemoryCan(const Startup& fixture)
        : MemoryResources(fixture.manager, fixture.state), clock(fixture.state),
          settings(fixture.record.profile.can.front().settings) {}
    Result<BusState> inspect(PortId) const override { return BusState::Active; }
    Result<void> bind(Lease& lease, const CanSettings&) override {
        if (!lease.holds("CAN1")) return Error{ErrorCode::Busy, "CAN1", "未占用"};
        return {};
    }
    Result<void> configure(Lease& lease, const CanSettings&, const WritePermit& permit) override {
        if (auto allowed = checkCanConfiguration(settings); !allowed) return allowed;
        return perform(lease, permit, "CAN1", Action::Configure, [&] {
            ++changes;
            return Result<void>{};
        });
    }
    Result<Frame> receive(Lease&, Deadline deadline) override {
        if (auto valid = checkDeadline(*clock, deadline); !valid) return valid.error();
        return Frame{};
    }
    Result<void> send(Lease& lease, const Frame& frame, const WritePermit& permit) override {
        if (auto valid = checkCanFrame(settings, frame); !valid) return valid;
        return write(lease, permit, "CAN1", Action::Transmit);
    }
};

void can() {
    Startup fixture;
    auto backend = std::make_shared<MemoryCan>(fixture);
    fixture.registry[BackendKind::Can] = backend;
    fixture.plan.required = {"CAN1"};
    fixture.manager->revision = 1;
    fixture.manager->actions = {Action::Configure, Action::Transmit};
    auto session = fixture.start();
    auto& lease = session.value().leases.at("CAN1");
    CHECK(backend->bind(lease, backend->settings));
    CHECK(!backend->writes && !backend->changes);
    const auto end = fixture.state->time + 1s;
    fails(lease.request(Action::Configure, end), ErrorCode::PermissionDenied);
    auto send = lease.request(Action::Transmit, end).value();
    fails(backend->configure(lease, backend->settings, send), ErrorCode::PermissionDenied);
    Frame frame;
    frame.bytes.resize(8);
    CHECK(backend->send(lease, frame, send));
    frame.bytes.resize(64);
    fails(backend->send(lease, frame, send), ErrorCode::MissingCapability);
    frame.fd = true;
    CHECK(backend->send(lease, frame, send));
    frame.bytes.resize(65);
    fails(backend->send(lease, frame, send), ErrorCode::MissingCapability);
    CHECK(backend->receive(lease, end));
    fixture.state->time += 2s;
    fails(backend->receive(lease, end), ErrorCode::Timeout);
    CHECK(backend->writes == 2 && !backend->changes);
    session.value().leases.clear();
    CHECK(!*backend->held && fixture.manager->locks.active->empty());
}
}

Cases transportTests() {
    return {{"serial_callbacks", serialCallbacks}, {"T03_readback", serial}, {"serial_ioctl", ioctlDirection}, {"T04_unmanaged", can},
            {"group_revocation", groupRevocation}, {"serial_reentry", serialReentry}, {"serial_aliases", serialAliases}};
}
}
