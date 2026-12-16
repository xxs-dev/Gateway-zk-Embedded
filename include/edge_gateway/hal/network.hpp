#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

using ModemId = std::string;
enum class NetworkRole { Uplink, Maintenance, Cluster };
struct LinkEvidence {
    std::string interfaceName, physicalDevice;
    bool carrier = false;
};
enum class CellularStatus { Unknown, NoSim, Offline, Online };
struct NetworkPlan {
    NetworkRole role;
    LinkEvidence expected;
    bool dhcp;
    std::string addressCidr, gateway;
};
struct Network : Backend {
    virtual Result<LinkEvidence> resolve(NetworkRole) const = 0;
    virtual Result<CellularStatus> cellular(ModemId) const = 0;
    virtual Result<void> apply(const NetworkPlan&, const WritePermit&) = 0;
};

}
