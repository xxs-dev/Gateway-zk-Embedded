#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/writeback_outcome.hpp"
#include "edge_gateway/control_dedup_store.hpp"
#include "memory_point_store_layout.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace edge_gateway {

std::uint32_t pendingWriteMonotonicNowMs() {
    // steady_clock is CLOCK_MONOTONIC: one clock for every process on this boot, never stepped.
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto stamp = static_cast<std::uint32_t>(ms);
    return stamp == 0 ? 1u : stamp;
}

namespace {

using namespace memory_layout;

std::int64_t currentTimeMs();
void pushWritebackResult(SharedStoreLayout* layout, const WritebackResultRecord& result);
std::string readString(const char* source, std::size_t size);

#ifndef _WIN32
static_assert(offsetof(SharedStoreLayout, header) == 0, "shared store header must remain the first layout field");

SharedStoreLayout* layoutFromMutex(pthread_mutex_t* mutex) noexcept {
    auto* headerBytes = reinterpret_cast<unsigned char*>(mutex) - offsetof(SharedStoreHeader, mutex);
    return reinterpret_cast<SharedStoreLayout*>(headerBytes);
}

void resetSharedStorePayloadAfterOwnerDeath(SharedStoreLayout* layout) noexcept {
    auto& header = layout->header;
    // Accepted commands are discarded (they may be torn); give each a terminal failed receipt
    // instead of letting callers time out without an answer.
    std::vector<WritebackResultRecord> discarded;
    if (hasValidRingCursors(header)) {
        try {
            const auto now = currentTimeMs();
            for (auto head = header.pendingWriteHead; head != header.pendingWriteTail &&
                     discarded.size() < kMaxWritebackResultSlots - 1;
                 head = (head + 1) % kMaxPendingWriteSlots) {
                const auto& slot = layout->pendingWrites[head];
                if (!slot.occupied) continue;
                WritebackResultRecord result;
                result.cmdId = readString(slot.cmdId, kCmdIdSize);
                if (result.cmdId.empty()) continue;
                result.index = slot.index;
                result.value = slot.value;
                result.success = false;
                result.message = "discarded after shared store owner death; not executed";
                result.stage = "owner-died";
                result.requestedAt = slot.ts;
                result.acceptedAt = slot.acceptedAt;
                result.completedAt = now;
                result.highPriority = slot.highPriority != 0;
                discarded.push_back(std::move(result));
            }
        } catch (...) {
            discarded.clear();
        }
    }
    // Sequence counters stay monotonic: consumers acknowledge "through sequence N", so
    // rewinding them would let an in-flight acknowledgement consume post-recovery samples.
    header.latestCount = 0;
    header.pendingWriteHead = 0;
    header.pendingWriteTail = 0;
    header.writebackResultHead = 0;
    header.writebackResultTail = 0;
    header.persistentHead = 0;
    header.persistentTail = 0;
    header.pointUpdateHead = 0;
    header.pointUpdateTail = 0;
    std::memset(layout->latest, 0, sizeof(layout->latest));
    std::memset(layout->pendingWrites, 0, sizeof(layout->pendingWrites));
    std::memset(layout->writebackResults, 0, sizeof(layout->writebackResults));
    std::memset(layout->persistent, 0, sizeof(layout->persistent));
    std::memset(layout->pointUpdates, 0, sizeof(layout->pointUpdates));
    std::memset(layout->owners, 0, sizeof(layout->owners));
    std::memset(layout->claims, 0, sizeof(layout->claims));
    layout->clusterAuthority = SharedClusterAuthoritySnapshot{};
    for (const auto& result : discarded) {
        pushWritebackResult(layout, result);
    }
}
#endif

#ifdef _WIN32
class SharedLockGuard {
public:
    explicit SharedLockGuard(void* handle) : handle_(static_cast<HANDLE>(handle)) {
        if (WaitForSingleObject(handle_, INFINITE) != WAIT_OBJECT_0) {
            throw std::runtime_error("failed to lock shared memory mutex");
        }
    }

    ~SharedLockGuard() {
        ReleaseMutex(handle_);
    }

private:
    HANDLE handle_;
};
#else
class SharedLockGuard {
public:
    explicit SharedLockGuard(pthread_mutex_t* mutex) : mutex_(mutex) {
        timespec deadline{};
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 30))
        // A monotonic deadline is immune to NTP/RTC steps (spurious timeouts or unbounded waits).
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += sharedMutexLockTimeoutSec();
        const auto rc = pthread_mutex_clocklock(mutex_, CLOCK_MONOTONIC, &deadline);
#else
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += sharedMutexLockTimeoutSec();
        const auto rc = pthread_mutex_timedlock(mutex_, &deadline);
#endif
        if (rc == EOWNERDEAD) {
            const auto consistentRc = pthread_mutex_consistent(mutex_);
            if (consistentRc != 0) {
                // Unlocking without marking the state consistent intentionally
                // makes the robust mutex permanently unrecoverable.
                pthread_mutex_unlock(mutex_);
                throw std::runtime_error(
                    std::string("failed to recover shared memory mutex: ") + std::strerror(consistentRc)
                );
            }
            resetSharedStorePayloadAfterOwnerDeath(layoutFromMutex(mutex_));
            return;
        }
        if (rc == ENOTRECOVERABLE) {
            throw std::runtime_error("shared memory mutex is not recoverable; rebuild the shared memory segment");
        }
        if (rc == ETIMEDOUT) {
            throw std::runtime_error("shared memory mutex lock timed out");
        }
        if (rc != 0) {
            throw std::runtime_error("failed to lock shared memory mutex");
        }
        if (!hasValidRingCursors(layoutFromMutex(mutex_)->header)) {
            pthread_mutex_unlock(mutex_);
            throw std::runtime_error(
                "shared memory header cursors are corrupted; rebuild the shared memory segment"
            );
        }
    }

    ~SharedLockGuard() {
        pthread_mutex_unlock(mutex_);
    }

private:
    pthread_mutex_t* mutex_;
};
#endif

SharedStoreLayout* layoutFrom(void* sharedView) {
    return static_cast<SharedStoreLayout*>(sharedView);
}

void copyString(char* target, std::size_t size, const std::string& value) {
    const auto count = std::min(size - 1, value.size());
    std::memset(target, 0, size);
    std::memcpy(target, value.data(), count);
}

std::string readString(const char* source, std::size_t size) {
    std::size_t length = 0;
    while (length < size && source[length] != '\0') {
        ++length;
    }
    return std::string(source, source + length);
}

std::int64_t currentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

std::uint64_t makeOwnerId() {
    return static_cast<std::uint64_t>(currentTimeMs()) ^
           static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&makeOwnerId));
}

LatestValueOrigin latestOriginOf(const SharedLatestSlot& slot) {
    switch (slot.reserved[0]) {
        case static_cast<std::uint8_t>(LatestValueOrigin::PlatformDispatch):
            return LatestValueOrigin::PlatformDispatch;
        case static_cast<std::uint8_t>(LatestValueOrigin::MaintenanceShadowTest):
            return LatestValueOrigin::MaintenanceShadowTest;
        default:
            return LatestValueOrigin::Ordinary;
    }
}

SharedLatestSlot* findLatestSlot(SharedStoreLayout* layout, std::uint32_t index) {
    for (auto& slot : layout->latest) {
        if (slot.occupied && slot.index == index) {
            return &slot;
        }
    }
    return nullptr;
}

const SharedLatestSlot* findLatestSlot(const SharedStoreLayout* layout, std::uint32_t index) {
    for (const auto& slot : layout->latest) {
        if (slot.occupied && slot.index == index) {
            return &slot;
        }
    }
    return nullptr;
}

SharedOwnerSlot* findOwnerSlot(SharedStoreLayout* layout, std::uint64_t ownerId) {
    for (auto& slot : layout->owners) {
        if (slot.occupied && slot.ownerId == ownerId) {
            return &slot;
        }
    }
    return nullptr;
}

SharedOwnerSlot* allocateOwnerSlot(SharedStoreLayout* layout, std::uint64_t ownerId) {
    if (auto* existing = findOwnerSlot(layout, ownerId)) {
        return existing;
    }
    for (auto& slot : layout->owners) {
        if (!slot.occupied) {
            slot = SharedOwnerSlot{};
            slot.ownerId = ownerId;
            slot.occupied = 1;
            return &slot;
        }
    }
    throw std::runtime_error("shared owner registry is full");
}

SharedClaimSlot* findClaimSlot(SharedStoreLayout* layout, std::uint32_t index, std::uint64_t ownerId) {
    for (auto& slot : layout->claims) {
        if (slot.occupied && slot.index == index && slot.ownerId == ownerId) {
            return &slot;
        }
    }
    return nullptr;
}

SharedClaimSlot* allocateClaimSlot(SharedStoreLayout* layout, std::uint32_t index, std::uint64_t ownerId) {
    if (auto* existing = findClaimSlot(layout, index, ownerId)) {
        return existing;
    }
    for (auto& slot : layout->claims) {
        if (!slot.occupied) {
            slot = SharedClaimSlot{};
            slot.index = index;
            slot.ownerId = ownerId;
            slot.occupied = 1;
            return &slot;
        }
    }
    throw std::runtime_error("shared claim registry is full");
}

// Heartbeats are wall-clock stamps from other processes; allow for lock waits and skew only.
constexpr std::int64_t kOwnerFutureHeartbeatToleranceMs = 5000;

bool ownerProcessIsGone(const SharedOwnerSlot& slot) {
#ifdef _WIN32
    (void)slot;
    return false;
#else
    // ownerSource_ is "pid-<pid>"; parse it without any ABI change. Only ESRCH proves death,
    // and our own PID is never judged (several store instances may share one process).
    const auto source = readString(slot.source, kSourceSize);
    if (source.size() <= 4 || source.compare(0, 4, "pid-") != 0 ||
        source.find_first_not_of("0123456789", 4) != std::string::npos || source.size() > 14) {
        return false;
    }
    const auto pid = std::strtoll(source.c_str() + 4, nullptr, 10);
    if (pid <= 0 || pid > 0x7fffffffLL || static_cast<pid_t>(pid) == getpid()) {
        return false;
    }
    return ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH;
#endif
}

bool isOwnerAlive(const SharedOwnerSlot& slot, std::int64_t nowMs) {
    // A heartbeat far in the future (wall clock stepped backwards) must not keep a dead
    // owner's claims alive until the clock catches up.
    return slot.occupied && slot.heartbeatMs > 0 && (nowMs - slot.heartbeatMs) <= kOwnerLeaseMs &&
        slot.heartbeatMs <= nowMs + kOwnerFutureHeartbeatToleranceMs && !ownerProcessIsGone(slot);
}

