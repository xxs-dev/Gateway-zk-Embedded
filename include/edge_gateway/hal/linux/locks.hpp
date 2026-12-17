#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

// 锁目录由服务管理器保护。持锁进程若要派生常驻子进程，子进程应立即执行新程序或关闭继承的句柄。
class LinuxFlockLocks final : public ExclusiveLocks {
    std::string root_ = "/run/gateway-station";
    bool fixture_ = false;
public:
    LinuxFlockLocks() = default;
    // 生产目录由服务管理器预建，仅离线测试允许替换根目录。
    static LinuxFlockLocks forTesting(std::string temporaryDirectory);
    Result<Lock> tryAcquire(const Keys&, Generation) override;
};

}
