#pragma once
#include "edge_gateway/agc_avc_controller.hpp"
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include <array>
#include <atomic>

namespace edge_gateway {
using AgcNs = std::int64_t; // receiver CLOCK_MONOTONIC nanoseconds, never a device timestamp
AgcNs agcMonotonicNs() noexcept;
AgcNs nextAgcRelease(AgcNs release, AgcNs now, AgcNs period) noexcept;
struct AgcRtClock {
    virtual ~AgcRtClock() = default;
    virtual AgcNs now() const noexcept = 0;
};
struct AgcSystemClock final : AgcRtClock {
    AgcNs now() const noexcept override { return agcMonotonicNs(); }
};
struct AgcRtCommand {
    std::uint64_t trace{}, lease{}; // authenticated dispatch, not values read from measurement points
    AgcNs received{}, deadline{}, leaseUntil{};
    double p{}, q{};
    bool matches(const AgcRtCommand &b) const noexcept {
        return trace == b.trace && lease == b.lease && received == b.received && deadline == b.deadline &&
               leaseUntil == b.leaseUntil && p == b.p && q == b.q;
    }
};
struct AgcRtPcs {
    double soc{}, actualP{}, actualQ{}, charge{}, discharge{}, kvar{};
    bool ready{};
};
struct AgcRealtimeSnapshot {
    std::uint64_t observationVersion{}, pollSeq{}, epoch{}, permit{}, generation{}, ringTail{}, faultEpoch{};
    AgcNs sampled{}, sampleUntil{}, permitUntil{};
    bool quality{}, interlocked{}; // true interlocked means blocked
    double pccP{}, pccQ{};
    AgcRtCommand command;
    std::size_t count{};
    std::array<AgcRtPcs, agcMaxPcs> pcs{};
};
static_assert(std::is_trivially_copyable<AgcRealtimeSnapshot>::value);
struct AgcRtTarget {
    double p{}, q{};
};
struct AgcSubmission {
    std::uint64_t transaction{}, fence{}, confirmedGen{};
    AgcRealtimeSnapshot snapshot;
    AgcNs computed{};
    bool diagnosticOnly{};
    std::array<AgcRtTarget, agcMaxPcs> outputs{};
};
class AgcAvcRealtimeEngine;
enum class AgcLiveCheck { Permitted, Superseded, Denied };
class AgcRtBus {
  public:
    virtual ~AgcRtBus() = default;
    // Single NRT adapter, single RT consumer. current() may only read lock-free fences.
    virtual AgcRealtimeSnapshot read() = 0;
    virtual bool current(const AgcRealtimeSnapshot &, AgcNs) const noexcept = 0;
    // Submitter only: independently read the current lease, interlocks and original permit.
    virtual bool outletPermitted(const AgcRealtimeSnapshot &, AgcNs) = 0;
    // NRT only, after a Gate txId. This check can never authorize a send.
    virtual bool settlementCurrent(const AgcRealtimeSnapshot &s, AgcNs now) {
        return outletPermitted(s, now);
    }
    // Acquire the adapter's processed watermark before reading fault/authority fences.
    virtual std::uint64_t settlementDrainedThrough() const noexcept { return 0; }
    virtual std::uint64_t settlementPublished() const noexcept { return 0; }
    virtual AgcLiveCheck checkOutlet(const AgcRealtimeSnapshot &s, AgcNs now) {
        return outletPermitted(s, now) ? AgcLiveCheck::Permitted : AgcLiveCheck::Denied;
    }

  protected:
    bool settling() const noexcept;
    void signalFault(const AgcRealtimeSnapshot &) noexcept;

