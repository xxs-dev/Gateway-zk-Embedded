#pragma once
#include "edge_gateway/station_dual_lan.hpp"
#include "edge_gateway/station_ups.hpp"
#include <memory>
namespace edge_gateway {
struct StationSafetyHealth {
    LanHealth network;
    UpsHealth ups;
};
// Starts read-only sampling only for an admitted station. Never configured through the HTTP API.
class StationSafetyRuntime {
  public:
    StationSafetyRuntime(std::string node, std::uint64_t generation, const std::string &profileSha256);
    ~StationSafetyRuntime();
    StationSafetyHealth snapshot() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace edge_gateway
