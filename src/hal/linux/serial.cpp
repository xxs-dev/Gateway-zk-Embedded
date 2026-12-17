#include "edge_gateway/hal/linux/serial.hpp"
#include "device.hpp"

#include <linux/serial.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <termios.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;

struct Terminal : File {
    using File::File;
    pid_t exclusiveOwner = 0;
    std::shared_ptr<ReadWait> readers = std::make_shared<ReadWait>();
    ~Terminal() {
        readers->cancel();
        // 子进程只能关闭继承的副本，不能撤销父进程设置的整台 tty 独占。
        if (exclusiveOwner == getpid()) ioctl(number, TIOCNXCL);
    }
};

struct Port final : DeviceHandle {
    SerialPort port;
    mutable std::unique_ptr<Terminal> serial;
    Generation revision = 0;
    serial_rs485 expected{};
    termios requested{};
    Port(const Resource& resource, const SerialPort& approved) : DeviceHandle(resource), port(approved) {}
};

bool prepare(termios& settings, const SerialSettings& target) {
    static const std::map<unsigned, speed_t> speeds{
        {300, B300}, {600, B600}, {1200, B1200}, {2400, B2400}, {4800, B4800},
        {9600, B9600}, {19200, B19200}, {38400, B38400}, {57600, B57600},
        {115200, B115200}, {230400, B230400}, {460800, B460800}, {921600, B921600}};
    const auto rate = speeds.find(target.baud);
    if (rate == speeds.end() || target.dataBits < 5 || target.dataBits > 8 ||
        (target.stopBits != 1 && target.stopBits != 2)) return false;
    constexpr tcflag_t widths[] = {CS5, CS6, CS7, CS8};
    settings.c_cflag = CLOCAL | CREAD | widths[target.dataBits - 5];
    if (target.stopBits == 2) settings.c_cflag |= CSTOPB;
    switch (target.parity) {
    case SerialSettings::Parity::None: break;
    case SerialSettings::Parity::Odd: settings.c_cflag |= PARODD; [[fallthrough]];
    case SerialSettings::Parity::Even:
        settings.c_cflag |= PARENB;
        settings.c_iflag |= INPCK;
        break;
    default: return false;
    }
    settings.c_cc[VMIN] = 1;
    return !cfsetispeed(&settings, rate->second) && !cfsetospeed(&settings, rate->second);
}

bool confirmed(int descriptor, const termios& expected) {
    termios actual{};
    return !tcgetattr(descriptor, &actual) && actual.c_line == N_TTY &&
           actual.c_cflag == expected.c_cflag &&
           actual.c_lflag == expected.c_lflag && actual.c_iflag == expected.c_iflag &&
           actual.c_oflag == expected.c_oflag && actual.c_cc[VMIN] == expected.c_cc[VMIN] &&
           actual.c_cc[VTIME] == expected.c_cc[VTIME] && cfgetispeed(&actual) == cfgetispeed(&expected) &&
           cfgetospeed(&actual) == cfgetospeed(&expected);
}

// Linux 把第 5 位用于终端电阻。保留该位，寻址、总线模式及未知扩展一律拒绝。
constexpr unsigned termination = 1u << 5;
constexpr unsigned managed = SER_RS485_ENABLED | SER_RS485_RTS_ON_SEND |
                             SER_RS485_RTS_AFTER_SEND | SER_RS485_RX_DURING_TX;

serial_rs485 driverSettings(const Rs485State& target, serial_rs485 settings) {
    settings.flags = (settings.flags & ~managed) | SER_RS485_ENABLED;
    if (*target.rtsOnSend) settings.flags |= SER_RS485_RTS_ON_SEND;
    if (*target.rtsAfterSend) settings.flags |= SER_RS485_RTS_AFTER_SEND;
    if (target.receiveDuringSend) settings.flags |= SER_RS485_RX_DURING_TX;
    settings.delay_rts_before_send = target.beforeMs;
    settings.delay_rts_after_send = target.afterMs;
    return settings;
}
}

Result<Resource> LinuxSerialBackend::inspect(const Profile& profile, const std::string& terminal) const {
    for (const auto& port : profile.serial) {
        if (terminal != port.terminal || !port.enabled || !port.verified || !ops_) continue;
        auto keys = manager().resolve(port.candidate);
        if (!keys) return keys.error();
        return describe(terminal, BackendKind::Serial, keys.value(), port);
    }
    return Error{ErrorCode::MissingCapability, terminal, "串口未经核实"};
}

