#pragma once

#include <atomic>
#include <deque>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "edge_gateway/compat.hpp"
#include "edge_gateway/models.hpp"

namespace edge_gateway {

enum class MemoryStoreOpenMode {
    CreateOrOpen,
    OpenExisting,
    // Create exactly one new object; never attach or follow a replacement.
    CreateExclusive
};

// Current CLOCK_MONOTONIC in ms, truncated to the 32-bit pending-write stamp; never 0 (0 marks an
// unstamped command). CLOCK_MONOTONIC is system-wide, so producer and consumer processes agree.
std::uint32_t pendingWriteMonotonicNowMs();

// Age of a queued write by its monotonic stamp; correct across one 32-bit wrap (49.7 days).
inline std::int64_t pendingWriteAgeMs(const PendingWriteCommand& command, std::uint32_t monotonicNowMs) {
    return static_cast<std::int32_t>(monotonicNowMs - command.acceptedMonotonicMs);
}

// True when a queued write is older than maxAgeMs by the producer's monotonic stamp. Wall-clock
// steps (NTP, manual time set) do not change the result. An unstamped command or a stamp ahead of
// now by more than maxAgeMs (not from this boot) is expired: such a command is never executed.
// maxAgeMs <= 0: never.
inline bool isPendingWriteExpired(const PendingWriteCommand& command, std::uint32_t monotonicNowMs,
                                  std::int64_t maxAgeMs) {
    if (maxAgeMs <= 0) {
        return false;
    }
    if (command.acceptedMonotonicMs == 0) {
        return true;
    }
    const auto age = pendingWriteAgeMs(command, monotonicNowMs);
    return age > maxAgeMs || -age > maxAgeMs;
}

class MemoryPointStore {
public:
    explicit MemoryPointStore(
        const std::string& segmentName = "gateway_point_store",
        MemoryStoreOpenMode openMode = MemoryStoreOpenMode::CreateOrOpen
    );
    explicit MemoryPointStore(const MemoryStoreConfig& config);
    ~MemoryPointStore();
    const std::string& segmentName() const { return segmentName_; }

    static bool cleanupOrphanedSegment(const std::string& segmentName, bool allowLegacyRemoval = false);

    MemoryPointStore(const MemoryPointStore&) = delete;
    MemoryPointStore& operator=(const MemoryPointStore&) = delete;

    void registerPoint(
        const std::string& machineCode,
        const std::string& meterCode,
        const PointDefinition& point
    );
    void registerPoints(
        const std::string& machineCode,
        const std::string& meterCode,
        const std::vector<PointDefinition>& points
    );
    void registerDevicePoints(const std::vector<DeviceConfig>& configs);

    void putLatest(const PointValue& value);
    void publishClusterAuthority(const ClusterAuthoritySnapshot& snapshot);
    Optional<ClusterAuthoritySnapshot> clusterAuthority() const;

    Optional<StoredPointValue> getLatest(
        const std::string& machineCode,
        const std::string& meterCode,
        const std::string& pointCode,
        std::int64_t nowMs
    ) const;

    Optional<StoredPointValue> getLatestByIndex(
        std::uint32_t index,
        std::int64_t nowMs
    ) const;

    std::vector<StoredPointValue> getLatestByIndexes(
        const std::vector<std::uint32_t>& indexes,
        std::int64_t nowMs
    ) const;

    std::vector<StoredPointValue> getAllLatest(std::int64_t nowMs) const;
    std::vector<PointLeaseStatus> getAllLeaseStatus(std::int64_t nowMs) const;

    std::vector<StoredPointValue> getDeviceLatest(
        const std::string& machineCode,
        const std::string& meterCode,
        std::int64_t nowMs
    ) const;

    void submitWriteCommand(const PendingWriteCommand& command);
    void submitWriteCommands(const std::vector<PendingWriteCommand>& commands);
    std::vector<PendingWriteCommand> drainPendingWriteCommands(std::size_t limit = 0);
    std::vector<PendingWriteCommand> drainPendingWriteCommandsByCmdId(
        const std::string& cmdId,
        std::size_t limit = 0
    );
    std::vector<PendingWriteCommand> peekPendingWriteCommands(std::size_t limit = 0) const;
    void recordWritebackResult(const WritebackResultRecord& result);
    // Newest retained records for one point; never consumes the bounded ring.
    std::vector<WritebackResultRecord> recentWritebackResults(std::uint32_t index, std::size_t limit) const;
    Optional<WritebackResultRecord> getWritebackResult(const std::string& cmdId) const;
    Optional<WritebackResultRecord> getWritebackResult(
        const std::string& cmdId,
        std::uint32_t index
    ) const;
    MemoryStoreStats getStats() const;

    std::vector<PersistentPointSample> peekPersistentSamples(std::size_t limit = 0) const;
    std::size_t acknowledgePersistentSamples(std::uint64_t throughSequence);
    std::vector<PersistentPointSample> drainPersistentSamples();
    std::uint64_t consumePersistentDropCount();
    std::uint64_t immediatePersistentGeneration() const noexcept;
    std::vector<PointUpdateRecord> drainPointUpdates(std::size_t limit = 0);
    void heartbeatRegisteredPoints(std::int64_t nowMs);
    void removeExpired(std::int64_t nowMs);

private:
    friend struct MemoryPointStoreReaderCacheTestAccess;
    MemoryPointStore(
        const std::string& segmentName,
        MemoryStoreOpenMode openMode,
        std::uint32_t createVersion
    );
    void ensureCurrentMapping() const;
    void refreshCurrentMappingLocked() const;
    void releaseOwnerClaims();
    Optional<PointBinding> getBindingByIndex(std::uint32_t index) const;
    static std::string buildKey(
        const std::string& machineCode,
        const std::string& meterCode,
        const std::string& pointCode
    );
    static bool isExpired(const StoredPointValue& value, std::int64_t nowMs);
    static StoredPointValue markStale(StoredPointValue value, std::int64_t nowMs);

    mutable SharedMutex mutex_;
    std::unordered_map<std::string, std::uint32_t> keyToIndex_;
    std::unordered_map<std::uint32_t, PointBinding> bindings_;
    // Protected by mutex_; cleared and rebuilt when the mapping changes.
    mutable std::unordered_map<std::uint32_t, std::size_t> latestSlotByIndex_;
    std::unordered_map<std::uint32_t, std::int64_t> lastPersistentSampleTs_;
    std::atomic<std::uint64_t> persistentDropped_{0};
    std::atomic<std::uint64_t> immediatePersistentGeneration_{0};
    std::set<std::uint32_t> registeredIndexes_;
    std::size_t maxLatestPoints_ = 100000;
    std::size_t maxPendingWrites_ = 4096;
    std::size_t maxPersistentSamples_ = 20000;
    std::string segmentName_;
    MemoryStoreOpenMode openMode_ = MemoryStoreOpenMode::CreateOrOpen;
    std::uint64_t ownerId_ = 0;
    std::string ownerSource_;
    mutable void* mappingHandle_ = nullptr;
    mutable void* mutexHandle_ = nullptr;
    mutable void* sharedView_ = nullptr;
};

}  // namespace edge_gateway
