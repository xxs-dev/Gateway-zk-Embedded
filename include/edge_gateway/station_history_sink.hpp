#pragma once
#include "edge_gateway/storage_budget.hpp"
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace edge_gateway::history {
using Number = std::int64_t;
enum class Stream : unsigned char { Telemetry, Alarm, Soe };
struct Sample {
    Number sourceId, pointCode, mappingEpoch, sourceEpoch, sampleSeq;
    double engineeringValue;
    std::optional<Number> deviceTsMs;
    Number receivedMs;
    std::uint32_t valueQuality, timeQuality; // zero = good
    Stream stream;
};
// queueId is provisioned once per spool generation, never recycled after media loss.
struct BatchKey {
    Number queueId;
    Stream stream;
    Number sequence;
};
struct Batch {
    BatchKey key;
    std::vector<Sample> samples;
};
struct CommittedWatermark { BatchKey durable; };
struct Retryable { std::string reason; };
struct PermanentReject { std::string reason; };
using Result = std::variant<CommittedWatermark, Retryable, PermanentReject>;
struct HistorySink {
    virtual ~HistorySink() = default;
    // Atomic whole batch. Only return the exact key after durable commit, never on enqueue.
    virtual Result submit(const Batch &) = 0;
};

// Opt-in 1.0 bridge for a fixed mapping, single source, timestamp-unique legacy telemetry only.
class LegacyHistorySink final : public HistorySink {
    struct Impl;
    std::unique_ptr<Impl> impl_;
  public:
    LegacyHistorySink(std::string path, Number sourceId, Number mappingEpoch,
                      std::map<Number, std::uint32_t> pointIndices, int retentionDays = 30,
                      StorageSpaceProbe probe = {});
    ~LegacyHistorySink() override;
    void cleanupExpiredSamples(Number nowMs);
    Result submit(const Batch &) override;
};

// Offline conformance fixture, not a production station database.
class ReferenceSink final : public HistorySink {
    struct Impl;
    std::unique_ptr<Impl> impl_;
  public:
    explicit ReferenceSink(std::string path);
    ~ReferenceSink() override;
    Result submit(const Batch &) override;
    Number rows() const;
    Number watermark(Number queueId, Stream stream) const;
};

enum class Engine { Timescale, TDengine };
struct Backend {
    Engine engine;
    std::string serverVersion, extensionVersion, license;
    Number schema;
    bool haLicensed, rollupLicensed, compressionLicensed;
};
// Compare one observed backend against the site's exact approved pairing. No dual-write mode.
bool compatible(const Backend &approved, const Backend &observed);
std::string timescaleSchema();
// Bind queueId, stream, sequence, canonical batch digest, then 11 values per row in SQL order.
std::string timescaleInsert(std::size_t rows);

struct QueueConfig {
    Number queueId = 0;
    std::size_t batchSize = 1000;
    Number delayMs = 100, replayIntervalMs = 100;
    std::array<std::uint64_t, 3> bytes{{64 << 20, 16 << 20, 16 << 20}};
    std::uint64_t minFreeBytes = 256 << 20;
    unsigned highPercent = 80;
    StorageSpaceProbe probe;
};
struct Gap {
    Number count = 0, earliestReceivedMs = 0, latestReceivedMs = 0;
};
struct Status {
    Number queued = 0, cursor = 0, quarantined = 0;
    Gap dropped; // cumulative envelope per stream; count, not an assertion of continuous loss
    bool high = false, gapPending = false;
    std::string lastError, lastRejection;
};
enum class Admission { Buffered, Invalid, Dropped, Backpressured };
// Per collector lifetime. Identical offers folded into one durable sample count as covered together.
struct DaemonProgress {
    std::uint64_t accepted, persisted;
    bool backpressured;
};
class Collector {
    struct Impl;
    std::unique_ptr<Impl> impl_;
  public:
    enum class Profile { Standard, StationDaemon };
    Collector(std::string basePath, QueueConfig, Profile = Profile::Standard);
    ~Collector();
    Collector(const Collector &) = delete;
    Collector &operator=(const Collector &) = delete;
    // Single producer: bounded, preallocated, no SQL, locks, callbacks or I/O. NOT a commit.
    Admission offer(const Sample &, Number elapsedMs) noexcept;
    // Single independent zone II worker only. Non-rollback elapsed time across restarts.
    void collect(Number elapsedMs, bool flush = false);
    std::optional<Result> replay(Stream, Number elapsedMs, HistorySink &);
    // Worker-side counters remain readable even while SQLite is unavailable.
    DaemonProgress daemonProgress(Stream) const;
    Status status(Stream) const;
};
} // namespace edge_gateway::history