  private:
    friend class AgcAvcRealtimeEngine;
    AgcAvcRealtimeEngine *consumer_{}; // bound before starting the single adapter; detached after join
};
class AgcDispatchIngress {
  public:
    virtual ~AgcDispatchIngress() = default;
    virtual AgcRtCommand command() = 0;
    virtual ClockUsagePermit permit() = 0;
    virtual bool authorized(const AgcRtCommand &) = 0;
    virtual bool settlementCurrent(const AgcRtCommand &cmd) { return authorized(cmd); }
};
// One authenticated aggregate SAS1 feed; the adapter compiles semantic point codes once at startup.
class AgcRingAdapter final : public AgcRtBus {
  public:
    static std::vector<std::string> bindings(const AgcAvcConfig &);
    AgcRingAdapter(StationAtomicSampleRing &, std::shared_ptr<StationClockGuard>, AgcDispatchIngress &,
                   const AgcAvcConfig &, const AgcRtClock &, std::uint32_t skewMs, std::uint32_t budgetUs);
    // Startup only: pin the approved SAS1 mapping instead of learning it from the first record.
    void bindMapping(std::uint64_t epoch) { mapping_ = epoch; }
    AgcRealtimeSnapshot read() override;
    bool current(const AgcRealtimeSnapshot &, AgcNs) const noexcept override;
    bool outletPermitted(const AgcRealtimeSnapshot &, AgcNs) override;
    bool settlementCurrent(const AgcRealtimeSnapshot &, AgcNs) override;
    std::uint64_t settlementDrainedThrough() const noexcept override;
    std::uint64_t settlementPublished() const noexcept override;
    AgcLiveCheck checkOutlet(const AgcRealtimeSnapshot &, AgcNs) override;

  private:
    StationAtomicSampleRing &ring_;
    std::shared_ptr<StationClockGuard> guard_;
    AgcDispatchIngress &ingress_;
    const AgcRtClock &clock_;
    const std::uint32_t skew_, budget_, maxAge_;
    std::uint64_t authorityId_{}, mapping_{}; // one authenticated ring and one commissioned point set per adapter
    std::uint64_t boundLease_{}, boundPermit_{}; // last authority window, raised on faults
    std::int64_t faultReceiptMs_{-1};
    std::vector<std::string> codes_;
    std::vector<CommittedStationSample> samples_;
    AgcRealtimeSnapshot previous_{};  // adapter-owned; pollSeq is diagnostic, not authority
    bool wasAuthorized_{}, wasUsable_{};
    std::atomic<std::uint64_t> revision_{0}, drainedTail_{0};
    std::mutex gate_;
    ClockUsagePermit latestPermit_;
};
enum class AgcRtResult {
    Idle,
    Shadow,
    Queued,
    Submitted,
    Invalid,
    Deadline,
    Overrun,
    Full,
    Frozen,
    Revoked,
    Unknown
};
struct AgcRtCounters {
    std::atomic<std::uint64_t> deadlines{0}, full{0}, invalid{0}, barriers{0}, shadow{0}, submissions{0},
        discarded{0}, conflicts{0}, faultEpoch{0};
    std::atomic<std::uint64_t> lastAttempt{0},
        drainThrough{0};                              // transaction high-watermarks, including unknown ACKs
    std::array<std::uint64_t, 64> cycleUsHistogram{}; // control-owned, read after join
};
class AgcRtOutlet {
  public:
    virtual ~AgcRtOutlet() = default;
    // Simulated CCU only in P0. The terminal must check the ticket at acceptance, not cache a prior decision.
    virtual bool accept(const AgcSubmission &, const AgcAvcRealtimeEngine &) = 0;
    struct Receipt {
        enum State { Confirmed, NotSent, Unknown } state;
        std::int64_t settleDeadlineMs = 0; // original absolute coord cutoff, never restarted at ACK
    };
    // Legacy outlets cannot prove that an unsuccessful exchange sent zero submit bytes.
    virtual Receipt deliver(const AgcSubmission &tx, const AgcAvcRealtimeEngine &engine) {
        return {accept(tx, engine) ? Receipt::Confirmed : Receipt::Unknown};
    }
};
class AgcAvcRealtimeEngine {
  public:
    static constexpr std::size_t queueCapacity = 8;
    AgcAvcRealtimeEngine(AgcAvcConfig, AgcRtBus &, const AgcRtClock &, unsigned missLimit = 2);
    ~AgcAvcRealtimeEngine();
    void bootstrapComplete(bool eligible) { eligible_.store(eligible); }  // before control loop starts
    void adapt();                                                         // adapter only
    AgcRtResult cycle(AgcNs release, AgcNs *computed = nullptr) noexcept;                            // RT only
    AgcRtResult submitOne(AgcRtOutlet *, AgcSubmission *audit = nullptr); // submitter only; never retries
    // Submitter/outlet only. Never extend this authority beyond the original local permit.
    bool ticketLive(const AgcSubmission &) const noexcept;
    std::uint64_t confirmedGeneration() const noexcept { return confirmedGen_.load(); }
    AgcNs period() const { return period_; }
    void pretouch() noexcept; // before workers leave startup barrier
    AgcRtCounters counters;

