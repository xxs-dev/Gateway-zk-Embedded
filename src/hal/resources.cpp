#include "ownership.hpp"

namespace edge_gateway::hal {

bool Ownership::active(Deadline expiry) const {
    if (!handle || endpoint.keys.empty() ||
        locks.size() != endpoint.keys.size()) return false;
    auto lock = locks.begin();
    for (const auto& key : endpoint.keys) {
        if (!*lock || !(*lock)->holds(key, endpoint.generation)) return false;
        ++lock;
    }
    // 锁查询也可能等待。最后读有效代次、绑定期限和本次许可期限。
    return bool(detection.boundProfile(expiry));
}

WritePermit::WritePermit(const std::shared_ptr<Ownership>& owner, Generation revision,
                         Action action, Deadline expiry)
    : session_(owner), revision_(revision), action_(action), expiry_(expiry) {}

bool Lease::holds(const std::string& terminal) const {
    const auto owner = owner_;
    return owner && owner->endpoint.terminal == terminal && owner->active() && owner == owner_;
}

Result<WritePermit> Lease::request(Action action, Deadline expiry) const {
    const auto owner = owner_;
    if (!owner || expiry > owner->detection.expires())
        return Error{ErrorCode::StaleManifest, "lease", "租约失效或许可超出绑定期限"};
    const auto& endpoint = owner->endpoint;
    auto guard = owner->allowed.count(action) ? owner->manager->grant(endpoint, action) : nullptr;
    if (!guard || !guard->revision)
        return Error{ErrorCode::PermissionDenied, endpoint.terminal, "缺少该操作的当前授权"};
    if (!owner->active(expiry) || owner != owner_)
        return Error{ErrorCode::StaleManifest, endpoint.terminal, "查询期间租约或许可失效"};
    if (!guard->current())
        return Error{ErrorCode::PermissionDenied, endpoint.terminal, "签发前授权已变更"};
    return WritePermit(owner, guard->revision, action, expiry);
}

Result<void> Lease::perform(WritePermit permit, const ResourceBackend& receiver,
                            const std::string& terminal, Action action,
                            const std::function<Result<void>()>& write) const {
    const auto owner = owner_;
    if (!owner) return Error{ErrorCode::StaleManifest, "lease", "租约已结束"};
    const auto& endpoint = owner->endpoint;
    if (!write || terminal != endpoint.terminal || owner->backend.get() != &receiver ||
        permit.session_.lock() != owner || permit.action_ != action || !owner->allowed.count(action))
        return Error{ErrorCode::PermissionDenied, terminal, "非本次占用、后端或操作"};
    const auto guard = owner->manager->grant(endpoint, action);
    if (!owner->active(permit.expiry_) || owner != owner_)
        return Error{ErrorCode::StaleManifest, terminal, "操作前租约或许可已失效"};
    if (!guard || !guard->current() || !guard->revision || guard->revision != permit.revision_ ||
        terminal != endpoint.terminal || permit.session_.lock() != owner)
        return Error{ErrorCode::PermissionDenied, terminal, "权限或操作目标已变更"};
    if (owner->serialDirection && action == Action::Transmit && !owner->serialReady)
        return Error{ErrorCode::ReadbackFailed, terminal, "本次串口配置尚未通过回读"};
    return write();
}
}