void cleanupStaleOwnersAndClaims(SharedStoreLayout* layout, std::int64_t nowMs) {
    for (auto& owner : layout->owners) {
        if (!owner.occupied || isOwnerAlive(owner, nowMs)) {
            continue;
        }
        const auto ownerId = owner.ownerId;
        owner = SharedOwnerSlot{};
        for (auto& claim : layout->claims) {
            if (claim.occupied && claim.ownerId == ownerId) {
                claim = SharedClaimSlot{};
            }
        }
    }
}

bool hasActiveClaim(const SharedStoreLayout* layout, std::uint32_t index, std::int64_t nowMs) {
    for (const auto& claim : layout->claims) {
        if (!claim.occupied || claim.index != index) {
            continue;
        }
        for (const auto& owner : layout->owners) {
            if (owner.occupied && owner.ownerId == claim.ownerId && isOwnerAlive(owner, nowMs)) {
                return true;
            }
        }
    }
    return false;
}

bool hasAnyActiveOwner(const SharedStoreLayout* layout, std::int64_t nowMs) {
    for (const auto& owner : layout->owners) {
        if (isOwnerAlive(owner, nowMs)) {
            return true;
        }
    }
    return false;
}

std::size_t ringCount(std::uint32_t head, std::uint32_t tail, std::size_t capacity) {
    return (tail + capacity - head) % capacity;
}

bool isIndexClaimedByOtherActiveOwner(
    const SharedStoreLayout* layout,
    std::uint32_t index,
    std::uint64_t ownerId,
    std::int64_t nowMs
) {
    for (const auto& claim : layout->claims) {
        if (!claim.occupied || claim.index != index || claim.ownerId == ownerId) {
            continue;
        }
        for (const auto& owner : layout->owners) {
            if (owner.occupied && owner.ownerId == claim.ownerId && isOwnerAlive(owner, nowMs)) {
                return true;
            }
        }
    }
    return false;
}

SharedLatestSlot* allocateLatestSlot(
    SharedStoreLayout* layout,
    std::uint32_t index,
    std::size_t maxLatestPoints,
    std::unordered_map<std::uint32_t, std::size_t>* latestSlotByIndex = nullptr
) {
    if (latestSlotByIndex != nullptr) {
        const auto cached = latestSlotByIndex->find(index);
        if (cached != latestSlotByIndex->end() && cached->second < kMaxLatestSlots) {
            auto* slot = &layout->latest[cached->second];
            if (slot->occupied && slot->index == index) {
                return slot;
            }
            latestSlotByIndex->erase(cached);
        }
    }
    // Another instance may have inserted or relocated this index since caching.
    if (auto* existing = findLatestSlot(layout, index)) {
        if (latestSlotByIndex != nullptr) {
            (*latestSlotByIndex)[index] = static_cast<std::size_t>(existing - layout->latest);
        }
        return existing;
    }
    if (layout->header.latestCount >= maxLatestPoints) {
        throw std::runtime_error("shared latest store reached configured limit");
    }
    if (layout->header.latestCount < kMaxLatestSlots) {
        auto& slot = layout->latest[layout->header.latestCount];
        if (!slot.occupied) {
            slot = SharedLatestSlot{};
            slot.index = index;
            slot.occupied = 1;
            if (latestSlotByIndex != nullptr) {
                (*latestSlotByIndex)[index] = layout->header.latestCount;
            }
            ++layout->header.latestCount;
            return &slot;
        }
    }
    for (auto& slot : layout->latest) {
        if (!slot.occupied) {
            slot = SharedLatestSlot{};
            slot.index = index;
            slot.occupied = 1;
            ++layout->header.latestCount;
            if (latestSlotByIndex != nullptr) {
                (*latestSlotByIndex)[index] = static_cast<std::size_t>(&slot - layout->latest);
            }
            return &slot;
        }
    }
    throw std::runtime_error("shared latest store is full");
}

SharedClusterWriteAuthorization encodeAuthorization(const Optional<ClusterWriteAuthorization>& input) {
    SharedClusterWriteAuthorization result{};
    if (!input) return result;
    const auto& auth = *input;
    if (auth.version != 1 || auth.flags != 0 || auth.notAfterMonotonicMs <= 0 ||
        auth.dispatchSequence == 0 || auth.authorityStoreName.empty() || auth.authorityStoreName.size() >= 64 ||
        auth.authorityStoreName.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos ||
        std::all_of(auth.kernelBootId.begin(), auth.kernelBootId.end(), [](std::uint8_t b) { return b == 0; }) ||
        std::all_of(auth.authorityEpoch.begin(), auth.authorityEpoch.end(), [](std::uint8_t b) { return b == 0; })) {
        throw std::invalid_argument("invalid cluster write authorization");
    }
    result.version = auth.version;
    result.flags = auth.flags;
    std::copy(auth.kernelBootId.begin(), auth.kernelBootId.end(), result.kernelBootId);
    std::copy(auth.authorityEpoch.begin(), auth.authorityEpoch.end(), result.authorityEpoch);
    result.notAfterMonotonicMs = auth.notAfterMonotonicMs;
    result.dispatchSequence = auth.dispatchSequence;
    copyString(result.authorityStoreName, sizeof(result.authorityStoreName), auth.authorityStoreName);
    return result;
}

Optional<ClusterWriteAuthorization> decodeAuthorization(const SharedClusterWriteAuthorization& input) {
    if (input.version == 0) {
        const SharedClusterWriteAuthorization empty{};
        if (std::memcmp(&input, &empty, sizeof(input)) != 0)
            throw std::runtime_error("malformed absent cluster authorization");
        return NullOpt;
    }
    ClusterWriteAuthorization result;
    result.version = input.version;
    result.flags = input.flags;
    std::copy(std::begin(input.kernelBootId), std::end(input.kernelBootId), result.kernelBootId.begin());
    std::copy(std::begin(input.authorityEpoch), std::end(input.authorityEpoch), result.authorityEpoch.begin());
    result.notAfterMonotonicMs = input.notAfterMonotonicMs;
    result.dispatchSequence = input.dispatchSequence;
    result.authorityStoreName = readString(input.authorityStoreName, sizeof(input.authorityStoreName));
    (void)encodeAuthorization(result);
    return result;
}

// Outcome of a stored receipt. A three-state receipt is normalized as written. A legacy receipt keeps its
// stage verbatim, and only a stage that never reaches a device stays a definite failure; anything else
// that failed may have taken effect (e.g. a dabb8fd Modbus timeout or a 29f5068 read-back mismatch, both
// recorded as writeback-failed), so it is reported unknown and never offered for a retry.
void decodeReceiptOutcome(const SharedWritebackResultSlot& slot, WritebackResultRecord& result) {
    result.success = (slot.success & 0x01U) != 0;
    result.highPriority = (slot.success & 0x02U) != 0;
    result.outcomeUnknown = (slot.success & 0x04U) != 0;
    result.feedbackMismatch = (slot.success & 0x08U) != 0;
    if (slot.occupied == kReceiptSlotThreeState) {
        normalizeWritebackOutcome(result);
        return;
    }
    applyLegacyWritebackOutcome(result);
}

// The stamp of a slot queued by a non-stamping release is padding, possibly any value: never trust it.
std::uint32_t slotMonotonicStamp(const SharedPendingWriteSlot& slot) {
    return slot.occupied == kPendingSlotStamped ? slot.acceptedMonotonicMs : 0;
}

void pushPendingWrite(
    SharedStoreLayout* layout,
    const PendingWriteCommand& command,
    std::size_t maxPendingWrites
) {
    const auto authorization = encodeAuthorization(command.clusterAuthorization);
    const auto pendingCount = ringCount(
        layout->header.pendingWriteHead,
        layout->header.pendingWriteTail,
        kMaxPendingWriteSlots
    );
    if (pendingCount >= maxPendingWrites) {
        throw std::runtime_error("shared pending write queue is full");
    }

    auto& slot = layout->pendingWrites[layout->header.pendingWriteTail];
    slot = SharedPendingWriteSlot{};
    slot.sequence = ++layout->header.writeSequence;
    slot.index = command.index;
    slot.value = command.value;
    slot.ts = command.ts;
    slot.acceptedAt = command.acceptedAt;
    slot.acceptedMonotonicMs =
        command.acceptedMonotonicMs != 0 ? command.acceptedMonotonicMs : pendingWriteMonotonicNowMs();
    copyString(slot.cmdId, kCmdIdSize, command.cmdId);
    copyString(slot.source, kSourceSize, command.source);
    slot.occupied = kPendingSlotStamped;
    slot.highPriority = command.highPriority ? 1 : 0;
    slot.controlGeneration = command.controlGeneration;
    slot.reserved[0] = command.durableControl ? 1 : 0;
    slot.reserved[1] = command.platformControl ? 1 : 0;
    slot.clusterAuthorization = authorization;

    layout->header.pendingWriteTail =
        (layout->header.pendingWriteTail + 1) % kMaxPendingWriteSlots;
}

std::vector<PendingWriteCommand> drainPendingWrites(
    SharedStoreLayout* layout,
    std::size_t limit,
    const std::set<std::uint32_t>* allowedIndexes,
    const std::string* requiredCmdId
) {
    std::vector<PendingWriteCommand> result;
    std::vector<SharedPendingWriteSlot> retained;
    std::vector<SharedPendingWriteSlot> malformed;
    auto head = layout->header.pendingWriteHead;
    while (head != layout->header.pendingWriteTail) {
        auto& slot = layout->pendingWrites[head];
        if (slot.occupied) {
            const bool allowed =
                allowedIndexes == nullptr ||
                allowedIndexes->empty() ||
                allowedIndexes->find(slot.index) != allowedIndexes->end();
            const auto slotCmdId = readString(slot.cmdId, kCmdIdSize);
            const bool requiredCommand =
                requiredCmdId == nullptr ||
                (!requiredCmdId->empty() && slotCmdId == *requiredCmdId && slot.highPriority != 0);
            const bool underLimit = limit == 0 || result.size() < limit;
            if (allowed && requiredCommand && underLimit) {
                Optional<ClusterWriteAuthorization> authorization;
                try {
                    authorization = decodeAuthorization(slot.clusterAuthorization);
                } catch (const std::exception&) {
                    // Drop a malformed slot with a terminal receipt; retaining it would make
                    // every later drain throw and wedge the whole control queue.
                    malformed.push_back(slot);
                    head = (head + 1) % kMaxPendingWriteSlots;
                    continue;
                }
                result.push_back(PendingWriteCommand{
                    slotCmdId,
                    slot.index,
                    slot.value,
                    readString(slot.source, kSourceSize),
                    slot.ts,
                    slot.acceptedAt,
                    slot.highPriority != 0,
                    slot.controlGeneration,
                    layout->header.version >= 10 && slot.reserved[0] == 1,
                    authorization,
                    slot.reserved[1] != 0,
                    slotMonotonicStamp(slot)
                });
            } else {
                retained.push_back(slot);
            }
        }
        head = (head + 1) % kMaxPendingWriteSlots;
    }

    for (auto& slot : layout->pendingWrites) {
        slot = SharedPendingWriteSlot{};
    }
    layout->header.pendingWriteHead = 0;
    layout->header.pendingWriteTail = 0;
    for (const auto& slot : retained) {
        layout->pendingWrites[layout->header.pendingWriteTail] = slot;
        layout->header.pendingWriteTail =
            (layout->header.pendingWriteTail + 1) % kMaxPendingWriteSlots;
    }
    for (const auto& slot : malformed) {
        WritebackResultRecord rejected;
        rejected.cmdId = readString(slot.cmdId, kCmdIdSize);
        if (rejected.cmdId.empty()) continue;
        rejected.index = slot.index;
        rejected.value = slot.value;
        rejected.success = false;
        rejected.message = "malformed cluster authorization in shared pending write; not executed";
        rejected.stage = "malformed-rejected";
        rejected.requestedAt = slot.ts;
        rejected.acceptedAt = slot.acceptedAt;
        rejected.completedAt = currentTimeMs();
        rejected.highPriority = slot.highPriority != 0;
        pushWritebackResult(layout, rejected);
    }
    return result;
}

