#include "ownership.hpp"

namespace edge_gateway::hal {

Protection Ownership::protect(Deadline expiry) const {
    if (!handle || endpoint.keys.empty() || !lock) return {};
    auto group = lock->protect(endpoint.keys, endpoint.generation);
    if (!group || !detection.boundProfile(expiry)) return {};
    return group;
}

std::unique_ptr<AccessGuard> Ownership::authorize(Action action) const {
    if (!allowed.count(action)) return {};
    auto guard = manager->grant(endpoint, action);
    if (!guard || !guard->revision) return {};
    // 同一策略读锁覆盖普通权限和本次物理端口的冻结换向参数，发送也要复核。
    if (serialDirection && serialDirection->direction == Rs485Mode::Ioctl &&
        !guard->allowsIoctl(detection.board, endpoint, *serialDirection)) return {};
    return guard;
}

namespace {
// 不同租约也可能共用同一张锁表。当前线程已在查表或执行动作时，不再进入提供方。
class LeaseOperation {
    static thread_local LeaseOperation* current_;
    Ownership& owner_;
    bool protected_ = false;
    const AccessGuard* policy_ = nullptr;
    const std::shared_ptr<Ownership>* session_ = nullptr;
    Deadline expiry_{};
public:
    explicit LeaseOperation(Ownership& owner) : owner_(owner) {
        if (!current_ && !owner_.inUse.test_and_set()) current_ = this;
    }
    bool entered() const { return current_ == this; }
    static bool holds(const Ownership& owner) {
        return current_ && current_->protected_ && &current_->owner_ == &owner;
    }
    void track(const AccessGuard& policy, const std::shared_ptr<Ownership>& session, Deadline expiry) {
        policy_ = &policy;
        session_ = &session;
        expiry_ = expiry;
    }
    static bool current(const ResourceBackend& backend, const HeldResource& handle) {
        auto* operation = current_;
        if (!operation || !operation->protected_ || !operation->policy_) return false;
        const auto& owner = operation->owner_;
        return owner.backend.get() == &backend && owner.handle.get() == &handle &&
               owner.detection.boundProfile(operation->expiry_) && operation->policy_->current() &&
               operation->session_->get() == &owner;
    }
    Result<void> apply(const std::function<Result<void>()>& write) {
        struct Reset {
            bool& active;
            ~Reset() { active = false; }
        } reset{protected_};
        protected_ = true;
        return write();
    }
    ~LeaseOperation() {
        if (!entered()) return;
        current_ = nullptr;
        owner_.inUse.clear();
    }
};
thread_local LeaseOperation* LeaseOperation::current_ = nullptr;

// 互斥量只保护占用标志和序号，不跨外部回调。重入配置使在途回读作废。
class SerialOperation {
    Ownership& owner_;
    Generation attempt_ = 0;
    bool entered_ = false;
public:
    explicit SerialOperation(Ownership& owner) : owner_(owner) {}
    bool enter(Action action) {
        std::lock_guard guard(owner_.serialMutex);
        if (action == Action::Configure) {
            attempt_ = ++owner_.attempt;
            owner_.readyRevision = 0;
        }
        if (owner_.serialBusy) return false;
        owner_.serialBusy = true;
        entered_ = true;
        return true;
    }
    bool ready(Generation revision) const {
        // 到达发送点后不再等待其他调用。
        std::unique_lock guard(owner_.serialMutex, std::try_to_lock);
        return guard.owns_lock() && owner_.readyRevision == revision;
    }
    bool confirm(Generation revision) {
        std::lock_guard guard(owner_.serialMutex);
        if (attempt_ != owner_.attempt) return false;
        owner_.readyRevision = revision;
        return true;
    }
    ~SerialOperation() {
        if (!entered_) return;
        std::lock_guard guard(owner_.serialMutex);
        owner_.serialBusy = false;
    }
};
}

WritePermit::WritePermit(const std::shared_ptr<Ownership>& owner, Generation revision,
                         Action action, Deadline expiry)
    : session_(owner), revision_(revision), action_(action), expiry_(expiry) {}

Result<void> ResourceBackend::access(const std::weak_ptr<Ownership>& active, const Operation& read) const {
    return access(Lease(active.lock()), read);
}

bool ResourceBackend::current(const HeldResource& handle) const {
    return LeaseOperation::current(*this, handle);
}

Result<void> ResourceBackend::access(const Lease& lease, const Operation& read) const {
    const auto owner = lease.owner_;
    if (!owner || owner->backend.get() != this)
        return Error{ErrorCode::PermissionDenied, "lease", "句柄不属于当前后端"};
    LeaseOperation operation(*owner);
    if (!operation.entered()) return Error{ErrorCode::Busy, owner->endpoint.terminal, "租约正在使用"};
    auto group = owner->protect();
    if (!group || owner != lease.owner_)
        return Error{ErrorCode::StaleManifest, owner->endpoint.terminal, "读取前租约失效"};
    return operation.apply([&] { return read(*owner->handle); });
}

Result<void> ResourceBackend::change(const Lease& lease, const WritePermit& permit, Action action,
                                     const Operation& write) const {
    const auto owner = lease.owner_;
    if (!owner) return Error{ErrorCode::StaleManifest, "lease", "租约已结束"};
    return perform(lease, permit, owner->endpoint.terminal, action, [&] { return write(*owner->handle); });
}

bool Lease::holds(const std::string& terminal) const {
    const auto owner = owner_;
    if (!owner || owner->endpoint.terminal != terminal) return false;
    LeaseOperation operation(*owner);
    if (!operation.entered()) return LeaseOperation::holds(*owner);
    return owner->protect() && owner == owner_;
}

Result<WritePermit> Lease::request(Action action, Deadline expiry) const {
    const auto owner = owner_;
    if (!owner || expiry > owner->detection.expires())
        return Error{ErrorCode::StaleManifest, "lease", "租约失效或许可超出绑定期限"};
    const auto& endpoint = owner->endpoint;
    LeaseOperation operation(*owner);
    if (!operation.entered()) return Error{ErrorCode::Busy, endpoint.terminal, "租约正在使用"};
    auto guard = owner->authorize(action);
    if (!guard || !guard->revision)
        return Error{ErrorCode::PermissionDenied, endpoint.terminal, "缺少该操作的当前授权"};
    auto group = owner->protect(expiry);
    if (!group || owner != owner_)
        return Error{ErrorCode::StaleManifest, endpoint.terminal, "查询期间租约或许可失效"};
    if (!guard->current())
        return Error{ErrorCode::PermissionDenied, endpoint.terminal, "签发前授权已变更"};
    return WritePermit(owner, guard->revision, action, expiry);
}

Result<void> Lease::perform(WritePermit permit, const ResourceBackend& receiver,
                            const std::string& terminal, Action action,
                            const std::function<Result<void>()>& write, const Rs485State* requested) const {
    const auto owner = owner_;
    if (!owner) return Error{ErrorCode::StaleManifest, "lease", "租约已结束"};
    const auto& endpoint = owner->endpoint;
    SerialOperation operation(*owner);
    const bool serial = owner->serialDirection.has_value();
    if (serial && !operation.enter(action))
        return Error{ErrorCode::Busy, terminal, "串口正在配置或发送"};
    if (serial && action == Action::Configure &&
        (!requested || !verifyReadback(*owner->serialDirection, *requested)))
        return Error{ErrorCode::PermissionDenied, terminal, "打开参数与批准的换向配置不符"};
    if (!write || terminal != endpoint.terminal || owner->backend.get() != &receiver ||
        permit.session_.lock() != owner || permit.action_ != action || !owner->allowed.count(action))
        return Error{ErrorCode::PermissionDenied, terminal, "非本次占用、后端或操作"};
    LeaseOperation access(*owner);
    if (!access.entered()) return Error{ErrorCode::Busy, terminal, "租约正在使用"};
    const auto guard = owner->authorize(action);
    auto group = owner->protect(permit.expiry_);
    if (!group || owner != owner_)
        return Error{ErrorCode::StaleManifest, terminal, "操作前租约或许可已失效"};
    if (!guard || !guard->current() || !guard->revision || guard->revision != permit.revision_ ||
        terminal != endpoint.terminal || permit.session_.lock() != owner)
        return Error{ErrorCode::PermissionDenied, terminal, "权限或操作目标已变更"};
    if (serial && action == Action::Transmit && !operation.ready(guard->revision))
        return Error{ErrorCode::ReadbackFailed, terminal, "本次串口配置尚未通过回读"};
    access.track(*guard, owner_, permit.expiry_);
    auto result = access.apply(write);
    if (!result || !serial || action != Action::Configure) return result;
    // 读回结束时两种保护仍在，只有本次配置能恢复当前修订的发送资格。
    if (!owner->detection.boundProfile(permit.expiry_) || owner != owner_ || !guard->current() ||
        !operation.confirm(guard->revision))
        return Error{ErrorCode::StaleManifest, terminal, "配置或回读期间串口状态变化"};
    return {};
}
}
