#pragma once
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include "edge_gateway/station_time_sync.hpp"
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
namespace station_test {
using namespace edge_gateway;
#define CHECK(expr)                                                                                                \
    do {                                                                                                           \
        if (!(expr))                                                                                               \
            throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #expr);         \
    } while (false)
struct Ledger {
    char path[64] = "/tmp/gz-p03-epoch-XXXXXX";
    Ledger() {
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        close(fd);
    }
    ~Ledger() {
        unlink(path);
    }
};
inline StationSourceId source() {
    StationSourceId id{};
    std::strcpy(id.authenticatedNode, "node-a");
    std::strcpy(id.logicalDevice, "inverter-a");
    return id;
}
inline StationAtomicSampleRecord sample(std::uint64_t epoch, std::uint64_t seq = 1, std::uint64_t clock = 1) {
    StationAtomicSampleRecord r{};
    r.sourceId = source();
    std::strcpy(r.pointCode, "P");
    r.sourceEpoch = epoch;
    r.sampleSeq = seq;
    r.clockEpoch = clock;
    r.mappingEpoch = 2;
    r.authorityId = 78;
    r.value = 15.0;
    r.quality = 1;
    r.hasDeviceTs = 1;
    r.deviceTsMs = 10000;
    r.timeQuality = ValueValid | SourceTimeTrusted | CrossNodeComparable;
    r.maxAgeMs = 100;
    r.receivedWallMs = 10000;
    r.receivedMonotonicMs = 1000;
    r.errorBoundUs = 0;
    return r;
}
inline StationTimeObservation normal(std::int64_t now) {
    StationTimeObservation o{};
    o.monoMs = now;
    o.wallMs = now + 100000;
    o.offsetMs = 1.5;
    o.sourceLocked = o.sourceAuthorized = o.systemLocked = o.phcChainTrusted = o.eventChannelHealthy = true;
    o.collectorEpoch = 4;
    o.eventSeq = 10;
    o.measurementAgeMs = 0;
    o.errorBoundUs = 1500;
    return o;
}
inline void recover(StationClockGuard &g, std::int64_t &now) {
    for (int i = 0; i < 10; ++i)
        g.observe(normal(++now));
    CHECK(g.snapshot().state == StationTimeState::Normal);
}
} // namespace station_test
