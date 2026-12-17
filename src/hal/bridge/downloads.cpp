#include "ota_records.hpp"
#include "../../ota_query_sha256.hpp"
#include <filesystem>
#include <iostream>
#include <set>
#include <sstream>
#include <algorithm>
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

// 非零返回值表示预约仍在使用。未知内容交给外层隔离，不能当作下载副本删除。
uint64_t inspect(const File& parent, const File& dir, const fs::path& path, bool idle) {
    const auto name = path.filename().string();
    File marker(openat(dir.number, "reservation", O_RDONLY | linux_detail::fileFlags));
    if (!marker) {
        require(errno == ENOENT && idle, "预约不可读取");
        for (const auto& item : fs::directory_iterator(path))
            require(item.path().filename() == ".reservation.tmp", "未发布目录有未知内容");
        File temp(openat(dir.number, ".reservation.tmp", O_RDONLY | linux_detail::fileFlags));
        if (temp)
            require(temp.regular() && linux_detail::trusted(temp.number, 0) &&
                    !unlinkat(dir.number, ".reservation.tmp", 0), "未发布预约异常");
        require(!unlinkat(parent.number, name.c_str(), AT_REMOVEDIR), "空目录回收失败");
        return 0;
    }
    require(marker.regular() && linux_detail::trusted(marker.number, 0), "下载凭据异常");
    Fields data(contents(marker.number, 1024));
    data.exact({"directory","bytes","file"});
    const auto& file = data.at("file");
    const auto size = data.number("bytes");
    require(data.at("directory") == name && linux_detail::component(file) && file != "reservation" &&
            size && size <= capacity, "下载预约损坏");
    if (!idle) return size;
    // 与重试共用同一份预约文件。目录已空闲但写入锁仍在时，保留整笔额度。
    if (flock(marker.number, LOCK_EX | LOCK_NB)) return size;
    for (const auto& item : fs::directory_iterator(path)) {
        const auto child = item.path().filename();
        require(child == file || child == "reservation", "下载目录有未知内容");
    }
    struct stat info{};
    if (!fstatat(dir.number, file.c_str(), &info, AT_SYMLINK_NOFOLLOW))
        require(S_ISREG(info.st_mode) && info.st_nlink == 1 && !info.st_uid &&
                uint64_t(info.st_size) <= size, "下载副本异常");
    else require(errno == ENOENT, "下载副本无法核验");
    require((!unlinkat(dir.number, file.c_str(), 0) || errno == ENOENT) &&
            !unlinkat(dir.number, "reservation", 0) && !unlinkat(parent.number, name.c_str(), AT_REMOVEDIR),
            "下载回收失败");
    return 0;
}

// 隔离材料仍计入卷用量。不能可靠计量时暂停新预约，已有任务照常核账。
uint64_t retained(const fs::path& path) {
    uint64_t bytes = 0;
    if (!fs::is_directory(fs::symlink_status(path))) return capacity;
    for (const auto& child : fs::directory_iterator(path)) {
        if (!fs::is_regular_file(child.symlink_status())) return capacity;
        bytes = std::min<uint64_t>(capacity, bytes + std::min<uint64_t>(capacity, child.file_size()));
    }
    return bytes;
}

std::pair<size_t, uint64_t> sweep(const File& parent) {
    size_t count = 0;
    uint64_t reserved = 0;
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(downloads)) paths.push_back(entry.path());
    for (const auto& path : paths) {
        const auto name = path.filename().string();
        if (name.compare(0, 11, "quarantine-") == 0) {
            reserved = std::min(capacity, reserved + retained(path));
            continue;
        }
        if (name.size() != 48 || name.compare(0, 12, "transaction-") ||
            name.find_first_not_of("0123456789abcdef-", 12) != std::string::npos) continue;
        File dir(openat(parent.number, name.c_str(), linux_detail::directoryFlags));
        const bool trusted = dir && linux_detail::trusted(dir.number, 0);
        const bool idle = trusted && !flock(dir.number, LOCK_EX | LOCK_NB);
        const bool busy = trusted && !idle && errno == EWOULDBLOCK;
        try {
            require(idle || busy,
                    "下载目录或租约异常");
            const auto bytes = inspect(parent, dir, path, idle);
            if (bytes) ++count;
            reserved = std::min(capacity, reserved + bytes);
        } catch (const std::exception& error) {
            std::cerr << "隔离下载目录 " << name << " " << error.what() << std::endl;
            const auto target = "quarantine-" + name;
            struct stat info{};
            if (!idle || !fstatat(parent.number, target.c_str(), &info, AT_SYMLINK_NOFOLLOW) ||
                errno != ENOENT || renameat(parent.number, name.c_str(), parent.number, target.c_str()) ||
                fsync(parent.number)) reserved = capacity;
            else reserved = std::min(capacity, reserved + retained(downloads / target));
        }
    }
    return {count, reserved};
}