std::vector<PendingWriteCommand> peekPendingWrites(const SharedStoreLayout* layout, std::size_t limit) {
    std::vector<PendingWriteCommand> result;
    auto head = layout->header.pendingWriteHead;
    while (head != layout->header.pendingWriteTail) {
        if (limit > 0 && result.size() >= limit) {
            break;
        }

        const auto& slot = layout->pendingWrites[head];
        Optional<ClusterWriteAuthorization> authorization;
        bool decodable = slot.occupied != 0;
        if (decodable) {
            try {
                authorization = decodeAuthorization(slot.clusterAuthorization);
            } catch (const std::exception&) {
                decodable = false;  // The next drain rejects it with a terminal receipt.
            }
        }
        if (decodable) {
            result.push_back(PendingWriteCommand{
                readString(slot.cmdId, kCmdIdSize),
                slot.index,
                slot.value,
                readString(slot.source, kSourceSize),
                slot.ts,
                slot.acceptedAt,
                slot.highPriority != 0,
                slot.controlGeneration,
                layout->header.version >= 10 && slot.reserved[0] == 1,
                authorization,
                slot.reserved[1] != 0,
                slotMonotonicStamp(slot)
            });
        }
        head = (head + 1) % kMaxPendingWriteSlots;
    }
    return result;
}

void pushWritebackResult(SharedStoreLayout* layout, const WritebackResultRecord& record) {
    // Stage and flags must agree for every reader (see writeback_outcome.hpp).
    auto result = record;
    normalizeWritebackOutcome(result);
    auto& slot = layout->writebackResults[layout->header.writebackResultTail];
    slot = SharedWritebackResultSlot{};
    slot.sequence = ++layout->header.writebackResultSequence;
    slot.index = result.index;
    slot.value = result.value;
    slot.requestedAt = result.requestedAt;
    slot.acceptedAt = result.acceptedAt;
    slot.startedAt = result.startedAt;
    slot.completedAt = result.completedAt;
    slot.queueDelayMs = result.queueDelayMs;
    slot.deviceWriteMs = result.deviceWriteMs;
    slot.edgeElapsedMs = result.edgeElapsedMs;
    slot.totalElapsedMs = result.totalElapsedMs;
    copyString(slot.cmdId, kCmdIdSize, result.cmdId);
    copyString(slot.message, kWritebackMessageSize, result.message);
    copyString(slot.stage, kWritebackStageSize, result.stage);
    // success byte bits: 0x01 success, 0x02 highPriority, 0x04 outcome unknown (incl. feedback
    // mismatch, so a reader that predates 0x08 still never reports a mismatch as a failure),
    // 0x08 feedback mismatch. Readers ignore bits they do not know; the stage string carries the cause.
    slot.success = static_cast<std::uint8_t>(
        (result.success ? 0x01U : 0x00U) |
        (result.highPriority ? 0x02U : 0x00U) |
        (result.outcomeUnknown ? 0x04U : 0x00U) |
        (result.feedbackMismatch ? 0x08U : 0x00U)
    );
    slot.verifyAttempted = result.verifyAttempted ? 1 : 0;
    slot.verifyPassed = result.verifyPassed ? 1 : 0;
    slot.occupied = kReceiptSlotThreeState;

    layout->header.writebackResultTail =
        (layout->header.writebackResultTail + 1) % kMaxWritebackResultSlots;
    if (layout->header.writebackResultTail == layout->header.writebackResultHead) {
        layout->header.writebackResultHead =
            (layout->header.writebackResultHead + 1) % kMaxWritebackResultSlots;
    }
}

Optional<WritebackResultRecord> findWritebackResult(
    const SharedStoreLayout* layout,
    const std::string& cmdId,
    std::uint32_t index,
    bool matchIndex
) {
    if (cmdId.empty()) {
        return NullOpt;
    }
    auto head = layout->header.writebackResultHead;
    Optional<WritebackResultRecord> found = NullOpt;
    while (head != layout->header.writebackResultTail) {
        const auto& slot = layout->writebackResults[head];
        if (slot.occupied && readString(slot.cmdId, kCmdIdSize) == cmdId &&
            (!matchIndex || slot.index == index)) {
            WritebackResultRecord result;
            result.cmdId = readString(slot.cmdId, kCmdIdSize);
            result.index = slot.index;
            result.value = slot.value;
            result.success = (slot.success & 0x01U) != 0;
            result.message = readString(slot.message, kWritebackMessageSize);
            result.stage = readString(slot.stage, kWritebackStageSize);
            result.requestedAt = slot.requestedAt;
            result.acceptedAt = slot.acceptedAt;
            result.startedAt = slot.startedAt;
            result.completedAt = slot.completedAt;
            result.queueDelayMs = slot.queueDelayMs;
            result.deviceWriteMs = slot.deviceWriteMs;
            result.edgeElapsedMs = slot.edgeElapsedMs;
            result.totalElapsedMs = slot.totalElapsedMs;
            result.verifyAttempted = slot.verifyAttempted != 0;
            result.verifyPassed = slot.verifyPassed != 0;
            decodeReceiptOutcome(slot, result);
            found = result;
        }
        head = (head + 1) % kMaxWritebackResultSlots;
    }
    return found;
}

std::uint64_t pushPersistentSample(
    SharedStoreLayout* layout,
    const PersistentPointSample& sample,
    std::size_t maxPersistentSamples
) {
    // Evict before insertion, keeping one physical slot free to distinguish empty from full.
    const auto limit = std::min(maxPersistentSamples, kMaxPersistentSlots - 1);
    std::uint64_t dropped = 0;
    while (((layout->header.persistentTail + kMaxPersistentSlots - layout->header.persistentHead) %
            kMaxPersistentSlots) >= limit) {
        auto& evicted = layout->persistent[layout->header.persistentHead];
        if (evicted.occupied) {
            ++dropped;
        }
        evicted = SharedPersistentSlot{};
        layout->header.persistentHead =
            (layout->header.persistentHead + 1) % kMaxPersistentSlots;
    }
    auto& slot = layout->persistent[layout->header.persistentTail];
    slot = SharedPersistentSlot{};
    slot.sequence = ++layout->header.persistentSequence;
    slot.index = sample.index;
    slot.value = sample.value;
    slot.ts = sample.ts;
    slot.occupied = 1;
    layout->header.persistentTail =
        (layout->header.persistentTail + 1) % kMaxPersistentSlots;
    return dropped;
}

std::vector<PersistentPointSample> drainPersistent(SharedStoreLayout* layout) {
    std::vector<PersistentPointSample> result;
    while (layout->header.persistentHead != layout->header.persistentTail) {
        auto& slot = layout->persistent[layout->header.persistentHead];
        if (slot.occupied) {
            result.push_back(PersistentPointSample{slot.index, slot.value, slot.ts, slot.sequence});
            slot = SharedPersistentSlot{};
        }
        layout->header.persistentHead =
            (layout->header.persistentHead + 1) % kMaxPersistentSlots;
    }
    return result;
}

std::vector<PersistentPointSample> peekPersistent(
    const SharedStoreLayout* layout,
    std::size_t limit
) {
    std::vector<PersistentPointSample> result;
    auto head = layout->header.persistentHead;
    while (head != layout->header.persistentTail && (limit == 0 || result.size() < limit)) {
        const auto& slot = layout->persistent[head];
        if (slot.occupied) {
            result.push_back(PersistentPointSample{slot.index, slot.value, slot.ts, slot.sequence});
        }
        head = (head + 1) % kMaxPersistentSlots;
    }
    return result;
}

std::size_t acknowledgePersistent(SharedStoreLayout* layout, std::uint64_t throughSequence) {
    std::size_t acknowledged = 0;
    while (layout->header.persistentHead != layout->header.persistentTail) {
        auto& slot = layout->persistent[layout->header.persistentHead];
        if (slot.occupied && slot.sequence > throughSequence) {
            break;
        }
        if (slot.occupied) {
            ++acknowledged;
        }
        slot = SharedPersistentSlot{};
        layout->header.persistentHead =
            (layout->header.persistentHead + 1) % kMaxPersistentSlots;
    }
    return acknowledged;
}

void pushPointUpdate(SharedStoreLayout* layout, const PointUpdateRecord& update) {
    auto& slot = layout->pointUpdates[layout->header.pointUpdateTail];
    slot = SharedPointUpdateSlot{};
    slot.sequence = ++layout->header.pointUpdateSequence;
    slot.index = update.index;
    slot.value = update.value;
    slot.quality = update.quality;
    slot.ts = update.ts;
    slot.expireAt = update.expireAt;
    slot.occupied = 1;

    layout->header.pointUpdateTail =
        (layout->header.pointUpdateTail + 1) % kMaxPointUpdateSlots;
    if (layout->header.pointUpdateTail == layout->header.pointUpdateHead) {
        layout->header.pointUpdateHead =
            (layout->header.pointUpdateHead + 1) % kMaxPointUpdateSlots;
    }
}

std::vector<PointUpdateRecord> drainPointUpdates(SharedStoreLayout* layout, std::size_t limit) {
    std::vector<PointUpdateRecord> result;
    while (layout->header.pointUpdateHead != layout->header.pointUpdateTail) {
        if (limit > 0 && result.size() >= limit) {
            break;
        }

        auto& slot = layout->pointUpdates[layout->header.pointUpdateHead];
        if (slot.occupied) {
            PointUpdateRecord update;
            update.sequence = slot.sequence;
            update.index = slot.index;
            update.value = slot.value;
            update.quality = slot.quality;
            update.ts = slot.ts;
            update.expireAt = slot.expireAt;
            result.push_back(update);
            slot = SharedPointUpdateSlot{};
        }
        layout->header.pointUpdateHead =
            (layout->header.pointUpdateHead + 1) % kMaxPointUpdateSlots;
    }
    return result;
}

