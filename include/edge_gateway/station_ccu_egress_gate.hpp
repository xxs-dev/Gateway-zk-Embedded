#pragma once
#include "edge_gateway/station_ccu_ledger.hpp"
#include "edge_gateway/station_safety_runtime.hpp"
#include "edge_gateway/station_time_sync.hpp"
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

namespace edge_gateway {
enum class ControlDimension { ActivePower, ReactivePower, Breaker, Mode, ProtectionDomain };
struct PhysicalResourceKey {
    std::string stationId, physicalDeviceId;
    ControlDimension controlDimension = ControlDimension::ActivePower;
    bool operator<(const PhysicalResourceKey &b) const {
        return std::tie(stationId, physicalDeviceId, controlDimension) <
               std::tie(b.stationId, b.physicalDeviceId, b.controlDimension);
    }
};
// Immutable during one gate incarnation. Unlisted endpoints reserve the entire station.
class ConflictGraph {
    friend class StationCcuEgressGate;
    CcuId mappingEpoch_;
    std::string mappingDigest_;

  public:
    ConflictGraph(CcuId approvedEpoch, std::string approvedDigest)
        : mappingEpoch_(approvedEpoch), mappingDigest_(std::move(approvedDigest)) {}
    void add(const PhysicalResourceKey &key);
    void couple(const PhysicalResourceKey &a, const PhysicalResourceKey &b);
    std::set<std::string> expand(const std::string &station,
                                 const std::vector<PhysicalResourceKey> &keys) const;

  private:
    std::map<PhysicalResourceKey, std::set<PhysicalResourceKey>> adjacent_;
};
struct CcuCommand {
    PhysicalResourceKey resource;
    double target = 0;
    unsigned qualifier = 0;
};
struct CcuIntent {
    std::string subjectId, sessionId, source; // source is audit/binding, never a lock key
    CcuCommand command;
    std::vector<CcuCommand> steps; // approved ordered allocation; empty for a direct command
    // Exclusive absolute deadline on CcuChecks::monoMs, shared by every approved step.
    // Independent of the Select window and authority lease; zero grants no execution time.
    std::int64_t commandDeadlineMonoMs = 0;
};
struct CcuAuthority {
    CcuId term = 0, leaseEpoch = 0, mappingEpoch = 0, clockEpoch = 0;
    std::string ownerId, leaseToken, mappingDigest;
    std::int64_t leaseUntilMonoMs = 0;
};
struct CcuPermit {
    // Verified by independent providers, not copied from the incoming request by the gate.
    CcuAuthority exclusiveLease;
    bool fencingEffective = false;
    std::int64_t safetyUntilMonoMs = 0;
    ClockUsagePermit clock;
    StationSafetyHealth safety;
    bool protectionAllows = false;
};
struct PhysicalAttempt {
    CcuId txId = 0, parentTxId = 0, attemptNo = 0, term = 0;
    std::string mappingDigest, deviceCommandSeq;
    CcuCommand command;
};
enum class EvidenceKind {
    MatchedTerminalReceipt,
    AttributableDeviceSeq,
    CertifiedTerminalReadback,
    ProvenFinalReadback = CertifiedTerminalReadback,
    SameValueTelemetry,
    LateTelemetry,
    TransportAckOnly,
    LocalQueueCleared,
    Disconnected,
    TimedOut,
    OperatorObservation
};
enum class TerminalResult { Executed, ProvenNotSent, Rejected };
struct ReconciliationEvidence {
    EvidenceKind kind = EvidenceKind::SameValueTelemetry;
    CcuId txId = 0, attemptNo = 0;
    TerminalResult result = TerminalResult::Executed;
    std::string deviceCommandSeq, proof; // immutable evidence reference, never raw credentials
};
enum class ReconcileCode {
    Recorded,
    StorageUnavailable,
    NotPending,
    MismatchedAttempt,
    UnsupportedEvidence,
    UnverifiedEvidence,
    DrainUnproven
};
struct ReconcileResult {
    ReconcileCode code;
    explicit operator bool() const { return code == ReconcileCode::Recorded; }
};
struct CcuDrainReport {
    bool joined = false;
    // Last observable acceptance per layer; absence is recorded as unknown, never inferred.
    std::optional<CcuId> driverSequence, linkSequence, deviceSequence;
};
class IPhysicalWriteAdapter {
  public:
    virtual ~IPhysicalWriteAdapter() = default;
    virtual bool controlledCancellation() const = 0;
    virtual bool hiddenQueueOrRetry() const = 0;
    // Synchronous one-shot handoff only. No deferred sends/reconnects/retries outside the gate.
    virtual void dispatch(const PhysicalAttempt &) = 0;
    virtual CcuDrainReport cancelUndeliveredAndJoin() = 0; // local barrier, NOT terminal evidence
    // Trusted read-only verifier: must authenticate proof, exact original endpoint/attempt/result,
    // and device-side drain/no delayed retry. Never infer completion from transport/local drain.
    virtual bool verifyTerminalAndDrain(const PhysicalAttempt &, const ReconciliationEvidence &) = 0;
    virtual bool verifyClosedLoop(CcuId parent, bool safeAbort, const std::string &proof) = 0;
};
struct CcuChecks {
    // Nonblocking local clock read only; must not call into the gate or wait for revoke.
    std::function<std::int64_t()> monoMs = stationMonotonicMs;
    // Authenticated owner/lease and live mapping, P0 clock/LAN/UPS and interlocks. No cached grants.
    std::function<CcuPermit(const CcuAuthority &)> livePermit;
    std::function<bool(const CcuAuthority &, const CcuIntent &)> approvedIntent;
};
class StationCcuEgressGate {
  public:
    // Private station directory, independently supplied witness; commissioning is explicit.
    StationCcuEgressGate(std::string directory, std::string station, ConflictGraph graph, CcuChecks checks,
                         std::shared_ptr<IMonotonicAnchor> anchor, bool provisionEmpty = false);
    ~StationCcuEgressGate();
    bool healthy() const;
    bool isOpen() const;
    bool permits(const CcuAuthority &); // read live fencing/safety; grants no transaction or physical exit
    bool registerAdapter(std::shared_ptr<IPhysicalWriteAdapter>);
    bool open(const CcuAuthority &); // new, strictly higher term and lease epoch only
    bool revoke();                   // publishes closure before waiting for the shared physical-exit barrier
    void disconnect(const std::string &sessionId);
    CcuId select(const CcuAuthority &, const CcuIntent &, std::int64_t ttlMs);
    CcuId execute(CcuId selection, const CcuAuthority &, const CcuIntent &);
    CcuId child(CcuId parent, std::size_t approvedStep, const CcuAuthority &);
    bool dispatch(CcuId txId, const CcuAuthority &, const std::string &deviceCommandSeq = {});
    // Additional constraints can only narrow the normal CCU permit. Checked inside the physical barrier.
    bool dispatchChecked(CcuId, const CcuAuthority &, const std::string &deviceCommandSeq,
                         const std::function<bool(const CcuAuthority &,const CcuIntent &)> &finalCheck,
                         std::int64_t stepDeadlineMonoMs = INT64_MAX);
    bool markUnknown(CcuId txId, const std::string &reason);
    ReconcileResult reconcile(CcuId txId, const ReconciliationEvidence &);
    bool finish(CcuId txId, bool safeAbort, const std::string &proof);
    std::optional<CcuLedgerRow> query(CcuId txId); // sweeps expired, never-attempted reservations
    // Read-only evidence projection, including after finish() replaces the latest row's proof.
    bool hasExecutedReceipt(CcuId txId) const;
    bool hasMatchedReceipt(CcuId txId) const; // stricter IEC 104 ACTTERM contract

