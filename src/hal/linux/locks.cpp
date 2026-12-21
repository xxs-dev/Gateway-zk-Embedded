#include "edge_gateway/hal/linux/locks.hpp"
#include "edge_gateway/hal/release_gate.hpp"
#include "file.hpp"
#include "digest.hpp"

#include <limits>
#include <mutex>
#include <sys/file.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;

std::string fileName(const std::string& key) {
    if (key == upsOwnerPath) return "station-safety.owner";
    return "physical-" + sha256Hex(key);
}

Generation nextNumber() {
    static std::atomic<Generation> last{0};
    auto previous = last.load();
    while (previous != std::numeric_limits<Generation>::max()) {
        if (last.compare_exchange_weak(previous, previous + 1)) return previous + 1;
    }
    return 0;
}

// 只有明确的权限或文件类型错误才拒绝配置。描述符耗尽、空间不足和读写故障可重试。
ErrorCode lockFailure(int error) {
    switch (error) {
    case EPERM: case EACCES: case ELOOP: case EISDIR: case ENOTDIR: case EINVAL: case ENXIO:
        return ErrorCode::PermissionDenied;
    default:
        return ErrorCode::ReadbackFailed;
    }
}

int checkLockFile(const File& file, uid_t owner) {
    if (!file) return errno;
    struct stat info{};
    if (fstat(file.number, &info)) return errno;
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1) return EACCES;
    int failure = 0;
    return trusted(file.number, owner, &failure) ? 0 : failure;
}

struct Occupation {
    const pid_t process = getpid();
    const Generation number = nextNumber();
    const Keys keys;
    const Generation generation;
    const std::string root;
    const bool fixture;
    int directoryError = 0;
    File directory;
    std::vector<File> files;
    std::vector<File> guards;
    std::mutex waitingMutex;
    std::weak_ptr<WaitCancellation> waiting;
    ~Occupation() {
        if (process == getpid()) {
            if (auto reader = waiting.lock()) reader->signal();
        }
    }

    Occupation(const Keys& group, Generation current, const std::string& path, bool testing)
        : keys(group), generation(current), root(path), fixture(testing),
          directory(directoryAt(path, testing, testing ? geteuid() : 0, &directoryError)) {}

    bool intact() const {
        auto visibleRoot = directoryAt(root, fixture, fixture ? geteuid() : 0);
        if (!sameFile(visibleRoot.number, directory.number)) return false;
        auto matches = [&](const File& file, const std::string& name) {
            File visible(openat(directory.number, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
            return file.regular() && trusted(file.number, fixture ? geteuid() : 0) &&
                   sameFile(file.number, visible.number);
        };
        size_t index = 0, guard = 0;
        for (const auto& key : keys) {
            if (!matches(files[index++], fileName(key))) return false;
            if (key != upsOwnerPath && !matches(guards[guard++], "guard-" + sha256Hex(key))) return false;
        }
        return true;
    }
};

// 保护对象保留整组文件。撤销只阻止新操作，最后一个进行中的操作退出才关闭文件。
struct Guard final : LockProtection {
    std::shared_ptr<Occupation> held;
    explicit Guard(std::shared_ptr<Occupation> value) : held(std::move(value)) {}
    void notifyOnRelease(std::weak_ptr<WaitCancellation> reader) override {
        std::lock_guard guard(held->waitingMutex);
        held->waiting = std::move(reader);
    }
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

LinuxFlockLocks LinuxFlockLocks::forTesting(std::string temporaryDirectory) {
    LinuxFlockLocks result;
    result.fixture_ = true;
    result.root_ = std::move(temporaryDirectory);
    return result;
}

Result<Lock> LinuxFlockLocks::tryAcquire(const Keys& keys, Generation generation) {
    if (keys.empty() || keys.count("") || !generation || root_.empty() || root_.find('\0') != std::string::npos)
        return Error{ErrorCode::InvalidProfile, "locks", "缺少锁目录、物理键或代次"};
    auto held = std::make_shared<Occupation>(keys, generation, root_, fixture_);
    auto& directory = held->directory;
    if (!directory || !held->number) return Error{lockFailure(held->directoryError), root_, "无法取得锁目录或占用编号"};
    const uid_t owner = fixture_ ? geteuid() : 0;
    // Keys 是有序集合。任一键失败时，局部对象自动关闭之前打开的全部文件，不删除锁文件。
    for (const auto& key : keys) {
        // 独立保护同名文件被移走后仍在执行的动作。UPS 直接锁定服务目录，另保留旧程序使用的文件锁。
        if (key == upsOwnerPath) {
            if (flock(directory.number, LOCK_EX | LOCK_NB))
                return Error{errno == EWOULDBLOCK ? ErrorCode::Busy : ErrorCode::ReadbackFailed, key, "服务目录已占用"};
        } else {
            const auto name = "guard-" + sha256Hex(key);
            File guard(openat(directory.number, name.c_str(), O_RDWR | O_CREAT | fileFlags, 0600));
            if (int error = checkLockFile(guard, owner))
                return Error{lockFailure(error), key, "无法核实物理键保护文件"};
            if (flock(guard.number, LOCK_EX | LOCK_NB))
                return Error{errno == EWOULDBLOCK ? ErrorCode::Busy : ErrorCode::ReadbackFailed, key, "保护文件已占用"};
            held->guards.push_back(std::move(guard));
        }
        File file(openat(directory.number, fileName(key).c_str(), O_RDWR | O_CREAT | fileFlags, 0600));
        if (int error = checkLockFile(file, owner))
            return Error{lockFailure(error), key, "无法核实独立锁文件"};
        if (flock(file.number, LOCK_EX | LOCK_NB))
            return Error{errno == EWOULDBLOCK ? ErrorCode::Busy : ErrorCode::ReadbackFailed, key, "无法取得独占锁"};
        held->files.push_back(std::move(file));
    }
    if (!held->intact()) return Error{ErrorCode::StaleManifest, root_, "锁文件已被替换"};
    return Lock(new Handle(std::move(held)));
}

}
