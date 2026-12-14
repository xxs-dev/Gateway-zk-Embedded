#pragma once
#include "edge_gateway/agc_avc_realtime.hpp"
#include "edge_gateway/json_value.hpp"
#include "edge_gateway/station_ccu_ipc.hpp"
#include <memory>
#include <string>

namespace edge_gateway {
struct StationCoordDispatch {
    double activePowerKw{}, reactivePowerKvar{};
    std::uint64_t traceId{};
    std::string source;
    std::int64_t deadlineMonoMs{};
    std::uint64_t leaseEpoch{};
    std::int64_t permitUntilMonoMs{};
};

class StationCoordDispatchClient {
    StationCcuIpcClient ipc_;
  public:
    StationCoordDispatchClient(std::string socketPath, std::string peerId, std::string hmacKeyFile);
    CcuIpcReply dispatch(const StationCoordDispatch &) const;
    CcuIpcReply revoke(std::uint64_t leaseEpoch) const;
};

// Construction validates only. start() reserves a fresh clock incarnation and starts non-RT workers.
// An embedding host can supply its own independently supervised local clock guard.
class StationCoordDispatchIngress final : public AgcDispatchIngress {
    struct Impl;
    std::unique_ptr<Impl> impl_;
  public:
    // Shared by process startup and validation. A write profile always requires the inlet.
    static bool enabled(const json::JsonValue *stationRt, bool writing);
    // A supplied collector uses the same workers as Linux and must support events() during sample().
    StationCoordDispatchIngress(const json::JsonValue &stationRt, const std::string &station,
                                CcuId mappingEpoch, std::shared_ptr<StationClockGuard> guard = {},
                                std::unique_ptr<StationTimeCollector> collector = {});
    ~StationCoordDispatchIngress() override;
    bool boardQualified() const noexcept;
    void start();
    std::shared_ptr<StationClockGuard> clockGuard() const;
    AgcRtCommand command() noexcept override;
    ClockUsagePermit permit() noexcept override;
    bool authorized(const AgcRtCommand &) noexcept override;
    bool settlementCurrent(const AgcRtCommand &) noexcept override;
};
} // namespace edge_gateway
