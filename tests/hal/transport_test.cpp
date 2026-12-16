#include "resources_fixture.hpp"

namespace hal_test {
namespace {

struct MemorySerial : Serial, MemoryResources {
    std::shared_ptr<State> clock;
    Rs485State observed;
    unsigned ioctlRequests = 0;
    bool readbackFailed = false;

    explicit MemorySerial(const Startup& fixture)
        : MemoryResources(fixture.manager, fixture.state), clock(fixture.state) {}
    Result<void> open(Lease& lease, const SerialSettings& settings) override {
        if (settings.requested.direction == Rs485Mode::Ioctl) ++ioctlRequests;
        return verifyReadback(settings.requested, readback(lease));
    }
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
    fixture.manager->actions = {Action::Transmit};
    fixture.manager->revision = 1;
    const auto end = fixture.state->time + 1s;
    SerialSettings settings;
    settings.baud = 9600;
    settings.requested = fixture.record.profile.serial.front().rs485;
    backend->observed.direction = Rs485Mode::HardwareAuto;
    {
        auto session = fixture.start();
        auto& lease = session.value().leases.at("S1");
        CHECK(backend->open(lease, settings));
        CHECK(!backend->ioctlRequests && !backend->writes);
        fails(fixture.start(), ErrorCode::Busy);
        CHECK(backend->read(lease, end));
        auto permit = lease.request(Action::Transmit, end).value();
        CHECK(backend->write(lease, {1}, permit));
        fixture.state->time += 1s;
        fails(backend->read(lease, end), ErrorCode::Timeout);
        fails(backend->write(lease, {1}, permit), ErrorCode::StaleManifest);
    }
    settings.requested = {Rs485Mode::Ioctl, true, false, 5, 10, false};
    auto attempt = [&]() {
        auto session = fixture.start();
        return backend->open(session.value().leases.at("S1"), settings);
    };
    backend->readbackFailed = true;
    fails(attempt(), ErrorCode::ReadbackFailed);
    backend->readbackFailed = false;
    for (const auto& observed : std::vector<Rs485State>{
             {Rs485Mode::None, true, false, 5, 10, false},
             {Rs485Mode::Ioctl, false, true, 5, 10, false},
             {Rs485Mode::Ioctl, true, false, 6, 10, false},
             {Rs485Mode::Ioctl, true, false, 5, 11, false},
             {Rs485Mode::Ioctl, true, false, 5, 10, true}}) {
        backend->observed = observed;
        fails(attempt(), ErrorCode::ReadbackFailed);
        CHECK(fixture.manager->locks.active->empty() && !*backend->held && backend->writes == 1);
    }
    backend->observed = {Rs485Mode::Ioctl, true, false, 5, 10, false};
    CHECK(attempt() && backend->ioctlRequests == 7);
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
        if (auto valid = lease.authorize(permit, *this, "CAN1", Action::Configure); !valid) return valid;
        ++changes;
        return {};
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

Cases transportTests() { return {{"T03_readback", serial}, {"T04_unmanaged", can}}; }
}
