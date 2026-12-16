#pragma once

#include "edge_gateway/hal/resources.hpp"
#include <array>

namespace edge_gateway::hal {

using ScreenId = std::string;
struct ScreenPlan {
    std::string platform, connector, touch, font;
    std::array<double, 9> rotation{};
    int minBacklight = 0, maxBacklight = 0;
};
struct Display : Backend {
    virtual Result<ScreenPlan> resolve(ScreenId) const = 0;
    virtual Result<void> setBacklight(Lease&, ScreenId, int percent, const WritePermit&) = 0;
};

}
