#include "edge_gateway/hal/profile.hpp"

#include <algorithm>

namespace edge_gateway::hal {
namespace {

bool token(const std::string& name) {
    return !name.empty() && name.size() <= 160 && name.front() != '.' &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
               std::string::npos;
}

bool serialPath(const std::string& path) {
    if (path.size() > 160 || path.compare(0, 8, "/dev/tty") != 0) return false;
    const auto name = path.substr(8);
    auto digit = name.find_first_of("0123456789");
    return digit != std::string::npos && digit > 0 &&
           name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") == digit &&
           name.find_first_not_of("0123456789", digit) == std::string::npos &&
           (digit + 1 == name.size() || name[digit] != '0');
}

bool contains(const std::vector<std::string>& list, const std::string& name) {
    return std::find(list.begin(), list.end(), name) != list.end();
}

Error invalid(const std::string& key, const std::string& reason) {
    return {ErrorCode::InvalidProfile, key, reason};
}

Error missing(const std::string& key) {
    return {ErrorCode::MissingCapability, key, "必需能力未确认"};
}

Result<void> checkPin(const Profile& profile, const DigitalLine& line) {
    const auto& name = line.terminal;
    const bool output = name.compare(0, 2, "DO") == 0;
    const bool v11 = profile.board.vendor == "Tronlong" && profile.board.carrierRevision == "V1.1";
    const Error denied{ErrorCode::Reserved, name, "未获批准的端子、方向或物理位置"};
    if (line.offset && profile.reservedGpio.count({line.chipLabel, *line.offset})) return denied;
    // 核心板型号不能代替成品号和线束版本。实际投运还要按完整板号向资源管理器核批准位置。
    if (v11) {
        if (output) {
            if (!line.offset || *line.offset < 4 || *line.offset > 7 ||
                line.chipLabel != "4-0021" || line.backend != DigitalBackend::Pca9555 ||
                line.expander != Expander::Nca9555 || line.activeHigh != true ||
                name != "DO_" + std::to_string(*line.offset - 3)) return denied;
        } else {
            static const std::map<std::string, std::string> inputs{
                {"DI_1", "PA0"}, {"DI_2", "PA1"}, {"DI_3", "PA4"}, {"DI_4", "PA3"}};
            const auto expected = inputs.find(name);
            const bool keys = line.backend == DigitalBackend::InputKeys;
            const bool gpio = line.backend == DigitalBackend::GpioChip || line.backend == DigitalBackend::SysfsGpio;
            if (!keys && (!gpio || line.chipLabel != "PA" || !line.offset)) return denied;
            const auto pin = keys ? line.pin : line.chipLabel + std::to_string(*line.offset);
            if (expected == inputs.end() || expected->second != pin || line.activeHigh != false ||
                profile.reservedGpio.count({"PA", unsigned(pin.back() - '0')})) return denied;
        }
        return {};
    }
    if (line.chipLabel == "4-0021" || line.chipLabel == "2-0021") return denied;
    if (line.offset) {
        const auto offset = *line.offset;
        if (line.chipLabel == "PJ" && (offset == 10 || offset == 26)) return denied;
        if (line.chipLabel == "PA" && (offset <= 4 || (offset >= 7 && offset <= 9))) return denied;
    }
    if (!line.pin.empty()) return denied;
    return {};
}

bool onboard485(const BoardId& board, const SerialPort& port) {
    if (board.vendor != "Tronlong" || board.carrierRevision != "V1.1") return false;
    static const std::set<std::string> terminals{"RS485_1", "RS485_2", "RS485_3", "RS485_4", "RS485_5", "RS485_6"};
    static const std::set<std::string> devices{"/dev/ttyAS16", "/dev/ttyAS7", "/dev/ttyAS3",
                                               "/dev/ttyAS8", "/dev/ttyAS2", "/dev/ttyAS11"};
    if (terminals.count(port.terminal) || devices.count(port.candidate)) return true;
    for (const auto& alias : port.aliases)
        if (devices.count(alias)) return true;
    return false;
}

Result<void> validateDirection(const SerialPort& port, bool strict) {
    const auto& state = port.rs485;
    const auto direction = state.direction;
    const auto& mode = port.mode;
    if (!mode.empty() && mode != "unknown" && mode != "rs232" && mode != "rs485")
        return invalid(port.terminal, "不支持的串口模式");
    if (direction == Rs485Mode::Ioctl) {
        if (mode != "rs485" || !state.rtsOnSend || !state.rtsAfterSend ||
            state.rtsOnSend == state.rtsAfterSend || state.beforeMs > 100 || state.afterMs > 100)
            return invalid(port.terminal, "驱动换向的极性或延时无效");
    } else if (state.rtsOnSend || state.rtsAfterSend || state.beforeMs || state.afterMs ||
               state.receiveDuringSend || (direction == Rs485Mode::HardwareAuto && mode != "rs485") ||
               (direction == Rs485Mode::None && mode != "rs232")) {
        return invalid(port.terminal, "串口模式与换向配置冲突");
    }
    if (!strict && port.enabled) return invalid(port.terminal, "草稿不能启用串口");
    if ((strict || port.enabled) && (!port.verified || port.candidate.empty() || port.terminal.empty() ||
        direction == Rs485Mode::Unknown || (strict && !port.enabled))) return missing(port.terminal);
    return {};
}

Result<void> validateNetwork(const NetworkProfile& network, bool strict) {
    std::set<std::string> devices, names;
    for (const auto& name : network.wiredCandidates)
        if (!token(name)) return invalid(name, "非法网口名");
    for (const auto& link : network.physical)
        if (!contains(network.wiredCandidates, link.first) || !token(link.second))
            return invalid(link.first, "无效的网口拓扑");
    for (auto role : {NetworkRole::Uplink, NetworkRole::Maintenance, NetworkRole::Cluster}) {
        const auto assigned = network.roles.find(role);
        if (assigned == network.roles.end() || assigned->second.empty()) {
            if (strict && role != NetworkRole::Cluster) return missing("network");
            continue;
        }
        const auto& name = assigned->second;
        const auto device = network.physical.find(name);
        if (!contains(network.wiredCandidates, name) || !names.insert(name).second)
            return invalid(name, "网口不在候选列表或重复分配");
        if (device != network.physical.end() && !devices.insert(device->second).second)
            return invalid(name, "网络角色共用底层设备");
        if (strict && (!network.verified || device == network.physical.end())) return missing(name);
    }
    if (!network.modem.empty() && (!token(network.modem) || contains(network.wiredCandidates, network.modem))) return invalid("modem", "非法蜂窝网口");
    if ((!network.atPort.empty() && network.modem.empty()) ||
        (strict && !network.modem.empty() && network.atPort.empty())) return missing("modem");
    return {};
}
}

Result<void> validate(const Profile& profile, ValidationMode mode) {
    const bool strict = profile.commissioned || mode == ValidationMode::Commissioned;
    if (profile.schemaVersion != 1 || !token(profile.profileId) || !token(profile.board.vendor))
        return invalid(profile.profileId, "版本或板卡标识无效");
    if (strict && (!profile.commissioned || !profile.board.complete() || profile.sources.empty() ||
                   profile.modelHint.empty() || !token(profile.topology) || profile.compatible.empty()))
        return missing(profile.profileId);
    for (const auto& id : {profile.board.product, profile.board.carrierRevision, profile.board.wiringRevision, profile.topology})
        if (!id.empty() && !token(id)) return invalid(id, "非法板卡字段");

    std::set<std::string> terminals{"uplink", "maintenance", "cluster", "clock", "backlight"};
    for (const auto& name : profile.watchdogCandidates) terminals.insert("watchdog." + name);
    auto unique = [&](const std::string& terminal) {
        return terminal.empty() ? !strict : token(terminal) && terminals.insert(terminal).second;
    };
    std::set<std::string> ports;
    for (const auto& name : profile.reservedSerial)
        if (!serialPath(name)) return invalid(name, "非法保留串口");
    auto addPort = [&](const std::string& name) -> Result<void> {
        if (!serialPath(name)) return invalid(name, "非法设备路径");
        if (name == "/dev/ttyAS0" || profile.reservedSerial.count(name))
            return Error{ErrorCode::Reserved, name, "保留串口"};
        if (!ports.insert(name).second) return invalid(name, "重复串口或别名");
        return {};
    };
    if (!profile.network.atPort.empty())
        if (auto check = addPort(profile.network.atPort); !check) return check;
    // 与 Schema 的 maxContains 一致。定位字段都为空时，默认值的写法不影响占位计数。
    bool emptySerial = false, emptyCan = false;
    for (const auto& port : profile.serial) {
        if (port.terminal.empty() && port.candidate.empty() && port.aliases.empty()) {
            if (emptySerial) return invalid("serial", "重复的空串口占位");
            emptySerial = true;
        }
        if (!unique(port.terminal)) return invalid(port.terminal, "端子重复或无效");
        if (!port.candidate.empty())
            if (auto check = addPort(port.candidate); !check) return check;
        for (const auto& alias : port.aliases)
            if (auto check = addPort(alias); !check) return check;
        if (onboard485(profile.board, port) && port.rs485.direction != Rs485Mode::HardwareAuto)
            return invalid(port.terminal, "板载六路 RS485 仅支持硬件自换向");
        if (auto check = validateDirection(port, strict); !check) return check;
    }
    for (const auto& port : profile.can) {
        const auto& bus = port.settings;
        if (port.terminal.empty() && port.candidate.empty()) {
            if (emptyCan) return invalid("can", "重复的空总线占位");
            emptyCan = true;
        }
        if (!unique(port.terminal) || (!port.candidate.empty() &&
            (!token(port.candidate) || !ports.insert(port.candidate).second ||
             contains(profile.network.wiredCandidates, port.candidate))))
            return invalid(port.terminal, "CAN 端子或接口重复或无效");
        if (!strict && (bus.fdEnabled || bus.manageInterface || bus.startupWrites))
            return invalid(port.terminal, "草稿不能启用总线");
        if ((strict || bus.fdEnabled || bus.manageInterface || bus.startupWrites) &&
            (!port.verified || port.candidate.empty() || port.terminal.empty() || !bus.bitrate))
            return missing(port.terminal);
        if (bus.bitrate > 1000000 || bus.dataBitrate > 8000000 ||
            (bus.fdEnabled ? !port.fdVerified || bus.dataBitrate < bus.bitrate : bus.dataBitrate != 0))
            return invalid(port.terminal, "CAN 速率或 FD 验证不符");
    }
    std::set<std::pair<std::string, unsigned>> lines, keys;
    for (const auto& entry : profile.reservedGpio)
        if (!token(entry.first) || entry.second > 65535) return invalid(entry.first, "保留线无效");
    for (const auto& line : profile.digital) {
        const auto& name = line.terminal;
        const bool output = name.compare(0, 2, "DO") == 0;
        if (name.empty() || !unique(name) || (!name.empty() && !output && name.compare(0, 2, "DI") != 0))
            return invalid(name, "数字端子类型无效或重复");
        if (auto pin = checkPin(profile, line); !pin) return pin;
        if (line.writable && (!output || !strict)) return invalid(name, "输入或草稿不可写");
        if (line.expander != Expander::Unspecified && line.backend != DigitalBackend::Pca9555)
            return invalid(name, "扩展芯片型号与后端不符");
        if (strict && (!line.verified || line.backend == DigitalBackend::Unknown)) return missing(name);
        if (output && strict && (!line.activeHigh || !line.safeValue || line.feedback.empty()))
            return missing(name);
        if (!line.feedback.empty() && line.feedback != "none" && line.feedback != "driver" &&
            line.feedback != "external") return invalid(name, "反馈类型无效");
        if (line.backend == DigitalBackend::InputKeys) {
            if (output || line.offset || !line.chipLabel.empty()) return invalid(name, "按键只允许输入");
            if (!line.deviceName.empty() && !token(line.deviceName)) return invalid(name, "按键设备名无效");
            if (line.code && (*line.code > 65535 || !keys.emplace(line.deviceName, *line.code).second))
                return invalid(name, "按键重复或超范围");
            if (strict && (!line.code || line.deviceName.empty() || !line.kernelInverted)) return missing(name);
        } else {
            if (line.code || !line.pin.empty() || !line.deviceName.empty() || (!line.chipLabel.empty() && !token(line.chipLabel)))
                return invalid(name, "芯片线定位无效");
            if (strict && (line.chipLabel.empty() || !line.offset || !line.activeHigh)) return missing(name);
            if (line.offset) {
                const auto offset = *line.offset;
                if (offset > 65535 || (line.backend == DigitalBackend::Pca9555 && offset >= 16) ||
                    !lines.emplace(line.chipLabel, offset).second)
                    return invalid(name, "芯片线重复或越界");
            }
        }
    }
    if (auto check = validateNetwork(profile.network, strict); !check) return check;
    for (const auto& name : profile.rtcCandidates)
        if (!token(name)) return invalid(name, "RTC 候选无效");
    for (const auto& name : profile.watchdogCandidates)
        if (!token(name)) return invalid(name, "看门狗候选无效");
    for (const auto& name : {profile.clockOwner, profile.watchdogOwner, profile.connector, profile.touch, profile.backlight, profile.displayOwner})
        if (!name.empty() && !token(name)) return invalid(name, "所有者或显示资源无效");
    if (!profile.rtc.empty() && !contains(profile.rtcCandidates, profile.rtc)) return invalid(profile.rtc, "RTC 不在候选列表");
    if (strict && (!profile.clockVerified || profile.rtc.empty() || profile.clockOwner.empty())) return missing("clock");
    if (strict && (!profile.watchdogVerified || profile.watchdogCandidates.empty() ||
        (profile.watchdogOwner != "init" && profile.watchdogOwner != "vendor" && profile.watchdogOwner != "gateway")))
        return missing("watchdog");
    if (strict && (!profile.connector.empty() || !profile.touch.empty() || !profile.backlight.empty() || !profile.displayOwner.empty()) &&
        (!profile.displayVerified || profile.connector.empty() || profile.touch.empty() || profile.backlight.empty() || profile.displayOwner.empty()))
        return missing("display");
    return {};
}
}