std::string normalizeSegmentName(std::string name) {
#ifndef _WIN32
    if (name.empty()) {
        name = "gateway_point_store";
    }
    if (name.front() != '/') {
        name.insert(name.begin(), '/');
    }
    return name;
#else
    return name;
#endif
}

#ifndef _WIN32
class PosixFileLockGuard {
public:
    explicit PosixFileLockGuard(int fd) : fd_(fd) {
        if (flock(fd_, LOCK_EX) != 0) {
            throw std::runtime_error("failed to lock shared memory file");
        }
    }

    ~PosixFileLockGuard() {
        flock(fd_, LOCK_UN);
    }

    PosixFileLockGuard(const PosixFileLockGuard&) = delete;
    PosixFileLockGuard& operator=(const PosixFileLockGuard&) = delete;

private:
    int fd_;
};

void initializePosixMutex(pthread_mutex_t& mutex) {
    pthread_mutexattr_t attr{};
    auto rc = pthread_mutexattr_init(&attr);
    if (rc != 0) {
        throw std::runtime_error(std::string("pthread_mutexattr_init failed: ") + std::strerror(rc));
    }

    rc = pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (rc != 0) {
        pthread_mutexattr_destroy(&attr);
        throw std::runtime_error(std::string("pthread_mutexattr_setpshared failed: ") + std::strerror(rc));
    }
#if defined(__linux__)
    rc = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    if (rc != 0) {
        pthread_mutexattr_destroy(&attr);
        throw std::runtime_error(std::string("pthread_mutexattr_setrobust failed: ") + std::strerror(rc));
    }
#endif
    rc = pthread_mutex_init(&mutex, &attr);
    const auto destroyRc = pthread_mutexattr_destroy(&attr);
    if (rc != 0) {
        throw std::runtime_error(std::string("pthread_mutex_init failed: ") + std::strerror(rc));
    }
    if (destroyRc != 0) {
        pthread_mutex_destroy(&mutex);
        throw std::runtime_error(std::string("pthread_mutexattr_destroy failed: ") + std::strerror(destroyRc));
    }
}
#endif

}  // namespace

MemoryPointStore::MemoryPointStore(const std::string& segmentName, MemoryStoreOpenMode openMode)
    : MemoryPointStore(segmentName, openMode, kSharedStoreVersion) {
}

MemoryPointStore::MemoryPointStore(
    const std::string& segmentName,
    MemoryStoreOpenMode openMode,
    std::uint32_t createVersion
)
    : segmentName_(normalizeSegmentName(segmentName)),
      openMode_(openMode),
      ownerId_(makeOwnerId()),
      ownerSource_("pid-" +
#ifdef _WIN32
                   std::to_string(static_cast<unsigned long long>(GetCurrentProcessId()))
#else
                   std::to_string(static_cast<unsigned long long>(getpid()))
#endif
      ) {
    if (!isCompatibleSharedStoreVersion(createVersion)) {
        throw std::invalid_argument("shared memory runtime requires ABI 11; offline migration to a new segment is required");
    }
    if (openMode == MemoryStoreOpenMode::CreateExclusive &&
        (segmentName.empty() || segmentName.find('\0') != std::string::npos)) {
        throw std::invalid_argument("exclusive shared memory requires an explicit non-NUL name");
    }
#ifdef _WIN32
    mappingHandle_ = openMode == MemoryStoreOpenMode::OpenExisting
        ? OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, segmentName_.c_str())
        : CreateFileMappingA(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(SharedStoreLayout)),
            segmentName_.c_str()
        );
    const bool createdMapping = openMode != MemoryStoreOpenMode::OpenExisting &&
        GetLastError() != ERROR_ALREADY_EXISTS;
    if (mappingHandle_ == nullptr) {
        throw std::runtime_error("shared memory open failed: " + segmentName_);
    }
    if (openMode == MemoryStoreOpenMode::CreateExclusive && !createdMapping) {
        CloseHandle(static_cast<HANDLE>(mappingHandle_));
        mappingHandle_ = nullptr;
        throw std::system_error(std::make_error_code(std::errc::file_exists), "exclusive shared memory create failed");
    }

    sharedView_ = MapViewOfFile(static_cast<HANDLE>(mappingHandle_), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedStoreLayout));
    if (sharedView_ == nullptr) {
        CloseHandle(static_cast<HANDLE>(mappingHandle_));
        mappingHandle_ = nullptr;
        throw std::runtime_error("MapViewOfFile failed");
    }

    const auto mutexName = segmentName_ + "_mutex";
    mutexHandle_ = openMode == MemoryStoreOpenMode::OpenExisting
        ? OpenMutexA(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, mutexName.c_str())
        : CreateMutexA(nullptr, FALSE, mutexName.c_str());
    const bool existingMutex = GetLastError() == ERROR_ALREADY_EXISTS;
    if (mutexHandle_ == nullptr) {
        UnmapViewOfFile(sharedView_);
        CloseHandle(static_cast<HANDLE>(mappingHandle_));
        sharedView_ = nullptr;
        mappingHandle_ = nullptr;
        throw std::runtime_error("CreateMutexA failed");
    }
    if (openMode == MemoryStoreOpenMode::CreateExclusive && existingMutex) {
        UnmapViewOfFile(sharedView_);
        CloseHandle(static_cast<HANDLE>(mutexHandle_));
        CloseHandle(static_cast<HANDLE>(mappingHandle_));
        sharedView_ = nullptr;
        mutexHandle_ = nullptr;
        mappingHandle_ = nullptr;
        throw std::system_error(std::make_error_code(std::errc::file_exists), "exclusive shared memory mutex create failed");
    }

    try {
        SharedLockGuard lock(mutexHandle_);
        auto* layout = layoutFrom(sharedView_);
        if (!createdMapping &&
            (layout->header.magic != kSharedStoreMagic ||
             !isCompatibleSharedStoreVersion(layout->header.version))) {
            throw std::runtime_error("shared memory version mismatch: " + segmentName_);
        }
        if (createdMapping) {
            std::memset(layout, 0, sizeof(SharedStoreLayout));
            layout->header.magic = kSharedStoreMagic;
            layout->header.version = createVersion;
        }
        latestSlotByIndex_.clear();
        latestSlotByIndex_.reserve(layout->header.latestCount);
        for (std::size_t i = 0; i < kMaxLatestSlots; ++i) {
            if (layout->latest[i].occupied) {
                latestSlotByIndex_[layout->latest[i].index] = i;
            }
        }
    } catch (...) {
        UnmapViewOfFile(sharedView_);
        CloseHandle(static_cast<HANDLE>(mutexHandle_));
        CloseHandle(static_cast<HANDLE>(mappingHandle_));
        sharedView_ = nullptr;
        mutexHandle_ = nullptr;
        mappingHandle_ = nullptr;
        throw;
    }
#else
    const int flags = openMode == MemoryStoreOpenMode::OpenExisting ? O_RDWR :
        openMode == MemoryStoreOpenMode::CreateExclusive ? O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC :
        O_CREAT | O_RDWR;
    const int fd = shm_open(segmentName_.c_str(), flags, 0600);
    if (fd < 0) {
        if (openMode == MemoryStoreOpenMode::CreateExclusive) {
            throw std::system_error(errno, std::generic_category(), "exclusive shared memory create failed: " + segmentName_);
        }
        throw std::runtime_error("shared memory open failed: " + segmentName_ + ": " + std::strerror(errno));
    }
    mappingHandle_ = reinterpret_cast<void*>(static_cast<std::intptr_t>(fd) + 1);
    PosixFileLockGuard fileLock(fd);

    struct stat shmStat;
    std::memset(&shmStat, 0, sizeof(shmStat));
    if (fstat(fd, &shmStat) != 0) {
        close(fd);
        mappingHandle_ = nullptr;
        throw std::runtime_error("fstat failed");
    }

    const bool needsInitialization = shmStat.st_size == 0;
    if ((openMode == MemoryStoreOpenMode::OpenExisting || !needsInitialization) &&
        shmStat.st_size != static_cast<off_t>(sizeof(SharedStoreLayout))) {
        close(fd);
        mappingHandle_ = nullptr;
        throw std::runtime_error("shared memory size mismatch: " + segmentName_);
    }
    if (needsInitialization) {
        if (ftruncate(fd, static_cast<off_t>(sizeof(SharedStoreLayout))) != 0) {
            close(fd);
            mappingHandle_ = nullptr;
            throw std::runtime_error("ftruncate failed");
        }
    }

    sharedView_ = mmap(nullptr, sizeof(SharedStoreLayout), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sharedView_ == MAP_FAILED) {
        close(fd);
        sharedView_ = nullptr;
        mappingHandle_ = nullptr;
        throw std::runtime_error("mmap failed");
    }

    auto* layout = layoutFrom(sharedView_);
    // A creator killed between ftruncate and publishing the magic leaves an all-zero header.
    // Nobody can have attached to it (attach requires the magic) and the file lock is held,
    // so finish the initialization instead of failing every process forever. A version
    // stamp (e.g. an unfinished offline migration target) is never initialized silently.
    const auto& probe = layout->header;
    const bool abandonedInitialization = !needsInitialization &&
        openMode != MemoryStoreOpenMode::OpenExisting &&
        probe.magic == 0 && probe.version == 0 && probe.latestCount == 0 &&
        probe.writeSequence == 0 && probe.persistentSequence == 0 && probe.pointUpdateSequence == 0;
    if (needsInitialization || abandonedInitialization) {
        std::memset(layout, 0, sizeof(SharedStoreLayout));
        try {
            initializePosixMutex(layout->header.mutex);
        } catch (...) {
            munmap(sharedView_, sizeof(SharedStoreLayout));
            sharedView_ = nullptr;
            close(fd);
            mappingHandle_ = nullptr;
            throw;
        }
        layout->header.magic = kSharedStoreMagic;
        layout->header.version = createVersion;
    } else if (layout->header.magic != kSharedStoreMagic ||
               !isCompatibleSharedStoreVersion(layout->header.version)) {
        munmap(sharedView_, sizeof(SharedStoreLayout));
        sharedView_ = nullptr;
        close(fd);
        mappingHandle_ = nullptr;
        throw std::runtime_error("shared memory version mismatch, rebuild all processes and restart");
    } else if (!hasValidRingCursors(layout->header)) {
        munmap(sharedView_, sizeof(SharedStoreLayout));
        sharedView_ = nullptr;
        close(fd);
        mappingHandle_ = nullptr;
        throw std::runtime_error("shared memory header cursors are corrupted: " + segmentName_);
    }
    try {
        SharedLockGuard sharedLock(&layout->header.mutex);
        latestSlotByIndex_.clear();
        latestSlotByIndex_.reserve(layout->header.latestCount);
        for (std::size_t i = 0; i < kMaxLatestSlots; ++i) {
            if (layout->latest[i].occupied) {
                latestSlotByIndex_[layout->latest[i].index] = i;
            }
        }
    } catch (...) {
        munmap(sharedView_, sizeof(SharedStoreLayout));
        sharedView_ = nullptr;
        close(fd);
        mappingHandle_ = nullptr;
        throw;
    }
