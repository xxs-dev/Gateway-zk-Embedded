#pragma once

#include "edge_gateway/hal/linux/hardware.hpp"
#include "edge_gateway/hal/linux/digital_io.hpp"
#include "edge_gateway/hal/release_gate.hpp"
#include <stdexcept>
#include <type_traits>

namespace edge_gateway::hal::bridge {

bool enabled();

enum class BridgeErrorKind { ConfigRejected, TransientFailure };

class BridgeError : public std::runtime_error {
public:
    explicit BridgeError(const std::string& reason, BridgeErrorKind kind = BridgeErrorKind::ConfigRejected)
        : std::runtime_error(reason), kind(kind) {}
    const BridgeErrorKind kind;
};

inline void requireAvailable(bool available, const std::string& reason) {
    if (!available) throw BridgeError("HAL " + reason, BridgeErrorKind::TransientFailure);
}

inline void require(bool valid, const std::string& reason) {
    if (!valid) throw BridgeError("HAL " + reason);
}

template<class T> T checked(Result<T> result) {
    if (!result) {
        const auto& error = result.error();
        const auto reason = "HAL " + error.resource + " " + error.reason;
        // 只有确定的配置、能力和授权拒绝才停止自动重试。资源占用、读回失败等仍拒绝本次启动。
        switch (error.code) {
        case ErrorCode::InvalidProfile:
        case ErrorCode::Ambiguous:
        case ErrorCode::PendingConfirmation:
        case ErrorCode::Reserved:
        case ErrorCode::MissingCapability:
        case ErrorCode::PermissionDenied:
        case ErrorCode::WrongBoard:
        case ErrorCode::ModeConflict:
        case ErrorCode::Untrusted:
        case ErrorCode::DigestMismatch:
        case ErrorCode::Incompatible:
            throw BridgeError(reason);
        default:
            throw BridgeError(reason, BridgeErrorKind::TransientFailure);
        }
    }
    if constexpr (!std::is_void_v<T>) return std::move(result.value());
}

struct StartupHalBridge {
    Detection detected;
    std::shared_ptr<ResourceManager> manager;
    std::map<int, LineId> points;
    std::map<LineId, LinuxLine> lines;
    static StartupHalBridge load();
    const Profile& profile() const { return *checked(detected.boundProfile()); }
    Assembly acquire(const Keys&, const Registry&) const;
};

inline WritePermit permit(Lease& lease, Action action, int milliseconds = 1000) {
    return checked(lease.request(action, std::chrono::steady_clock::now() +
                                         std::chrono::milliseconds(milliseconds)));
}

}
