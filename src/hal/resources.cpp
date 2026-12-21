#include "ownership.hpp"

namespace edge_gateway::hal {

Protection Ownership::protect(Deadline expiry) const {
    if (!handle || endpoint.keys.empty() || !lock) return {};
    auto group = lock->protect(endpoint.keys, endpoint.generation);
    if (!group || !detection.boundProfile(expiry)) return {};
    return group;
}

Result<std::unique_ptr<AccessGuard>> Ownership::authorize(Action action) const {
    const Error denied{ErrorCode::PermissionDenied, endpoint.terminal, "缺少该操作的当前授权"};
    if (!allowed.count(action)) return denied;
    auto guard = manager->grant(endpoint, action);
    if (!guard) return guard.error();
    if (!guard.value() || !guard.value()->revision) return denied;
    // 同一策略读锁覆盖普通权限和本次物理端口的冻结换向参数，发送也要复核。
    if (serialDirection && serialDirection->direction == Rs485Mode::Ioctl &&
        !guard.value()->allowsIoctl(detection.board, endpoint, *serialDirection)) return denied;
    return guard;
}

namespace {
thread_local Ownership* pending = nullptr;

void drain() noexcept {
    while (pending) {
        auto* owner = pending;
        pending = owner->nextRelease;
        delete owner;
    }
}

class LeaseOperation {
    static thread_local LeaseOperation* current_;
    LockTableScope scope_;
    Ownership& owner_;
    bool protected_ = false;
    const AccessGuard* policy_ = nullptr;
    const Generation session_;
    Deadline expiry_ = Deadline::max();
    Protection group_;
    bool occupied_ = false;
public:
    explicit LeaseOperation(Ownership& owner) : owner_(owner), session_(owner.session.load()) {
        if (scope_.entered() && !owner_.inUse.test_and_set()) {
            current_ = this;
            occupied_ = true;
        }
    }
    Generation number() const { return session_; }
    bool entered() const { return current_ == this; }
    bool alive() const { return session_ && owner_.session.load() == session_; }
    bool protectRead() {
        group_ = owner_.protect();
        return group_ && alive();
    }
    static bool holds(const Ownership& owner) {
        return current_ && current_->protected_ && &current_->owner_ == &owner && current_->alive();
    }
    void track(const AccessGuard& policy, Deadline expiry) {
        policy_ = &policy;
        expiry_ = expiry;
    }
    static bool current(const ResourceBackend& backend, const HeldResource& handle) {
        auto* operation = current_;
        if (!operation || !operation->protected_) return false;
        const auto& owner = operation->owner_;
        return owner.backend.get() == &backend && owner.handle.get() == &handle &&
               owner.detection.boundProfile(operation->expiry_) &&
               (!operation->policy_ || operation->policy_->current()) && operation->alive();
    }
    static Deadline limit(Deadline deadline) {
        using namespace std::chrono;
        if (!current_ || !current_->protected_) return steady_clock::now();
        const auto& detection = current_->owner_.detection;
        const auto expiry = std::min(detection.expires(), current_->expiry_);
        if (expiry == Deadline::max()) return deadline;
        // 装机时钟可由调用方提供，按剩余时长换算到 poll 使用的单调时钟。
        const auto start = steady_clock::now();
        const auto now = detection.state()->now();
        if (!current_->alive() || now >= expiry || deadline <= start) return start;
        const auto remaining = expiry - now;
        return remaining < deadline - start ? start + remaining : deadline;
    }
    static Result<void> wait(const ResourceBackend& backend, const HeldResource& handle, Deadline& deadline,
                             std::weak_ptr<WaitCancellation> cancellation,
                             const std::function<Result<void>(Deadline)>& poll) {
        using namespace std::chrono;
        const Error stale{ErrorCode::StaleManifest, "lease", "等待期间租约失效"};
        auto* operation = current_;
        if (!current(backend, handle) || operation->policy_ || !operation->group_) return stale;
        auto& owner = operation->owner_;
        deadline = limit(deadline);
        operation->group_->notifyOnRelease(std::move(cancellation));
        operation->protected_ = false;
        operation->group_.reset();
        operation->occupied_ = false;
        owner.inUse.clear();
        // 等待时不持有整组保护。每段等待前短暂核对原锁，撤锁后即使没有数据也能退出。
        for (;;) {
            if (!operation->alive() || !owner.detection.boundProfile() || !operation->alive()) return stale;
            if (!owner.lock->protect(owner.endpoint.keys, owner.endpoint.generation)) return stale;
            // 上一次回调若清理了其他输出，不能让它一直等到本次读收到数据才归位。
            drain();
            if (!operation->alive()) return stale;
            auto result = poll(std::min(deadline, steady_clock::now() + milliseconds(10)));
            if (result) break;
            if (result.error().code != ErrorCode::Timeout || steady_clock::now() >= deadline) return result;
        }
        if (owner.inUse.test_and_set()) return Error{ErrorCode::Busy, "lease", "设备正在使用"};
        operation->occupied_ = true;
        if (!operation->protectRead()) return stale;
        operation->protected_ = true;
        if (steady_clock::now() >= deadline) return Error{ErrorCode::Timeout, "lease", "读取已超时"};
        return {};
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
        group_.reset();
        current_ = nullptr;
        if (occupied_) owner_.inUse.clear();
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
    void invalidate() {
        std::lock_guard guard(owner_.serialMutex);
        owner_.readyRevision = 0;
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

thread_local bool LockTableScope::active_ = false;

LockTableScope::LockTableScope() noexcept : entered_(!active_) {
    if (entered_) active_ = true;
}

LockTableScope::~LockTableScope() {
    if (!entered_) return;
    // 归位回调仍可能清除其他租约，排空之前继续拦截重入。
    drain();
    active_ = false;
}

void Ownership::release(Ownership* owner) noexcept {
    // 单独销毁时在这里归位，嵌套销毁时留给外层解锁后归位。
    LockTableScope scope;
    owner->nextRelease = pending;
    pending = owner;
}

Lease::~Lease() {
    if (owner_) owner_->session.store(0);
}

Lease::Lease(Lease&& other) noexcept : owner_(std::move(other.owner_)) {
    if (owner_) ++owner_->session;
}

Lease& Lease::operator=(Lease&& other) noexcept {
    if (this == &other) return *this;
    // 先换号再交接。返回引用求值后才释放旧资源，通知可能已清空目标所在容器。
    auto previous = std::move(owner_);
    if (previous) previous->session.store(0);
    auto incoming = std::move(other.owner_);
    if (incoming) ++incoming->session;
    owner_ = std::move(incoming);
    return *this;
}

Deadline ResourceBackend::limitWait(Deadline deadline) const {
    return LeaseOperation::limit(deadline);
}

Result<void> ResourceBackend::waitReadable(const HeldResource& held, Deadline& deadline,
                                           std::weak_ptr<WaitCancellation> cancellation,
                                           const std::function<Result<void>(Deadline)>& poll) const {
    return LeaseOperation::wait(*this, held, deadline, std::move(cancellation), poll);
}

WritePermit::WritePermit(const std::shared_ptr<Ownership>& owner, Generation number, Generation revision,
                         Action action, Deadline expiry)
    : session_(owner), revision_(revision), leaseNumber_(number), action_(action), expiry_(expiry) {}

Result<void> ResourceBackend::access(const std::weak_ptr<Ownership>& active, const Operation& read) const {
    auto owner = active.lock();
    if (!owner || !owner->published.load())
        return Error{ErrorCode::PermissionDenied, "lease", "端子未装配"};
    return accessOwned(std::move(owner), read);
}

bool ResourceBackend::current(const HeldResource& handle) const {
    return LeaseOperation::current(*this, handle);
}

Result<void> ResourceBackend::access(const Lease& lease, const Operation& read) const {
    return accessOwned(lease.owner_, read);
}

Result<void> ResourceBackend::accessOwned(std::shared_ptr<Ownership> owner, const Operation& read) const {
    if (!owner || owner->backend.get() != this)
        return Error{ErrorCode::PermissionDenied, "lease", "句柄不属于当前后端"};
    LeaseOperation operation(*owner);
    if (!operation.entered()) return Error{ErrorCode::Busy, owner->endpoint.terminal, "租约正在使用"};
    if (!operation.protectRead())
        return Error{ErrorCode::StaleManifest, owner->endpoint.terminal, "读取前租约失效"};
    return operation.apply([&]() -> Result<void> {
        auto result = read(*owner->handle);
        if (result && !current(*owner->handle))
            return Error{ErrorCode::StaleManifest, owner->endpoint.terminal, "发布前租约失效"};
        return result;
    });
}

Result<void> ResourceBackend::change(const Lease& lease, const WritePermit& permit, Action action,
                                     const Operation& write) const {
    const auto owner = lease.owner_;
    if (!owner) return Error{ErrorCode::StaleManifest, "lease", "租约已结束"};
    return perform(lease, permit, owner->endpoint.terminal, action, [&] { return write(*owner->handle); });
}

Keys Lease::physicalKeys() const {
    return owner_ ? owner_->endpoint.keys : Keys{};
}

bool Lease::holds(const std::string& terminal) const {
    const auto owner = owner_;
    if (!owner || owner->endpoint.terminal != terminal) return false;
    LeaseOperation operation(*owner);
    if (!operation.entered()) return LeaseOperation::holds(*owner);
    return owner->protect() && operation.alive();
}

Result<WritePermit> Lease::request(Action action, Deadline expiry) const {
    const auto owner = owner_;
    if (!owner || expiry > owner->detection.expires())
        return Error{ErrorCode::StaleManifest, "lease", "租约失效或许可超出绑定期限"};
    const auto& endpoint = owner->endpoint;
    LeaseOperation operation(*owner);
    if (!operation.entered()) return Error{ErrorCode::Busy, endpoint.terminal, "租约正在使用"};
    auto authorization = owner->authorize(action);
    if (!authorization) return authorization.error();
    const auto& guard = authorization.value();
    auto group = owner->protect(expiry);
    if (!group || !operation.alive())
        return Error{ErrorCode::StaleManifest, endpoint.terminal, "查询期间租约或许可失效"};
    if (!guard->current())
        return Error{ErrorCode::PermissionDenied, endpoint.terminal, "签发前授权已变更"};
    if (!operation.alive()) return Error{ErrorCode::StaleManifest, endpoint.terminal, "签发期间租约已移交"};
    return WritePermit(owner, operation.number(), guard->revision, action, expiry);
}

Result<void> Lease::perform(WritePermit permit, const ResourceBackend& receiver,
                            std::string terminal, Action action,
                            const std::function<Result<void>()>& write, const Rs485State* requested) const {
    const auto owner = owner_;
    if (!owner) return Error{ErrorCode::StaleManifest, "lease", "租约已结束"};
    const auto& endpoint = owner->endpoint;
    LeaseOperation access(*owner);
    SerialOperation operation(*owner);
    const bool serial = owner->serialDirection.has_value();
    if (serial && !operation.enter(action))
        return Error{ErrorCode::Busy, terminal, "串口正在配置或发送"};
    if (serial && action == Action::Configure &&
        (!requested || !verifyReadback(*owner->serialDirection, *requested)))
        return Error{ErrorCode::PermissionDenied, terminal, "打开参数与批准的换向配置不符"};
    if (!write || terminal != endpoint.terminal || owner->backend.get() != &receiver ||
        permit.session_.lock() != owner || permit.leaseNumber_ != access.number() ||
        permit.action_ != action || !owner->allowed.count(action))
        return Error{ErrorCode::PermissionDenied, terminal, "非本次占用、后端或操作"};
    if (!access.entered()) return Error{ErrorCode::Busy, terminal, "租约正在使用"};
    const auto authorization = owner->authorize(action);
    if (!authorization) return authorization.error();
    const auto& guard = authorization.value();
    auto group = owner->protect(permit.expiry_);
    if (!group || !access.alive())
        return Error{ErrorCode::StaleManifest, terminal, "操作前租约或许可已失效"};
    if (!guard || !guard->current() || !guard->revision || guard->revision != permit.revision_ ||
        terminal != endpoint.terminal || permit.session_.lock() != owner)
        return Error{ErrorCode::PermissionDenied, terminal, "权限或操作目标已变更"};
    if (serial && action == Action::Transmit && !operation.ready(guard->revision))
        return Error{ErrorCode::ReadbackFailed, terminal, "本次串口配置尚未通过回读"};
    if (!access.alive()) return Error{ErrorCode::StaleManifest, terminal, "操作前租约已移交"};
    access.track(*guard, permit.expiry_);
    auto result = access.apply(write);
    if (serial && action == Action::Transmit && !result && result.error().code == ErrorCode::ReadbackFailed)
        operation.invalidate();
    if (!result || !serial || action != Action::Configure) return result;
    // 读回结束时两种保护仍在，只有本次配置能恢复当前修订的发送资格。
    if (!owner->detection.boundProfile(permit.expiry_) || !guard->current() || !access.alive() ||
        !operation.confirm(guard->revision))
        return Error{ErrorCode::StaleManifest, terminal, "配置或回读期间串口状态变化"};
    return {};
}
}
