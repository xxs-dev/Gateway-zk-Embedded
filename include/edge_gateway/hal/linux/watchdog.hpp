#pragma once

#include "edge_gateway/hal/linux/device.hpp"
#include "edge_gateway/hal/watchdog.hpp"

namespace edge_gateway::hal {

// 打开后即可能计时。只有最近一次喂狗成功才能报告正常监护。
enum class WatchdogState { Closed, PossiblyActive, Verified, Fed };

struct WatchdogSettings {
    WatchdogId id;
    std::string path;
    OwnerPolicy policy = OwnerPolicy::Unknown;
    int minimum = 0, maximum = 0;
    std::optional<int> requested;
    bool nowayout = true, allowMagicClose = false;
};

class LinuxWatchdogBackend final : public ResourceBackend, public Watchdog {
    const WatchdogSettings settings_;
    std::shared_ptr<DeviceOps> ops_;
public:
    LinuxWatchdogBackend(std::shared_ptr<ResourceManager> manager, std::shared_ptr<const LiveState> state,
                         WatchdogSettings settings, std::shared_ptr<DeviceOps> ops = std::make_shared<DeviceOps>())
        : ResourceBackend(manager, state), settings_(std::move(settings)), ops_(std::move(ops)) {}
    Result<Resource> inspect(const Profile&, const std::string&) const override;
    Result<std::unique_ptr<HeldResource>> reserve(const Resource&, Generation) override;
    Result<OwnerPolicy> owner(WatchdogId) const override;
    // 这里只登记接管意向。首次持证喂狗才允许打开设备，避免预检激活硬狗。
    Result<void> acquire(Lease&, OwnerPolicy) override;
    Result<void> feed(Lease&, const WritePermit&) override;
    Result<WatchdogState> status(Lease&) const;
    Result<int> timeout(Lease&) const;
};

}
