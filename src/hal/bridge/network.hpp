#pragma once

#include "edge_gateway/hal/linux/hardware.hpp"
#include <cerrno>
#include <net/if.h>

namespace edge_gateway::hal::bridge {

// 装配时再次核对物理位置。只有完整扫描才能证明缺少设备，不能用空集合代替读错。
inline Result<Keys> resolveNetwork(const LinuxHardwareProbe& probe, const std::string& name,
                                   const std::string* approvedModem,
                                   unsigned (*indexOf)(const char*) = if_nametoindex) {
    auto index = [&]() -> Result<unsigned> {
        if (approvedModem) return 0u;
        errno = 0;
        auto value = indexOf(name.c_str());
        if (!value && errno != ENODEV && errno != ENXIO)
            return Error{ErrorCode::ReadbackFailed, name, "暂时无法读取接口编号"};
        return value;
    };
    auto before = index();
    if (!before) return before.error();
    auto live = probe.scan();
    if (!live) return live.error();
    auto after = index();
    if (!after) return after.error();
    auto found = live.value().network.find(name);
    if (before.value() != after.value() ||
        (!approvedModem && !before.value() && found != live.value().network.end()))
        return Error{ErrorCode::ReadbackFailed, name, "采集期间接口编号发生变化"};
    if (found == live.value().network.end())
        return Error{ErrorCode::MissingCapability, name, "未找到所需物理接口"};
    const auto& physical = found->second.physical;
    if (approvedModem && physical != *approvedModem)
        return Error{ErrorCode::WrongBoard, name, "蜂窝接口与装机位置不符"};
    Keys keys{"net:" + physical};
    if (!approvedModem) keys.insert("ifindex:" + std::to_string(before.value()));
    return keys;
}

}