struct Download {
    File dir;
    ~Download() {
        dir = File();
        OtaHalBridge::collectDownloads();
    }
};

std::string unchangedProof(const std::string& job, const std::string& id) {
    using namespace records;
    const auto frozen = linux_detail::sha256Hex(read("prepared-" + id));
    const auto copies = read("copies-" + id);
    const auto header = "transaction=" + id + "\nfrozen=" + frozen + "\n";
    require(copies.compare(0, header.size(), header) == 0 && copies.size() == header.size() + 64 &&
            read("consumed-" + id) == frozen + "\n" && read("executing-" + id) == frozen + "\n",
            "未变更证明与原副本不符");
    return copies + "\nhandoff=" + linux_detail::sha256Hex(read("handoff-" + id)) +
        "\nhealth=" + linux_detail::sha256Hex(contents(trustedFile(staging, "health_" + job + ".txt").number, 4096)) + "\n";
}
}

// 后续任务获准前仍持有旧租约，且已核对失败终态和未变更结果。此时还能核对原版本指针。
void records::rememberUnchanged(const std::string& job, const std::string& token) {
    const auto id = key(job, token);
    if (!exists("copies-" + id) || exists("plan-" + id) ||
        exists("permit-" + id) || exists("restored-" + id) || !OtaHalBridge::notStarted(job, token)) return;
    const auto name = "unchanged-" + id;
    const auto proof = unchangedProof(job, id);
    if (!exists(name)) save(name, proof);
    auto ledger = linux_detail::directoryAt(root, false, 0);
    require(ledger && !fsync(ledger.number) && read(name) == proof, "未变更证明尚未持久化");
}