  private:
    // HA may persist a strictly newer term while still closed. A staged activation is
    // single-use, process-local and never reconstructed from the ledger or a mirror.
    friend class StationCoordHa;
    // HA must still have a fresh local mirror after the live CCU permit provider returns.
    bool dispatchChecked(CcuId, const CcuAuthority &, const std::string &deviceCommandSeq,
                         const std::function<bool(const CcuAuthority &, const CcuIntent &)> &finalCheck,
                         std::int64_t stepDeadlineMonoMs,
                         const std::function<bool(const CcuAuthority &, const CcuIntent &)> &afterPermit,
                         const std::function<bool()> &mirrorFreshAtClaim);
    std::optional<CcuMeta> haView(const std::string &station, const std::string &mapping);
    bool haFence(const CcuMeta &previous, CcuId term, const std::string &owner);
    bool haRenew(const CcuAuthority &previous, const CcuAuthority &next);
    bool haReady(const CcuAuthority &, const PhysicalResourceKey &);
    bool openImpl(const CcuAuthority &, bool staged);
    bool revokeLocked();
    void withdraw(CcuId term);
    CcuId lifecycleTerm_ = 0, stagedTerm_ = 0; // protected by lifecycle_, not the physical barrier
    bool allowed(const CcuAuthority &, bool requireOpen = true, std::int64_t *safeUntil = nullptr);
    bool witnessed();
    bool store(CcuLedgerRow, const CcuMeta &);
    void project(const CcuLedgerRow &);
    bool recover(const std::string &reason, const CcuDrainReport & = {});
    bool expireReservations();
    bool beforeCommandDeadline(std::int64_t deadline) const;
    bool confirmCompletedAllocation(CcuLedgerRow root);
    bool blocked(const std::set<std::string> &) const;
    bool approved(const CcuAuthority &, const CcuIntent &) const;
    std::string station_;
    ConflictGraph graph_;
    CcuChecks checks_;
    mutable std::mutex barrier_, lifecycle_;
    std::mutex handoff_; // revoke closes here before joining barrier_; never nest in reverse order
    std::atomic<bool> admitting_{false};
    std::map<CcuId, CcuLedgerRow> records_; // key = selectId for roots, txId for children
    std::map<CcuId, CcuId> txKeys_;
    std::set<CcuId> executedReceipts_, matchedReceipts_;
    std::set<CcuId> liveRoots_; // admission cost depends on reservations, not historical terminal rows
    std::map<CcuId, std::vector<CcuId>> children_;
    std::shared_ptr<IPhysicalWriteAdapter> adapter_;
    CcuAuthority active_;
    StationCcuLedger ledger_; // restore callback needs maps constructed above
};
} // namespace edge_gateway
