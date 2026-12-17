#include "ota_records.hpp"
#include <filesystem>
#include <sys/file.h>
#include <sys/statvfs.h>

namespace edge_gateway::hal::bridge {
namespace {
namespace fs = std::filesystem;
const fs::path downloads = "/opt/modbus-gateway/ota/downloads";
constexpr uint64_t capacity = 2ULL << 30;

struct DirectoryLock {
    File parent{linux_detail::directoryAt(downloads.string(), false, 0)};
    DirectoryLock() {
        require(parent && !flock(parent.number, LOCK_EX), "不能锁定下载目录");
    }
};

// 活跃下载者持有私有目录锁。只回收本协议创建的单份原始下载，绝不递归删除。
std::pair<size_t, uint64_t> sweep(const File& parent) {
    size_t count = 0;
    uint64_t reserved = 0;
    for (const auto& entry : fs::directory_iterator(downloads)) {
        const auto name = entry.path().filename().string();
        if (name.size() != 48 || name.compare(0, 12, "transaction-") ||
            name.find_first_not_of("0123456789abcdef-", 12) != std::string::npos) continue;
        ++count;
        File dir(openat(parent.number, name.c_str(), linux_detail::directoryFlags));
        require(dir && linux_detail::trusted(dir.number, 0), "下载目录身份异常");
        File marker(openat(dir.number, "reservation", O_RDONLY | linux_detail::fileFlags));
        if (!marker) {
            // 仅清理创建标记之前崩溃留下的空目录。
            if (errno == ENOENT && !unlinkat(parent.number, name.c_str(), AT_REMOVEDIR)) --count;
            continue;
        }
        require(marker.regular() && linux_detail::trusted(marker.number, 0), "下载凭据异常");
        Fields data(contents(marker.number, 1024));
        data.exact({"directory","bytes","file"});
        const auto& file = data.at("file");
        const auto size = data.number("bytes");
        require(data.at("directory") == name && linux_detail::component(file) && file != "reservation" &&
                size && size <= capacity, "下载预约损坏");
        if (flock(dir.number, LOCK_EX | LOCK_NB)) {
            require(errno == EWOULDBLOCK, "下载租约不可读取");
            reserved += size;
            continue;
        }
        bool disposable = true;
        for (const auto& path : fs::directory_iterator(entry.path())) {
            auto child = path.path().filename().string();
            if (child != file && child != "reservation") disposable = false;
        }
        struct stat info{};
        if (!fstatat(dir.number, file.c_str(), &info, AT_SYMLINK_NOFOLLOW))
            disposable &= S_ISREG(info.st_mode) && info.st_nlink == 1 && !info.st_uid;
        else disposable &= errno == ENOENT;
        if (!disposable) { reserved += size; continue; }
        require((!unlinkat(dir.number, file.c_str(), 0) || errno == ENOENT) &&
                !unlinkat(dir.number, "reservation", 0) && !unlinkat(parent.number, name.c_str(), AT_REMOVEDIR),
                "下载回收失败");
        --count;
    }
    return {count, reserved};
}

struct Download {
    File dir;
    ~Download() {
        dir = File();
        try { OtaHalBridge::collectDownloads(); }
        catch (const std::exception&) { /* 下次持锁准入时再次核实，不能删除未知目录 */ }
    }
};
}

void OtaHalBridge::collectDownloads() {
    DirectoryLock lock;
    sweep(lock.parent);
}

std::shared_ptr<void> OtaHalBridge::reserveDownload(std::string& path, const std::string& token,
                                                    uint64_t size, uint64_t minimum) {
    auto held = std::make_shared<Download>();
    DirectoryLock lock;
    const auto budget = sweep(lock.parent);
    const auto name = "transaction-" + token;
    const auto file = fs::path(path).filename().string();
    struct statvfs volume{};
    require(budget.first < 8 && size && size <= capacity && budget.second <= capacity - size &&
            !fstatvfs(lock.parent.number, &volume), "下载数量或总量已达上限");
    const auto free = volume.f_bavail * volume.f_frsize;
    require(free >= minimum && free - minimum >= (budget.second + size) * 2, "下载卷空间不足");
    require(fs::path(path).parent_path() == downloads && linux_detail::component(file) && name.size() == 48 &&
            name.find_first_not_of("0123456789abcdef-", 12) == std::string::npos &&
            !mkdirat(lock.parent.number, name.c_str(), 0700), "无法独占创建下载目录");
    held->dir = File(openat(lock.parent.number, name.c_str(), linux_detail::directoryFlags));
    require(held->dir && !flock(held->dir.number, LOCK_EX | LOCK_NB), "不能取得下载租约");
    File marker(openat(held->dir.number, "reservation", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0400));
    auto bytes = "directory=" + name + "\nfile=" + file + "\nbytes=" + std::to_string(size) + "\n";
    require(marker && write(marker.number, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()) &&
            !fsync(marker.number) && !fsync(held->dir.number) && !fsync(lock.parent.number), "无法确认下载预约");
    // 从验签结束起执行者只消费无目录项快照。下载副本不承担恢复、备份或审计职责。
    path = (downloads / name / file).string();
    return held;
}
}
