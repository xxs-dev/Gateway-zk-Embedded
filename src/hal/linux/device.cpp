#include "device.hpp"

#include <algorithm>
#include <climits>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>

namespace edge_gateway::hal {
namespace linux_detail {
bool matches(int descriptor, const Keys& keys) {
    struct stat info{};
    if (fstat(descriptor, &info) || !S_ISCHR(info.st_mode)) return false;
    const auto key = "dev:" + std::to_string(major(info.st_rdev)) + ":" + std::to_string(minor(info.st_rdev));
    return keys.count(key) && std::count_if(keys.begin(), keys.end(), [](const std::string& item) {
        return item.compare(0, 4, "dev:") == 0;
    }) == 1;
}

bool numberedDevice(const std::string& name, const std::string& prefix) {
    return name.size() > prefix.size() && !name.compare(0, prefix.size(), prefix) &&
           name.find_first_not_of("0123456789", prefix.size()) == std::string::npos;
}

Result<void> waitReady(int descriptor, short events, Deadline deadline) {
    using namespace std::chrono;
    for (;;) {
        const auto now = steady_clock::now();
        if (now >= deadline) return Error{ErrorCode::Timeout, "poll", "操作已到截止时间"};
        const auto remaining = ceil<milliseconds>(deadline - now);
        pollfd item{descriptor, events, 0};
        const int result = poll(&item, 1, static_cast<int>(std::min<long long>(INT_MAX, remaining.count())));
        if (!result || (result < 0 && errno == EINTR)) continue;
        if (result < 0 || !(item.revents & events))
            return Error{ErrorCode::ReadbackFailed, "poll", "设备异常或已断开"};
        if (steady_clock::now() < deadline) return {};
    }
}

// 只允许 class 的最后一级链接，目标必须是受信装机表给出的设备目录。
File classDirectory(const std::string& root, const std::string& category,
                    const std::string& node, const std::string& parent) {
    if (!component(node) || !component(category) || parent.compare(0, 8, "devices/") ||
        !safePath("/" + parent)) return File();
    const bool fixture = root != "/sys";
    auto entries = directoryAt(root + "/class/" + category, fixture);
    auto expected = directoryAt(root + "/" + parent + "/" + node, fixture);
    if (!entries || !expected) return File();
    File visible(openat(entries.number, node.c_str(), directoryFlags & ~O_NOFOLLOW));
    if (!sameFile(visible.number, expected.number)) return File();
    return expected;
}

File attributeFileAt(const File& directory, const std::string& name, int flags) {
    if (!directory || !component(name)) return File();
    File pinned(openat(directory.number, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (!pinned.regular() || !trusted(pinned.number)) return File();
    File file(open(("/proc/self/fd/" + std::to_string(pinned.number)).c_str(), flags | O_CLOEXEC | O_NONBLOCK));
    File current(openat(directory.number, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    if (!sameFile(pinned.number, file.number) || !sameFile(pinned.number, current.number)) return File();
    return file;
}

std::string attributeText(const File& directory, const std::string& name) {
    auto file = attributeFileAt(directory, name, O_RDONLY);
    std::string value;
    if (!file || !readAll(file.number, value, 4096)) return {};
    if (!value.empty() && value.back() == '\n') value.pop_back();
    return value;
}
}

int DeviceOps::openDevice(const std::string& path, int flags, const Keys& expected) const {
    linux_detail::File pin(locate(path, expected));
    return pin ? openLocated(pin.number, flags, expected) : -1;
}

int DeviceOps::locate(const std::string& path, const Keys& expected) const {
    using namespace linux_detail;
    if (!safePath(path)) return -1;
    File pin(open(path.c_str(), O_PATH | O_CLOEXEC));
    if (!pin || !matches(pin.number, expected)) return -1;
    return std::exchange(pin.number, -1);
}

int DeviceOps::openLocated(int pin, int flags, const Keys& expected) const {
    using namespace linux_detail;
    File device(open(("/proc/self/fd/" + std::to_string(pin)).c_str(), flags | O_CLOEXEC));
    if (!device || !sameFile(pin, device.number) || !matches(device.number, expected)) return -1;
    return std::exchange(device.number, -1);
}

int DeviceOps::control(int descriptor, unsigned long request, void* argument) const {
    return ioctl(descriptor, request, argument);
}

bool LinuxPeripheral::attached(const std::string& name, std::weak_ptr<Ownership> owner) {
    std::lock_guard guard(mutex_);
    auto& slot = active_[name];
    if (!slot.expired()) return false;
    slot = std::move(owner);
    return true;
}

Result<void> LinuxPeripheral::query(const std::string& name, const Operation& operation) const {
    std::weak_ptr<Ownership> active;
    {
        std::lock_guard guard(mutex_);
        const auto item = active_.find(name);
        if (item != active_.end()) active = item->second;
    }
    return access(active, operation);
}
}
