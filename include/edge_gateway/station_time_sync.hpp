#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace edge_gateway {
enum class StationTimeState { Normal, Warning, Desync };
enum class StationTimeReason {
    Startup,
    Recovering,
    Ok,
    OffsetWarning,
    OffsetInvalid,
    SourceUnlocked,
    Unauthorized,
    SystemUnlocked,
    ChainUntrusted,
    ChannelLost,
    Continuity,
    ClockStep,
    Expired,
    Measurement,
    Stopped
};
struct StationTimeObservation {
    std::int64_t monoMs = 0, wallMs = 0;
    double offsetMs = 0;
    bool sourceLocked = false, sourceAuthorized = false, systemLocked = false, phcChainTrusted = false;
    // Conservative bounds on the underlying measurement, independent of query/heartbeat age.
    std::int64_t measurementAgeMs = INT64_MAX;
    // Linux: both links must advance. Direct observations may instead provide a bounded capture interval.
    std::int64_t referenceUtcSec = 0, ingressTaiNs = 0;
    std::uint32_t errorBoundUs = UINT32_MAX;
    bool eventChannelHealthy = false;
    std::int64_t eventProofUntil = INT64_MAX; // a separately supervised event channel can have a shorter lease
    std::uint32_t gmTimeBaseIndicator = 0;    // published by the grandmaster, not inferred from offsets
    std::uint64_t collectorEpoch = 0, eventSeq = 0, clockStepEpoch = 0, sourceSwitchEpoch = 0;
};
struct StationEventWatermark {
    bool healthy = false;
    std::uint64_t collector = 0, seq = 0, step = 0, switched = 0;
    std::int64_t proofUntil = 0;
};
inline bool sameStationEvents(const StationEventWatermark &a, const StationEventWatermark &b) {
    return a.healthy && b.healthy && a.collector == b.collector && a.seq == b.seq && a.step == b.step &&
           a.switched == b.switched;
}
class StationTimeCollector {
  public:
    virtual ~StationTimeCollector() = default;
    virtual StationTimeObservation sample() = 0;
    virtual StationEventWatermark events() { return {}; }
};
struct StationTimeSnapshot {
    StationTimeState state = StationTimeState::Desync;
    std::uint64_t clockEpoch = 0;
    double offsetMs = 0;
    bool observed = false, permitActive = false;
    StationTimeReason reason = StationTimeReason::Startup;
    std::int64_t observationAgeMs = -1;
    bool historical = false, crossNodeComparable = false;
};
std::string stationTimeDiagnostic(const StationTimeSnapshot &);
std::int64_t stationMonotonicMs();
std::int64_t stationWallMs();
struct StationClockChallenge {
    std::uint64_t nonce = 0, epoch = 0;
    std::int64_t started = 0;
};
// Transport-neutral exchange. Only a mutually authenticated reply from the selected issuer may be
// handed to the callback. No remote absolute monotonic timestamp is compared to a local clock.
struct StationPermitRequest {
    std::uint64_t clientIncarnation, nonce, clockEpoch;
};
struct StationPermitReply {
    StationPermitRequest echo{};
    std::int64_t parentRemainingMs = 0;
};
class ClockUsagePermit {
  public:
    std::uint64_t serial() const { return nonce_; }
    std::uint64_t epoch() const { return epoch_; }
    std::int64_t deadline() const { return deadline_; }
    // Local receiver check; an independent outlet does not call a stopped remote projector/issuer.
    bool clientUsable(std::uint64_t expectedEpoch) const;

  private:
    friend class StationClockGuard;
    friend class StationPermitClient;
    std::uint64_t epoch_ = 0, nonce_ = 0;
    std::int64_t started_ = 0, deadline_ = 0;
    std::weak_ptr<const int> issuer_;
    std::weak_ptr<std::atomic<std::uint64_t>> clientFence_;
    std::uint64_t clientGeneration_ = 0;
    std::function<std::int64_t()> clientMono_;
};
class StationPermitClient {
  public:
    StationPermitClient(std::uint64_t durableClientIncarnation,
                        std::function<std::int64_t()> mono = stationMonotonicMs);
    void invalidate() { fence_->fetch_add(1); }
    StationPermitClient(const StationPermitClient &) = delete;
    ClockUsagePermit
    acquire(std::uint64_t expectedEpoch, std::uint32_t uncertaintyMs,
            const std::function<StationPermitReply(const StationPermitRequest &)> &authenticatedExchange);

