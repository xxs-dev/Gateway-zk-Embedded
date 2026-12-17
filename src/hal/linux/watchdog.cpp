#include "edge_gateway/hal/linux/watchdog.hpp"
#include "device.hpp"
#include <algorithm>
#include <cstdio>
#include <linux/watchdog.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;
struct Timer final : DeviceHandle {
    using DeviceHandle::DeviceHandle;
    const pid_t process = getpid();
    bool acquired = false, magic = false, identified = false;
    WatchdogState state = WatchdogState::Closed;
    int seconds = 0;

    template<class Check>
    bool start(const WatchdogSettings& settings, const DeviceOps& ops, Check current) {
        if (!device) {
            File pin(ops.locate(settings.path, resource.physicalKeys));
            if (!pin || !current()) return false;
            device = File(ops.openLocated(pin.number, O_WRONLY | O_CLOEXEC));
            if (!device) return false;
            state = WatchdogState::PossiblyActive;
            identified = ops.verifyLocated(pin.number, device.number, resource.physicalKeys);
            if (!identified)
                std::fprintf(stderr, "看门狗 %s 实开后身份不明，已隔离，需要监护\n", resource.terminal.c_str());
        }
        // 身份不明的句柄只能留待监护处置，不重开、不再发命令。
        if (!identified || !current()) return false;
        if (state == WatchdogState::Fed || state == WatchdogState::Verified) return true;
        // 查询失败保留已打开的句柄，下一次持证调用可在原句柄重核。
        magic = false;
        watchdog_info info{};
        if (ops.control(device.number, WDIOC_GETSUPPORT, &info)) return false;
        magic = !settings.nowayout && settings.allowMagicClose && (info.options & WDIOF_MAGICCLOSE);
        if (!current() || ops.control(device.number, WDIOC_GETTIMEOUT, &seconds) ||
            seconds < settings.minimum || seconds > settings.maximum) return false;
        if (settings.requested && *settings.requested != seconds) {
            int target = *settings.requested;
            if (!(info.options & WDIOF_SETTIMEOUT) || !current() ||
                ops.control(device.number, WDIOC_SETTIMEOUT, &target) ||
                target != *settings.requested || !current() || ops.control(device.number, WDIOC_GETTIMEOUT, &seconds) ||
                seconds != *settings.requested) return false;
        }
        state = WatchdogState::Verified;
        return true;
    }

    ~Timer() override {
        if (!device || process != getpid()) return;
        const bool disarmed = identified && magic && ::write(device.number, "V", 1) == 1;
        const int closed = ::close(std::exchange(device.number, -1));
        if (!disarmed || closed)
            std::fprintf(stderr, "看门狗 %s 关闭后可能仍在计时\n", resource.terminal.c_str());
    }
};
}

Result<OwnerPolicy> LinuxWatchdogBackend::owner(WatchdogId id) const {
    return id == settings_.id ? settings_.policy : OwnerPolicy::Unknown;
}

Result<Resource> LinuxWatchdogBackend::inspect(const Profile& profile, const std::string& name) const {
    const auto& config = settings_;
    if (!ops_ || config.policy != OwnerPolicy::Gateway || profile.watchdogOwner != "gateway" ||
        !profile.watchdogVerified || name != "watchdog." + config.id || config.id.empty() ||
        std::find(profile.watchdogCandidates.begin(), profile.watchdogCandidates.end(), config.id) ==
            profile.watchdogCandidates.end() ||
        (config.path != "/dev/watchdog" && !numberedDevice(config.path, "/dev/watchdog")) ||
        config.minimum <= 0 || config.maximum < config.minimum ||
        (config.requested && (*config.requested < config.minimum || *config.requested > config.maximum)))
        return Error{ErrorCode::PermissionDenied, name, "未获硬狗独占授权或超时范围不符"};
    auto keys = manager().resolve(config.id);
    if (!keys) return keys.error();
    return describe(name, BackendKind::Watchdog, keys.value(), config.id);
}

Result<std::unique_ptr<HeldResource>> LinuxWatchdogBackend::reserve(const Resource& resource, Generation) {
    if (settings_.policy != OwnerPolicy::Gateway || resource.terminal != "watchdog." + settings_.id)
        return Error{ErrorCode::PermissionDenied, resource.terminal, "禁止接管硬狗"};
    return std::unique_ptr<HeldResource>(new Timer(resource));
}

Result<void> LinuxWatchdogBackend::acquire(Lease& lease, OwnerPolicy policy) {
    if (policy != OwnerPolicy::Gateway || settings_.policy != policy)
        return Error{ErrorCode::PermissionDenied, settings_.id, "禁止接管其他所有者的硬狗"};
    return access(lease, [](HeldResource& held) -> Result<void> {
        static_cast<Timer&>(held).acquired = true;
        return {};
    });
}

Result<void> LinuxWatchdogBackend::feed(Lease& lease, const WritePermit& permit) {
    return change(lease, permit, Action::FeedWatchdog, [&](HeldResource& held) -> Result<void> {
        auto& timer = static_cast<Timer&>(held);
        if (!timer.acquired || settings_.policy != OwnerPolicy::Gateway)
            return Error{ErrorCode::PermissionDenied, settings_.id, "尚未接管硬狗"};
        int ignored = 0;
        const Error monitor{ErrorCode::ReadbackFailed, settings_.id, "硬狗可能已启动，需要继续监护"};
        if (!timer.start(settings_, *ops_, [&] { return current(held); }) || !current(held)) {
            if (timer.device && !timer.identified)
                return Error{ErrorCode::ReadbackFailed, settings_.id, "硬狗实开后身份不明，已隔离，需要监护"};
            return timer.device ? monitor : timer.failure();
        }
        if (ops_->control(timer.device.number, WDIOC_KEEPALIVE, &ignored)) {
            timer.state = WatchdogState::PossiblyActive;
            return monitor;
        }
        timer.state = WatchdogState::Fed;
        return {};
    });
}

Result<WatchdogState> LinuxWatchdogBackend::status(Lease& lease) const {
    WatchdogState state{};
    auto result = access(lease, [&](HeldResource& held) -> Result<void> {
        state = static_cast<Timer&>(held).state;
        return {};
    });
    if (!result) return result.error();
    return state;
}

Result<int> LinuxWatchdogBackend::timeout(Lease& lease) const {
    int seconds = 0;
    auto result = access(lease, [&](HeldResource& held) -> Result<void> {
        auto& timer = static_cast<Timer&>(held);
        if (timer.state != WatchdogState::Verified && timer.state != WatchdogState::Fed) return timer.failure();
        seconds = timer.seconds;
        return {};
    });
    if (!result) return result.error();
    return seconds;
}

}
