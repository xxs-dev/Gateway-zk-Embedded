#pragma once
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include "edge_gateway/station_time_sync.hpp"
#include <condition_variable>
#include <map>
#include <thread>
namespace edge_gateway {
// Copy to the *consuming* adapter. Every supply must recheck on its local clock, independently
// of whether the projecting writer still runs. Unguarded raw-v11 readers are not station outlets.
struct StationSupplyPage;
class StationV11SupplyGate {
  public:
    static StationV11SupplyGate openOutlet(const MemoryPointStore &, std::uint32_t index);
    // Does not enter MPST or the publisher. Recheck at send time, never cache a good reply.
    bool usableForSupply(std::uint64_t expectedClockEpoch) const;
    Optional<StoredPointValue> read(const MemoryPointStore &, std::uint64_t expectedClockEpoch,
                                    std::int64_t wallMs) const;
    bool usable(StationClockGuard &, std::int64_t nowMonoMs) const;

  private:
    friend class StationV11Projector;
    static StationV11SupplyGate publisher(const MemoryPointStore &, std::uint32_t);
    void closePage() const;
    void commitPage(std::uint64_t epoch, std::int64_t start, std::int64_t deadline) const;
    std::uint64_t ticket(std::uint64_t epoch) const;
    std::shared_ptr<StationSupplyPage> page_;
    std::string storeName_;
    std::uint32_t index_ = 0;
    CommittedStationSample sample_;
    ClockUsagePermit permit_;
    std::shared_ptr<std::atomic<bool>> open_;
    std::int64_t deadline_ = 0;
};
class StationV11Projector {
  public:
    using Clock = StationClockGuard::Clock;
    StationV11Projector(MemoryPointStore &, StationClockGuard &, Clock mono = stationMonotonicMs,
                        Clock wall = stationWallMs);
    ~StationV11Projector();
    StationV11Projector(const StationV11Projector &) = delete;
    // Binding is commissioned, not learned from an incoming frame. Start invalid even after a restart.
    void registerCriticalPoint(std::uint32_t index, const StationSourceId &, const std::string &pointCode);
    StationV11SupplyGate project(std::uint32_t index, const CommittedStationSample &, const ClockUsagePermit &);
    void offline(std::uint32_t index);
    void checkDeadlines();

  private:
    struct Entry {
        StationSourceId source;
        PointValue value;
        StationV11SupplyGate gate, outlet;
        std::uint64_t epoch = 0, seq = 0;
        bool dirty = true;
    };
    void revoke(Entry &);
    void watch();
    MemoryPointStore &store_;
    StationClockGuard &clock_;
    Clock mono_, wall_;
    std::map<std::uint32_t, Entry> entries_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::thread watcher_;
};
} // namespace edge_gateway
