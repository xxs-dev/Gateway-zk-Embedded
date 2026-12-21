#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include <cstdio>
#include <cstdlib>
#include <sysexits.h>

namespace edge_gateway::hal::bridge {

// 只在驱动入口统一处理。异常原文可能包含配置值、设备路径或现场标识，不能直接写入日志。
template<class Run>
int driverMain(Run run) noexcept try {
    return run();
} catch (const BridgeError& error) {
    if (error.kind == BridgeErrorKind::TransientFailure) {
        std::fputs("HAL 暂时无法启动，请检查资源占用和设备状态后重试。\n", stderr);
        return EXIT_FAILURE;
    }
    std::fputs("HAL 拒绝启动，请检查运行开关、binding.conf、装机授权和端子配置。\n", stderr);
    return EX_CONFIG;
} catch (const std::exception&) {
    std::fputs("驱动运行失败，请检查应用配置和系统资源。\n", stderr);
    return EXIT_FAILURE;
}

}
