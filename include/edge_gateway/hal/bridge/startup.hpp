#pragma once

#include "edge_gateway/hal/linux/hardware.hpp"
#include "edge_gateway/hal/linux/digital_io.hpp"
#include "edge_gateway/hal/release_gate.hpp"
#include <stdexcept>
#include <type_traits>

namespace edge_gateway::hal::bridge {

bool enabled();

class BridgeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline void require(bool valid, const std::string& reason) {
    if (!valid) throw BridgeError("HAL " + reason);
}

template<class T> T checked(Result<T> result) {
    if (!result) throw BridgeError("HAL " + result.error().resource + " " + result.error().reason);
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
