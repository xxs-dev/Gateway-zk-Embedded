#pragma once
#include "edge_gateway/station_ups_storage.hpp"
#include <cstdint>
#include <functional>
#include <memory>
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
    InvalidLatch,
    InvalidProfile,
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
    bool diagnosticOnly = false;
};
enum class RecoveryPath { None, ColdRestartRecovery, CompletedShutdownRecovery, CancelledShutdownRecovery };
enum class OutageTiming { Unknown, NoOutage, ElapsedMonotonic };
struct UpsHealth {
    OutageTiming outageTimingBasis = OutageTiming::Unknown;
    UpsState state = UpsState::InputLost;
    UpsReason reason = UpsReason::NoSample;
    bool allowNewDispatch = false, telemetryMeasured = false, watchdogBlocked = false;
    std::optional<bool> bypass;
    std::optional<unsigned> remainingSeconds;
    std::optional<std::uint64_t> outageSeconds;
};
enum class StepStatus { Unknown, Pending, Done, Cancelled };
struct ShutdownActions {
    // All hooks are synchronously acknowledged, bounded and idempotent for the persistent latch ID.
    // Handover requires independently verified peer health; unknown/dual-low -> local safe state.
    std::function<bool(bool allowHandover, bool expedited)> safeState;
    std::function<bool(bool expedited)> persistCommandsAndSoe;
    std::function<bool()> stopApplications, requestOsShutdown, retireOldAuthority;
    // Read-only executor confirmation: cancellation is terminal and no prior step can still run.
    std::function<bool()> cancelledAndQuiescent = {};
    std::function<bool()> siteReady = {};
    // Read-only reconciliation for a step interrupted between sending and recording its ACK.
    std::function<StepStatus(unsigned)> reconcile = {};
};
struct UpsRevalidation {
    bool time = false, lan = false, interlocks = false, writeAuthority = false;
};
inline constexpr const char *stationUpsLatch = "/opt/modbus-gateway/data/station-ups-shutdown.lock";
inline constexpr const char *stationUpsIntent = "/opt/modbus-gateway/data/station-ups-shutdown.lock.pending";
class StationUps {
  public:
    StationUps(UpsConfig, std::string latchPath, std::string bootId, ShutdownActions,
               const std::string &runDirectory = stationUpsRunDirectory);
    StationUps(UpsConfig, std::shared_ptr<UpsLatchStore>, std::string bootId, ShutdownActions);
    ~StationUps() { store_->revoke(); }
    UpsHealth observe(const UpsReading &, std::optional<bool> peerLow, std::uint64_t monoMs);
    // Explicit call AFTER stable mains with fresh evidence; never resumes interrupted actions or replays a
    // command.
    bool recover(const UpsRevalidation &, std::uint64_t monoMs, std::uint64_t confirmedMonoMs,
                 const std::function<bool()> &finalRevalidation);
    const std::string &eventRecord() const { return event_; }
    RecoveryPath recoveryPath() const { return recovery_; }
    const UpsHealth &health() const { return health_; }

  private:
    bool grant(std::uint64_t now);
    void emergencySafe();
    void progressShutdown(bool handover, bool expedited);
    UpsConfig cfg_;
    std::shared_ptr<UpsLatchStore> store_;
    std::string boot_, event_, cancelled_;
    bool degraded_ = false, uncertain_ = false;
    unsigned copies_ = 0;
    bool powerReturn_ = false, invalid_ = false, retired_ = false;
    RecoveryPath recovery_ = RecoveryPath::None;
    ShutdownActions actions_;
    UpsHealth health_;
    std::optional<std::uint64_t> outage_, lowSince_, stableSince_, candidateSince_, sample_;
    int candidate_ = -1, accepted_ = -1, stage_ = 0;
    bool latched_ = false, restarted_ = false, expedited_ = false, localOnly_ = false;
    UpsReason trigger_ = UpsReason::Low;
    std::uint64_t lastNow_ = 0;
};
const char *name(OutageTiming);
const char *name(UpsState);
const char *name(UpsReason);
} // namespace edge_gateway
