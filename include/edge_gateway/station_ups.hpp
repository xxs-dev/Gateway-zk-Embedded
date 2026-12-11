#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace edge_gateway {
enum class UpsSource { DioDryContact, ModbusReadOnly, SnmpV3ReadOnly };
enum class UpsState { InputLost, Normal, OnBattery, LowBattery, OrderedShutdown, RecoveryBlocked };
enum class UpsReason {
    NoSample,
    Debouncing,
    None,
    MainsLost,
    Low,
    DualLow,
    RuntimeCritical,
    EstimateExpired,
    RetainedLatch,
    LatchIo,
    ActionFailed,
    AwaitRevalidation
};
struct UpsReading {
    UpsSource source = UpsSource::DioDryContact;
    bool qualityGood = false, mains = false, bypass = false, low = false;
    std::optional<unsigned> remainingSeconds; // measured only, never a fabricated SOC
    std::uint64_t sampledMonoMs = 0;
};
using ReadOnlyUpsInput = std::function<UpsReading()>;
struct UpsConfig {
    UpsSource source = UpsSource::DioDryContact;
    unsigned debounceMs = 250, maxAgeMs = 2000, lowHoldMs = 1000, stableMainsMs = 30000;
    // >=30 minutes is a witnessed full-load discharge acceptance item, never a software estimate.
    unsigned conservativeBudgetSeconds = 0, criticalSeconds = 15; // zero = no DIO runtime prediction
};
struct UpsHealth {
    UpsState state = UpsState::InputLost;
    UpsReason reason = UpsReason::NoSample;
    bool allowNewDispatch = false, telemetryMeasured = false, watchdogBlocked = false;
    std::optional<bool> bypass;
    std::optional<unsigned> remainingSeconds;
    std::optional<std::uint64_t> outageSeconds;
};
struct ShutdownActions {
    // All hooks are synchronously acknowledged, bounded and idempotent for the persistent latch ID.
    // Handover requires independently verified peer health; unknown/dual-low -> local safe state.
    std::function<bool(bool allowHandover, bool expedited)> safeState;
    std::function<bool(bool expedited)> persistCommandsAndSoe;
    std::function<bool()> stopApplications, requestOsShutdown, retireOldAuthority;
};
struct UpsRevalidation {
    bool time = false, lan = false, interlocks = false, writeAuthority = false;
};
inline constexpr const char *stationUpsLatch = "/opt/modbus-gateway/data/station-ups-shutdown.lock";
inline constexpr const char *stationUpsIntent = "/opt/modbus-gateway/data/station-ups-shutdown.lock.pending";
class StationUps {
  public:
    StationUps(UpsConfig, std::string latchPath, std::string bootId, ShutdownActions);
    UpsHealth observe(const UpsReading &, std::optional<bool> peerLow, std::uint64_t monoMs);
    // Explicit call AFTER stable mains with fresh evidence; never resumes interrupted actions or replays a
    // command.
    bool recover(const UpsRevalidation &, std::uint64_t monoMs, std::uint64_t confirmedMonoMs);
    const UpsHealth &health() const { return health_; }

  private:
    void progressShutdown(bool handover, bool expedited, std::uint64_t now);
    UpsConfig cfg_;
    std::string path_, boot_;
    ShutdownActions actions_;
    UpsHealth health_;
    std::optional<std::uint64_t> outage_, lowSince_, stableSince_, candidateSince_, sample_;
    int candidate_ = -1, accepted_ = -1, stage_ = 0;
    bool latched_ = false, restarted_ = false, expedited_ = false, localOnly_ = false;
    UpsReason trigger_ = UpsReason::Low;
    std::uint64_t lastNow_ = 0;
};
const char *name(UpsState);
const char *name(UpsReason);
} // namespace edge_gateway
