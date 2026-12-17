#pragma once

#include "edge_gateway/hal/board.hpp"

namespace edge_gateway::hal {

struct LinuxProbeRoots {
    // 默认的 / 表示使用本机 /sys、/dev、/proc。注入时分别指向对应的挂载点。
    std::string sysfsRoot = "/", devRoot = "/", procRoot = "/";
    // 仅供离线夹具模拟字符设备，键为解析别名后的设备文件名。
    std::map<std::string, std::pair<unsigned, unsigned>> simulatedDevices;
};

struct NetworkEvidence {
    std::string physical, devicePath;
    std::optional<bool> carrier;
};
struct GpioEvidence {
    std::string label, driver;
    unsigned lines = 0;
};
struct LinuxInputEvidence {
    std::string deviceName, driver;
    InputOwner owner = InputOwner::Unknown;
};

// 由受保护的装机记录提供，必须独立于 EEPROM 内容。总线路径相对 sysfs 根目录。
struct ApprovedEeprom {
    std::string device, busPath, model;
    std::uint64_t capacity = 0;
    BoardId board;
};

struct LinuxTopology {
    std::optional<BoardId> eepromCandidate;
    BoardEvidence board;
    std::map<std::string, Keys> serial;
    std::map<std::string, NetworkEvidence> network;
    std::map<std::string, GpioEvidence> gpio;
    std::map<std::string, LinuxInputEvidence> inputs;
};

class LinuxHardwareProbe final : public Identity {
    LinuxProbeRoots roots_;
    std::optional<ApprovedEeprom> approved_;
    Keys serialTargets_;
public:
    // 外接串口、别名及调制解调器的 AT 口由受信清单给出绝对设备路径。
    explicit LinuxHardwareProbe(LinuxProbeRoots roots = {}, std::optional<ApprovedEeprom> approved = {},
                                Keys serialTargets = {})
        : roots_(std::move(roots)), approved_(std::move(approved)), serialTargets_(std::move(serialTargets)) {}
    Result<Keys> serialKeys(const std::string& path) const;
    Result<LinuxTopology> scan() const;
    Result<BoardEvidence> inspect() const override;
};

}
