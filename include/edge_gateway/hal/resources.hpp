#pragma once

#include <chrono>
#include <functional>
#include <cstdint>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace edge_gateway::hal {

enum class ErrorCode {
    Unrecognized, Ambiguous, PendingConfirmation, InvalidProfile, Reserved,
    MissingCapability, Busy, PermissionDenied, StaleManifest, WrongVolume,
    InsufficientSpace, Timeout, ReadbackFailed, WrongBoard, ModeConflict,
    Untrusted, DigestMismatch, Incompatible, RestrictedRecovery, UpsUnavailable, TransactionConflict,
    AppliedAuditPending
};

struct Error {
    ErrorCode code = ErrorCode::Unrecognized;
    std::string resource;
    std::string reason;
};

template<class T>
class [[nodiscard]] Result {
public:
    Result(T value) : data_(std::move(value)) {}
    Result(Error error) : data_(std::move(error)) {}
    explicit operator bool() const { return std::holds_alternative<T>(data_); }
    T& value() { return std::get<T>(data_); }
    const T& value() const { return std::get<T>(data_); }
    const Error& error() const { return std::get<Error>(data_); }

private:
    std::variant<T, Error> data_;
};

template<>
class [[nodiscard]] Result<void> {
public:
    Result() = default;
    Result(Error error) : error_(std::move(error)) {}
    explicit operator bool() const { return !error_; }
    const Error& error() const { return error_.value(); }

private:
    std::optional<Error> error_;
};

using Deadline = std::chrono::steady_clock::time_point;
using Generation = std::uint64_t;
using PortId = std::string;
using LineId = std::string;
using InstanceId = std::string;

struct Backend {
    virtual ~Backend() = default;
};

enum class Action {
    Unknown, Transmit, Configure, Output, RestoreClock, Backlight, FeedWatchdog, Start, Stop, Restart
};
enum class BackendKind { Unknown, Serial, Can, GpioChip, Pca9555, InputKeys, SysfsGpio, Network, Service, Clock, Display, Watchdog };

struct LiveState : Backend {
    virtual Deadline now() const = 0;
    virtual Generation generation(const std::string& device) const = 0;
    // 与 now 使用同一单调时钟。只读本地时间，不阻塞、不调用外部逻辑。
    virtual Deadline commitTime() const noexcept = 0;
};

using Keys = std::set<std::string>;

struct WaitCancellation : Backend {
    // 只通知等待者，不取租约锁、不等待回调结束。
    virtual void signal() noexcept = 0;
};

// 提供方在同一临界区核对整组键、代次和本次占用编号。保护对象销毁前不得撤锁或交接。
// 任一键失效即撤销整组，重新取得相同键也必须换号，旧句柄只能释放自己的占用。
struct LockProtection : Backend {
    // 在原占用保护内登记。不能主动通知的提供方仍由等待循环分段核锁。
    virtual void notifyOnRelease(std::weak_ptr<WaitCancellation>) {}
};
using Protection = std::unique_ptr<LockProtection>;
struct LockHandle : Backend {
    virtual Protection protect(const Keys&, Generation) const = 0;
    virtual void release() noexcept = 0;
    bool holds(const std::string& key, Generation generation) const {
        return bool(protect({key}, generation));
    }
};

using Lock = std::unique_ptr<LockHandle>;
struct ExclusiveLocks : Backend {
    virtual Result<Lock> tryAcquire(const Keys&, Generation) = 0;
};

struct Endpoint {
    std::string device, terminal;
    BackendKind kind = BackendKind::Unknown;
    Keys keys;
    Generation generation = 0;
};

struct BoardId;
struct Rs485State;
// 从授权查询到动作结束持有策略读锁，覆盖端点、通用动作和换向专项审批。
// 撤权或换代必须与写入互斥，专项变更也必须更新修订号。
struct AccessGuard : Backend {
    const Generation revision;
    explicit AccessGuard(Generation value) : revision(value) {}
    // 仅检查本地撤销标志，不得在提交点重新发起阻塞查询。
    virtual bool current() const noexcept = 0;
    // 用当前读锁下的策略核准专项参数，不能再次申请另一把策略锁。
    virtual bool allowsIoctl(const BoardId&, const Endpoint&, const Rs485State&) const { return false; }
};
struct AccessPolicy : Backend {
    // 复核失败要保留换代或读取错误，不能当作没有权限。重新批准必须换用更高的编号。
    virtual Result<std::unique_ptr<AccessGuard>> grant(const Endpoint&, Action) const = 0;
};

class ResourceBackend;
class Assembler;
class Lease;
struct Ownership;

class WritePermit final {
    friend class Lease;
    std::weak_ptr<const Ownership> session_;
    Generation revision_ = 0, leaseNumber_ = 0;
    Action action_ = Action::Unknown;
    Deadline expiry_{};
    WritePermit(const std::shared_ptr<Ownership>&, Generation, Generation, Action, Deadline);
};

// 只有装配器能把已复核的句柄封装成租约，许可只弱引用本次独占会话。
class Lease final {
    friend class Assembler;
    friend class ResourceBackend;
    friend struct Serial;
    std::shared_ptr<Ownership> owner_;
    explicit Lease(std::shared_ptr<Ownership> owner) : owner_(std::move(owner)) {}
public:
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    ~Lease();
    Lease(Lease&&) noexcept;
    Lease& operator=(Lease&&) noexcept;

    // 回调中重复申请许可返回 Busy。holds 只认本线程已受保护的端子，重叠查询保守返回假。
    Result<WritePermit> request(Action, Deadline expiry) const;
    bool holds(const std::string& terminal) const;
    Keys physicalKeys() const;
private:
    // 后端先完成所有阻塞准备，回调只做当前句柄的实际操作，不得保存或延后执行。
    Result<void> perform(WritePermit, const ResourceBackend& receiver,
                         std::string terminal, Action, const std::function<Result<void>()>& write,
                         const Rs485State* requested = nullptr) const;
};

Result<void> checkDeadline(const LiveState&, Deadline);

}
