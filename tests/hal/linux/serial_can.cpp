#include "peripherals.hpp"
#include "edge_gateway/hal/linux/can.hpp"
#include "edge_gateway/hal/linux/serial.hpp"

#include <linux/can.h>
#include <linux/can/error.h>
#include <linux/can/raw.h>
#include <linux/serial.h>
#include <net/if.h>
#include <pty.h>
#include <sys/file.h>
#include <future>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

namespace hal_test {
namespace {
using ClockSource = std::chrono::steady_clock;
using Bytes = std::vector<std::uint8_t>;

bool quiet(int descriptor) {
    pollfd item{descriptor, POLLIN, 0};
    return poll(&item, 1, 5) == 0;
}

struct Pty : DeviceOps {
    File master, slave;
    mutable int opened = -1, gets = 0, sets = 0;
    mutable serial_rs485 driver{};
    std::string fault;
    bool real = false;
    std::function<void()> duringOpen, duringGet;
    Pty() { CHECK(!openpty(&master.number, &slave.number, nullptr, nullptr, nullptr)); }
    int openDevice(const std::string&, int flags, const Keys& keys) const override {
        if (duringOpen) duringOpen();
        if (fault == "swap") return opened = ::open("/dev/null", flags);
        return opened = DeviceOps::openDevice(ttyname(slave.number), flags, keys);
    }
    int control(int descriptor, unsigned long request, void* argument) const override {
        if (real) {
            const int result = DeviceOps::control(descriptor, request, argument);
            // 旧版用户态模拟器不翻译此请求。只对本夹具的真实伪终端模拟不支持换向。
            if (result == -1 && errno == ENOSYS && request == TIOCGRS485 && isatty(descriptor))
                errno = ENOTTY;
            return result;
        }
        auto& value = *static_cast<serial_rs485*>(argument);
        if (request == TIOCSRS485) {
            ++sets;
            driver = value;
            if (fault == "rewrite") value.flags = driver.flags ^= (1u << 5);
            if (fault == "set") { errno = ENOTTY; return -1; }
            return 0;
        }
        CHECK(request == TIOCGRS485);
        ++gets;
        if (duringGet) duringGet();
        if (fault == "get" || fault == "io") { errno = fault == "io" ? EIO : ENOTTY; return -1; }
        value = driver;
        if (fault == "enabled") value.flags ^= SER_RS485_ENABLED;
        if (fault == "on") value.flags ^= SER_RS485_RTS_ON_SEND;
        if (fault == "after") value.flags ^= SER_RS485_RTS_AFTER_SEND;
        if (fault == "rx") value.flags ^= SER_RS485_RX_DURING_TX;
        if (fault == "beforeMs") ++value.delay_rts_before_send;
        if (fault == "afterMs") ++value.delay_rts_after_send;
        return 0;
    }
    void closed() const { CHECK(opened >= 0 && fcntl(opened, F_GETFD) == -1 && errno == EBADF); }
};

struct PtyManager : Manager {
    struct Approval : AccessGuard {
        const PtyManager& source;
        explicit Approval(const PtyManager& manager) : AccessGuard(manager.revision), source(manager) {}
        bool current() const noexcept override { return revision == source.revision; }
        bool allowsIoctl(const BoardId& board, const Endpoint& endpoint, const Rs485State& value) const override {
            return source.ioctlApproved(board, endpoint, value);
        }
    };
    bool ioctlApproved(const BoardId& id, const Endpoint& endpoint, const Rs485State& value) const override {
        return id == board && positions.at("S1") == endpoint.keys && approvedIoctl &&
               verifyReadback(*approvedIoctl, value);
    }
    std::unique_ptr<AccessGuard> grant(const Endpoint&, Action action) const override {
        return actions.count(action) ? std::make_unique<Approval>(*this) : nullptr;
    }
};

struct SerialRig : Rig {
    std::shared_ptr<Pty> pty = std::make_shared<Pty>();
    std::shared_ptr<LinuxSerialBackend> serial;
    SerialSettings settings;
    Keys keys{deviceKey(pty->slave.number), "controller:uart16"};
    explicit SerialRig(bool driver = false) {
        auto policy = std::make_shared<PtyManager>();
        policy->actions = manager->actions;
        policy->revision = 1;
        manager = policy;
        if (!driver) v11();
        manager->board = profile.board;
        manager->aliases["/dev/ttyAS16"] = manager->aliases["/dev/ttySP1"] = keys;
        for (const auto& item : profile.reservedGpio) {
            auto key = "gpio:" + item.first + ":" + std::to_string(item.second);
            manager->aliases[key] = {key};
        }
        settings.baud = 115200;
        if (driver) {
            profile.serial[0].rs485 = {Rs485Mode::Ioctl, true, false, 0, 100, true};
            manager->changeIoctl(profile.serial[0].rs485);
        }
        settings.requested = profile.serial[0].rs485;
        serial = std::make_shared<LinuxSerialBackend>(manager, state, pty, 40ms);
    }
    Lease lease() { return take("S1", BackendKind::Serial, keys, serial); }
    Result<void> open(Lease& lease) {
        return serial->open(lease, settings, permit(lease, Action::Configure));
    }
    void blocked(Lease& lease) {
        fails(open(lease), ErrorCode::ReadbackFailed);
        pty->closed();
        fails(serial->write(lease, {1}, permit(lease, Action::Transmit)), ErrorCode::ReadbackFailed);
        CHECK(quiet(pty->master.number));
    }
};

void ptySerial() {
    SerialRig rig;
    rig.pty->real = true;
    {
        auto lease = rig.lease();
        CHECK(rig.pty->opened == -1 && rig.open(lease));
        const auto descriptor = rig.pty->opened;
        CHECK((fcntl(descriptor, F_GETFL) & O_NONBLOCK) && (fcntl(descriptor, F_GETFD) & FD_CLOEXEC));
        termios actual{};
        CHECK(!tcgetattr(descriptor, &actual) && cfgetospeed(&actual) == B115200 && cfgetispeed(&actual) == B115200);
        CHECK((actual.c_cflag & (CSIZE | CSTOPB | PARENB)) == CS8 && !actual.c_lflag);
        Bytes bytes{0, 10, 13, 255};
        CHECK(write(rig.pty->master.number, bytes.data(), bytes.size()) == 4);
        CHECK(rig.serial->read(lease, ClockSource::now() + 1s).value() == bytes);
        CHECK(rig.serial->write(lease, bytes, rig.permit(lease, Action::Transmit)));
        Bytes answer(4);
        CHECK(read(rig.pty->master.number, answer.data(), answer.size()) == 4 && bytes == answer);
    }
    rig.pty->closed();
}

void ptyDeadline() {
    SerialRig rig;
    auto lease = rig.lease();
    CHECK(rig.open(lease));
    auto start = ClockSource::now();
    fails(rig.serial->read(lease, start + 20ms), ErrorCode::Timeout);
    CHECK(ClockSource::now() - start >= 20ms && ClockSource::now() - start < 2s);
    fails(rig.serial->write(lease, Bytes(1024 * 1024), rig.permit(lease, Action::Transmit)), ErrorCode::Timeout);
}

void serialChange() {
    SerialRig rig;
    auto lease = rig.lease();
    CHECK(rig.open(lease));
    rig.pty->fault = "swap";
    rig.blocked(lease);
    rig.pty->fault.clear();
    rig.settings.parity = SerialSettings::Parity::Even;
    rig.blocked(lease);
    rig.settings.baud = 0;
    fails(rig.open(lease), ErrorCode::ReadbackFailed);
}

void automatic() {
    SerialRig rig;
    auto lease = rig.lease();
    for (auto failure : {"", "get", "enabled", "io"}) {
        rig.pty->fault = failure;
        if (rig.pty->fault == "io" || rig.pty->fault == "enabled") rig.blocked(lease);
        else CHECK(rig.open(lease));
    }
    CHECK(!rig.pty->sets && rig.pty->gets == 4);
}

void ioctlDirection() {
    SerialRig rig(true);
    rig.manager->changeIoctl({});
    fails(rig.assembleOne("S1", BackendKind::Serial, rig.keys, rig.serial), ErrorCode::PermissionDenied);
    CHECK(!rig.pty->sets && rig.pty->opened == -1);
    rig.manager->changeIoctl(rig.settings.requested);
    auto lease = rig.lease();
    CHECK(rig.open(lease));
    const auto& driver = rig.pty->driver;
    CHECK(rig.pty->sets == 1 && rig.pty->gets == 2 && driver.delay_rts_after_send == 100);
    CHECK(driver.flags == (SER_RS485_ENABLED | SER_RS485_RTS_ON_SEND | SER_RS485_RX_DURING_TX));
    auto permit = rig.permit(lease, Action::Transmit);
    rig.manager->changeIoctl({});
    fails(rig.serial->write(lease, {3}, permit), ErrorCode::PermissionDenied);
    CHECK(quiet(rig.pty->master.number));
    rig.manager->changeIoctl(rig.settings.requested);
    rig.pty->duringOpen = [&] { rig.state->time += 3s; };
    rig.blocked(lease);
    CHECK(rig.pty->sets == 1);
}

void drift() {
    SerialRig rig(true);
    auto lease = rig.lease();
    for (auto failure : {"set", "get", "enabled", "io", "on", "after", "rx", "beforeMs", "afterMs"}) {
        rig.pty->fault.clear();
        CHECK(rig.open(lease));
        rig.pty->fault = failure;
        rig.blocked(lease);
    }
}

struct Pair : CanOps {
    mutable File peer;
    int mtu = CANFD_MTU, index = 7;
    bool up = true;
    int fail = -1;
    mutable int fdOptions = 0, filters = 0;
    std::function<void()> onCreate, onIndex;
    int create() const override {
        if (onCreate) onCreate();
        int sockets[2];
        CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sockets));
        peer = File(sockets[1]);
        return sockets[0];
    }
    int control(int, unsigned long request, void* argument) const override {
        auto& info = *static_cast<ifreq*>(argument);
        if (request == SIOCGIFINDEX) {
            if (onIndex) onIndex();
            info.ifr_ifindex = index;
        }
        else if (request == SIOCGIFMTU) info.ifr_mtu = mtu;
        else if (request == SIOCGIFFLAGS) info.ifr_flags = up ? IFF_UP : 0;
        else CHECK(false);
        return 0;
    }
    int option(int, int name, const void* value, unsigned) const override {
        if (name == CAN_RAW_FD_FRAMES) {
            CHECK(*static_cast<const int*>(value) == 1);
            ++fdOptions;
        } else {
            CHECK(name == CAN_RAW_ERR_FILTER && *static_cast<const can_err_mask_t*>(value) == CAN_ERR_MASK);
            ++filters;
        }
        return name == fail ? -1 : 0;
    }
    int bindIndex(int, int actual) const override { CHECK(index == actual); return 0; }
};

