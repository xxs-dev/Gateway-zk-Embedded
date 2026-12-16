#include "resources_fixture.hpp"

namespace hal_test {
namespace {

struct MemorySerial : Serial, MemoryResources {
    std::shared_ptr<State> clock;
    Rs485State observed;
    unsigned configurations = 0, ioctlRequests = 0;
    bool readbackFailed = false;

    explicit MemorySerial(const Startup& fixture)
        : MemoryResources(fixture.manager, fixture.state), clock(fixture.state) {}
private:
    Result<void> configure(HeldResource&, const SerialSettings& settings) override {
        ++configurations;
        if (settings.requested.direction == Rs485Mode::Ioctl) ++ioctlRequests;
        return {};
    }
public:
    Result<Rs485State> readback(const Lease&) const override {
        if (readbackFailed) return Error{ErrorCode::ReadbackFailed, "S1", "驱动未确认换向"};
        return observed;
    }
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
    ++settings.requested.afterMs;
    fails(backend->open(lease, settings, config), ErrorCode::PermissionDenied);
    fails(backend->write(lease, {1}, send), ErrorCode::ReadbackFailed);
    CHECK(backend->configurations == 7 && backend->writes == 1);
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

Cases transportTests() { return {{"T03_readback", serial}, {"serial_ioctl", ioctlDirection}, {"T04_unmanaged", can}}; }
}
