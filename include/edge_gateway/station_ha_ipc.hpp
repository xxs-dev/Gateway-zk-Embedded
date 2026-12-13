#pragma once
#include "edge_gateway/station_ccu_ipc.hpp"

namespace edge_gateway {
// All endpoints use the same kernel monotonic domain and authenticated AF_UNIX transport.
struct StationHaGrant {
    std::string owner;
    CcuId term = 0;
    std::int64_t untilMonoMs = 0;
    bool live(const std::string &peer, CcuId expected) const;
};
class StationHaClient {
  public:
    StationHaClient(std::string station, std::string socket, std::string peer, std::string keyFile);
    std::optional<StationHaGrant> request(const std::string &operation, CcuId term = 0) const;
  private:
    std::string station_;
    StationCcuIpcClient ipc_;
};
void runStationHaWitness(const std::string &configPath, bool validate);
} // namespace edge_gateway
