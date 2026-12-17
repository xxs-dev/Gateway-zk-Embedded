#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include "edge_gateway/hal/linux/can.hpp"
#include "edge_gateway/models.hpp"

namespace edge_gateway::hal::bridge {

class CanHalBridge final {
    CanPort port_;
    std::string partition_;
    std::shared_ptr<LinuxCanBackend> bus_;
    Assembly assembly_;
    bool bound_ = false;
    bool listenOnly_;
    Lease& lease() { return assembly_.leases.at(port_.terminal); }
public:
    CanHalBridge(const StartupHalBridge&, const CanProtocolConfig&,
                 std::shared_ptr<CanOps> = std::make_shared<CanOps>());
    void bind();
    const std::string& partition() const { return partition_; }
    bool startupWrites() const { return port_.settings.startupWrites && !listenOnly_; }
    BusState state() const;
    std::optional<Frame> receive(int timeoutMs);
    void send(const Frame&, bool remote);
};

}