#endif
}

bool MemoryPointStore::cleanupOrphanedSegment(const std::string& segmentName, bool allowLegacyRemoval) {
#ifdef _WIN32
    (void)segmentName;
    (void)allowLegacyRemoval;
    return false;
#else
    const auto normalizedName = normalizeSegmentName(segmentName);
    const int fd = shm_open(normalizedName.c_str(), O_RDWR, 0666);
    if (fd < 0) {
        return false;
    }

    bool removed = false;
    struct stat info{};
    if (fstat(fd, &info) != 0 || info.st_size != static_cast<off_t>(sizeof(SharedStoreLayout))) {
        close(fd);
        return false;
    }
    void* view = mmap(nullptr, sizeof(SharedStoreLayout), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (view != MAP_FAILED) {
        auto* layout = layoutFrom(view);
        if (layout->header.magic == kSharedStoreMagic &&
            isCompatibleSharedStoreVersion(layout->header.version) &&
            (layout->header.version >= 10 || allowLegacyRemoval)) {
            try {
                SharedLockGuard sharedLock(&layout->header.mutex);
                const auto ts = currentTimeMs();
                cleanupStaleOwnersAndClaims(layout, ts);
                if (!hasAnyActiveOwner(layout, ts)) {
                    removed = shm_unlink(normalizedName.c_str()) == 0;
                }
            } catch (...) {
            }
        }
        munmap(view, sizeof(SharedStoreLayout));
    }
    close(fd);
    return removed;
#endif
}

MemoryPointStore::MemoryPointStore(const MemoryStoreConfig& config)
    : MemoryPointStore(
          config.sharedMemoryName,
          MemoryStoreOpenMode::CreateOrOpen,
          static_cast<std::uint32_t>(config.sharedMemoryCreateVersion)
      ) {
    maxLatestPoints_ = config.maxLatestPoints == 0
        ? kMaxLatestSlots
        : std::max<std::size_t>(1, std::min(config.maxLatestPoints, kMaxLatestSlots));
    maxPendingWrites_ = std::max<std::size_t>(1, std::min(config.maxPendingWrites, kMaxPendingWriteSlots - 1));
    maxPersistentSamples_ = std::max<std::size_t>(1, std::min(config.maxPersistentSamples, kMaxPersistentSlots - 1));
}

MemoryPointStore::~MemoryPointStore() {
#ifdef _WIN32
    if (sharedView_ != nullptr) {
        UnmapViewOfFile(sharedView_);
        sharedView_ = nullptr;
    }
    if (mappingHandle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(mappingHandle_));
        mappingHandle_ = nullptr;
    }
    if (mutexHandle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(mutexHandle_));
        mutexHandle_ = nullptr;
    }
#else
    releaseOwnerClaims();
    if (sharedView_ != nullptr) {
        munmap(sharedView_, sizeof(SharedStoreLayout));
        sharedView_ = nullptr;
    }
    if (mappingHandle_ != nullptr) {
        const int fd = static_cast<int>(reinterpret_cast<std::intptr_t>(mappingHandle_) - 1);
        close(fd);
        mappingHandle_ = nullptr;
    }
#endif
}

void MemoryPointStore::ensureCurrentMapping() const {
    WriteLock lock(mutex_);
    refreshCurrentMappingLocked();
}

void MemoryPointStore::refreshCurrentMappingLocked() const {
#ifdef _WIN32
    return;
#else
    if (segmentName_.empty() || sharedView_ == nullptr || mappingHandle_ == nullptr) {
        return;
    }

    const int existingFd = static_cast<int>(reinterpret_cast<std::intptr_t>(mappingHandle_) - 1);
    const int currentFd = shm_open(segmentName_.c_str(), openMode_ == MemoryStoreOpenMode::CreateExclusive
        ? O_RDWR | O_NOFOLLOW | O_CLOEXEC : O_RDWR, 0600);
    if (currentFd < 0) {
        if (openMode_ == MemoryStoreOpenMode::OpenExisting || openMode_ == MemoryStoreOpenMode::CreateExclusive) {
            throw std::runtime_error(
                "required shared memory store disappeared: " + segmentName_ + ": " + std::strerror(errno)
            );
        }
        return;
    }

    struct stat existingStat;
    struct stat currentStat;
    std::memset(&existingStat, 0, sizeof(existingStat));
    std::memset(&currentStat, 0, sizeof(currentStat));
    if (fstat(existingFd, &existingStat) != 0 || fstat(currentFd, &currentStat) != 0) {
        close(currentFd);
        if (openMode_ == MemoryStoreOpenMode::OpenExisting || openMode_ == MemoryStoreOpenMode::CreateExclusive) {
            throw std::runtime_error("fstat failed while refreshing required shared memory mapping");
        }
        return;
    }

    const bool sameObject =
        existingStat.st_dev == currentStat.st_dev &&
        existingStat.st_ino == currentStat.st_ino &&
        existingStat.st_size == currentStat.st_size;
    if (openMode_ == MemoryStoreOpenMode::CreateExclusive &&
        (existingStat.st_size != static_cast<off_t>(sizeof(SharedStoreLayout)) ||
         currentStat.st_size != static_cast<off_t>(sizeof(SharedStoreLayout)))) {
        close(currentFd);
        throw std::runtime_error("exclusive shared memory layout size changed: " + segmentName_);
    }
    if (sameObject) {
        close(currentFd);
        return;
    }
    if (openMode_ == MemoryStoreOpenMode::CreateExclusive) {
        close(currentFd);
        throw std::runtime_error("exclusive shared memory identity or size changed: " + segmentName_);
    }

    if (currentStat.st_size != static_cast<off_t>(sizeof(SharedStoreLayout))) {
        close(currentFd);
        throw std::runtime_error("shared memory size mismatch while refreshing mapping");
    }

    void* newView = mmap(nullptr, sizeof(SharedStoreLayout), PROT_READ | PROT_WRITE, MAP_SHARED, currentFd, 0);
    if (newView == MAP_FAILED) {
        close(currentFd);
        throw std::runtime_error("mmap failed while refreshing shared memory mapping");
    }

    auto* newLayout = layoutFrom(newView);
    if (newLayout->header.magic != kSharedStoreMagic ||
        !isCompatibleSharedStoreVersion(newLayout->header.version) ||
        !hasValidRingCursors(newLayout->header)) {
        munmap(newView, sizeof(SharedStoreLayout));
        close(currentFd);
        throw std::runtime_error("shared memory version mismatch while refreshing mapping");
    }

    munmap(sharedView_, sizeof(SharedStoreLayout));
    close(existingFd);
    sharedView_ = newView;
    mappingHandle_ = reinterpret_cast<void*>(static_cast<std::intptr_t>(currentFd) + 1);

    latestSlotByIndex_.clear();
    {
        SharedLockGuard sharedLock(&newLayout->header.mutex);
        latestSlotByIndex_.reserve(newLayout->header.latestCount);
        for (std::size_t i = 0; i < kMaxLatestSlots; ++i) {
            if (newLayout->latest[i].occupied) {
                latestSlotByIndex_[newLayout->latest[i].index] = i;
            }
        }
    }
#endif
}

void MemoryPointStore::releaseOwnerClaims() {
#ifdef _WIN32
    return;
#else
    if (sharedView_ == nullptr) {
        return;
    }
    if (openMode_ == MemoryStoreOpenMode::CreateExclusive) {
        struct stat identity{};
        if (mappingHandle_ == nullptr ||
            fstat(static_cast<int>(reinterpret_cast<std::intptr_t>(mappingHandle_) - 1), &identity) != 0 ||
            identity.st_size != static_cast<off_t>(sizeof(SharedStoreLayout))) {
            // A shortened owned object cannot safely expose its mapped claim registry.
            return;
        }
    }

    auto* layout = layoutFrom(sharedView_);
    try {
        SharedLockGuard sharedLock(&layout->header.mutex);
        const auto ts = currentTimeMs();
        cleanupStaleOwnersAndClaims(layout, ts);
        for (auto& claim : layout->claims) {
            if (claim.occupied && claim.ownerId == ownerId_) {
                claim = SharedClaimSlot{};
            }
        }
        for (auto& owner : layout->owners) {
            if (owner.occupied && owner.ownerId == ownerId_) {
                owner = SharedOwnerSlot{};
            }
        }
        cleanupStaleOwnersAndClaims(layout, ts);
    } catch (...) {
        return;
    }
#endif
}

void MemoryPointStore::registerPoint(
    const std::string& machineCode,
    const std::string& meterCode,
    const PointDefinition& point
) {
    registerPoints(machineCode, meterCode, std::vector<PointDefinition>{point});
}

void MemoryPointStore::registerPoints(
    const std::string& machineCode,
    const std::string& meterCode,
    const std::vector<PointDefinition>& points
) {
    DeviceConfig config;
    config.machineCode = machineCode;
    config.meterCode = meterCode;
    config.points = points;
    registerDevicePoints(std::vector<DeviceConfig>{config});
}

