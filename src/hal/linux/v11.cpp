#include "edge_gateway/hal/linux/hardware.hpp"

#include "edge_gateway/hal/linux/storage.hpp"
#include <algorithm>

namespace edge_gateway::hal {

struct stat v11PartitionNode(const std::string& path) {
    struct stat node{};
    if (lstat(path.c_str(), &node)) return {};
    return node;
}

V11Root inspectV11Root(const struct stat& node, const std::string& point, const std::string& table) {
    struct stat root{};
    // 来源字符串本身不能证明设备身份。拒绝软链、普通文件和其他分区。
    if (!S_ISBLK(node.st_mode) || stat(point.c_str(), &root) || node.st_rdev != root.st_dev)
        return {false, {}, Error{ErrorCode::WrongVolume, point, "TF 分区节点或设备号不符"}};
    auto volume = LinuxStorageBackend(point, V11Root::partition, table).inspectVolume();
    if (volume || volume.error().code != ErrorCode::WrongVolume)
        return {true, V11Root::partition, std::move(volume)};
    // 自建内核的挂载表可用 /dev/root 表示同一个块设备。
    return {true, "/dev/root", LinuxStorageBackend(point, "/dev/root", table).inspectVolume()};
}

const char* ClassDirectory::status() const {
    switch (state) {
    case State::Missing: return "missing";
    case State::Empty: return "empty";
    case State::Present: return "present";
    default: return "error";
    }
}

Keys v11Mismatches(const Profile& profile, const LinuxTopology& live, const V11Nodes& nodes) {
    Keys errors;
    auto check = [&](bool matches, const std::string& item) {
        if (!matches) errors.insert(item);
    };
    auto equals = [](const auto& table, const auto& name, const auto& value) {
        const auto found = table.find(name);
        return found != table.end() && found->second == value;
    };
    check(!profile.commissioned && profile.board.vendor == "Tronlong" &&
          profile.board.carrierRevision == "V1.1" && validate(profile, ValidationMode::Draft), "draft");
    check(profile.modelHint == live.board.model, "model");
    check(profile.compatible == live.board.compatible, "compatible");
    check(live.factCount == 25 && profile.topology == live.board.topology && !profile.topology.empty(), "topology");

    // 摘要对设备重命名不敏感，还要核对端子对应的候选和被保留的串口。
    const std::map<std::string, std::string> ports{
        {"RS485_1", "/dev/ttyAS16"}, {"RS485_2", "/dev/ttyAS7"}, {"RS485_3", "/dev/ttyAS3"},
        {"RS485_4", "/dev/ttyAS8"}, {"RS485_5", "/dev/ttyAS2"}, {"RS485_6", "/dev/ttyAS11"}};
    check(profile.serial.size() == ports.size() &&
          profile.reservedSerial == Keys{"/dev/ttyAS0", "/dev/ttyAS1", "/dev/ttyAS15"}, "serial");
    for (const auto& name : profile.reservedSerial)
        check(name.size() > 5 && live.serial.count(name.substr(5)), name);
    for (const auto& port : profile.serial)
        check(equals(ports, port.terminal, port.candidate) && port.mode == "rs485" && port.aliases.empty() &&
              !port.verified && !port.enabled && live.serial.count(port.candidate.substr(5)), port.terminal);

    check(profile.network.wiredCandidates.size() == 2 && profile.network.modem.empty() &&
          profile.network.atPort.empty() && !profile.network.verified, "network");
    for (const auto& name : {"eth0", "eth1"})
        check(std::count(profile.network.wiredCandidates.begin(), profile.network.wiredCandidates.end(), name) == 1 &&
              live.network.count(name) && equals(nodes.networkTypes, name, "1"), name);
    check(profile.can.size() == 1 && profile.can.front().candidate == "can0" &&
          profile.can.front().terminal == "CAN0_H-L" && !profile.can.front().verified &&
          !profile.can.front().fdVerified && live.network.count("can0") && equals(nodes.networkTypes, "can0", "280"), "can");

    check(profile.digital.size() == 8, "digital");
    for (const auto& line : profile.digital) {
        bool matched = false;
        if (line.backend == DigitalBackend::InputKeys && line.code && line.deviceName == "din-keys") {
            matched = equals(nodes.keyCodes, line.terminal, *line.code) &&
                std::count_if(live.inputs.begin(), live.inputs.end(), [&](const auto& input) {
                    return input.second.deviceName == line.deviceName && input.second.owner == InputOwner::InputDriver;
                }) == 1;
        } else if (line.backend == DigitalBackend::Pca9555 && line.offset) {
            for (const auto& chip : live.gpio)
                if (chip.second.label == line.chipLabel && chip.second.driver == "pca953x" &&
                    *line.offset < chip.second.lines) matched = true;
        }
        check(matched && !line.writable && !line.verified, line.terminal);
    }
    check(profile.rtcCandidates == std::vector<std::string>{"rtc0", "rtc1"} &&
          equals(nodes.rtc, "rtc0", "sunxi-rtc 7090000.rtc") && equals(nodes.rtc, "rtc1", "rtc-pcf8563 6-0051"), "rtc");
    check(profile.watchdogCandidates == std::vector<std::string>{"sunxi-wdt"} &&
          nodes.watchdog.size() == 1 && nodes.watchdog.begin()->second == "sunxi-wdt", "watchdog");
    check(nodes.drmDirectory.state != ClassDirectory::State::Error, "drmDirectory");
    check(nodes.backlightDirectory.state != ClassDirectory::State::Error, "backlightDirectory");
    check(profile.connector.empty() && profile.touch.empty() && profile.backlight.empty() &&
          nodes.displays.empty() && nodes.backlights.empty(), "display");
    check(nodes.leds == Keys{"LED_1", "LED_2", "LED_3", "LED_4"}, "leds");
    for (const auto& item : std::map<std::string, std::string>{
            {"3-0040", "htu21"}, {"4-0021", "pca953x"}, {"6-0050", "at24"}, {"6-0051", "rtc-pcf8563"}})
        check(equals(nodes.i2c, item.first, item.second), item.first);
    return errors;
}
}