struct Bus : Rig {
    std::shared_ptr<Pair> pair = std::make_shared<Pair>();
    std::shared_ptr<LinuxCanBackend> can;
    CanSettings& settings = profile.can.front().settings;
    Keys keys;
    explicit Bus(bool fd = true, unsigned actual = 0) {
        settings.fdEnabled = fd;
        if (!fd) settings.dataBitrate = 0;
        if (actual) profile.can.front().candidate = "vcan0";
        keys = {"ifindex:" + std::to_string(actual ? actual : 7)};
        manager->aliases[profile.can.front().candidate] = keys;
        can = std::make_shared<LinuxCanBackend>(manager, state, actual ? std::make_shared<CanOps>() : pair);
    }
    Lease lease() { return take("CAN1", BackendKind::Can, keys, can); }
    Result<void> send(Lease& lease, Frame frame) {
        return can->send(lease, frame, permit(lease, Action::Transmit));
    }
};

void wire() {
    // 仅在显式提供的隔离网络中发帧。没有指定虚拟接口时仍走真实内核报文套接字。
    const bool actual = std::getenv("HAL_TEST_VCAN") && std::string(std::getenv("HAL_TEST_VCAN")) == "vcan0";
    const unsigned index = actual ? if_nametoindex("vcan0") : 0;
    CHECK(!actual || index);
    for (bool fd : {false, true}) {
        Bus bus(fd, index);
        auto lease = bus.lease();
        File peer;
        if (actual) {
            CanOps ops;
            peer = File(ops.create());
            int enable = 1;
            CHECK(peer && !ops.option(peer.number, CAN_RAW_FD_FRAMES, &enable, sizeof enable));
            CHECK(!ops.bindIndex(peer.number, index));
        }
        CHECK(bus.can->bind(lease, bus.settings));
        int other = actual ? peer.number : bus.pair->peer.number;
        CHECK(quiet(other));
        auto permit = bus.permit(lease, Action::Transmit);
        fails(bus.can->configure(lease, bus.settings, permit), ErrorCode::PermissionDenied);
        Frame frame{fd ? 0x1fffffffu : 0x7ffu, fd, fd, false, Bytes(fd ? 64 : 8, 0xa5)};
        CHECK(bus.send(lease, frame));
        canfd_frame packet{};
        const ssize_t size = fd ? CANFD_MTU : CAN_MTU;
        CHECK(!quiet(other) && read(other, &packet, sizeof packet) == size);
        CHECK(packet.len == frame.bytes.size() && packet.data[packet.len - 1] == 0xa5);
        CHECK(write(other, &packet, size) == size);
        auto answer = bus.can->receive(lease, ClockSource::now() + 1s);
        CHECK(answer && answer.value().fd == fd && answer.value().bytes == frame.bytes);
        CHECK(answer.value().id == frame.id && answer.value().extended == frame.extended);
    }
}

