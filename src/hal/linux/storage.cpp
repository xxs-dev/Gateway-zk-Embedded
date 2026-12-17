#include "edge_gateway/hal/linux/storage.hpp"
#include "file.hpp"

#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;
constexpr auto wrong = ErrorCode::WrongVolume;

struct Directory final : DirectoryHandle {
    File file;
    explicit Directory(File value) : file(std::move(value)) {}
};

std::string purpose(DataKind kind) {
    switch (kind) {
    case DataKind::History: return "history";
    case DataKind::Alarm: return "alarm";
    case DataKind::Soe: return "soe";
    case DataKind::Control: return "control";
    case DataKind::Telemetry: return "telemetry";
    case DataKind::Staging: return "staging";
    case DataKind::Backup: return "backup";
    default: return {};
    }
}

std::string escaped(const std::string& value) {
    std::string result;
    for (char ch : value) {
        switch (ch) {
        case ' ': result += "\\040"; break;
        case '\t': result += "\\011"; break;
        case '\n': result += "\\012"; break;
        case '\\': result += "\\134"; break;
        default: result += ch;
        }
    }
    return result;
}

std::string mountId(int descriptor) {
    std::ifstream info("/proc/self/fdinfo/" + std::to_string(descriptor));
    for (std::string key, value; info >> key >> value;)
        if (key == "mnt_id:") return value;
    return {};
}

bool writable(const std::string& options) {
    const auto list = "," + options + ",";
    return list.find(",rw,") != std::string::npos && list.find(",ro,") == std::string::npos;
}

Result<std::string> filesystem(int descriptor, const std::string& point, const std::string& source,
                               const std::string& table) {
    const Error rejected{wrong, point, "挂载点、卷来源或文件系统不符"};
    const auto expected = mountId(descriptor);
    if (expected.empty() || source.empty()) return rejected;
    std::ifstream mounts(table);
    for (std::string line; std::getline(mounts, line);) {
        std::istringstream fields(line);
        std::string id, parent, device, root, path, options, separator, type, origin, super;
        if (!(fields >> id >> parent >> device >> root >> path >> options) || id != expected) continue;
        while (fields >> separator && separator != "-") {}
        if (!(fields >> type >> origin >> super) || path != escaped(point) || origin != escaped(source) ||
            (type != "ext4" && type != "xfs" && type != "btrfs")) return rejected;
        struct stat info{};
        if (fstat(descriptor, &info) || device != std::to_string(major(info.st_dev)) + ":" +
            std::to_string(minor(info.st_dev))) return rejected;
        struct statvfs space{};
        if (fstatvfs(descriptor, &space) || (space.f_flag & ST_RDONLY) || !writable(options) || !writable(super))
            return Error{ErrorCode::PermissionDenied, point, "数据卷只读或状态未知"};
        return type;
    }
    return rejected;
}

// 用实例目录里所有普通文件的逻辑长度核额度。拒绝跨挂载、符号链接和无法计量的文件。
bool measure(int directory, const std::string& mount, unsigned depth, std::uint64_t& used) {
    if (depth > 32) return false;
    File copy(openat(directory, ".", directoryFlags));
    if (!copy) return false;
    auto stream = fdopendir(copy.number);
    if (!stream) return false;
    copy.number = -1;
    struct Close {
        DIR* stream;
        ~Close() { closedir(stream); }
    } closeStream{stream};
    for (;;) {
        errno = 0;
        auto entry = readdir(stream);
        if (!entry) return !errno;
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        File item(openat(directory, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        struct stat info{};
        if (!item || fstat(item.number, &info) || mountId(item.number) != mount) return false;
        if (S_ISDIR(info.st_mode)) {
            if (!measure(item.number, mount, depth + 1, used)) return false;
        } else {
            if (!S_ISREG(info.st_mode) || info.st_size < 0 || std::uint64_t(info.st_size) > UINT64_MAX - used)
                return false;
            used += info.st_size;
        }
    }
}
}

Result<VerifiedPath> LinuxStorageBackend::resolve(DataKind kind, InstanceId instance) const {
    auto group = purpose(kind);
    if (group.empty() || !component(instance) || mount_.empty() || mount_.front() != '/' ||
        mount_.find('\0') != std::string::npos)
        return Error{wrong, mount_, "无效挂载点、用途或实例"};
    File root(open(mount_.c_str(), directoryFlags));
    if (!root) return Error{wrong, mount_, "无法打开数据卷"};
    auto type = filesystem(root.number, mount_, source_, mountInfo_);
    if (!type) return type.error();
    File parent(openat(root.number, group.c_str(), directoryFlags));
    File directory(openat(parent.number, instance.c_str(), directoryFlags));
    if (!parent || !directory || mountId(root.number) != mountId(parent.number) ||
        mountId(root.number) != mountId(directory.number))
        return Error{wrong, instance, "实例目录缺失或跨卷"};
    if (faccessat(directory.number, ".", W_OK | X_OK, AT_EACCESS))
        return Error{ErrorCode::PermissionDenied, instance, "实例目录不可写"};
    return VerifiedPath{std::make_shared<Directory>(std::move(directory)), source_, type.value(), kind, instance, true};
}

Result<int> LinuxStorageBackend::checkedDirectory(const VerifiedPath& path) const {
    if (auto result = verifyPath(path, source_); !result) return result.error();
    auto current = resolve(path.kind, path.instance);
    if (!current) return current.error();
    auto held = dynamic_cast<const Directory*>(path.directory.get());
    auto live = static_cast<const Directory*>(current.value().directory.get());
    struct stat original{}, actual{};
    if (!held || path.filesystem != current.value().filesystem || fstat(held->file.number, &original) ||
        fstat(live->file.number, &actual) || original.st_dev != actual.st_dev || original.st_ino != actual.st_ino ||
        mountId(held->file.number) != mountId(live->file.number))
        return Error{wrong, path.instance, "目录句柄已失效"};
    return held->file.number;
}

Result<SpaceReport> LinuxStorageBackend::check(const StoragePlan& plan) const {
    auto directory = checkedDirectory(plan.target);
    if (!directory) return directory.error();
    struct statvfs space{};
    SpaceReport report;
    if (!measure(directory.value(), mountId(directory.value()), 0, report.used) ||
        fstatvfs(directory.value(), &space) || !space.f_frsize || space.f_bavail > UINT64_MAX / space.f_frsize)
        return Error{ErrorCode::ReadbackFailed, plan.target.instance, "无法核算卷空间或实例用量"};
    report.freeBytes = space.f_bavail * space.f_frsize;
    report.freeInodes = space.f_favail;
    return checkSpace(plan, source_, report);
}

Result<void> LinuxStorageBackend::sync(const VerifiedPath& path) {
    auto directory = checkedDirectory(path);
    if (!directory) return directory.error();
    if (fsync(directory.value())) return Error{ErrorCode::ReadbackFailed, path.instance, "目录同步失败"};
    return {};
}

Result<void> LinuxStorageBackend::syncFile(const VerifiedPath& path, const std::string& name) const {
    auto directory = checkedDirectory(path);
    if (!directory) return directory.error();
    if (!component(name)) return Error{wrong, name, "无效文件名"};
    File file(openat(directory.value(), name.c_str(), fileFlags | O_RDONLY));
    if (!file || !file.regular() || mountId(file.number) != mountId(directory.value()))
        return Error{wrong, name, "文件类型或挂载点不符"};
    if (fsync(file.number) || fsync(directory.value()))
        return Error{ErrorCode::ReadbackFailed, name, "文件或目录同步失败"};
    return {};
}
}
