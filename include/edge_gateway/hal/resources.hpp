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
    Untrusted, DigestMismatch, Incompatible, RestrictedRecovery, UpsUnavailable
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
};

struct LockHandle : Backend {
    virtual bool holds(const std::string& key, Generation generation) const = 0;
};

using Lock = std::unique_ptr<LockHandle>;
struct ExclusiveLocks : Backend {
    virtual Result<Lock> tryAcquire(const std::string& key, Generation generation) = 0;
};

struct Endpoint {
    std::string device, terminal;
    BackendKind kind = BackendKind::Unknown;
    std::set<std::string> keys;
    Generation generation = 0;
};

// 查询完成后保持策略读锁到本次操作结束，撤权或换代必须与写入互斥。
struct AccessGuard : Backend {
    const Generation revision;
    explicit AccessGuard(Generation value) : revision(value) {}
    // 仅检查本地撤销标志，不得在提交点重新发起阻塞查询。
    virtual bool current() const noexcept = 0;
};
struct AccessPolicy : Backend {
    // 拒绝时返回空指针。撤权后重新批准必须换用更高的编号。
    virtual std::unique_ptr<AccessGuard> grant(const Endpoint&, Action) const = 0;
};

class ResourceBackend;
class Assembler;
class Lease;
struct Ownership;

class WritePermit final {
    friend class Lease;
    std::weak_ptr<const Ownership> session_;
    Generation revision_ = 0;
    Action action_ = Action::Unknown;
    Deadline expiry_{};
    WritePermit(const std::shared_ptr<Ownership>&, Generation, Action, Deadline);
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
    Lease(Lease&&) noexcept = default;
    Lease& operator=(Lease&&) noexcept = default;

    Result<WritePermit> request(Action, Deadline expiry) const;
    bool holds(const std::string& terminal) const;
private:
    // 后端先完成所有阻塞准备，回调只做当前句柄的实际操作，不得保存或延后执行。
    Result<void> perform(WritePermit, const ResourceBackend& receiver,
                         const std::string& terminal, Action, const std::function<Result<void>()>& write) const;
};

Result<void> checkDeadline(const LiveState&, Deadline);

}
