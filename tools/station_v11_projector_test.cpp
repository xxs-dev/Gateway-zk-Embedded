#include "edge_gateway/station_v11_projector.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include "edge_gateway/gateway_daemon.hpp"
#include <csignal>
#include <sys/wait.h>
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
bool modbus(const StoredPointValue &v) { return v.quality == 1 && !v.stale && std::isfinite(v.value); }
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
    ~Fixture() { shm_unlink(("/" + name).c_str()); }
    std::int64_t time() { return real ? stationMonotonicMs() : mono.load(); }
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
    ClockUsagePermit permit() { return guard.grant(guard.challenge()); }
    bool isBad() {
        auto v = store.getLatestByIndex(88, wall);
        return v && v->quality == 0 && v->stale && v->sourceStale && v->expireAt > 0 && v->expireAt < wall &&
               !agc(*v) && !modbus(*v);
    }
    void bad() { CHECK(isBad()); }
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
void stoppedProjector() {
    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pipefd[0]);
        Fixture f(true);
        auto s = f.commit(f.next());
        auto p = f.permit();
        f.projector.project(88, s, p);
        f.good();
        std::uint64_t info[]{p.epoch(), static_cast<std::uint64_t>(f.time())};
        if (write(pipefd[1], info, sizeof(info)) != sizeof(info))
            _exit(1);
        unlink(f.ledger.path); // the deliberately killed fixture cannot run its destructor
        raise(SIGSTOP);
        _exit(0);
    }
    close(pipefd[1]);
    std::uint64_t info[2]{};
    CHECK(read(pipefd[0], info, sizeof(info)) == sizeof(info));
    close(pipefd[0]);
    int status;
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
    struct Cleanup {
        pid_t pid;
        ~Cleanup() {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    } cleanup{child};
    auto name = "gz_p03_test_" + std::to_string(child);
    MemoryPointStore store(name, MemoryStoreOpenMode::OpenExisting);
    auto outlet = StationV11SupplyGate::openOutlet(store, 88);
    CHECK(outlet.read(store, info[0], 5000) && !outlet.read(store, info[0] + 1, 5000));
    const auto started = static_cast<std::int64_t>(info[1]);
    while (outlet.usableForSupply(info[0]))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto elapsed = stationMonotonicMs() - started;
    CHECK(elapsed <= 100 && !outlet.read(store, info[0], 5000));
    while (stationMonotonicMs() - started < 126)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    auto raw = store.getLatestByIndex(88, 5000);
    CHECK(raw && raw->quality == 1 && !raw->stale);
    CHECK(!outlet.read(store, info[0], 5000));
    std::cout << "SIGSTOP projector: cross-process outlet closed after " << elapsed
              << " ms; raw v11 still good at 126 ms\n";
    shm_unlink(("/" + name).c_str());
    shm_unlink(("/gz_gate1_88_" + name).c_str());
}
void forbiddenRoles() {
    Fixture f;
    DeviceConfig device;
    device.northboundServer.enabled = true;
    device.points.resize(1);
    device.points.front().northbound.onInvalid = "hold";
    requireLegacyNorthboundAllowed(NodeProfile::AllInOne, device);
    for (auto profile : {NodeProfile::Ccu, NodeProfile::Coord, NodeProfile::StationScada}) {
        bool denied = false;
        try {
            requireLegacyNorthboundAllowed(profile, device);
        } catch (const std::exception &) {
            denied = true;
        }
        CHECK(denied);
        denied = false;
        try {
            GatewayDaemon daemon(device, f.store, std::shared_ptr<IModbusClient>{}, nullptr, nullptr, nullptr, "",
                                 profile);
        } catch (const std::invalid_argument &e) {
            denied = std::string(e.what()).find("unguarded Modbus") != std::string::npos;
        }
        CHECK(denied);
    }
}
} // namespace
int main() {
    try {
        simulated();
        stoppedProjector();
        forbiddenRoles();
        realDeadline(true);
        realDeadline(false);
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
