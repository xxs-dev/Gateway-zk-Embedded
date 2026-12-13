#pragma once
#include "edge_gateway/station_time_sync.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace edge_gateway {
// Native little-endian IEEE754 ABI, independent of MPST. Strings are NUL-terminated, zero-padded.
struct StationSourceId {
    char authenticatedNode[32], logicalDevice[32];
};
constexpr std::uint32_t stationSampleMagic = 0x31534153; // SAS1
constexpr std::uint8_t ValueValid = 1, SourceTimeTrusted = 2, CrossNodeComparable = 4, TimeInvalid = 8;
struct alignas(8) StationAtomicSampleRecord {
    std::uint32_t magic;
    std::uint16_t schemaVersion, recordLength;
    StationSourceId sourceId;
    char pointCode[64];
    std::uint64_t mappingEpoch, sourceEpoch, sampleSeq, clockEpoch, authorityId;
    double value;
    std::int64_t deviceTsMs, receivedWallMs, receivedMonotonicMs;
    std::uint32_t maxAgeMs, errorBoundUs;
    std::int32_t quality;
    std::uint8_t hasDeviceTs, timeQuality;
    std::uint16_t reserved;
    std::uint32_t reserved2, payloadCrc32;
};
static_assert(std::is_trivial<StationAtomicSampleRecord>::value &&
              std::is_standard_layout<StationAtomicSampleRecord>::value);
static_assert(sizeof(StationAtomicSampleRecord) == 232 && offsetof(StationAtomicSampleRecord, payloadCrc32) == 228);
void sealStationSample(StationAtomicSampleRecord &);
bool validStationFrame(const StationAtomicSampleRecord &);
// Absolute local monotonic deadline; no source time or unknown cross-domain error has no deadline.
std::optional<std::int64_t> stationSampleDeadline(const StationAtomicSampleRecord &,
                                                 std::uint32_t localMaxAgeMs = UINT32_MAX);
// Commission an empty, private, persistent regular file once per source (not /run). Never recreate on open.
std::uint64_t reserveStationEpoch(const std::string &ledger);

enum class StationRingResult { Ok, Empty, Duplicate, Gap, Conflict, Invalid };
class CommittedStationSample {
  public:
    const StationAtomicSampleRecord &record() const {
        return record_;
    }
    bool current() const {
        return generation_ && generation_->load(std::memory_order_acquire) == watermark_;
    }
    std::uint64_t watermark() const {
        return watermark_;
    }

  private:
    friend class StationAtomicSampleRing;
    StationAtomicSampleRecord record_{};
    std::uint64_t watermark_ = 0;
    std::shared_ptr<const std::atomic<std::uint64_t>> generation_;
};

// Local endpoints may share an object across the one publisher and its one reader. Named endpoints
// have separate roles; openReader claims one OS lease. One ring per authenticated source and reader.
class StationAtomicSampleRing {
  public:
    StationAtomicSampleRing(std::size_t capacity, const StationSourceId &, const std::string &epochLedger,
                            std::size_t maxKeysPerEpoch = 4096);
    static std::unique_ptr<StationAtomicSampleRing> createPublisher(const std::string &name, std::size_t capacity,
                                                                    const StationSourceId &,
                                                                    const std::string &epochLedger,
                                                                    std::size_t maxKeysPerEpoch = 4096);
    static std::unique_ptr<StationAtomicSampleRing> openReader(const std::string &name,
                                                               const StationSourceId &expected);
    ~StationAtomicSampleRing();
    StationAtomicSampleRing(const StationAtomicSampleRing &) = delete;
    // Authenticated re-handshake, then publish the fresh snapshot. Returns a new sourceEpoch, never an old one.
    std::uint64_t beginSnapshot(std::uint64_t mappingEpoch, std::uint64_t clockEpoch);
    // Called by the authenticated ingress only; persist the peer's monotonic epoch, not a coincident local counter.
    std::uint64_t beginRemoteSnapshot(const StationSourceId &peer, std::uint64_t sourceEpoch,
                                      std::uint64_t mappingEpoch, std::uint64_t clockEpoch);
    StationRingResult publish(StationAtomicSampleRecord record);
    StationRingResult publishFrame(const void *frame, std::size_t length);
    // The authenticated transport supplies the peer, and this machine supplies the receipt stamps.
    // Remote monotonic time is never imported. A retransmission cannot refresh the first receipt.
    StationRingResult ingestAuthenticatedFrame(const StationSourceId &peer, const void *frame, std::size_t length,
                                               std::int64_t localMonoMs, std::int64_t localWallMs);
    StationRingResult consume(CommittedStationSample &);
#ifdef __linux__
    std::size_t freeSlots() const;
    // Non-authoritative historian tap; never claims/releases slots or yields a control permit.
    // Requires a regular reader to advance the ring. A slow tap reports gaps, never blocks it.
    struct Observer {
        std::uint64_t cursor = 0, inode = 0;
        StationRingResult read(const std::string &name, const StationSourceId &, StationAtomicSampleRecord &);
    };
#endif
    void readerRestart(); // consumer only; discards outstanding data, not historical SOEs
    std::uint64_t generation() const;
    std::uint64_t publishedCount() const; // invalidates an outlet view even before its adapter polls again

  private:
    StationRingResult commit(const StationAtomicSampleRecord &, const StationAtomicSampleRecord &replayKey);
    std::uint64_t handshake(std::uint64_t mapping, std::uint64_t clock, std::uint64_t requested);
    struct Impl;
    explicit StationAtomicSampleRing(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
struct PermittedStationPoint {
    CommittedStationSample sample;
    std::shared_ptr<StationClockGuard> authority;
    ClockUsagePermit permit;
    std::uint32_t localMaxAgeMs = UINT32_MAX;
};
class StationMultiPointView {
  public:
    static std::optional<StationMultiPointView> freeze(std::vector<PermittedStationPoint> points,
                                                       std::int64_t nowMonoMs, std::uint32_t maxSkewMs,
                                                       std::uint32_t errorBudgetUs);
    bool usable(std::int64_t nowMonoMs) const;
    const std::vector<PermittedStationPoint> &points() const {
        return points_;
    }

  private:
    std::vector<PermittedStationPoint> points_;
};
} // namespace edge_gateway