void canGates() {
    Bus bus;
    bus.profile.can.front().fdVerified = false;
    CHECK(!bus.assembleOne("CAN1", BackendKind::Can, bus.keys, bus.can));
    bus.profile.can.front().fdVerified = true;
    auto lease = bus.lease();
    auto bind = [&] { return bus.can->bind(lease, bus.settings); };
    auto& pair = *bus.pair;
    pair.mtu = CAN_MTU;
    CHECK(!bind());
    pair.mtu = CANFD_MTU;
    pair.fail = CAN_RAW_FD_FRAMES;
    CHECK(!bind() && !bus.send(lease, Frame{}));
    pair.fail = CAN_RAW_ERR_FILTER;
    CHECK(!bind());
    pair.fail = -1;
    pair.up = false;
    CHECK(!bind());
    pair.up = true;
    ++pair.index;
    CHECK(!bind());
    --pair.index;
    CHECK(bind() && pair.filters && pair.fdOptions);
    CHECK(!bus.send(lease, {3, true, false, false, Bytes(65)}));
    auto changed = bus.settings;
    changed.manageInterface = true;
    CHECK(!bus.can->bind(lease, changed));
    Bus classic(false);
    auto other = classic.lease();
    CHECK(classic.can->bind(other, classic.settings) && !classic.pair->fdOptions);
    for (Frame frame : {Frame{3, false, false, false, Bytes(9)}, Frame{3, true, false, false, Bytes(1)},
                        Frame{2048, false, false, false, {}}, Frame{1, false, false, true, {}}})
        CHECK(!classic.send(other, frame));
    CHECK(quiet(classic.pair->peer.number));
}

