#pragma once

#include "edge_gateway/hal/board.hpp"
#include <mutex>
#include <atomic>

namespace edge_gateway::hal {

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
    std::atomic_flag inUse = ATOMIC_FLAG_INIT;
    std::mutex serialMutex;
    bool serialBusy = false;
    Generation attempt = 0, readyRevision = 0;
    Protection protect(Deadline expiry = Deadline::max()) const;
    std::unique_ptr<AccessGuard> authorize(Action) const;
};
}