Result<std::unique_ptr<HeldResource>> LinuxSerialBackend::reserve(const Resource& resource, Generation) {
    auto data = dynamic_cast<const Parameters<SerialPort>*>(resource.details.get());
    if (!data) return Error{ErrorCode::MissingCapability, resource.terminal, "缺少串口核验记录"};
    return std::unique_ptr<HeldResource>(new Port(resource, data->value));
}

Result<void> LinuxSerialBackend::configure(HeldResource& held, const SerialSettings& settings) {
    auto& handle = static_cast<Port&>(held);
    ++handle.revision;
    handle.serial.reset();
    termios target{};
    if (!prepare(target, settings) || !verifyReadback(handle.port.rs485, settings.requested))
        return handle.failure();
    const auto& keys = handle.resource.physicalKeys;
    auto file = std::make_unique<Terminal>();
    if (!file->readers->available()) return handle.failure();
    file->number = ops_->openDevice(handle.port.candidate, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC, keys);
    const int descriptor = file->number;
    if (!*file || !matches(descriptor, keys) || !current(held) || flock(descriptor, LOCK_EX | LOCK_NB))
        return handle.failure();
    termios previous{};
    if (tcgetattr(descriptor, &previous) || previous.c_line != N_TTY) return handle.failure();
    if (!ioctl(descriptor, TIOCEXCL)) file->exclusiveOwner = getpid();
    else if (errno != ENOTTY && errno != EINVAL) return handle.failure();
    if (!current(held) || tcsetattr(descriptor, TCSAFLUSH, &target)) return handle.failure();
    const auto& direction = settings.requested;
    if (direction.direction == Rs485Mode::Ioctl) {
        if (!direction.rtsOnSend || !direction.rtsAfterSend || direction.rtsOnSend == direction.rtsAfterSend ||
            direction.beforeMs > 100 || direction.afterMs > 100) return handle.failure();
        serial_rs485 baseline{};
        if (ops_->control(descriptor, TIOCGRS485, &baseline) ||
            (baseline.flags & ~(managed | termination))) return handle.failure();
        handle.expected = driverSettings(direction, baseline);
        auto driver = handle.expected;
        if (!current(held) || ops_->control(descriptor, TIOCSRS485, &driver)) return handle.failure();
    }
    handle.requested = target;
    handle.serial = std::move(file);
    return {};
}

Result<Rs485State> LinuxSerialBackend::readback(const HeldResource& held) const {
    // 回读失败即关闭。只有全部字段符合冻结参数时才把句柄交还租约。
    auto& handle = static_cast<const Port&>(held);
    auto file = std::move(handle.serial);
    if (!file || !confirmed(file->number, handle.requested)) return handle.failure();
    const auto& target = handle.port.rs485;
    serial_rs485 driver{};
    const int result = ops_->control(file->number, TIOCGRS485, &driver);
    if (target.direction == Rs485Mode::Ioctl) {
        const auto& expected = handle.expected;
        if (result || driver.flags != expected.flags || driver.delay_rts_before_send != target.beforeMs ||
            driver.delay_rts_after_send != target.afterMs) return handle.failure();
    } else if (result) {
        // 自换向和普通串口统一只对伪终端从端放行 ENOTTY。
        if (errno != ENOTTY) return handle.failure();
        struct stat info{};
        if (fstat(file->number, &info) || major(info.st_rdev) < 136 || major(info.st_rdev) > 143)
            return handle.failure();
    } else if (driver.flags & SER_RS485_ENABLED) {
        return handle.failure();
    }
    if (!current(held)) return handle.failure();
    handle.serial = std::move(file);
    return target;
}

Result<std::vector<std::uint8_t>> LinuxSerialBackend::read(Lease& lease, Deadline deadline) {
    std::vector<std::uint8_t> bytes(4096);
    auto result = access(lease, [&](HeldResource& held) -> Result<void> {
        auto& handle = static_cast<Port&>(held);
        if (!handle.serial) return handle.failure();
        const auto revision = handle.revision;
        const auto readers = handle.serial->readers;
        const int descriptor = handle.serial->number;
        for (;;) {
            auto ready = waitReadable(held, deadline, readers, [&](Deadline end) {
                return readers->wait(descriptor, end);
            });
            if (!ready) return ready;
            if (revision != handle.revision || !handle.serial || !current(held)) return handle.failure();
            if (std::chrono::steady_clock::now() >= deadline)
                return Error{ErrorCode::Timeout, handle.port.terminal, "串口读取超时"};
            auto count = ::read(handle.serial->number, bytes.data(), bytes.size());
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (count <= 0) return handle.failure();
            if (std::chrono::steady_clock::now() >= deadline)
                return Error{ErrorCode::Timeout, handle.port.terminal, "发布串口数据超时"};
            bytes.resize(count);
            return {};
        }
    });
    if (!result) return result.error();
    return bytes;
}

