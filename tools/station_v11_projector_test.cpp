#include "edge_gateway/station_v11_projector.hpp"
#include "station_sample_test_support.hpp"
#include <atomic>
#include <cmath>
#include <sys/mman.h>
#include <thread>
using namespace station_test;
namespace {
bool agc(const StoredPointValue &v) {
    return !(v.quality <= 0 || v.stale || !std::isfinite(v.value) || v.ts <= 0);
}
bool modbus(const StoredPointValue &v) {
    return v.quality == 1 && !v.stale && std::isfinite(v.value);
}
struct Fixture {
    Ledger ledger;
    StationAtomicSampleRing ring{8, source(), ledger.path};
    std::string name = "gz_p03_test_" + std::to_string(getpid());
    MemoryPointStore store{name, MemoryStoreOpenMode::CreateExclusive};
    bool real;
    std::atomic<std::int64_t> mono{10000}, wall{10000};
    StationClockGuard guard;
    StationV11Projector projector;
    std::uint64_t sourceEpoch = 0, seq = 0;
    Fixture(bool actual = false)
        : real(actual), guard(10, [this] { return time(); }),
          projector(store, guard, [this] { return time(); }, [this] { return wall.load(); }) {
        for (int i = 0; i < 10; ++i) {
            if (real)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            else
                ++mono;
            guard.observe(normal(time()));
        }
        CHECK(guard.snapshot().state == StationTimeState::Normal);
        sourceEpoch = ring.beginSnapshot(2, guard.snapshot().clockEpoch);
        projector.registerCriticalPoint(88, source(), "P");
        bad();
    }
    ~Fixture() {
        shm_unlink(("/" + name).c_str());
    }
    std::int64_t time() {
        return real ? stationMonotonicMs() : mono.load();
    }
    StationAtomicSampleRecord next() {
        auto r = sample(sourceEpoch, ++seq, guard.snapshot().clockEpoch);
        r.receivedMonotonicMs = time();
        r.receivedWallMs = r.deviceTsMs = wall;
        r.maxAgeMs = 5000;
        return r;
    }
    CommittedStationSample commit(StationAtomicSampleRecord r) {
        CommittedStationSample s;
        CHECK(ring.publish(r) == StationRingResult::Ok && ring.consume(s) == StationRingResult::Ok);
        return s;
    }
    ClockUsagePermit permit() {
        return guard.grant(guard.challenge());
    }
    bool isBad() {
        auto v = store.getLatestByIndex(88, wall);
        return v && v->quality == 0 && v->stale && v->sourceStale && v->expireAt > 0 && v->expireAt < wall &&
               !agc(*v) && !modbus(*v);
    }
    void bad() {
        CHECK(isBad());
    }
    void good() {
        auto v = store.getLatestByIndex(88, wall);
        CHECK(v && v->quality == 1 && !v->stale && !v->sourceStale && agc(*v) && modbus(*v));
    }
};
void simulated() {
    Fixture f;
    auto s = f.commit(f.next());
    auto p = f.permit();
    auto gate = f.projector.project(88, s, p);
    CHECK(gate.usable(f.guard, f.time()));
    f.good();
    f.mono += 79;
    f.good();
    f.wall -= 3000;
    ++f.mono;
    CHECK(!gate.usable(f.guard, f.time()));
    f.projector.checkDeadlines();
    f.bad();
    f.projector.project(88, s, f.permit());
    f.bad();
    for (int fault = 0; fault < 6; ++fault) {
        auto r = f.next();
        p = f.permit();
        if (fault == 0)
            p = {};
        if (fault == 1)
            r.receivedMonotonicMs -= r.maxAgeMs;
        if (fault == 2)
            r.quality = 0;
        if (fault == 3)
            r.timeQuality = ValueValid | TimeInvalid;
        if (fault == 4)
            r.hasDeviceTs = 0;
        if (fault == 5)
            r.deviceTsMs -= r.maxAgeMs;
        f.projector.project(88, f.commit(r), p);
        f.bad();
    }
    s = f.commit(f.next());
    gate = f.projector.project(88, s, f.permit());
    f.good();
    f.projector.offline(88);
    CHECK(!gate.usable(f.guard, f.time()));
    f.bad();
    s = f.commit(f.next());
    gate = f.projector.project(88, s, f.permit());
    f.good();
    f.ring.readerRestart();
    CHECK(!gate.usable(f.guard, f.time()));
    f.projector.checkDeadlines();
    f.bad();
}
void realDeadline(bool notify) {
    Fixture f(true);
    auto s = f.commit(f.next());
    auto started = f.time();
    auto p = f.permit();
    auto gate = f.projector.project(88, s, p);
    f.good();
    auto detection = f.time();
    if (notify)
        f.guard.notifyEvent(4, 11, 1, 0); // otherwise silently lose notification, never publish another value
    f.wall -= 5000;                       // v11 wall TTL alone would still report the old good value
    while (!f.isBad() && f.time() - detection <= 105)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto elapsed = f.time() - detection;
    CHECK(!gate.usable(f.guard, f.time()) && elapsed <= 100);
    f.bad();
    CHECK(p.deadline() <= started + 81);
    std::cout << (notify ? "step notification" : "lost notification") << ": " << elapsed
              << " ms to bad v11 readback\n";
}
} // namespace
int main() {
    try {
        simulated();
        realDeadline(true);
        realDeadline(false);
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