void errors() {
    Bus bus;
    auto lease = bus.lease();
    CHECK(bus.can->bind(lease, bus.settings));
    CHECK(bus.can->inspect("CAN1").value() == BusState::Unknown);
    auto inject = [&](unsigned id, BusState state, int flags = CAN_ERR_CRTL_TX_PASSIVE) {
        can_frame frame{};
        frame.can_id = CAN_ERR_FLAG | id;
        frame.can_dlc = 8;
        frame.data[1] = flags;
        CHECK(write(bus.pair->peer.number, &frame, sizeof frame) == sizeof frame);
        auto answer = bus.can->receive(lease, ClockSource::now() + 1s);
        CHECK(answer && answer.value().error && answer.value().id == id);
        CHECK(bus.can->inspect("CAN1").value() == state);
    };
    inject(CAN_ERR_CRTL, BusState::Passive);
    inject(CAN_ERR_CRTL, BusState::Active, CAN_ERR_CRTL_ACTIVE);
    inject(CAN_ERR_BUSOFF, BusState::BusOff);
    CHECK(bus.can->bind(lease, bus.settings));
    CHECK(bus.can->inspect("CAN1").value() == BusState::BusOff && !bus.send(lease, Frame{}));
    bus.pair->fail = CAN_RAW_ERR_FILTER;
    CHECK(!bus.can->bind(lease, bus.settings));
    bus.pair->fail = -1;
    CHECK(bus.can->bind(lease, bus.settings));
    inject(CAN_ERR_CRTL, BusState::BusOff, CAN_ERR_CRTL_ACTIVE);
    inject(CAN_ERR_CRTL, BusState::BusOff);
    CHECK(!bus.send(lease, Frame{}) && quiet(bus.pair->peer.number));
    inject(CAN_ERR_RESTARTED, BusState::Active);
    bus.pair->up = false;
    CHECK(bus.can->inspect("CAN1").value() == BusState::Down);
}