void MemoryPointStore::registerDevicePoints(const std::vector<DeviceConfig>& configs) {
    WriteLock lock(mutex_);
    if (openMode_ == MemoryStoreOpenMode::CreateExclusive) {
        refreshCurrentMappingLocked();
    }

    struct PendingRegistration {
        std::string key;
        PointBinding binding;
        const PointDefinition* point = nullptr;
    };

    std::vector<PendingRegistration> pendingRegistrations;
    pendingRegistrations.reserve(configs.size() * 16);
    std::vector<const PointDefinition*> newPoints;
    std::unordered_map<std::string, std::uint32_t> pendingKeys;
    std::unordered_map<std::uint32_t, PointBinding> pendingBindings;

    for (const auto& config : configs) {
        for (const auto& point : config.points) {
            if (!point.enabled) {
                continue;
            }
            if (point.index == 0) {
                throw std::invalid_argument("point.index must be non-zero");
            }

            const auto key = buildKey(config.machineCode, config.meterCode, point.pointCode);
            const auto keyIt = keyToIndex_.find(key);
            if (keyIt != keyToIndex_.end() && keyIt->second != point.index) {
                throw std::invalid_argument("point key already bound to another index");
            }
            const auto pendingKeyIt = pendingKeys.find(key);
            if (pendingKeyIt != pendingKeys.end() && pendingKeyIt->second != point.index) {
                throw std::invalid_argument("point key already bound to another index");
            }

            const PointBinding binding{point.index, config.machineCode, config.meterCode, point.pointCode};
            const auto bindingIt = bindings_.find(point.index);
            if (bindingIt != bindings_.end()) {
                const auto& existing = bindingIt->second;
                if (existing.machineCode != binding.machineCode ||
                    existing.meterCode != binding.meterCode ||
                    existing.pointCode != binding.pointCode) {
                    throw std::invalid_argument("duplicate point.index detected");
                }
            }
            const auto pendingBindingIt = pendingBindings.find(point.index);
            if (pendingBindingIt != pendingBindings.end()) {
                const auto& existing = pendingBindingIt->second;
                if (existing.machineCode != binding.machineCode ||
                    existing.meterCode != binding.meterCode ||
                    existing.pointCode != binding.pointCode) {
                    throw std::invalid_argument("duplicate point.index detected");
                }
                continue;
            }

            pendingKeys[key] = point.index;
            pendingBindings[point.index] = binding;
            pendingRegistrations.push_back(PendingRegistration{key, binding, &point});
            if (registeredIndexes_.find(point.index) == registeredIndexes_.end()) {
                newPoints.push_back(&point);
            }
        }
    }

    if (newPoints.empty()) {
        for (const auto& entry : pendingKeys) {
            keyToIndex_[entry.first] = entry.second;
        }
        for (const auto& entry : pendingBindings) {
            bindings_[entry.first] = entry.second;
            registeredIndexes_.insert(entry.first);
        }
        return;
    }

#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    const auto ts = currentTimeMs();
    cleanupStaleOwnersAndClaims(layout2, ts);

    std::unordered_set<std::uint64_t> activeOtherOwners;
    for (const auto& owner : layout2->owners) {
        if (owner.ownerId != ownerId_ && isOwnerAlive(owner, ts)) {
            activeOtherOwners.insert(owner.ownerId);
        }
    }
    if (!activeOtherOwners.empty()) {
        std::unordered_set<std::uint32_t> claimedByOtherOwners;
        for (const auto& claim : layout2->claims) {
            if (claim.occupied && activeOtherOwners.find(claim.ownerId) != activeOtherOwners.end()) {
                claimedByOtherOwners.insert(claim.index);
            }
        }
        for (const auto* point : newPoints) {
            if (claimedByOtherOwners.find(point->index) != claimedByOtherOwners.end()) {
                throw std::invalid_argument("point.index already claimed by another active process");
            }
        }
    }

    auto* ownerSlot = allocateOwnerSlot(layout2, ownerId_);
    ownerSlot->heartbeatMs = ts;
    copyString(ownerSlot->source, kSourceSize, ownerSource_);

    std::unordered_map<std::uint32_t, SharedClaimSlot*> ownClaims;
    std::vector<SharedClaimSlot*> freeClaims;
    ownClaims.reserve(newPoints.size());
    freeClaims.reserve(newPoints.size());
    for (auto& claim : layout2->claims) {
        if (claim.occupied) {
            if (claim.ownerId == ownerId_) {
                ownClaims.emplace(claim.index, &claim);
            }
        } else if (freeClaims.size() < newPoints.size()) {
            freeClaims.push_back(&claim);
        }
    }

    std::size_t freeCursor = 0;
    for (const auto* point : newPoints) {
        SharedClaimSlot* claimSlot = nullptr;
        const auto existing = ownClaims.find(point->index);
        if (existing != ownClaims.end()) {
            claimSlot = existing->second;
        } else {
            if (freeCursor >= freeClaims.size()) {
                throw std::runtime_error("shared claim registry is full");
            }
            claimSlot = freeClaims[freeCursor++];
            *claimSlot = SharedClaimSlot{};
            claimSlot->index = point->index;
            claimSlot->ownerId = ownerId_;
            claimSlot->occupied = 1;
        }
        claimSlot->heartbeatMs = ts;
    }

    for (const auto& registration : pendingRegistrations) {
        keyToIndex_[registration.key] = registration.binding.index;
        bindings_[registration.binding.index] = registration.binding;
        registeredIndexes_.insert(registration.binding.index);
    }
}

void MemoryPointStore::publishClusterAuthority(const ClusterAuthoritySnapshot& snapshot) {
    SharedClusterAuthoritySnapshot encoded{};
    encoded.authorization = encodeAuthorization(snapshot.authorization);
    if ((snapshot.valid && !snapshot.authorization) || snapshot.targetIndexes.size() > 256 ||
        std::any_of(snapshot.targets.begin(), snapshot.targets.end(), [](double x) { return !std::isfinite(x); }))
        throw std::invalid_argument("invalid cluster authority snapshot");
    const std::set<std::uint32_t> targets(snapshot.targetIndexes.begin(), snapshot.targetIndexes.end());
    if (targets.count(0) || targets.size() != snapshot.targetIndexes.size())
        throw std::invalid_argument("invalid cluster authority target scope");
    encoded.occupied = 1;
    encoded.valid = snapshot.valid ? 1 : 0;
    encoded.role = snapshot.role;
    encoded.dispatchCode = snapshot.dispatchCode;
    encoded.stationStrategyActive = snapshot.stationStrategyActive ? 1 : 0;
    std::copy(snapshot.strategyKernelBootId.begin(), snapshot.strategyKernelBootId.end(), encoded.strategyKernelBootId);
    encoded.strategyNotAfterMonotonicMs = snapshot.strategyNotAfterMonotonicMs;
    encoded.targetCount = static_cast<std::uint32_t>(snapshot.targetIndexes.size());
    std::copy(snapshot.targets.begin(), snapshot.targets.end(), encoded.targets);
    std::copy(snapshot.targetIndexes.begin(), snapshot.targetIndexes.end(), encoded.targetIndexes);
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    SharedLockGuard sharedLock(&layoutFrom(sharedView_)->header.mutex);
#endif
    layoutFrom(sharedView_)->clusterAuthority = encoded;
}

Optional<ClusterAuthoritySnapshot> MemoryPointStore::clusterAuthority() const {
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    SharedLockGuard sharedLock(&layoutFrom(sharedView_)->header.mutex);
#endif
    const auto& stored = layoutFrom(sharedView_)->clusterAuthority;
    if (!stored.occupied) return NullOpt;
    if (stored.occupied != 1 || stored.valid > 1 || stored.stationStrategyActive > 1 || stored.targetCount > 256)
        throw std::runtime_error("malformed cluster authority snapshot");
    ClusterAuthoritySnapshot result;
    result.authorization = decodeAuthorization(stored.authorization);
    result.valid = stored.valid == 1;
    if (result.valid && !result.authorization) throw std::runtime_error("cluster authority has no context");
    result.role = stored.role;
    result.dispatchCode = stored.dispatchCode;
    result.stationStrategyActive = stored.stationStrategyActive == 1;
    std::copy(std::begin(stored.strategyKernelBootId), std::end(stored.strategyKernelBootId), result.strategyKernelBootId.begin());
    result.strategyNotAfterMonotonicMs = stored.strategyNotAfterMonotonicMs;
    std::copy(std::begin(stored.targets), std::end(stored.targets), result.targets.begin());
    result.targetIndexes.assign(stored.targetIndexes, stored.targetIndexes + stored.targetCount);
    return result;
}

void MemoryPointStore::putLatest(const PointValue& value) {
    WriteLock lock(mutex_);
    if (openMode_ == MemoryStoreOpenMode::CreateExclusive) {
        refreshCurrentMappingLocked();
    }
    const auto key = buildKey(value.machineCode, value.meterCode, value.pointCode);
    keyToIndex_[key] = value.index;
    bindings_[value.index] = PointBinding{value.index, value.machineCode, value.meterCode, value.pointCode};

#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    auto* slot = allocateLatestSlot(layout2, value.index, maxLatestPoints_, &latestSlotByIndex_);
    const bool hadLatestValue = slot->occupied != 0;
    const bool latestValueChanged = !hadLatestValue || slot->value != value.value;
    slot->index = value.index;
    slot->value = value.value;
    slot->quality = value.quality;
    slot->ts = value.ts;
    slot->expireAt = value.expireAt;
    slot->stale = value.stale ? 1 : 0;
    // Latest-slot reserved byte 0: the ingress that committed the value (LatestValueOrigin). Every
    // write sets it, so an ordinary writer can never leave a mailbox origin behind.
    slot->reserved[0] = static_cast<std::uint8_t>(value.origin);
    slot->occupied = 1;
    pushPointUpdate(
        layout2,
        PointUpdateRecord{
            0,
            value.index,
            value.value,
            value.quality,
            value.ts,
            value.expireAt
        }
    );

    if (value.isStore) {
        const auto intervalMs = static_cast<std::int64_t>(std::max(1, value.persistIntervalSec)) * 1000;
        const auto lastIt = lastPersistentSampleTs_.find(value.index);
        const bool firstPersistentSample = lastIt == lastPersistentSampleTs_.end();
        const bool immediate = value.persistOnChange && (firstPersistentSample || latestValueChanged);
        if (immediate || firstPersistentSample || (value.ts - lastIt->second) >= intervalMs) {
            const auto dropped = pushPersistentSample(
                layout2,
                PersistentPointSample{value.index, value.value, value.ts},
                maxPersistentSamples_
            );
            if (dropped > 0) {
                persistentDropped_.fetch_add(dropped, std::memory_order_relaxed);
            }
            lastPersistentSampleTs_[value.index] = value.ts;
            if (immediate) {
                immediatePersistentGeneration_.fetch_add(1, std::memory_order_release);
            }
        }
    }
}

Optional<StoredPointValue> MemoryPointStore::getLatest(
    const std::string& machineCode,
    const std::string& meterCode,
    const std::string& pointCode,
    std::int64_t nowMs
) const {
    ensureCurrentMapping();
    std::uint32_t index = 0;
    {
        ReadLock lock(mutex_);
        const auto keyIt = keyToIndex_.find(buildKey(machineCode, meterCode, pointCode));
        if (keyIt == keyToIndex_.end()) {
            return NullOpt;
        }
        index = keyIt->second;
    }
    return getLatestByIndex(index, nowMs);
}

