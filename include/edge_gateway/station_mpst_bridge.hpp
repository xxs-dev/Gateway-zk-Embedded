#pragma once
#include <string>

namespace edge_gateway {
// SAS1 quality reasons. v11 has no clock authority: even a good value carries no cross-node permit.
enum class StationMpstQuality : int {
    Good = 1, SourceBad = 2, SourceStale = 3, Expired = 4, InvalidTime = 5,
    Unavailable = 6, Missing = 7, NonFinite = 8, AgeExceeded = 9
};
void runStationMpstBridge(const std::string &configPath, bool validate, bool once);
} // namespace edge_gateway
