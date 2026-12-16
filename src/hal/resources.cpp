#include "ownership.hpp"

namespace edge_gateway::hal {

bool Ownership::active() const {
    if (!detection.boundProfile() || !handle || endpoint.keys.empty() ||
        locks.size() != endpoint.keys.size()) return false;
    auto lock = locks.begin();
    for (const auto& key : endpoint.keys) {
        if (!*lock || !(*lock)->holds(key, endpoint.generation)) return false;
        ++lock;
    }
    return true;
}

WritePermit::WritePermit(const std::shared_ptr<Ownership>& owner, Generation revision,
                         Action action, Deadline expiry)
    : session_(owner), revision_(revision), action_(action), expiry_(expiry) {}

bool Lease::holds(const std::string& terminal) const {
    return owner_ && owner_->endpoint.terminal == terminal && owner_->active();
}

Result<WritePermit> Lease::request(Action action, Deadline expiry) const {
    if (!owner_ || !owner_->active() || expiry <= owner_->detection.state()->now() ||
        expiry > owner_->detection.expires())
        return Error{ErrorCode::StaleManifest, "lease", "租约失效或许可超出绑定期限"};
    const auto& endpoint = owner_->endpoint;
    const auto revision = owner_->allowed.count(action) ? owner_->manager->grant(endpoint, action) : 0;
    if (!revision)
        return Error{ErrorCode::PermissionDenied, endpoint.terminal, "缺少该操作的当前授权"};
    return WritePermit(owner_, revision, action, expiry);
}

Result<void> Lease::authorize(const WritePermit& permit, const ResourceBackend& receiver,
                              const std::string& terminal, Action action) const {
    if (!owner_ || !owner_->active() || owner_->detection.state()->now() >= permit.expiry_)
        return Error{ErrorCode::StaleManifest, "lease", "租约或许可已过期"};
    const auto& endpoint = owner_->endpoint;
    if (terminal != endpoint.terminal || owner_->backend.get() != &receiver || permit.session_.lock() != owner_ ||
        permit.action_ != action || !owner_->allowed.count(action) ||
        owner_->manager->grant(endpoint, action) != permit.revision_)
        return Error{ErrorCode::PermissionDenied, endpoint.terminal, "非本次占用、后端或操作已撤权"};
    return {};
}
}
