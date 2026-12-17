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
struct LinuxTopology {
    BoardEvidence board;
    std::map<std::string, Keys> serial;
    std::map<std::string, NetworkEvidence> network;
    std::map<std::string, GpioEvidence> gpio;
    std::map<std::string, InputEvidence> inputs;
};

class LinuxHardwareProbe final : public Identity {
    LinuxProbeRoots roots_;
public:
    explicit LinuxHardwareProbe(LinuxProbeRoots roots = {}) : roots_(std::move(roots)) {}
    Result<Keys> serialKeys(const std::string& path) const;
    Result<LinuxTopology> scan() const;
    Result<BoardEvidence> inspect() const override;
};

}
