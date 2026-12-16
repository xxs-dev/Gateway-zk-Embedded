#pragma once

#include "edge_gateway/hal/board.hpp"

namespace edge_gateway::hal {

// 后端句柄先释放，物理键锁最后释放，防止另一计划过早接管。
struct Ownership final {
    Detection detection;
    Endpoint endpoint;
    std::shared_ptr<ResourceManager> manager;
    std::shared_ptr<ResourceBackend> backend;
    std::set<Action> allowed;
    std::vector<Lock> locks;
    std::unique_ptr<HeldResource> handle;

    std::optional<Rs485State> serialDirection;
    bool serialReady = false;
    bool active(Deadline expiry = Deadline::max()) const;
};
}