void canTimeout() {
    Bus bus;
    auto lease = bus.lease();
    CHECK(bus.can->bind(lease, bus.settings));
    auto end = ClockSource::now() + 15ms;
    fails(bus.can->receive(lease, end), ErrorCode::Timeout);
    CHECK(ClockSource::now() >= end);
    auto permit = bus.permit(lease, Action::Transmit);
    ++bus.manager->revision;
    fails(bus.can->send(lease, Frame{}, permit), ErrorCode::PermissionDenied);
    CHECK(quiet(bus.pair->peer.number));
}

void packets() {
    for (bool fd : {false, true}) {
        Bus bus(fd);
        auto lease = bus.lease();
        CHECK(bus.can->bind(lease, bus.settings));
        for (auto size : {1u, 16u, 72u, 73u}) {
            Bytes packet(size);
            if (size >= 16) packet[4] = size == 16 ? 9 : fd ? 65 : 8;
            CHECK(write(bus.pair->peer.number, packet.data(), size) == size);
            fails(bus.can->receive(lease, ClockSource::now() + 1s), ErrorCode::ReadbackFailed);
        }
    }
}

void serialCancel() {
    for (bool move : {false, true}) {
        SerialRig rig(true);
        auto assembly = rig.assembleOne("S1", BackendKind::Serial, rig.keys, rig.serial);
        auto& leases = assembly.value().leases;
        auto& lease = leases.at("S1");
        std::optional<Lease> moved;
        rig.pty->duringOpen = [&] {
            if (move) moved.emplace(std::move(lease));
            leases.erase("S1");
        };
        CHECK(!rig.open(lease));
        CHECK(leases.empty() && !rig.pty->sets && !rig.pty->gets);
        rig.pty->closed();
        moved.reset();
        CHECK(rig.manager->locks.active->empty() && quiet(rig.pty->master.number));
    }
}

