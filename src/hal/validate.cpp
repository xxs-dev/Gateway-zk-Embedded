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
    if (path.compare(0, 8, "/dev/tty") != 0) return false;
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

bool reserved(const Profile& p, const std::string& label, unsigned offset) {
    if (p.reservedGpio.count({label, offset})) return true;
    // 不能靠删除草稿里的保留表，把蜂窝控制、指示灯或网口复位脚交给业务。
    if (label == "4-0021" && (offset == 13 || offset == 14)) return true;
    if (p.board.vendor == "Zhongke") return label == "PA" && (offset == 3 || offset == 4);
    return (label == "PJ" && (offset == 10 || offset == 26)) ||
           (label == "PA" && (offset == 2 || offset == 7 || offset == 8 || offset == 9));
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
    if (!network.modem.empty() && !token(network.modem)) return invalid("modem", "非法蜂窝网口");
    if ((!network.atPort.empty() && network.modem.empty()) ||
        (strict && !network.modem.empty() && network.atPort.empty())) return missing("modem");
    return {};
}
}

Result<void> validate(const Profile& p, ValidationMode mode) {
    const bool strict = p.commissioned || mode == ValidationMode::Commissioned;
    if (p.schemaVersion != 1 || !token(p.profileId) || !token(p.board.vendor))
        return invalid(p.profileId, "版本或板卡标识无效");
    if (strict && (!p.commissioned || !p.board.complete() || p.sources.empty() ||
                   p.modelHint.empty() || !token(p.topology) || p.compatible.empty()))
        return missing(p.profileId);
    for (const auto& id : {p.board.product, p.board.carrierRevision, p.board.wiringRevision, p.topology})
        if (!id.empty() && !token(id)) return invalid(id, "非法板卡字段");

    std::set<std::string> terminals{"uplink", "maintenance", "cluster"};
    auto unique = [&](const std::string& terminal) {
        return terminal.empty() ? !strict : token(terminal) && terminals.insert(terminal).second;
    };
    std::set<std::string> ports;
    for (const auto& name : p.reservedSerial)
        if (!serialPath(name)) return invalid(name, "非法保留串口");
    auto addPort = [&](const std::string& name) -> Result<void> {
        if (!serialPath(name)) return invalid(name, "非法设备路径");
        if (name == "/dev/ttyAS0" || p.reservedSerial.count(name))
            return Error{ErrorCode::Reserved, name, "保留串口"};
        if (!ports.insert(name).second) return invalid(name, "重复串口或别名");
        return {};
    };
    if (!p.network.atPort.empty())
        if (auto check = addPort(p.network.atPort); !check) return check;
    for (const auto& port : p.serial) {
        if (!unique(port.terminal)) return invalid(port.terminal, "端子重复或无效");
        if (!port.candidate.empty())
            if (auto check = addPort(port.candidate); !check) return check;
        for (const auto& alias : port.aliases)
            if (auto check = addPort(alias); !check) return check;
        if (auto check = validateDirection(port, strict); !check) return check;
    }
    for (const auto& port : p.can) {
        const auto& bus = port.settings;
        if (!unique(port.terminal) || (!port.candidate.empty() &&
            (!token(port.candidate) || !ports.insert(port.candidate).second ||
             contains(p.network.wiredCandidates, port.candidate))))
            return invalid(port.terminal, "CAN 端子或接口重复或无效");
        if ((strict || bus.fdEnabled || bus.manageInterface || bus.startupWrites) &&
            (!port.verified || port.candidate.empty() || port.terminal.empty() || !bus.bitrate))
            return missing(port.terminal);
        if (bus.bitrate > 1000000 || bus.dataBitrate > 8000000 ||
            (bus.fdEnabled ? !port.fdVerified || bus.dataBitrate < bus.bitrate : bus.dataBitrate != 0))
            return invalid(port.terminal, "CAN 速率或 FD 验证不符");
    }
    std::set<std::pair<std::string, unsigned>> lines, keys;
    for (const auto& entry : p.reservedGpio)
        if (!token(entry.first) || entry.second > 65535) return invalid(entry.first, "保留线无效");
    for (const auto& line : p.digital) {
        const auto& name = line.terminal;
        const bool output = name.compare(0, 2, "DO") == 0;
        if (!unique(name) || (!name.empty() && !output && name.compare(0, 2, "DI") != 0))
            return invalid(name, "数字端子类型无效或重复");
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
            if (line.code || !line.deviceName.empty() || (!line.chipLabel.empty() && !token(line.chipLabel)))
                return invalid(name, "芯片线定位无效");
            if (strict && (line.chipLabel.empty() || !line.offset || !line.activeHigh)) return missing(name);
            if (line.offset) {
                const auto offset = *line.offset;
                if (reserved(p, line.chipLabel, offset))
                    return Error{ErrorCode::Reserved, name, "保留控制线"};
                if (offset > 65535 || (line.backend == DigitalBackend::Pca9555 && offset >= 16) ||
                    !lines.emplace(line.chipLabel, offset).second)
                    return invalid(name, "芯片线重复或越界");
            }
        }
    }
    if (auto check = validateNetwork(p.network, strict); !check) return check;
    for (const auto& name : p.rtcCandidates)
        if (!token(name)) return invalid(name, "RTC 候选无效");
    for (const auto& name : p.watchdogCandidates)
        if (!token(name)) return invalid(name, "看门狗候选无效");
    for (const auto& name : {p.clockOwner, p.watchdogOwner, p.connector, p.touch, p.backlight, p.displayOwner})
        if (!name.empty() && !token(name)) return invalid(name, "所有者或显示资源无效");
    if (!p.rtc.empty() && !contains(p.rtcCandidates, p.rtc)) return invalid(p.rtc, "RTC 不在候选列表");
    if (strict && (!p.clockVerified || p.rtc.empty() || p.clockOwner.empty())) return missing("clock");
    if (strict && (!p.watchdogVerified || p.watchdogCandidates.empty() ||
        (p.watchdogOwner != "init" && p.watchdogOwner != "vendor" && p.watchdogOwner != "gateway")))
        return missing("watchdog");
    if (strict && (!p.connector.empty() || !p.touch.empty() || !p.backlight.empty() || !p.displayOwner.empty()) &&
        (!p.displayVerified || p.connector.empty() || p.touch.empty() || p.backlight.empty() || p.displayOwner.empty()))
        return missing("display");
    return {};
}
}
