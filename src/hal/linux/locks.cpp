#include "edge_gateway/hal/linux/locks.hpp"
#include "edge_gateway/hal/release_gate.hpp"
#include "file.hpp"
#include "../../ota_query_sha256.hpp"

#include <limits>
#include <sys/file.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;

std::string fileName(const std::string& key) {
    if (key == upsOwnerPath) return "station-safety.owner";
    return "physical-" + ota_query_detail::sha256Hex(key);
}

Generation nextNumber() {
    static std::atomic<Generation> last{0};
    auto previous = last.load();
    while (previous != std::numeric_limits<Generation>::max()) {
        if (last.compare_exchange_weak(previous, previous + 1)) return previous + 1;
    }
    return 0;
}

struct Occupation {
    const pid_t process = getpid();
    const Generation number = nextNumber();
    const Keys keys;
    const Generation generation;
    const std::string root;
    std::vector<File> files;

    Occupation(const Keys& group, Generation current, const std::string& directory)
        : keys(group), generation(current), root(directory) {}

    bool intact() const {
        File directory(open(root.c_str(), directoryFlags));
        if (!directory) return false;
        size_t index = 0;
        for (const auto& key : keys) {
            struct stat held{}, visible{};
            if (fstat(files[index++].number, &held) ||
                fstatat(directory.number, fileName(key).c_str(), &visible, AT_SYMLINK_NOFOLLOW) ||
                held.st_nlink != 1 || held.st_dev != visible.st_dev || held.st_ino != visible.st_ino)
                return false;
        }
        return true;
    }
};

// 保护对象保留整组文件。撤销只阻止新操作，最后一个进行中的操作退出才关闭文件。
struct Guard final : LockProtection {
    std::shared_ptr<Occupation> held;
    explicit Guard(std::shared_ptr<Occupation> value) : held(std::move(value)) {}
};

class Handle final : public LockHandle {
    const Generation number_;
    mutable std::shared_ptr<Occupation> held_;
public:
    explicit Handle(std::shared_ptr<Occupation> value) : number_(value->number), held_(std::move(value)) {}
    Protection protect(const Keys& group, Generation current) const override {
        auto held = std::atomic_load(&held_);
        if (!held || held->number != number_ || held->process != getpid() ||
            held->keys != group || held->generation != current) return {};
        if (!held->intact()) {
            // 任一文件被换走，整组永久失效。恢复旧文件名也不能让旧句柄重新生效。
            std::atomic_store(&held_, std::shared_ptr<Occupation>{});
            return {};
        }
        if (!std::atomic_load(&held_)) return {};
        return std::make_unique<Guard>(std::move(held));
    }
    void release() noexcept override {
        std::atomic_store(&held_, std::shared_ptr<Occupation>{});
    }
};
}

Result<Lock> LinuxFlockLocks::tryAcquire(const Keys& keys, Generation generation) {
    if (keys.empty() || keys.count("") || !generation || root_.empty() || root_.find('\0') != std::string::npos)
        return Error{ErrorCode::InvalidProfile, "locks", "缺少锁目录、物理键或代次"};
    if (mkdir(root_.c_str(), 0750) && errno != EEXIST)
        return Error{ErrorCode::PermissionDenied, root_, "无法创建锁目录"};
    File directory(open(root_.c_str(), directoryFlags));
    auto held = std::make_shared<Occupation>(keys, generation, root_);
    if (!directory || !held->number) return Error{ErrorCode::PermissionDenied, root_, "无法取得锁目录或占用编号"};
    // Keys 是有序集合。任一键失败时，局部对象自动关闭之前打开的全部文件，不删除锁文件。
    for (const auto& key : keys) {
        File file(openat(directory.number, fileName(key).c_str(), O_RDWR | O_CREAT | fileFlags, 0600));
        if (!file || !file.regular()) return Error{ErrorCode::PermissionDenied, key, "无法打开独立锁文件"};
        if (flock(file.number, LOCK_EX | LOCK_NB))
            return Error{errno == EWOULDBLOCK ? ErrorCode::Busy : ErrorCode::ReadbackFailed, key, "无法取得独占锁"};
        held->files.push_back(std::move(file));
    }
    if (!held->intact()) return Error{ErrorCode::StaleManifest, root_, "锁文件已被替换"};
    return Lock(new Handle(std::move(held)));
}

}