void serialOwnership() {
    SerialRig rig;
    auto lease = rig.lease();
    const int slave = rig.pty->slave.number;
    CHECK(!flock(slave, LOCK_EX | LOCK_NB));
    rig.blocked(lease);
    CHECK(!flock(slave, LOCK_UN) && rig.open(lease));
    CHECK(flock(slave, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK);
    auto permit = rig.permit(lease, Action::Transmit);
    for (int fault : {0, 1, 2}) {
        CHECK(rig.open(lease));
        if (fault == 0) {
            termios changed{};
            CHECK(!tcgetattr(slave, &changed));
            CHECK(!cfsetospeed(&changed, B9600) && !tcsetattr(slave, TCSANOW, &changed));
        }
        if (fault == 1) alternateDiscipline = rig.pty->opened;
        if (fault == 2) rig.pty->driver.flags = SER_RS485_ENABLED;
        CHECK(!rig.serial->write(lease, {1}, permit));
        rig.pty->closed();
        alternateDiscipline = -1;
        CHECK(!rig.serial->write(lease, {2}, permit) && quiet(rig.pty->master.number));
    }
}

void serialBaseline() {
    SerialRig rig(true);
    auto lease = rig.lease();
    auto& pty = *rig.pty;
    pty.driver.flags = 1u << 5;
    CHECK(rig.open(lease) && (pty.driver.flags & (1u << 5)));
    auto permit = rig.permit(lease, Action::Transmit);
    pty.driver.flags ^= SER_RS485_RTS_AFTER_SEND;
    CHECK(!rig.serial->write(lease, {3}, permit) && quiet(pty.master.number));
    pty.closed();
    pty.driver.flags = 1u << 6;
    rig.blocked(lease);
    pty.driver.flags = 0;
    pty.fault = "get";
    rig.blocked(lease);
    CHECK(pty.sets == 1);
    pty.fault = "rewrite";
    rig.blocked(lease);
    CHECK(pty.sets == 2);
    SerialRig plain(true);
    plain.profile.serial[0].mode = "rs232";
    plain.settings.requested = plain.profile.serial[0].rs485 = {};
    plain.settings.requested.direction = plain.profile.serial[0].rs485.direction = Rs485Mode::None;
    auto other = plain.lease();
    plain.pty->fault = "get";
    CHECK(plain.open(other));
    plain.pty->fault = "io";
    plain.blocked(other);
    CHECK(!plain.pty->sets);
}

void serialSnapshot() {
    SerialRig rig;
    auto lease = rig.lease();
    CHECK(rig.open(lease));
    auto permit = rig.permit(lease, Action::Transmit);
    Bytes bytes{1, 2, 3, 4}, expected = bytes, answer(4);
    shortWrite = rig.pty->opened;
    afterShortWrite = [&] { Bytes{}.swap(bytes); };
    CHECK(rig.serial->write(lease, bytes, permit) && bytes.empty());
    CHECK(read(rig.pty->master.number, answer.data(), 4) == 4 && answer == expected);
    CHECK(!rig.serial->write(lease, Bytes(1024 * 1024 + 1), permit));
    rig.pty->duringGet = [] { usleep(70000); };
    fails(rig.serial->write(lease, {1}, permit), ErrorCode::Timeout);
    CHECK(quiet(rig.pty->master.number));
    rig.pty->duringGet = {};
    lateDrain = rig.pty->opened;
    fails(rig.serial->write(lease, {2}, permit), ErrorCode::Timeout);
    CHECK(read(rig.pty->master.number, answer.data(), 1) == 1 && answer[0] == 2);
}

void readLimits() {
    SerialRig rig;
    rig.binding.manual = true;
    rig.binding.expires = rig.state->time + 25ms;
    auto lease = rig.lease();
    CHECK(rig.serial->open(lease, rig.settings, lease.request(Action::Configure, *rig.binding.expires).value()));
    auto start = ClockSource::now();
    CHECK(!rig.serial->read(lease, start + 2s));
    CHECK(ClockSource::now() - start < 1s);
    for (int event : {0, 1, 2}) {
        Bus bus;
        bus.binding.manual = true;
        bus.binding.expires = bus.state->time + 30ms;
        std::optional<Lease> port(bus.lease());
        CHECK(bus.can->bind(*port, bus.settings));
        int calls = 0;
        bus.state->duringTime = [&] {
            if (++calls != 5) return;
            if (event == 0) bus.state->time += 1s;
            if (event == 1) ++bus.state->current;
            if (event == 2) port.reset();
        };
        start = ClockSource::now();
        CHECK(!bus.can->receive(*port, start + 2s));
        CHECK(ClockSource::now() - start < 1s && calls >= 5);
    }
}

void readCancellation() {
    for (int event : {0, 1, 2}) {
        SerialRig rig;
        auto lease = rig.lease();
        CHECK(rig.open(lease));
        CHECK(write(rig.pty->master.number, "x", 1) == 1);
        int calls = 0;
        std::optional<Lease> moved;
        rig.state->duringTime = [&] {
            if (++calls != 4) return;
            if (event == 0) ++rig.state->current;
            if (event == 1) moved.emplace(std::move(lease));
        };
        if (event == 2) {
            rig.state->duringTime = {};
            rig.manager->locks.active->revoke(*rig.keys.begin());
        }
        CHECK(!rig.serial->read(lease, ClockSource::now() + 1s));
        char byte = 0;
        CHECK(read(rig.pty->opened, &byte, 1) == 1 && byte == 'x');
    }
}

void duplex() {
    SerialRig rig;
    auto lease = rig.lease();
    CHECK(rig.open(lease));
    int calls = 0;
    rig.state->duringTime = [&] {
        if (++calls != 3) return;
        auto sent = std::async(std::launch::async, [&] {
            return rig.serial->write(lease, {42}, rig.permit(lease, Action::Transmit));
        });
        CHECK(sent.wait_for(1s) == std::future_status::ready && sent.get());
        char byte = 0;
        CHECK(read(rig.pty->master.number, &byte, 1) == 1 && byte == 42);
        CHECK(write(rig.pty->master.number, "R", 1) == 1);
    };
    auto answer = rig.serial->read(lease, ClockSource::now() + 2s);
    CHECK(answer && answer.value() == Bytes{'R'});
}

void canSnapshot() {
    Bus bus;
    auto lease = bus.lease();
    auto original = bus.settings;
    bus.pair->onCreate = [&] { original.fdEnabled = false; };
    CHECK(bus.can->bind(lease, original) && bus.pair->fdOptions == 1);
    Frame frame{123, false, false, false, Bytes(8, 0xab)};
    bus.pair->onIndex = [&] { frame = {888, true, true, false, Bytes(65)}; };
    CHECK(bus.can->send(lease, frame, bus.permit(lease, Action::Transmit)));
    can_frame packet{};
    CHECK(read(bus.pair->peer.number, &packet, sizeof packet) == CAN_MTU);
    CHECK(packet.can_id == 123 && packet.can_dlc == 8 && packet.data[7] == 0xab);
}

void canLengths() {
    Bus bus;
    auto lease = bus.lease();
    CHECK(bus.can->bind(lease, bus.settings));
    const int peer = bus.pair->peer.number;
    const std::set<unsigned> valid{0,1,2,3,4,5,6,7,8,12,16,20,24,32,48,64};
    for (unsigned length = 0; length <= 65; ++length) {
        bool allowed = valid.count(length);
        CHECK(bool(bus.send(lease, {55, true, false, false, Bytes(length)})) == allowed);
        canfd_frame packet{};
        auto count = read(peer, &packet, sizeof packet);
        if (allowed) CHECK(count == CANFD_MTU && packet.len == length && !packet.flags);
        else CHECK(count < 0 && errno == EAGAIN);
        packet.len = length;
        CHECK(write(peer, &packet, sizeof packet) == CANFD_MTU);
        CHECK(bool(bus.can->receive(lease, ClockSource::now() + 1s)) == allowed);
    }
    for (unsigned flags : {1, 2, 4, 8, 255}) {
        canfd_frame packet{};
        packet.flags = flags;
        CHECK(write(peer, &packet, sizeof packet) == CANFD_MTU);
        CHECK(bool(bus.can->receive(lease, ClockSource::now() + 1s)) == (flags == 4));
    }
}

void canIdentity() {
    Bus invalid;
    for (auto key : {"ifindex:", "ifindex:0", "ifindex:-1", "ifindex:07", "ifindex:7x", "ifindex:2147483648"}) {
        invalid.manager->aliases["can0"] = {key};
        CHECK(!invalid.assembleOne("CAN1", BackendKind::Can, {key}, invalid.can));
    }
    invalid.keys.insert("ifindex:8");
    invalid.manager->aliases["can0"] = invalid.keys;
    CHECK(!invalid.assembleOne("CAN1", BackendKind::Can, invalid.keys, invalid.can));
    for (int event : {0, 1, 2, 3, 4}) {
        Bus bus;
        auto lease = bus.lease();
        auto bind = [&] { return bus.can->bind(lease, bus.settings); };
        auto& pair = *bus.pair;
        int queries = 0;
        auto change = [&] { if (++queries == 3) ++pair.index; };
        if (event == 0) {
            pair.onIndex = change;
            CHECK(!bind());
            continue;
        }
        CHECK(bind());
        if (event == 1) {
            pair.onIndex = change;
            CHECK(!bus.send(lease, Frame{}));
            can_frame packet{};
            CHECK(read(pair.peer.number, &packet, sizeof packet) <= 0);
        } else {
            canfd_frame packet{};
            CHECK(write(pair.peer.number, &packet, sizeof packet) == CANFD_MTU);
            if (event == 2) ++pair.index;
            if (event == 3) pair.onIndex = change;
            if (event == 4) pair.mtu = CAN_MTU;
            CHECK(!bus.can->receive(lease, ClockSource::now() + 1s));
        }
        pair.index = 7;
        pair.mtu = CANFD_MTU;
        CHECK(!bind());
    }
}

void duplicatePort() {
    Bus bus;
    {
        auto lease = bus.lease();
        CHECK(bus.can->bind(lease, bus.settings));
        bus.keys = {"ifindex:8"};
        bus.manager->aliases[bus.profile.can.front().candidate] = bus.keys;
        fails(bus.assembleOne("CAN1", BackendKind::Can, bus.keys, bus.can), ErrorCode::Ambiguous);
        CHECK(bus.can->inspect("CAN1") && !bus.manager->locks.active->count("ifindex:8"));
    }
    CHECK(!bus.can->inspect("CAN1"));
    bus.pair->index = 8;
    auto next = bus.lease();
    CHECK(bus.can->bind(next, bus.settings) && bus.can->inspect("CAN1"));
}
}

Cases serialCanTests() {
    return {{"serial_cancel", serialCancel}, {"serial_owner", serialOwnership}, {"serial_baseline", serialBaseline},
            {"serial_snapshot", serialSnapshot}, {"read_limits", readLimits}, {"duplex", duplex},
            {"read_cancel", readCancellation},
            {"can_snapshot", canSnapshot}, {"can_lengths", canLengths}, {"can_identity", canIdentity},
            {"duplicate_port", duplicatePort}, {"pty_serial", ptySerial}, {"pty_deadline", ptyDeadline}, {"serial_change", serialChange},
            {"rs485_auto", automatic}, {"rs485_ioctl", ioctlDirection}, {"rs485_drift", drift},
            {"can_wire", wire}, {"can_gates", canGates}, {"can_errors", errors},
            {"can_timeout", canTimeout}, {"can_packets", packets}};
}
}
