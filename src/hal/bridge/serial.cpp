#include "edge_gateway/hal/bridge/serial.hpp"
#include "edge_gateway/posix_serial_port.hpp"
#include <algorithm>
#include "edge_gateway/modbus_error.hpp"

namespace edge_gateway::hal::bridge {

std::shared_ptr<ISerialPort> serialPortFor(const SerialPortOptions& options) {
    if (!enabled()) return std::make_shared<PosixSerialPort>(options);
    return std::make_shared<SerialHalBridge>(StartupHalBridge::load(), options);
}

SerialHalBridge::SerialHalBridge(StartupHalBridge site, const SerialPortOptions& options,
                                 std::shared_ptr<DeviceOps> devices)
    : site_(std::move(site)), timeoutMs_(options.timeoutMs) {
    require(timeoutMs_ > 0 && options.baudRate > 0, "串口速率或超时无效");
    for (const auto& port : site_.profile().serial) {
        if (!port.enabled || (port.terminal != options.device && port.candidate != options.device &&
            std::find(port.aliases.begin(), port.aliases.end(), options.device) == port.aliases.end())) continue;
        require(terminal_.empty(), "串口映射不唯一");
        terminal_ = port.terminal;
        settings_.requested = port.rs485;
    }
    require(!terminal_.empty(), "未批准该业务串口 " + options.device);
    settings_.baud = options.baudRate;
    settings_.dataBits = options.dataBits;
    settings_.stopBits = options.stopBits;
    if (options.parity == "E" || options.parity == "e") settings_.parity = SerialSettings::Parity::Even;
    else if (options.parity == "O" || options.parity == "o") settings_.parity = SerialSettings::Parity::Odd;
    else require(options.parity == "N" || options.parity == "n", "未知串口校验方式");
    backend_ = std::make_shared<LinuxSerialBackend>(site_.manager, site_.detected.state(),
                                                   std::move(devices), std::chrono::milliseconds(timeoutMs_));
    // 进入采集循环前即核齐端子和物理锁，端口本身在首次 open 时才配置。
    reserved_ = site_.acquire({terminal_}, {{BackendKind::Serial, backend_}});
}

void SerialHalBridge::open() {
    if (isOpen()) return;
    auto pending = reserved_.leases.empty() ? site_.acquire({terminal_}, {{BackendKind::Serial, backend_}})
                                            : std::exchange(reserved_, Assembly{});
    auto& port = pending.leases.at(terminal_);
    checked(backend_->open(port, settings_, permit(port, Action::Configure, timeoutMs_)));
    assembly_ = std::move(pending);
}

bool SerialHalBridge::isOpen() const { return !assembly_.leases.empty(); }

Lease& SerialHalBridge::lease() {
    require(isOpen(), "串口尚未打开");
    return assembly_.leases.at(terminal_);
}

void SerialHalBridge::close() {
    reserved_.leases.clear();
    assembly_.leases.clear();
    buffered_.clear();
}

void SerialHalBridge::write(const std::vector<std::uint8_t>& bytes) { write(bytes, {}); }

void SerialHalBridge::write(const std::vector<std::uint8_t>& bytes, const BeforePhysicalWrite& guard) {
    SerialWriteStage stage{};
    try {
        auto& port = lease();
        checked(backend_->writeGuarded(port, bytes, permit(port, Action::Transmit, timeoutMs_), guard, &stage));
    } catch (...) {
        close();
        if (stage != SerialWriteStage::BeforeWrite)
            throw ModbusError(ModbusFailureKind::Transport, stage == SerialWriteStage::Partial ?
                "串口部分写出后中断，结果未知" : "串口排空或复核失败，结果未知", true);
        throw ModbusError(ModbusFailureKind::Transport, "串口首字节前拒绝写入", false);
    }
}

std::vector<std::uint8_t> SerialHalBridge::read(std::size_t maximum, int timeoutMs) {
    if (!maximum) return {};
    auto& port = lease();
    if (buffered_.empty()) {
        auto data = timeoutMs <= 0 ? backend_->readAvailable(port) :
            backend_->read(port, std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs));
        if (!data && data.error().code == ErrorCode::Timeout) return {};
        if (!data) {
            close();
            throw std::system_error(EIO, std::generic_category(), "HAL 串口读取失败 " + data.error().reason);
        }
        buffered_ = checked(std::move(data));
    }
    // 后端一次最多读取 4096 字节，保留本次请求以外的数据给下一次协议解析。
    if (!port.holds(terminal_)) {
        close();
        throw std::system_error(EIO, std::generic_category(), "串口租约失效");
    }
    auto end = buffered_.begin() + std::min(maximum, buffered_.size());
    std::vector<std::uint8_t> result(buffered_.begin(), end);
    buffered_.erase(buffered_.begin(), end);
    return result;
}
}