Result<std::vector<std::uint8_t>> LinuxSerialBackend::readAvailable(Lease& lease) {
    std::vector<std::uint8_t> bytes(4096);
    auto result = access(lease, [&](HeldResource& held) -> Result<void> {
        auto& port = static_cast<Port&>(held);
        if (!port.serial || !current(held)) return port.failure();
        // 打开时已经设为非阻塞，不调用等待函数。发布前由 access 再核租约。
        const auto count = ::read(port.serial->number, bytes.data(), bytes.size());
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) bytes.clear();
        else if (count <= 0) return port.failure();
        else bytes.resize(count);
        return {};
    });
    if (!result) return result.error();
    return bytes;
}

Result<void> LinuxSerialBackend::write(Lease& lease, const std::vector<std::uint8_t>& source,
                                       const WritePermit& permit) {
    return writeGuarded(lease, source, permit, {});
}

Result<void> LinuxSerialBackend::writeGuarded(Lease& lease, const std::vector<std::uint8_t>& source,
                                              const WritePermit& permit, const std::function<void()>& beforeWrite,
                                              SerialWriteStage* stage) {
    SerialWriteStage local{};
    if (!stage) stage = &local;
    *stage = SerialWriteStage::BeforeWrite;
    auto deadline = std::chrono::steady_clock::now() + timeout_;
    if (source.empty() || source.size() > 1024 * 1024)
        return Error{ErrorCode::InvalidProfile, "serial", "单次发送须为 1 字节至 1 MiB"};
    const auto bytes = source;
    return change(lease, permit, Action::Transmit, [&](HeldResource& held) -> Result<void> {
        auto& handle = static_cast<Port&>(held);
        if (!handle.serial) return handle.failure();
        deadline = limitWait(deadline);
        const int descriptor = handle.serial->number;
        // 回读失败可能关闭原句柄，保留同一端口的副本用于撤权时丢弃未发送部分。
        struct PendingBytes {
            File port;
            SerialWriteStage& stage;
            ~PendingBytes() {
                if (stage == SerialWriteStage::Partial || stage == SerialWriteStage::Draining)
                    tcflush(port.number, TCOFLUSH);
            }
        } pending{File(fcntl(descriptor, F_DUPFD_CLOEXEC, 3)), *stage};
        if (!pending.port) return handle.failure();
        const Error timeout{ErrorCode::Timeout, handle.port.terminal, "串口发送超时"};
        for (size_t offset = 0; offset < bytes.size();) {
            auto ready = waitReady(descriptor, POLLOUT, deadline);
            if (!ready) return ready;
            // 分段写也要逐次复核原业务授权，回调返回后继续核对设备和许可。
            if (beforeWrite) beforeWrite();
            if (!readback(held)) return handle.failure();
            if (!current(held)) return Error{ErrorCode::StaleManifest, handle.port.terminal, "串口发送许可已失效"};
            if (std::chrono::steady_clock::now() >= deadline) return timeout;
            const auto count = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (count <= 0) return handle.failure();
            *stage = SerialWriteStage::Partial;
            offset += count;
        }
        *stage = SerialWriteStage::Draining;
        if (beforeWrite) beforeWrite();
        if (!current(held)) return handle.failure();
        if (std::chrono::steady_clock::now() >= deadline) return timeout;
        // 排空本身可能阻塞，返回后仍须核对完整发送的时间预算。
        while (tcdrain(descriptor)) {
            if (errno != EINTR) return handle.failure();
            if (std::chrono::steady_clock::now() >= deadline)
                return Error{ErrorCode::Timeout, handle.resource.terminal, "等待串口发送完成超时"};
        }
        if (!current(held)) return handle.failure();
        if (std::chrono::steady_clock::now() >= deadline) return timeout;
        *stage = SerialWriteStage::Sent;
        return {};
    });
}
}
