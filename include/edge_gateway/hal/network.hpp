#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

using ModemId = std::string;
enum class NetworkRole { Unknown, Uplink, Maintenance, Cluster };
struct LinkEvidence {
    std::string interfaceName, physicalDevice;
    bool carrier = false;
};
enum class CellularStatus { Unknown, NoSim, Offline, Online };
struct NetworkPlan {
    NetworkRole role = NetworkRole::Unknown;
    LinkEvidence expected;
    bool dhcp = false;
    std::string addressCidr, gateway;
};
struct Network : Backend {
    virtual Result<LinkEvidence> resolve(NetworkRole) const = 0;
    virtual Result<CellularStatus> cellular(ModemId) const = 0;
    virtual Result<void> apply(Lease&, const NetworkPlan&, const WritePermit&) = 0;
};

}