  private:
    std::shared_ptr<std::atomic<std::uint64_t>> fence_ = std::make_shared<std::atomic<std::uint64_t>>(1);
    std::uint64_t incarnation_;
    std::atomic<std::uint64_t> nonce_{0};
    std::function<std::int64_t()> mono_;
};
class StationClockGuard {
  public:
    using Clock = std::function<std::int64_t()>;
    // incarnation is durably reserved per authority before starting the issuer; zero cannot issue.
    explicit StationClockGuard(std::uint64_t incarnation, Clock mono = stationMonotonicMs);
    void observe(const StationTimeObservation &);
    void poll(StationTimeCollector &);
    void collectorStopped();
    void observeEvents(const StationEventWatermark &);
    void notifyEvent(std::uint64_t collectorEpoch, std::uint64_t eventSeq, std::uint64_t step,
                     std::uint64_t switched);
    StationTimeSnapshot snapshot();
    // Read-only RT fence for a local permit already authenticated by usable(). Never grants a lease.
    bool localFenceOpen(std::uint64_t epoch, std::int64_t now) const noexcept {
        return epoch && rtEpoch_.load() == epoch && now < rtParentUntil_.load();
    }
    bool issuedHere(const ClockUsagePermit& p) const { return p.issuer_.lock() == identity_; }
    StationClockChallenge challenge();
    StationPermitReply answer(const StationPermitRequest &);
    ClockUsagePermit grant(const StationClockChallenge &, std::uint32_t uncertaintyMs = 0);
    bool usable(const ClockUsagePermit &, std::uint64_t expectedEpoch, std::int64_t notBefore = 0,
                std::int64_t before = INT64_MAX);

  private:
    bool advanceWatermark(const StationEventWatermark &);
    void interrupt(StationTimeReason);
    void observeLocked(const StationTimeObservation &);
    void fence();
    void publishRtFence();
    std::atomic<std::uint64_t> rtEpoch_{0};
    std::atomic<std::int64_t> rtParentUntil_{0};
    void expire(std::int64_t now);
    std::shared_ptr<const int> identity_ = std::make_shared<const int>(0);
    std::mutex mutex_;
    Clock mono_;
    StationTimeState state_ = StationTimeState::Desync;
    std::uint64_t epoch_, nonce_ = 0;
    StationTimeObservation last_{};
    StationEventWatermark high_{};
    StationTimeReason reason_ = StationTimeReason::Startup;
    bool continuityLost_ = false;
    std::int64_t eventAt_ = -1, measurementUntil_ = 0;
    std::int64_t parentUntil() const;
    std::int64_t activeUntil_ = 0;
    StationClockChallenge issued_{};
    int normalCount_ = 0;
    bool recovering_ = true, observed_ = false, expired_ = true;
};
struct StationProtocolQuality {
    bool valueValid, sourceTimeTrusted, crossNodeComparable;
    bool iec104IV, iec104NT, cp56IV, iec103TimeValid, mmsQInvalid, mmsClockNotSynchronized;
};
StationProtocolQuality stationProtocolQuality(std::uint8_t bits, bool hasDeviceTs, bool fresh);

// Commissioned chrony PHC refclock and PTP grandmaster (not inferred from the selected source).
// Event high-water marks are independent of the polling interval; missing proof fails closed.
struct StationTimeAuthority {
    std::string phcRefId, grandmasterId;
};
struct StationLinuxEvidence {
    std::string tracking, sources, pmc;
    bool kernelSynced = false;
    std::int64_t wallMs = 0, taiNs = 0;
    int kernelTaiOffset = 0;
};
StationTimeObservation parseStationLinuxEvidence(const StationLinuxEvidence &, const StationTimeAuthority &);
std::unique_ptr<StationTimeCollector> linuxStationTimeCollector(const StationTimeAuthority &);
} // namespace edge_gateway
