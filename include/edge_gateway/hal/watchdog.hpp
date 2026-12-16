#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

using WatchdogId = std::string;
enum class OwnerPolicy { Unknown, Init, Vendor, Gateway };
struct Watchdog : Backend {
    virtual Result<OwnerPolicy> owner(WatchdogId) const = 0;
    virtual Result<void> acquire(Lease&, OwnerPolicy) = 0;
    virtual Result<void> feed(Lease&, const WritePermit&) = 0;
};

}
