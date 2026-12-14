#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace edge_gateway::telemetry {
using Number = std::int64_t;
using Bytes = std::string;
// Both zones supply their OWN non-rollback elapsed milliseconds, continuous across restarts.
using Clock = std::function<Number()>;
enum class Stream : unsigned char { Telemetry, Alarm, Soe, Full };
struct Source {
    Number stationId, sourceId;
    Stream stream;
};
struct Key {
    Source source;
    Number bootEpoch, batchSeq;
};
struct Point {
    Number pointCode, scaledValue, sourceTimeMs;
    unsigned char quality;
};
// Closed projection: no raw strings, metadata, configuration or extension map.
struct Batch {
    Source source;
    Number mappingEpoch;
    std::vector<Point> points;
};
enum class Result { PersistedLocally, HandedToDevice, RateLimited, Failed };
struct TelemetryTransport {
    virtual ~TelemetryTransport() = default;
    virtual Result submit(const Batch &) = 0;
};
// Optional local hand-off only. Never substitutes for the running 1.0 forwarder.
class IntegratedAdapter final : public TelemetryTransport {
    std::function<Result(const Batch &)> local_;

  public:
    explicit IntegratedAdapter(std::function<Result(const Batch &)> local);
    Result submit(const Batch &) override;
};
struct Windows {
    Number replayMs, delayMs, dedupMs, retryMs;
    void validate() const;
};
// One preprovisioned grant per id and generation. Local vault, not a wire structure.
enum class Direction { ZoneIIToIII, Unauthorized };
struct Grant {
    Source source;
    Direction direction;
    Number keyId, bootEpoch, firstSeq, lastSeq, activeMs;
    std::optional<Number> retireMs;
    bool compromised = false;
};
using Secret = std::array<unsigned char, 32>;
using Vault = std::function<Secret(Number keyId)>;
class KeyRing {
    Windows windows_;
    Vault vault_;
    std::vector<Grant> grants_;

  public:
    KeyRing(Windows, Vault);
    void provision(Grant);
    void rotate(Number oldId, Grant replacement, Number retireOldMs);
    Grant revoke(Number keyId);
    const Grant *lookup(const Key &, Number keyId) const;
    Bytes authenticate(const Key &, Number keyId, Number now, const Bytes &) const;
    const Windows &windows() const { return windows_; }
};
struct RingLimit {
    Number capacityBytes, eventReserveBytes, peakBytesPerSecond, marginPercent;
    Number bytesPerTick, replayBytesPerTick, tickMs;
    // Single daemon producer immediately schedules each burst. Persist its tick with the new frame.
    bool reserveTickOnSubmit = false;
};
// Must compare-and-advance a separately protected durable counter for this identity.
using AllocateEpoch = std::function<bool(Number stationId, Number sourceId, Number previous, Number next)>;
using HandOff = std::function<bool(const Bytes &)>;
struct Discard {
    Stream stream;
    Number epoch, first, last, count;
};
class StationSender final : public TelemetryTransport {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    StationSender(std::string database, Number stationId, Number sourceId, RingLimit, KeyRing &, Clock,
                  AllocateEpoch);
    ~StationSender() override;
    Number epoch() const;
    void selectKey(Stream, Number keyId);
    Result submit(const Batch &) override;
    Result schedule(const HandOff &);
    std::vector<Discard> discards() const;
    // Authenticated progress only for an already discarded prefix.
    Bytes closeFrame(Stream, Number epoch, Number keyId) const;
};

enum class Receipt { Accepted, Duplicate, Conflict, Rejected, Closed, Incomplete, Progress };
enum class GapState { Unknown, Pending, Terminal, Compromised };
struct Gap {
    Number first, last;
    GapState state;
};
struct Status {
    Number continuous, highest, rejectedThrough;
    std::vector<Gap> gaps;
};
enum class Delivery { Idle, Retry, DeliveredByKey, DeliveredMayRepeat, Quarantined };
struct CloudPort {
    bool provenIdempotent;
    std::function<bool(const Key &, const Batch &)> publish;
};
class Receiver {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend class Reassembler;
    Number monotonic() const;
    bool verifyChunk(const Key &, Number id, const Bytes &, const Bytes &) const;
    Receipt preflight(const Key &, Number id, const Bytes &digest, bool close);
    void partial(const Key &, const Bytes &digest, bool conflict);

  public:
    Receiver(std::string database, KeyRing &, Clock);
    ~Receiver();
    Receipt receive(const Bytes &);
    void revoke(Number keyId);
    void advance();
    Status status(Source, Number epoch) const;
    Number conflicts() const;
    Number pending() const;
    Number history(Stream) const;
    Delivery publishOne(const CloudPort &);
};
struct UdpLimits {
    std::size_t mtu, chunkBytes, slots;
    Number timeoutMs;
};
class UnidirectionalUdpFramer {
    UdpLimits limits_;
    KeyRing &keys_;
    Clock clock_;

  public:
    UnidirectionalUdpFramer(UdpLimits, KeyRing &, Clock);
    std::vector<Bytes> split(const Bytes &) const;
};
class Reassembler {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    Reassembler(UdpLimits, Receiver &);
    ~Reassembler();
    Receipt ingest(const Bytes &);
    std::size_t expire();
    std::size_t slots() const;
};
struct FerryLimits {
    Number maxBytes = 8 << 20, maxFiles = 512, minFreeBytes = 16 << 20;
};
struct UnidirectionalFileFerry {
    // Encoded frame plus the exact manifest for its SHA-256 filename.
    static Number pairBytes(std::size_t points);
    static std::string publish(const std::string &directory, const Bytes &frame, const KeyRing &,
                               const Clock &, FerryLimits = {});
    // True only when this call completed a new file pair; an intact replay is a successful no-op.
    static bool publishNew(const std::string &directory, const Bytes &frame, const KeyRing &,
                           const Clock &, FerryLimits);
    static Receipt ingest(const std::string &directory, const std::string &name, Receiver &);
};
} // namespace edge_gateway::telemetry
