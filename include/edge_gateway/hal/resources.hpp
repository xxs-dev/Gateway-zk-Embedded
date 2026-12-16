#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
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
    ErrorCode code;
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

enum class Action { Transmit, Configure, Output, RestoreClock, Backlight, Service };

// 只有业务授权方派生类可以签发许可。每次操作都要按当前代次和时间复核。
class WritePermit {
    friend class PermitIssuer;
    WritePermit(std::string resource, Generation generation, Deadline expiry, Action action)
        : resource_(std::move(resource)), generation_(generation), expiry_(expiry), action_(action) {}
    std::string resource_;
    Generation generation_;
    Deadline expiry_;
    Action action_;

public:
    Result<void> check(const std::string& resource, Generation current, Deadline now, Action action) const {
        if (!generation_ || generation_ != current || now >= expiry_)
            return Error{ErrorCode::StaleManifest, resource, "许可过期或代次变化"};
        if (resource.empty() || resource != resource_ || action != action_)
            return Error{ErrorCode::PermissionDenied, resource, "资源或操作未获授权"};
        return {};
    }
};

class PermitIssuer {
protected:
    static WritePermit issue(std::string resource, Generation generation, Deadline expiry, Action action) {
        return WritePermit(std::move(resource), generation, expiry, action);
    }
};

// 释放回调必须不抛异常。它持有资源所需的状态，不能依赖已经销毁的工厂。
class Lease {
    struct Ownership {
        std::string resource;
        Generation generation;
        std::function<void()> release;
        ~Ownership() { if (release) release(); }
    };
    std::unique_ptr<Ownership> owner_;

public:
    Lease(std::string resource, Generation generation, std::function<void()> release)
        : owner_(new Ownership{std::move(resource), generation, std::move(release)}) {}
    bool holds(const std::string& resource, Generation generation) const {
        return owner_ && owner_->release && generation && !resource.empty() &&
               owner_->resource == resource && owner_->generation == generation;
    }
    Result<void> authorize(const WritePermit& permit, Generation current, Deadline now, Action action) const {
        if (!owner_ || !owner_->release || owner_->generation != current)
            return Error{ErrorCode::StaleManifest, "lease", "租约失效"};
        return permit.check(owner_->resource, current, now, action);
    }
};

struct ExclusiveLocks : Backend {
    virtual Result<Lease> tryAcquire(const std::string& key, Generation generation) = 0;
};

}
