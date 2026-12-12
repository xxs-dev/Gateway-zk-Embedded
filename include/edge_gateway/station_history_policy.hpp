#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace edge_gateway::history {
using Bytes = std::uint64_t;
constexpr Bytes dayMs = 86400000;
struct Density {
    Bytes points = 10000, samplesPerPointSecond = 1, rawBytes = 32, minuteBytes = 48;
    unsigned extraPercent = 35, freePercent = 30;
};
struct Online {
    Bytes samples, windows, raw, aggregates, usablePerNode, usableTwoReplicas;
};
Online onlineBudget(Density, unsigned days = 366); // 365 is comparison only
struct RecoveryInput {
    Bytes outageSeconds, replicaOfflineSeconds, walBytesPerSecond;
    Bytes checkpointBytes, catchupBytes, rebuildBytes, walQuota, replayQuota;
    Bytes dailyOtherWrites, ratedWriteBytes;
    unsigned envelopePercent, writeAmplificationPercent;
};
struct Recovery {
    Bytes outagePayload, spoolRequired, walBacklog, walPeak, dailyPhysicalWrites, enduranceDays;
    bool rebuildRequired, replayOverQuota;
};
Recovery recoveryBudget(Density, RecoveryInput);
struct Backup {
    Bytes independentMedia, restoreSeconds;
};
Backup backupBudget(Bytes dailyArchive, Bytes retentionDays, Bytes copies, Bytes walPerCopy,
                    Bytes restoreBytesPerSecond);
struct Pressure {
    bool alarm, stopNoncriticalDerivation, stopBackfill;
    unsigned keepDays;
};
Pressure pressure(Bytes used, Bytes quota, Bytes auditReserve, unsigned keepDays = 366,
                  unsigned highPercent = 80);

struct Daily {
    Bytes startMs, rows, badValues, badTimes, missing, lagMs, inventoryBytes;
    std::string qualityDigest, gapDigest, minuteDigest;
};
Daily summarize(Bytes startMs, Bytes rows, Bytes badValues, Bytes badTimes, Bytes missing,
                Bytes latestMs, Bytes durableMs, Bytes inventoryBytes, std::string qualityDigest,
                std::string gapDigest, std::string minuteDigest);
struct Partition {
    Bytes startMs, endMs, rows;
    std::vector<Daily> days;
};
struct Manifest {
    Bytes startMs, endMs, rows;
    std::string sha256, verifiedSha256;
    bool offline;
};
struct Restore {
    std::string archiveSha256;
    bool isolated, succeeded;
    Bytes targetWatermark, restoredWatermark, measuredRtoMs;
    std::vector<Daily> days;
};
struct AggregateProof {
    Bytes startMs, endMs;
    bool finalized, refreshExcludesRange;
};
bool compressCold(const Partition &, Bytes nowMs, unsigned coldDays);
bool mayDeleteRaw(const Partition &, const Manifest &, const Restore &, const AggregateProof &,
                  Bytes nowMs, unsigned keepDays = 366);

enum class Phase { ReadOnly, Imported, Reconciled, Frozen, Switched, Failed, Merged };
// Pure transition guard. The operator owns the immutable old snapshot and durable delta log.
class Migration {
    Phase phase_ = Phase::ReadOnly;
    Bytes original_, deltaEnd_, verified_ = 0;
  public:
    explicit Migration(Bytes oldWatermark);
    Phase phase() const { return phase_; }
    Bytes original() const { return original_; }
    Bytes deltaEnd() const { return deltaEnd_; }
    bool oldWritable() const { return phase_ == Phase::Merged; }
    bool newWritable() const { return phase_ == Phase::Switched; }
    bool appendDelta(Bytes next);
    bool importReplica(Bytes watermark);
    bool reconcile(Bytes through, bool matches);
    bool freeze(Bytes at);
    bool switchWriter();
    void fail();
    bool mergeBack(Bytes through, bool lossless);
};
} // namespace edge_gateway::history