// 调用方已在终态锁内重新独占原任务租约。符合条件的可再生副本保留上限为零份、零字节。
void records::discardCopies(const std::string& job, const std::string& token) try {
    const auto id = key(job, token);
    const auto journal = "discard-" + id;
    const bool resuming = exists(journal);
    if (fs::exists(fs::path(staging) / "ota-in-progress") || !exists("copies-" + id) ||
        exists("hal-pending") || exists("restarting-" + id) || exists("healthy-" + id) ||
        exists("permit-" + id) || exists("restored-" + id) || exists("plan-" + id)) return;
    // 清理记录只在首次确认尚未改动运行文件后生成。续删时当前版本可能已由下一笔任务晋升。
    if (!resuming && !OtaHalBridge::notStarted(job, token) &&
        (!exists("unchanged-" + id) || read("unchanged-" + id) != unchangedProof(job, id))) return;
    auto parent = linux_detail::directoryAt(staging, false, 0);
    const auto work = fs::path(staging) / job;
    struct stat volume{};
    if (!parent || fstat(parent.number, &volume)) return;
    const auto header = "transaction=" + id + "\nfrozen=" + linux_detail::sha256Hex(read("prepared-" + id)) + "\n";
    auto ledger = linux_detail::directoryAt(root, false, 0);
    const auto loadJournal = [&] { return contents(trustedFile(root, journal).number, 4 * 1024 * 1024); };
    const auto verify = [&](const std::string& list) {
        require(read("copies-" + id) == header + linux_detail::sha256Hex(list), "工作目录含待审或未知材料");
    };
    auto finish = [&] {
        require(!fsync(parent.number), "工作目录回收未完成");
        require(ledger && !unlinkat(ledger.number, journal.c_str(), 0) && !fsync(ledger.number), "清理清单回收未完成");
    };
    // 工作目录已删除、清单尚未删除时中断，只收尾本次清单。
    if (!linux_detail::directoryAt(work.string(), false, 0)) {
        struct stat info{};
        if (resuming && fstatat(parent.number, job.c_str(), &info, AT_SYMLINK_NOFOLLOW) && errno == ENOENT) {
            verify(loadJournal());
            finish();
        }
        return;
    }
    std::vector<fs::path> paths;
    std::vector<std::string> entries;
    uint64_t remaining = capacity + 512ULL * 1024 * 1024;
    auto capture = [&](const fs::path& path, const std::string& relative) {
        struct stat info{};
        require(!lstat(path.c_str(), &info) && !info.st_uid && info.st_dev == volume.st_dev &&
                !(info.st_mode & 0022) && (S_ISDIR(info.st_mode) || (S_ISREG(info.st_mode) && info.st_nlink == 1)),
                "解包副本类型或所在卷变化");
        // 按块核对原始签名包和解包成员，同长度的改写也必须保留待审。
        std::string content = "-";
        if (S_ISREG(info.st_mode)) {
            File file(open(path.c_str(), O_RDONLY | linux_detail::fileFlags));
            struct stat current{};
            require(file && !fstat(file.number, &current) && current.st_dev == info.st_dev &&
                    current.st_ino == info.st_ino && uint64_t(info.st_size) <= remaining, "工作副本已变化");
            remaining -= info.st_size;
            ota_query_detail::Sha256 hash;
            std::string block(65536, '\0');
            off_t left = info.st_size;
            while (left) {
                block.resize(std::min<off_t>(left, block.size()));
                const auto count = ::read(file.number, block.data(), block.size());
                require(count > 0, "读取工作副本失败");
                block.resize(count);
                hash.update(block);
                left -= count;
            }
            char extra;
            require(!::read(file.number, &extra, 1), "工作副本长度已变化");
            content = hash.finishHex();
        }
        return linux_detail::sha256Hex(relative) + (S_ISDIR(info.st_mode) ? " d " : " f ") +
            std::to_string(info.st_dev) + " " + std::to_string(info.st_ino) + " " +
            std::to_string(info.st_size) + " " + content + "\n";
    };
    entries.push_back(capture(work, ""));
    for (const auto& child : fs::recursive_directory_iterator(work)) {
        require(paths.size() < 16384, "工作目录超出核对范围");
        paths.push_back(child.path());
        entries.push_back(capture(child.path(), child.path().lexically_relative(work).string()));
    }
    std::sort(entries.begin(), entries.end());
    std::string bytes;
    for (const auto& line : entries) bytes += line;
    const auto original = resuming ? loadJournal() : bytes;
    verify(original);
    if (!resuming) save(journal, original);
    require(ledger && !fsync(ledger.number) && loadJournal() == original, "清理清单未持久化");

    // 目录删掉子项后长度可能改变，只核对路径、类型、卷和 inode。普通文件仍逐件比对长度和内容。
    auto identity = [](const std::string& line) {
        if (line.compare(64, 3, " d ") != 0) return line;
        const auto content = line.rfind(' ');
        return line.substr(0, line.rfind(' ', content - 1));
    };
    std::set<std::string> allowed;
    std::istringstream input(original);
    for (std::string line; std::getline(input, line);) allowed.insert(identity(line));
    for (const auto& entry : entries)
        require(allowed.count(identity(entry.substr(0, entry.size() - 1))), "剩余副本与清理清单不符");
    // 先核对全部剩余项，再倒序逐件删除。中途退出时原清单仍在，不对未知路径递归删除。
    for (auto item = paths.rbegin(); item != paths.rend(); ++item) {
        auto dir = linux_detail::directoryAt(item->parent_path().string(), false, 0);
        const int flags = fs::is_directory(fs::symlink_status(*item)) ? AT_REMOVEDIR : 0;
        require(dir && !unlinkat(dir.number, item->filename().c_str(), flags), "工作副本删除失败");
    }
    require(!unlinkat(parent.number, job.c_str(), AT_REMOVEDIR), "工作目录回收未完成");
    finish();
} catch (const std::exception& error) {
    std::cerr << "保留升级工作目录 " << job << " " << error.what() << std::endl;
}

void OtaHalBridge::collectDownloads() try {
    DirectoryLock lock;
    sweep(lock.parent);
} catch (const std::exception& error) {
    std::cerr << "暂缓下载回收 " << error.what() << std::endl;
}

std::shared_ptr<void> OtaHalBridge::reserveDownload(std::string& path, const std::string& token,
                                                    uint64_t size, uint64_t minimum, int* lease) {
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
    require(fs::path(path).parent_path() == downloads && linux_detail::component(file) && file != "reservation" && name.size() == 48 &&
            name.find_first_not_of("0123456789abcdef-", 12) == std::string::npos &&
            !mkdirat(lock.parent.number, name.c_str(), 0700), "无法独占创建下载目录");
    held->dir = File(openat(lock.parent.number, name.c_str(), linux_detail::directoryFlags));
    require(held->dir && !flock(held->dir.number, LOCK_EX | LOCK_NB), "不能取得下载租约");
    File marker(openat(held->dir.number, ".reservation.tmp", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0400));
    auto bytes = "directory=" + name + "\nfile=" + file + "\nbytes=" + std::to_string(size) + "\n";
    require(marker && write(marker.number, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()) &&
            !fsync(marker.number) &&
            !renameat(held->dir.number, ".reservation.tmp", held->dir.number, "reservation") &&
            !fsync(held->dir.number) && !fsync(lock.parent.number), "无法确认下载预约");
    // 从验签结束起执行者只消费无目录项快照。下载副本不承担恢复、备份或审计职责。
    path = (downloads / name / file).string();
    if (lease) *lease = held->dir.number;
    return held;
}
}
