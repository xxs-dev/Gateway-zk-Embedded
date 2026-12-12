#pragma once
#include "edge_gateway/station_dual_lan.hpp"
#include "edge_gateway/station_ups.hpp"
#include <memory>
#include "edge_gateway/station_agc_projection.hpp"
namespace edge_gateway {
struct StationSafetyHealth {
    LanHealth network;
    UpsHealth ups;
    std::shared_ptr<const StationAgcAvcSnapshot> stationAgcAvc;
};
// Starts read-only sampling only for an admitted station. Never configured through the HTTP API.
class StationSafetyRuntime {
  public:
    StationSafetyRuntime(std::string node, std::uint64_t generation, const std::string &profileSha256,
                         std::shared_ptr<const StationAgcReadModel> dispatch = {});
    ~StationSafetyRuntime();
    StationSafetyHealth snapshot() const;

  private:
    std::shared_ptr<const StationAgcReadModel> dispatch_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace edge_gateway
