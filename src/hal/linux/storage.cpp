#include "edge_gateway/hal/linux/storage.hpp"
#include "file.hpp"

#include <charconv>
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
    const std::uint64_t mount;
    Directory(File value, std::uint64_t id) : file(std::move(value)), mount(id) {}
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

Result<std::uint64_t> mountId(int descriptor) {
    const Error failure{wrong, "fdinfo", "无法读取有效的挂载编号"};
    File info(open(("/proc/self/fdinfo/" + std::to_string(descriptor)).c_str(), O_RDONLY | O_CLOEXEC));
    std::string bytes;
    if (!info || !readAll(info.number, bytes, 16384)) return failure;
    std::istringstream lines(bytes);
    for (std::string line; std::getline(lines, line);) {
        if (line.compare(0, 7, "mnt_id:") != 0) continue;
        const auto begin = line.find_first_not_of(" \t", 7);
        if (begin == std::string::npos) break;
        std::uint64_t value{};
        auto parsed = std::from_chars(line.data() + begin, line.data() + line.size(), value);
        if (parsed.ec == std::errc{} && parsed.ptr == line.data() + line.size() && value) return value;
        break;
    }
    return failure;
}

bool onVolume(int descriptor, std::uint64_t expected) {
    auto id = mountId(descriptor);
    return id && id.value() == expected;
}

bool writable(const std::string& options) {
    const auto list = "," + options + ",";
    return list.find(",rw,") != std::string::npos && list.find(",ro,") == std::string::npos;
}

Result<std::string> filesystem(int descriptor, const std::string& point, const std::string& source,
                               const std::string& table, const std::string& volumeRoot, std::uint64_t mount) {
    const Error rejected{wrong, point, "挂载点、卷来源或文件系统不符"};
    const auto expected = std::to_string(mount);
    if (source.empty() || (volumeRoot != "/" && !safePath(volumeRoot))) return rejected;
    std::ifstream mounts(table);
    for (std::string line; std::getline(mounts, line);) {
        std::istringstream fields(line);
        std::string id, parent, device, root, path, options, separator, type, origin, super;
        if (!(fields >> id >> parent >> device >> root >> path >> options) || id != expected) continue;
        while (fields >> separator && separator != "-") {}
        if (!(fields >> type >> origin >> super) || root != escaped(volumeRoot) ||
            path != escaped(point) || origin != escaped(source) ||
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
bool measure(int directory, std::uint64_t mount, unsigned depth, std::uint64_t& used) {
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
        if (!item || fstat(item.number, &info) || !onVolume(item.number, mount)) return false;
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

Result<LinuxVolumeInfo> LinuxStorageBackend::inspectVolume() const {
    if (mount_ != "/" && !safePath(mount_)) return Error{wrong, mount_, "无效挂载点"};
    File root(open(mount_.c_str(), directoryFlags));
    if (!root) return Error{wrong, mount_, "无法打开挂载点"};
    auto id = mountId(root.number);
    if (!id) return id.error();
    auto type = filesystem(root.number, mount_, source_, mountInfo_, volumeRoot_, id.value());
    if (!type) return type.error();
    struct statvfs space{};
    if (fstatvfs(root.number, &space) || !space.f_frsize || space.f_bavail > UINT64_MAX / space.f_frsize)
        return Error{ErrorCode::ReadbackFailed, mount_, "无法读取卷空间"};
    return LinuxVolumeInfo{type.value(), space.f_bavail * space.f_frsize};
}

Result<VerifiedPath> LinuxStorageBackend::resolve(DataKind kind, InstanceId instance) const {
    auto group = purpose(kind);
    if (group.empty() || !component(instance) || mount_.empty() || mount_.front() != '/' ||
        mount_.find('\0') != std::string::npos)
        return Error{wrong, mount_, "无效挂载点、用途或实例"};
    File root(open(mount_.c_str(), directoryFlags));
    if (!root) return Error{wrong, mount_, "无法打开数据卷"};
    auto expected = mountId(root.number);
    if (!expected) return expected.error();
    auto type = filesystem(root.number, mount_, source_, mountInfo_, volumeRoot_, expected.value());
    if (!type) return type.error();
    File parent(openat(root.number, group.c_str(), directoryFlags));
    if (!parent || !onVolume(parent.number, expected.value())) return Error{wrong, instance, "用途目录缺失或跨卷"};
    File directory(openat(parent.number, instance.c_str(), directoryFlags));
    if (!directory || !onVolume(directory.number, expected.value()))
        return Error{wrong, instance, "实例目录缺失或跨卷"};
    if (faccessat(directory.number, ".", W_OK | X_OK, AT_EACCESS))
        return Error{ErrorCode::PermissionDenied, instance, "实例目录不可写"};
    return VerifiedPath{std::make_shared<Directory>(std::move(directory), expected.value()), source_, type.value(), kind, instance, true};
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
        held->mount != live->mount || !onVolume(held->file.number, live->mount))
        return Error{wrong, path.instance, "目录句柄已失效"};
    return held->file.number;
}

Result<SpaceReport> LinuxStorageBackend::check(const StoragePlan& plan) const {
    auto directory = checkedDirectory(plan.target);
    if (!directory) return directory.error();
    struct statvfs space{};
    SpaceReport report;
    if (!measure(directory.value(), static_cast<const Directory&>(*plan.target.directory).mount, 0, report.used) ||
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
    if (!file || !file.regular() || !onVolume(file.number, static_cast<const Directory&>(*path.directory).mount))
        return Error{wrong, name, "文件类型或挂载点不符"};
    if (fsync(file.number) || fsync(directory.value()))
        return Error{ErrorCode::ReadbackFailed, name, "文件或目录同步失败"};
    return {};
}
}