Optional<StoredPointValue> MemoryPointStore::getLatestByIndex(
    std::uint32_t index,
    std::int64_t nowMs
) const {
    // Keep cache writeback in the same mapping protected by the instance lock.
    WriteLock lock(mutex_);
    refreshCurrentMappingLocked();
    Optional<PointBinding> binding;
    Optional<std::size_t> cachedSlot;
    binding = getBindingByIndex(index);
    const auto cached = latestSlotByIndex_.find(index);
    if (cached != latestSlotByIndex_.end()) {
        cachedSlot = cached->second;
    }

    SharedLatestSlot sample;
    {
#ifdef _WIN32
        SharedLockGuard sharedLock(mutexHandle_);
#else
        auto* layout = layoutFrom(sharedView_);
        SharedLockGuard sharedLock(&layout->header.mutex);
#endif
        const auto* layout2 = layoutFrom(sharedView_);
        const SharedLatestSlot* slot = nullptr;
        if (cachedSlot && *cachedSlot < kMaxLatestSlots) {
            const auto* candidate = &layout2->latest[*cachedSlot];
            if (candidate->occupied && candidate->index == index) {
                slot = candidate;
            }
        }
        if (slot == nullptr) {
            slot = findLatestSlot(layout2, index);
            if (slot != nullptr) {
                // Bound old keys left behind when other writers delete or reuse slots.
                if (latestSlotByIndex_.size() >= kMaxLatestSlots &&
                    latestSlotByIndex_.find(index) == latestSlotByIndex_.end()) {
                    latestSlotByIndex_.clear();
                }
                latestSlotByIndex_[index] = static_cast<std::size_t>(slot - layout2->latest);
            } else {
                latestSlotByIndex_.erase(index);
            }
        }
        if (slot == nullptr) {
            return NullOpt;
        }
        sample = *slot;
    }

    StoredPointValue value;
    value.index = sample.index;
    value.value = sample.value;
    value.quality = sample.quality;
    value.ts = sample.ts;
    value.expireAt = sample.expireAt;
    value.stale = sample.stale != 0;
    value.origin = latestOriginOf(sample);
    if (binding) {
        value.machineCode = binding->machineCode;
        value.meterCode = binding->meterCode;
        value.pointCode = binding->pointCode;
    }
    return markStale(value, nowMs);
}

std::vector<StoredPointValue> MemoryPointStore::getLatestByIndexes(
    const std::vector<std::uint32_t>& indexes,
    std::int64_t nowMs
) const {
    WriteLock lock(mutex_);
    refreshCurrentMappingLocked();
    std::unordered_map<std::uint32_t, PointBinding> bindingsSnapshot;
    std::unordered_map<std::uint32_t, std::size_t> slotSnapshot;
    std::unordered_set<std::uint32_t> missingSlotIndexes;
    bindingsSnapshot.reserve(indexes.size());
    slotSnapshot.reserve(indexes.size());
    missingSlotIndexes.reserve(indexes.size());
    for (const auto index : indexes) {
        const auto binding = bindings_.find(index);
        if (binding != bindings_.end()) {
            bindingsSnapshot.emplace(index, binding->second);
        }
        const auto slot = latestSlotByIndex_.find(index);
        if (slot != latestSlotByIndex_.end()) {
            slotSnapshot.emplace(index, slot->second);
        } else {
            missingSlotIndexes.insert(index);
        }
    }

    // Copy only fixed-size records under the SHM lock; build strings after releasing it.
    std::vector<SharedLatestSlot> samples;
    samples.reserve(indexes.size());
    {
#ifdef _WIN32
        SharedLockGuard sharedLock(mutexHandle_);
#else
        auto* layout = layoutFrom(sharedView_);
        SharedLockGuard sharedLock(&layout->header.mutex);
#endif
        const auto* layout2 = layoutFrom(sharedView_);
        const bool scannedMissingSlots = !missingSlotIndexes.empty();
        std::unordered_map<std::uint32_t, std::size_t> discoveredSlots;
        if (!missingSlotIndexes.empty()) {
            discoveredSlots.reserve(missingSlotIndexes.size());
            for (std::size_t slotIndex = 0;
                 slotIndex < kMaxLatestSlots && discoveredSlots.size() < missingSlotIndexes.size();
                 ++slotIndex) {
                const auto& candidate = layout2->latest[slotIndex];
                if (candidate.occupied && missingSlotIndexes.find(candidate.index) != missingSlotIndexes.end()) {
                    discoveredSlots.emplace(candidate.index, slotIndex);
                }
            }
        }

        for (const auto index : indexes) {
            const SharedLatestSlot* slot = nullptr;
            const auto cached = slotSnapshot.find(index);
            if (cached != slotSnapshot.end() && cached->second < kMaxLatestSlots) {
                const auto* candidate = &layout2->latest[cached->second];
                if (candidate->occupied && candidate->index == index) {
                    slot = candidate;
                }
            }
            if (slot == nullptr) {
                const auto discovered = discoveredSlots.find(index);
                if (discovered != discoveredSlots.end() && discovered->second < kMaxLatestSlots) {
                    const auto* candidate = &layout2->latest[discovered->second];
                    if (candidate->occupied && candidate->index == index) {
                        slot = candidate;
                    }
                }
            }
            if (slot == nullptr && scannedMissingSlots && missingSlotIndexes.find(index) != missingSlotIndexes.end()) {
                continue;
            }
            if (slot == nullptr) {
                slot = findLatestSlot(layout2, index);
            }
            if (slot == nullptr) {
                latestSlotByIndex_.erase(index);
                continue;
            }
            const auto slotIndex = static_cast<std::size_t>(slot - layout2->latest);
            if (latestSlotByIndex_.size() >= kMaxLatestSlots &&
                latestSlotByIndex_.find(index) == latestSlotByIndex_.end()) {
                latestSlotByIndex_.clear();
            }
            latestSlotByIndex_[index] = slotIndex;
            samples.push_back(*slot);
        }
    }

    std::vector<StoredPointValue> result;
    result.reserve(samples.size());
    for (const auto& sample : samples) {
        StoredPointValue value;
        value.index = sample.index;
        value.value = sample.value;
        value.quality = sample.quality;
        value.ts = sample.ts;
        value.expireAt = sample.expireAt;
        value.stale = sample.stale != 0;
        value.origin = latestOriginOf(sample);
        const auto binding = bindingsSnapshot.find(value.index);
        if (binding != bindingsSnapshot.end()) {
            value.machineCode = binding->second.machineCode;
            value.meterCode = binding->second.meterCode;
            value.pointCode = binding->second.pointCode;
        }
        result.push_back(markStale(value, nowMs));
    }
    return result;
}

std::vector<StoredPointValue> MemoryPointStore::getAllLatest(std::int64_t nowMs) const {
    ensureCurrentMapping();
    std::unordered_map<std::uint32_t, PointBinding> bindingsSnapshot;
    ReadLock lock(mutex_);
    bindingsSnapshot = bindings_;

#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    const auto* layout2 = layoutFrom(sharedView_);
    std::unordered_map<std::uint32_t, StoredPointValue> merged;
    merged.reserve(layout2->header.latestCount);
    for (const auto& slot : layout2->latest) {
        if (!slot.occupied) {
            continue;
        }
        StoredPointValue value;
        value.index = slot.index;
        value.value = slot.value;
        value.quality = slot.quality;
        value.ts = slot.ts;
        value.expireAt = slot.expireAt;
        value.stale = slot.stale != 0;
        value.origin = latestOriginOf(slot);
        const auto binding = bindingsSnapshot.find(value.index);
        if (binding != bindingsSnapshot.end()) {
            value.machineCode = binding->second.machineCode;
            value.meterCode = binding->second.meterCode;
            value.pointCode = binding->second.pointCode;
        }
        value = markStale(value, nowMs);

        const auto existing = merged.find(value.index);
        if (existing == merged.end() ||
            value.ts > existing->second.ts ||
            (value.ts == existing->second.ts && value.expireAt > existing->second.expireAt)) {
            merged[value.index] = value;
        }
    }

    std::vector<StoredPointValue> result;
    result.reserve(merged.size());
    for (const auto& entry : merged) {
        result.push_back(entry.second);
    }
    std::sort(result.begin(), result.end(), [](const StoredPointValue& lhs, const StoredPointValue& rhs) {
        return lhs.index < rhs.index;
    });
    return result;
}

std::vector<PointLeaseStatus> MemoryPointStore::getAllLeaseStatus(std::int64_t nowMs) const {
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    cleanupStaleOwnersAndClaims(layout2, nowMs);

    std::unordered_set<std::uint64_t> aliveOwners;
    for (const auto& owner : layout2->owners) {
        if (isOwnerAlive(owner, nowMs)) {
            aliveOwners.insert(owner.ownerId);
        }
    }
    std::unordered_map<std::uint32_t, PointLeaseStatus> merged;
    for (const auto& slot : layout2->latest) {
        if (!slot.occupied) {
            continue;
        }
        merged[slot.index].index = slot.index;
    }
    for (const auto& claim : layout2->claims) {
        if (!claim.occupied) {
            continue;
        }
        auto& item = merged[claim.index];
        item.index = claim.index;
        ++item.ownerCount;
        item.lastClaimTs = std::max(item.lastClaimTs, claim.heartbeatMs);
        if (aliveOwners.count(claim.ownerId) != 0) {
            item.hasActiveOwner = true;
        }
    }

    std::vector<PointLeaseStatus> result;
    result.reserve(merged.size());
    for (const auto& entry : merged) {
        result.push_back(entry.second);
    }
    std::sort(result.begin(), result.end(), [](const PointLeaseStatus& lhs, const PointLeaseStatus& rhs) {
        return lhs.index < rhs.index;
    });
    return result;
}

std::vector<StoredPointValue> MemoryPointStore::getDeviceLatest(
    const std::string& machineCode,
    const std::string& meterCode,
    std::int64_t nowMs
) const {
    std::vector<std::uint32_t> indexes;
    {
        ReadLock lock(mutex_);
        for (const auto& entry : bindings_) {
            const auto& binding = entry.second;
            if (binding.machineCode == machineCode && binding.meterCode == meterCode) {
                indexes.push_back(entry.first);
            }
        }
    }

    std::vector<StoredPointValue> result;
    result.reserve(indexes.size());
    for (const auto index : indexes) {
        const auto latest = getLatestByIndex(index, nowMs);
        if (latest) {
            result.push_back(*latest);
        }
    }
    return result;
}

void MemoryPointStore::submitWriteCommand(const PendingWriteCommand& command) {
    if (command.durableControl) validateControlCommandId(command.cmdId);
    if (command.index == 0) {
        throw std::invalid_argument("pending write index must be non-zero");
    }

    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    if (command.durableControl && layout2->header.version < 10) {
        throw std::runtime_error("durable control requires a controlled SHM v10 migration with all participants stopped and data preserved");
    }
    pushPendingWrite(layout2, command, maxPendingWrites_);
}

void MemoryPointStore::submitWriteCommands(const std::vector<PendingWriteCommand>& commands) {
    if (commands.empty()) {
        return;
    }
    const auto& cmdId = commands.front().cmdId;
    if (cmdId.empty()) {
        throw std::invalid_argument("pending write group cmdId must not be empty");
    }
    for (const auto& command : commands) {
        (void)encodeAuthorization(command.clusterAuthorization);
        if (command.durableControl) {
            throw std::invalid_argument("durable controls require individual operation IDs, not internal atomic groups");
        }
        if (command.index == 0) {
            throw std::invalid_argument("pending write index must be non-zero");
        }
        if (command.cmdId != cmdId) {
            throw std::invalid_argument("pending write group must use one cmdId");
        }
    }

    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    const auto pendingCount = ringCount(
        layout2->header.pendingWriteHead,
        layout2->header.pendingWriteTail,
        kMaxPendingWriteSlots
    );
    if (commands.size() > maxPendingWrites_ - std::min(maxPendingWrites_, pendingCount)) {
        throw std::runtime_error("shared pending write queue is full");
    }
    for (const auto& command : commands) {
        pushPendingWrite(layout2, command, maxPendingWrites_);
    }
}