  private:
    friend class AgcRtBus;
    friend class StationCoordCcuBridge;
    // Only the coord bridge may start this phase, on an authenticated nonzero Gate txId.
    mutable std::atomic<std::uint64_t> settling_{0};
    bool settlementLive(const AgcSubmission &, std::int64_t settleDeadlineMs, bool final = false) const noexcept;
    void fault(const AgcRealtimeSnapshot &) noexcept;
    void withdraw(std::uint64_t lease, std::uint64_t permit) noexcept;
    // Adapter-owned high water: one authenticated authority/domain per engine. Old keys never reopen.
    AgcRtCommand accepted_{};
    std::uint64_t acceptedPermit_{};
    std::atomic<std::uint64_t> consumedTrace_{0};
    AgcRtBus &bus_;
    const AgcRtClock &clock_;
    AgcAvcController controller_;
    AgcAvcCycleInput input_;
    const AgcNs period_;
    const unsigned missLimit_;
    const bool shadow_;
    std::array<AgcRealtimeSnapshot, 3> slots_{};
    unsigned writer_{0}, reader_{2};
    std::atomic<unsigned> middle_{1}; // dirty bit 4; exchange transfers exclusive slot ownership
    std::array<AgcSubmission, queueCapacity> queue_{};
    std::atomic<std::uint64_t> head_{0}, tail_{0}, fence_{1}, published_{0};
    // Control owns deadlines. At most queueCapacity queued plus one dequeued transaction can be live.
    std::array<AgcNs, queueCapacity + 1> originalDeadlines_{};
    std::atomic<std::uint64_t> inFlight_{0};
    AgcLiveCheck authorizedTicket(const AgcSubmission &) const noexcept;
    bool expired(const AgcRealtimeSnapshot &, AgcNs) const noexcept;
    void latchDeadline(bool withdrawn = false) noexcept;
    std::atomic<bool> eligible_{false}, frozen_{false};
    AgcNs lastReceived_{};
    std::uint64_t lastTrace_{}, minPermit_{}, minLease_{}, minVersion_{};
    std::uint64_t previousPermit_{}, previousLease_{};
    // The confirmed transaction ID is the monotone baseline generation; gaps are unsent slots.
    std::atomic<std::uint64_t> confirmedGen_{0}, staleProposal_{0}, outletLeaseFloor_{0}, outletPermitFloor_{0};
    // Control-owned; room for every queued slot, one in flight, and the last completed proposal.
    std::array<AgcAvcController::Baseline, queueCapacity + 2> proposals_{};
    AgcAvcController::Baseline confirmed_{};
    std::uint64_t confirmedTransaction_{}, controlFence_{}, lastComputedVersion_{};
    std::array<AgcRtTarget, agcMaxPcs> lastOutputs_{};
    unsigned misses_{};
    bool valid(const AgcRealtimeSnapshot &, AgcNs) const noexcept;
    AgcRtResult revoke(AgcRtResult, const AgcRealtimeSnapshot &, bool latch) noexcept;
};
} // namespace edge_gateway
