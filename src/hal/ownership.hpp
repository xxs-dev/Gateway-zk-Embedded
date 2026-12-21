#pragma once

#include "edge_gateway/hal/board.hpp"
#include <mutex>
#include <atomic>

namespace edge_gateway::hal {

// 不同端子可能共用非递归锁表。只有最外层能进表，并在解锁后处理排队的释放。
class LockTableScope final {
    static thread_local bool active_;
    const bool entered_;
public:
    LockTableScope() noexcept;
    LockTableScope(const LockTableScope&) = delete;
    LockTableScope& operator=(const LockTableScope&) = delete;
    ~LockTableScope();
    static bool busy() noexcept { return active_; }
    bool entered() const noexcept { return entered_; }
};

// 后端句柄先释放，物理键锁最后释放，防止另一计划过早接管。
struct Ownership final {
    Detection detection;
    Endpoint endpoint;
    std::shared_ptr<ResourceManager> manager;
    std::shared_ptr<ResourceBackend> backend;
    std::set<Action> allowed;
    Lock lock;
    std::unique_ptr<HeldResource> handle;

    std::optional<Rs485State> serialDirection;
    // 租约每次移交都换号，零表示已销毁。操作只持有这份独立状态。
    std::atomic<Generation> session{1};
    std::atomic<bool> published{false};
    std::atomic_flag inUse = ATOMIC_FLAG_INIT;
    std::mutex serialMutex;
    bool serialBusy = false;
    Generation attempt = 0, readyRevision = 0;
    // 释放回调可能连带销毁同一锁表里的其他租约，直接用对象本身排队，析构时无需分配。
    Ownership* nextRelease = nullptr;
    static void release(Ownership*) noexcept;
    ~Ownership() {
        if (handle && lock) handle->beforeRelease(*lock, endpoint);
    }
    Protection protect(Deadline expiry = Deadline::max()) const;
    Result<std::unique_ptr<AccessGuard>> authorize(Action) const;
};
}
