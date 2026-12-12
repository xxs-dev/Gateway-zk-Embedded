#pragma once
#include "edge_gateway/station_telemetry_transport.hpp"
#include <map>


namespace edge_gateway::scada {
using telemetry::Bytes;
using telemetry::Number;
using telemetry::Key;

// Offline projection: only mapping and screen bindings, no arbitrary archive members.
struct SignedPackage {
    std::map<std::string, std::string> files;
    std::string signatureHex;
};
class PackageStore {
    std::string directory_, publicKey_;
  public:
    PackageStore(std::string privateDirectory, std::string ed25519PublicHex);
    std::string install(const SignedPackage &) const;
    std::string verifiedDigest() const;
};

struct Term {
    std::string node;
    Number epoch = 0;
};
bool operator==(const Term &, const Term &);
struct Wal {
    Term primary;
    std::string synchronousStandbyNames, flushSource, synchronousCommit;
    Number commitLsn = 0, localFlush = 0, replicaFlush = 0, replay = 0;
    bool fsync = false, connected = false, walSpace = false, flushKnown = false;
    bool immediateRead = false;
};
// Empty reason only for a synchronous confirmation, never for ordinary telemetry.
std::string syncRefusal(const Wal &, const Term &, const std::string &approved, Number protectedLsn);
enum class Service { Blocked, Async, SingleCopy };
struct TelemetrySla {
    Service service;
    Number watermark, lagMs;
    bool gapOrOverdue;
};
TelemetrySla telemetrySla(bool dualHealthy, bool preapprovedSingle, Number watermark, Number lagMs, bool gap);

struct TimelineStep {
    Number parent, child, forkLsn;
};
struct Replica {
    std::string node, systemId;
    Number timeline = 0, flush = 0, replay = 0;
    std::vector<TimelineStep> history; // from last protected timeline to candidate, in order
    bool approvedSync = false, durable = false, completeHistory = false;
    bool missingSegment = true, diverged = true, recoveryError = true;
};
// Trusted deployment configuration. Never copy/restore this store with a replica.
struct Protection {
    std::string path, deploymentId;
};
struct Promotion {
    Term previous;
    Replica candidate;
    Number protectedLsn = 0, newTimeline = 0;
    std::string protectedPackageDigest;
    bool planned = false, consumersDrained = false, watermarksMatched = false;
};
// Live external authority. An empty grant never authorizes a DB mutation or a device send.
struct Authority {
    Term writer, sender, fenced, successor;
    bool quorum = false, dbIsolated = false, outletClosed = false;
};
using Witness = std::function<Authority()>;
// Device-side fence, with its own live lease check at the final one-way hand-off.
class LeasedOutlet {
    Witness authority_;
    telemetry::HandOff device_;
    friend class StationScadaHa;
    bool operator()(const Term &, const Bytes &, const std::function<bool()> &withinWindow) const;
  public:
    LeasedOutlet(Witness, telemetry::HandOff);
};
struct Probe {
    std::string restoredDigest;
    bool query = false, alarmDisplay = false;
};
struct View {
    Term registered;
    Number timeline = 0, protectedLsn = 0, takeoverWalFloorLsn = 0, pending = 0;
    bool writing = false, sending = false, vip = false, rebuilt = false;
    std::string restoredDigest;
    std::vector<Number> active, acknowledgements;
    std::vector<Bytes> submitted, discarded;
};
struct Cursor {
    Number attempts = 0, watermark = 0;
    bool submitted = false, discarded = false;
    Number createdMonoMs = 0, replayDeadlineMs = 0;
};
enum class Result { Rejected, Unconfirmed, Confirmed, Absent };
enum class Action { Activate, Acknowledge, Audit, Deduplicate, Claim, Attempt, Submit, Advance };
struct Change {
    Action action;
    Number event = 0; // alarm/event ID or attempt ordinal
    Key batch{};
    Bytes frame; // only on Claim; identical bytes and original key on retries
};
// One connection per actor. This SQLite reference model is not a PostgreSQL driver.
class StationScadaHa {
    struct Impl;
    std::unique_ptr<Impl> impl_;
  public:
    StationScadaHa(const std::string &path, std::string localNode, PackageStore, Witness,
                   telemetry::KeyRing &, telemetry::Clock, Protection);
    ~StationScadaHa();
    void commission(Term, std::string approvedStandby, std::string systemId, Number timeline);
    std::string promote(const Promotion &); // empty = registered, still no VIP or rebuilt standby
    bool rejoin(const Term &, const Replica &, bool rebuiltFromCurrentPrimary);
    bool announce(const Term &, const Probe &);
    View view() const;
    Cursor cursor(const Key &) const;
    Result lookup(const Change &) const;
    Result commit(const Term &, const Change &, const Wal &);
    // Local device acceptance only. The adapter must independently check this exact lease.
    bool handOff(const Term &, const Key &, const Wal &, const LeasedOutlet &);
};

struct Reconciliation {
    std::size_t missing = 0, duplicates = 0, unexpected = 0;
    bool exact() const { return !missing && !duplicates && !unexpected; }
};
struct StationScadaFailoverMetrics {
    explicit StationScadaFailoverMetrics(Number firstFaultMs);
    const Number t0;
    std::optional<Number> queryMs, criticalMs, senderMs;
    unsigned peakVip = 0, peakWriters = 0;
    Reconciliation alarms, batches;
    std::optional<std::size_t> lostConfirmed;
    void observe(Number now, unsigned vipCount, unsigned writers, bool legalVipQueryAndDisplay,
                 bool syncConfirmed, bool deviceAccepted);
    void reconcile(const View &atFault, const View &expected, const View &actual);
    bool meetsTargets() const;
  private:
    Number last_;
};
} // namespace edge_gateway::scada
