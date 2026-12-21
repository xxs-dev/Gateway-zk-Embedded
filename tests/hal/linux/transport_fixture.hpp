#pragma once

#include "peripherals.hpp"
#include "edge_gateway/hal/linux/can.hpp"
#include "edge_gateway/hal/linux/serial.hpp"

#include <linux/can.h>
#include <linux/can/netlink.h>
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
#include <sys/wait.h>

namespace hal_test {
namespace {
using ClockSource = std::chrono::steady_clock;
using Bytes = std::vector<std::uint8_t>;

inline bool quiet(int descriptor) {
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
    Result<std::unique_ptr<AccessGuard>> grant(const Endpoint&, Action action) const override {
        if (!actions.count(action)) return Error{ErrorCode::PermissionDenied, "串口", "动作未授权"};
        return std::unique_ptr<AccessGuard>(new Approval(*this));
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

struct VirtualCan : CanOps {
    CanController live{"net:fixture", "4541800.can", 500000, 2000000, CAN_CTRLMODE_FD, BusState::Active};
    CanController controller(const std::string&, int) const override { return live; }
};

struct Pair : VirtualCan {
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
        // vcan 没有硬件配速，给实际使用的套接字补上本轮要核对的控制器状态。
        auto operations = actual ? std::make_shared<VirtualCan>() : pair;
        if (!fd) {
            settings.dataBitrate = 0;
            operations->live.dataBitrate = operations->live.mode = 0;
        }
        if (actual) profile.can.front().candidate = "vcan0";
        keys = {"net:fixture", "ifindex:" + std::to_string(actual ? actual : 7)};
        manager->aliases[profile.can.front().candidate] = keys;
        can = std::make_shared<LinuxCanBackend>(manager, state, operations);
    }
    Lease lease() { return take("CAN1", BackendKind::Can, keys, can); }
    Result<void> send(Lease& lease, Frame frame) {
        return can->send(lease, frame, permit(lease, Action::Transmit));
    }
};
}
}
