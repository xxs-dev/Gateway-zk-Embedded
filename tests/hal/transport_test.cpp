#include "test.hpp"

namespace hal_test {
namespace {

struct Grants : PermitIssuer { using PermitIssuer::issue; };

struct MemorySerial : Serial {
    Locks locks;
    Rs485State observed;
    unsigned ioctlRequests = 0, writes = 0;
    bool readbackFailed = false;

    Result<Lease> open(PortId id, const SerialSettings& settings) override {
        auto lease = locks.tryAcquire(id, 3);
        if (!lease) return lease.error();
        observed = settings.requested;
        if (observed.direction == Rs485Mode::Ioctl) ++ioctlRequests;
        if (auto state = readback(lease.value()); !state) return state.error();
        return lease;
    }
    Result<Rs485State> readback(const Lease&) const override {
        if (readbackFailed) return Error{ErrorCode::ReadbackFailed, "S1", "驱动未确认换向"};
        return observed;
    }
    Result<std::vector<std::uint8_t>> read(Lease&, Deadline) override {
        return Error{ErrorCode::Timeout, "S1", "无数据"};
    }
    Result<void> write(Lease& lease, const std::vector<std::uint8_t>&, const WritePermit& permit) override {
        if (auto check = lease.authorize(permit, 3, {}, Action::Transmit); !check) return check;
        ++writes;
        return {};
    }
};

void serial() {
    Fixture f;
    MemorySerial backend;
    SerialSettings settings;
    settings.baud = 9600;
    settings.requested = f.record.profile.serial.front().rs485;
    {
        auto lease = backend.open("S1", settings);
        CHECK(lease && backend.ioctlRequests == 0 && backend.writes == 0);
        CHECK(backend.readback(lease.value()).value().direction == Rs485Mode::HardwareAuto);
        fails(backend.open("S1", settings), ErrorCode::Busy);
        fails(backend.read(lease.value(), {}), ErrorCode::Timeout);
        CHECK(backend.write(lease.value(), {1}, Grants::issue("S1", 3, f.now, Action::Transmit)));
    }
    settings.requested.direction = Rs485Mode::Ioctl;
    settings.requested.rtsOnSend = true;
    settings.requested.rtsAfterSend = false;
    backend.readbackFailed = true;
    fails(backend.open("S1", settings), ErrorCode::ReadbackFailed);
    CHECK(backend.locks.active->empty() && backend.ioctlRequests == 1 && backend.writes == 1);
    backend.readbackFailed = false;
    CHECK(backend.open("S1", settings));
}

struct MemoryCan : CanBus {
    Locks locks;
    CanSettings settings;
    unsigned frames = 0, changes = 0;
    Result<BusState> inspect(PortId) const override { return BusState::Active; }
    Result<Lease> bind(PortId id, const CanSettings& desired) override {
        auto lease = locks.tryAcquire(id, 3);
        if (lease) settings = desired;
        return lease;
    }
    Result<void> configure(Lease& lease, const CanSettings&, const WritePermit& permit) override {
        if (!settings.manageInterface) return Error{ErrorCode::PermissionDenied, "CAN1", "非托管接口"};
        if (auto check = lease.authorize(permit, 3, {}, Action::Configure); !check) return check;
        ++changes;
        return {};
    }
    Result<Frame> receive(Lease&, Deadline) override {
        return Error{ErrorCode::Timeout, "CAN1", "无数据"};
    }
    Result<void> send(Lease& lease, const Frame& frame, const WritePermit& permit) override {
        if (auto check = lease.authorize(permit, 3, {}, Action::Transmit); !check) return check;
        if ((frame.fd && !settings.fdEnabled) || frame.bytes.size() > (frame.fd ? 64u : 8u))
            return Error{ErrorCode::MissingCapability, "CAN1", "帧类型或长度不符"};
        ++frames;
        return {};
    }
};

void can() {
    Fixture f;
    MemoryCan backend;
    auto settings = f.record.profile.can.front().settings;
    auto lease = backend.bind("CAN1", settings);
    CHECK(lease && !backend.frames && !backend.changes);
    auto manage = Grants::issue("CAN1", 3, f.now, Action::Configure);
    auto send = Grants::issue("CAN1", 3, f.now, Action::Transmit);
    fails(backend.configure(lease.value(), settings, manage), ErrorCode::PermissionDenied);
    Frame frame;
    frame.bytes.resize(8);
    fails(backend.send(lease.value(), frame, manage), ErrorCode::PermissionDenied);
    CHECK(backend.send(lease.value(), frame, send));
    frame.bytes.resize(64);
    fails(backend.send(lease.value(), frame, send), ErrorCode::MissingCapability);
    frame.fd = true;
    CHECK(backend.send(lease.value(), frame, send));
    frame.bytes.resize(65);
    fails(backend.send(lease.value(), frame, send), ErrorCode::MissingCapability);
    CHECK(backend.frames == 2 && !backend.changes);
}
}

Cases transportTests() { return {{"T03_readback", serial}, {"T04_unmanaged", can}}; }
}