std::vector<PendingWriteCommand> MemoryPointStore::drainPendingWriteCommands(std::size_t limit) {
    ensureCurrentMapping();
    std::set<std::uint32_t> registeredIndexes;
    ReadLock lock(mutex_);
    registeredIndexes = registeredIndexes_;

#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    return drainPendingWrites(layout2, limit, registeredIndexes.empty() ? nullptr : &registeredIndexes, nullptr);
}

std::vector<PendingWriteCommand> MemoryPointStore::drainPendingWriteCommandsByCmdId(
    const std::string& cmdId,
    std::size_t limit
) {
    if (cmdId.empty()) {
        return {};
    }

    ensureCurrentMapping();
    std::set<std::uint32_t> registeredIndexes;
    ReadLock lock(mutex_);
    registeredIndexes = registeredIndexes_;

#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    return drainPendingWrites(layout2, limit, registeredIndexes.empty() ? nullptr : &registeredIndexes, &cmdId);
}

std::vector<PendingWriteCommand> MemoryPointStore::peekPendingWriteCommands(std::size_t limit) const {
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    const auto* layout2 = layoutFrom(sharedView_);
    return peekPendingWrites(layout2, limit);
}

void MemoryPointStore::recordWritebackResult(const WritebackResultRecord& result) {
    if (result.cmdId.empty()) {
        return;
    }

    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    pushWritebackResult(layout2, result);
}

Optional<WritebackResultRecord> MemoryPointStore::getWritebackResult(const std::string& cmdId) const {
    if (cmdId.empty()) {
        return NullOpt;
    }

    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    const auto* layout2 = layoutFrom(sharedView_);
    return findWritebackResult(layout2, cmdId, 0, false);
}

std::vector<WritebackResultRecord> MemoryPointStore::recentWritebackResults(
    std::uint32_t index, std::size_t limit
) const {
    if (index == 0 || limit == 0 || limit > 100) throw std::invalid_argument("invalid receipt query bounds");
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    const auto* data = layoutFrom(sharedView_);
    std::vector<WritebackResultRecord> results;
    auto cursor = data->header.writebackResultTail;
    // Walk backwards by insertion order, independent of clock corrections.
    while (cursor != data->header.writebackResultHead && results.size() < limit) {
        cursor = (cursor + kMaxWritebackResultSlots - 1) % kMaxWritebackResultSlots;
        const auto& slot = data->writebackResults[cursor];
        if (!slot.occupied || slot.index != index) continue;
        WritebackResultRecord r;
        r.cmdId = readString(slot.cmdId, kCmdIdSize);
        r.index = slot.index; r.value = slot.value;
        r.message = readString(slot.message, kWritebackMessageSize);
        r.stage = readString(slot.stage, kWritebackStageSize);
        r.requestedAt = slot.requestedAt; r.acceptedAt = slot.acceptedAt;
        r.startedAt = slot.startedAt; r.completedAt = slot.completedAt;
        r.queueDelayMs = slot.queueDelayMs; r.deviceWriteMs = slot.deviceWriteMs;
        r.edgeElapsedMs = slot.edgeElapsedMs; r.totalElapsedMs = slot.totalElapsedMs;
        r.verifyAttempted = slot.verifyAttempted != 0; r.verifyPassed = slot.verifyPassed != 0;
        decodeReceiptOutcome(slot, r);
        results.push_back(std::move(r));
    }
    return results;
}

Optional<WritebackResultRecord> MemoryPointStore::getWritebackResult(
    const std::string& cmdId,
    std::uint32_t index
) const {
    if (cmdId.empty() || index == 0) {
        return NullOpt;
    }

    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    const auto* layout2 = layoutFrom(sharedView_);
    return findWritebackResult(layout2, cmdId, index, true);
}

MemoryStoreStats MemoryPointStore::getStats() const {
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    const auto* layout2 = layoutFrom(sharedView_);
    MemoryStoreStats stats;
    stats.sharedMemoryName = segmentName_;
    stats.latestCount = layout2->header.latestCount;
    stats.latestCapacity = kMaxLatestSlots;
    stats.latestConfiguredLimit = maxLatestPoints_;
    stats.pendingWriteCount = ringCount(
        layout2->header.pendingWriteHead,
        layout2->header.pendingWriteTail,
        kMaxPendingWriteSlots
    );
    stats.pendingWriteCapacity = kMaxPendingWriteSlots - 1;
    stats.pendingWriteConfiguredLimit = maxPendingWrites_;
    stats.persistentCount = ringCount(
        layout2->header.persistentHead,
        layout2->header.persistentTail,
        kMaxPersistentSlots
    );
    stats.persistentCapacity = kMaxPersistentSlots - 1;
    stats.persistentConfiguredLimit = maxPersistentSamples_;
    stats.pointUpdateCount = ringCount(
        layout2->header.pointUpdateHead,
        layout2->header.pointUpdateTail,
        kMaxPointUpdateSlots
    );
    stats.pointUpdateCapacity = kMaxPointUpdateSlots - 1;
    stats.writeSequence = layout2->header.writeSequence;
    stats.persistentSequence = layout2->header.persistentSequence;
    stats.pointUpdateSequence = layout2->header.pointUpdateSequence;
    return stats;
}

std::vector<PersistentPointSample> MemoryPointStore::peekPersistentSamples(std::size_t limit) const {
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    return peekPersistent(layoutFrom(sharedView_), limit);
}

std::size_t MemoryPointStore::acknowledgePersistentSamples(std::uint64_t throughSequence) {
    if (throughSequence == 0) {
        return 0;
    }
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    return acknowledgePersistent(layoutFrom(sharedView_), throughSequence);
}

std::vector<PersistentPointSample> MemoryPointStore::drainPersistentSamples() {
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    return drainPersistent(layout2);
}

std::uint64_t MemoryPointStore::consumePersistentDropCount() {
    return persistentDropped_.exchange(0, std::memory_order_relaxed);
}

std::uint64_t MemoryPointStore::immediatePersistentGeneration() const noexcept {
    return immediatePersistentGeneration_.load(std::memory_order_acquire);
}

std::vector<PointUpdateRecord> MemoryPointStore::drainPointUpdates(std::size_t limit) {
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    return edge_gateway::drainPointUpdates(layout2, limit);
}

void MemoryPointStore::heartbeatRegisteredPoints(std::int64_t nowMs) {
    // Periodic writer path: follow a replaced segment so this owner's claims and later
    // writes land where readers look (hot putLatest keeps its single mapping).
    ensureCurrentMapping();
    ReadLock lock(mutex_);
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    cleanupStaleOwnersAndClaims(layout2, nowMs);
    auto* ownerSlot = allocateOwnerSlot(layout2, ownerId_);
    ownerSlot->heartbeatMs = nowMs;
    copyString(ownerSlot->source, kSourceSize, ownerSource_);

    std::unordered_set<std::uint32_t> pendingIndexes(registeredIndexes_.begin(), registeredIndexes_.end());
    std::vector<SharedClaimSlot*> freeClaims;
    freeClaims.reserve(pendingIndexes.size());
    for (auto& claim : layout2->claims) {
        if (claim.occupied) {
            if (claim.ownerId == ownerId_) {
                const auto pending = pendingIndexes.find(claim.index);
                if (pending != pendingIndexes.end()) {
                    claim.heartbeatMs = nowMs;
                    pendingIndexes.erase(pending);
                }
            }
        } else if (freeClaims.size() < pendingIndexes.size()) {
            freeClaims.push_back(&claim);
        }
    }

    auto freeIt = freeClaims.begin();
    for (const auto index : pendingIndexes) {
        if (freeIt == freeClaims.end()) {
            throw std::runtime_error("shared claim registry is full");
        }
        auto* claimSlot = *freeIt++;
        *claimSlot = SharedClaimSlot{};
        claimSlot->index = index;
        claimSlot->ownerId = ownerId_;
        claimSlot->occupied = 1;
        claimSlot->heartbeatMs = nowMs;
    }
}

void MemoryPointStore::removeExpired(std::int64_t nowMs) {
    WriteLock lock(mutex_);
    refreshCurrentMappingLocked();
#ifdef _WIN32
    SharedLockGuard sharedLock(mutexHandle_);
#else
    auto* layout = layoutFrom(sharedView_);
    SharedLockGuard sharedLock(&layout->header.mutex);
#endif
    auto* layout2 = layoutFrom(sharedView_);
    cleanupStaleOwnersAndClaims(layout2, nowMs);
    std::unordered_set<std::uint64_t> activeOwners;
    for (const auto& owner : layout2->owners) {
        if (isOwnerAlive(owner, nowMs)) {
            activeOwners.insert(owner.ownerId);
        }
    }
    std::unordered_set<std::uint32_t> activelyClaimedIndexes;
    for (const auto& claim : layout2->claims) {
        if (claim.occupied && activeOwners.find(claim.ownerId) != activeOwners.end()) {
            activelyClaimedIndexes.insert(claim.index);
        }
    }
    for (auto& slot : layout2->latest) {
        if (!slot.occupied) {
            continue;
        }
        StoredPointValue value;
        value.index = slot.index;
        value.value = slot.value;
        value.quality = slot.quality;
        value.ts = slot.ts;
        value.expireAt = slot.expireAt;
        if (isExpired(value, nowMs) || activelyClaimedIndexes.find(slot.index) == activelyClaimedIndexes.end()) {
            latestSlotByIndex_.erase(slot.index);
            slot = SharedLatestSlot{};
            if (layout2->header.latestCount > 0) {
                --layout2->header.latestCount;
            }
        }
    }
}

std::string MemoryPointStore::buildKey(
    const std::string& machineCode,
    const std::string& meterCode,
    const std::string& pointCode
) {
    return machineCode + ":" + meterCode + ":" + pointCode;
}

Optional<PointBinding> MemoryPointStore::getBindingByIndex(std::uint32_t index) const {
    const auto it = bindings_.find(index);
    if (it == bindings_.end()) {
        return NullOpt;
    }
    return it->second;
}

bool MemoryPointStore::isExpired(const StoredPointValue& value, std::int64_t nowMs) {
    return value.expireAt > 0 && nowMs > value.expireAt;
}

StoredPointValue MemoryPointStore::markStale(StoredPointValue value, std::int64_t nowMs) {
    value.sourceStale = value.stale;
    value.stale = isExpired(value, nowMs);
    return value;
}

}  // namespace edge_gateway
