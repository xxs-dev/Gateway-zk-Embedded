#pragma once
#include "edge_gateway/station_dual_lan.hpp"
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
} // namespace edge_gateway::i104
