#pragma once
#include "edge_gateway/station_dual_lan.hpp"
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include "ota_query_sha256.hpp"
#include <cmath>
#include <cstring>
#include <map>
#include <limits>
#include <optional>

namespace edge_gateway::i104 {
// Bound the P0-4 exact-key set without expiring the caller's monotonic source/transaction watermark.
// Each batch admits at most capacity attempts, so an insert cannot fail due to lifetime traffic volume.
class DedupBatch {
  public:
    DualLanDeduplicator &next(std::uint64_t generation) {
        if (!entries_ || generation != generation_ || used_ == capacity) {
            entries_.emplace(generation, capacity);
            generation_ = generation;
            used_ = 0;
        }
        ++used_;
        return *entries_;
    }

  private:
    static constexpr size_t capacity = 1024;
    std::optional<DualLanDeduplicator> entries_;
    std::uint64_t generation_ = 0;
    size_t used_ = 0;
};

// The key identifies the device fact; the digest proves its payload. Do not hash local
// receipt clocks, transport CRC, struct padding, or a formatted floating-point value.
inline std::string sampleFingerprint(const StationAtomicSampleRecord &r) {
    std::string bytes(r.pointCode);
    bytes.push_back('\0');
    auto word = [&](std::uint64_t n) {
        for (unsigned i = 0; i < 8; ++i) {
            bytes.push_back(static_cast<char>(n & 255));
            n >>= 8;
        }
    };
    std::uint64_t value;
    static_assert(sizeof(value) == sizeof(r.value) && std::numeric_limits<double>::is_iec559);
    std::memcpy(&value, &r.value, sizeof(value)); // Preserve the sign of zero; collapse all NaN payloads.
    word(std::isnan(r.value) ? UINT64_C(0x7ff8000000000000) : value);
    word(r.quality);
    word(r.hasDeviceTs);
    word(r.deviceTsMs);
    word(r.timeQuality);
    word(r.clockEpoch);
    word(r.authorityId);
    word(r.maxAgeMs);
    word(r.errorBoundUs);
    return ota_query_detail::sha256Hex(bytes);
}

enum class Admission { New, Discontinuity, Duplicate, Conflict, Unproven };
// One bounded FIFO of equality evidence per approved source/stream, scoped to its current epoch.
// Dropping an entry never drops the high watermark or turns a late arrival into a proven duplicate.
class SampleWindow {
  public:
    Admission observe(const StationAtomicSampleRecord &r, bool events, bool firstOnLan) {
        if (r.sourceEpoch < epoch_)
            return Admission::Unproven;
        auto digest = sampleFingerprint(r);
        if (r.sourceEpoch == epoch_ && r.sampleSeq <= last_) {
            auto it = retained_.find(r.sampleSeq);
            if (it == retained_.end())
                return Admission::Unproven;
            return it->second == digest ? Admission::Duplicate : Admission::Conflict;
        }
        if (!firstOnLan)
            return Admission::Unproven;
        bool discontinuity = epoch_ && (epoch_ != r.sourceEpoch || (events && r.sampleSeq - 1 != last_));
        if (epoch_ != r.sourceEpoch)
            retained_.clear();
        epoch_ = r.sourceEpoch;
        last_ = r.sampleSeq;
        if (retained_.size() == capacity)
            retained_.erase(retained_.begin());
        retained_.emplace(last_, std::move(digest));
        return discontinuity ? Admission::Discontinuity : Admission::New;
    }

  private:
    static constexpr size_t capacity = 1024;
    std::uint64_t epoch_ = 0, last_ = 0;
    std::map<std::uint64_t, std::string> retained_;
};
} // namespace edge_gateway::i104
