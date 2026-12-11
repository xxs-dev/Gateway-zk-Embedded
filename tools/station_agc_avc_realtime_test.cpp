#include "agc_rt_fixture.hpp"
#include "edge_gateway/agc_rt_bootstrap.hpp"
#include "station_sample_test_support.hpp"
#include <cstdlib>
#include <new>
#include <sys/resource.h>
#include <sys/wait.h>

// Count only the actual control thread's window. Link wrapping also covers direct C allocator calls in the static
// library.
thread_local bool counting = false;
thread_local unsigned allocations = 0;
extern "C" void *__real_malloc(size_t);
extern "C" void *__real_calloc(size_t, size_t);
extern "C" void *__real_realloc(void *, size_t);
extern "C" void *__wrap_malloc(size_t n) {
    allocations += counting;
    return __real_malloc(n);
}
extern "C" void *__wrap_calloc(size_t n, size_t s) {
    allocations += counting;
    return __real_calloc(n, s);
}
extern "C" void *__wrap_realloc(void *p, size_t n) {
    allocations += counting;
    return __real_realloc(p, n);
}
void *operator new(size_t n) {
    allocations += counting;
    if (auto p = __real_malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void *operator new[](size_t n) { return ::operator new(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
void operator delete[](void *p, size_t) noexcept { std::free(p); }
namespace {
using namespace agc_fixture;
using R = AgcRtResult;
struct Clock : AgcRtClock {
    AgcNs t = 1000 * ms;
    AgcNs now() const noexcept override { return t; }
};
struct Outlet : AgcRtOutlet {
    unsigned calls = 0;
    bool ack = true;
    bool accept(const AgcSubmission &tx, const AgcAvcRealtimeEngine &e) override {
        CHECK(e.ticketLive(tx));
        ++calls;
        return ack;
    }
};
struct Rig {
    Clock clock;
    Bus bus;
    Outlet out;
    AgcAvcRealtimeEngine e;
    explicit Rig(AgcAvcConfig c = config()) : e(std::move(c), bus, clock) {
        e.pretouch();
        e.bootstrapComplete(true);
    }
    void cmd(unsigned i) {
        bus.command(clock.t, i, i * 2);
        e.adapt();
    }
    R cycle(AgcNs lag = 0) {
        counting = true;
        auto r = e.cycle(clock.t - lag);
        counting = false;
        CHECK(allocations == 0);
        return r;
    }
};
void cycles() {
    // Positive control: these exact link-time hooks must see both C and C++ allocations in this thread.
    void *(*volatile callNew)(std::size_t) = ::operator new;
    void *(*volatile callMalloc)(std::size_t) = std::malloc;
    counting = true;
    void *one = callNew(17);
    void *two = callMalloc(19);
    counting = false;
    ::operator delete(one);
    std::free(two);
    CHECK(allocations == 2);
    allocations = 0;
    CHECK(nextAgcRelease(100, 101, 10) == 110 && nextAgcRelease(100, 130, 10) == 140);
    Rig a;
    a.cmd(1);
    CHECK(a.cycle() == R::Queued && a.e.submitOne(&a.out) == R::Submitted);
    a.cmd(2);
    CHECK(a.cycle() == R::Queued);
    a.cmd(3);
    CHECK(a.cycle(a.e.period()) == R::Overrun);
    CHECK(a.cycle(a.e.period()) == R::Overrun);
    CHECK(a.e.counters.barriers == 1 && a.e.counters.drainThrough == 1 && a.cycle() == R::Frozen);
    CHECK(a.e.submitOne(&a.out) == R::Revoked && a.out.calls == 1);
    Rig b;
    b.cmd(1);
    b.clock.t = b.bus.s.command.deadline;
    CHECK(b.cycle() == R::Deadline && b.e.counters.deadlines == 1 && b.cycle() == R::Frozen);
    Rig d;
    for (unsigned i = 1; i <= AgcAvcRealtimeEngine::queueCapacity; ++i) {
        d.cmd(i);
        CHECK(d.cycle() == R::Queued);
    }
    d.cmd(9);
    CHECK(d.cycle() == R::Full && d.e.counters.full == 1 && d.cycle() == R::Frozen);
    for (unsigned i = 1; i <= AgcAvcRealtimeEngine::queueCapacity; ++i) {
        AgcSubmission archived;
        CHECK(d.e.submitOne(&d.out, &archived) == R::Revoked);
        CHECK(archived.snapshot.command.trace == i && archived.transaction == i &&
              archived.snapshot.command.p == 2 * i);
    }
    CHECK(!d.out.calls && d.e.submitOne(&d.out) == R::Idle);
    for (int fault = 0; fault < 3; ++fault) {
        Rig x;
        x.cmd(1);
        CHECK(x.cycle() == R::Queued);
        if (fault == 0)
            x.bus.lease = false;
        else if (fault == 1)
            x.bus.interlock = false;
        else
            x.bus.sync = false;
        CHECK(x.e.submitOne(&x.out) == R::Revoked && !x.out.calls);
    }
    Rig stale;
    stale.cmd(1);
    CHECK(stale.cycle() == R::Queued);
    stale.clock.t += 10 * ms;
    stale.bus.s.sampleUntil = stale.clock.t;
    ++stale.bus.s.sequence;
    stale.e.adapt();
    CHECK(stale.cycle() == R::Invalid && stale.e.submitOne(&stale.out) == R::Revoked);
    stale.cmd(2);
    CHECK(stale.cycle() == R::Revoked);
    ++stale.bus.s.command.lease;
    ++stale.bus.s.permit;
    ++stale.bus.s.sequence;
    stale.e.adapt();
    CHECK(stale.cycle() == R::Queued);
    stale.out.ack = false;
    CHECK(stale.e.submitOne(&stale.out) == R::Unknown && stale.cycle() == R::Frozen);
    Rig bad;
    bad.cmd(1);
    bad.bus.s.quality = false;
    bad.e.adapt();
    CHECK(bad.cycle() == R::Invalid && bad.e.submitOne(&bad.out) == R::Idle);
    Rig boot;
    boot.e.bootstrapComplete(false);
    boot.cmd(1);
    CHECK(boot.cycle() == R::Shadow && boot.e.submitOne(&boot.out) == R::Shadow && !boot.out.calls);
    auto c = config();
    c.shadowMode = true;
    Rig shadow(c);
    shadow.cmd(1);
    CHECK(shadow.cycle() == R::Shadow && shadow.e.submitOne(&shadow.out) == R::Shadow && !shadow.out.calls);
    c = config();
    c.pcs.resize(agcMaxPcs, c.pcs[0]);
    c.pqPriority = "reactivePowerFirst";
    c.activeResourcePriority = "capacityWeighted";
    Rig full(c);
    full.cmd(1);
    full.bus.s.count = agcMaxPcs;
    full.bus.s.pcs.fill(full.bus.s.pcs[0]);
    full.e.adapt();
    CHECK(full.cycle() == R::Queued);
    std::cout << "32-PCS control window malloc/calloc/realloc/new allocations: " << allocations << '\n';
}
struct Ops : RealtimeBootstrapOps {
    std::string order;
    bool helper = true, fifo = true, affinity = true;
    unsigned locked = 8;
    bool initiallyNormal() override {
        order += "1";
        return true;
    }
    bool prefault() override {
        order += "2";
        return true;
    }
    bool lockAndProbe(RealtimeBootstrapReport &r) override {
        order += "3";
        r.rssKb = 8;
        r.lockedKb = locked;
        r.vmKb = 8;
        r.limitBytes = 8192;
        return true;
    }
    void configureAndReadback(RealtimeBootstrapReport &r) override {
        order += "4";
        r.schedVerified = fifo;
        r.affinityVerified = affinity;
    }
    bool helpersNormal() override {
        order += "5";
        return helper;
    }
};
void bootstrap() {
    for (unsigned f = 0; f < 6; ++f) {
        Ops o;
        o.helper = f != 1;
        o.fifo = f != 2;
        o.affinity = f != 3;
        o.locked = f == 4 ? 7 : 8;
        auto r = RealtimeThreadBootstrap::verify(o, true, f != 5);
        CHECK(r.writeEligible == (f == 0));
        CHECK(o.order == (f == 4 ? "1235" : "12345"));
        if (!f)
            CHECK(r.mlockVerified && r.schedVerified && r.affinityVerified && r.helperNonRtVerified);
    }
    // A real process with zero lock quota; the child must launch and exit shadow, even when running tests as root.
    auto pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        rlimit zero{};
        if (setrlimit(RLIMIT_MEMLOCK, &zero))
            _exit(7);
        AgcSystemClock clk;
        Bus bus;
        auto c = config();
        c.shadowMode = true;
        c.submitWrites = false;
        c.stationRt.lockMemory = true;
        RealtimeBootstrapReport observed;
        int rc = runStationAgc(c, bus, clk, true, [] { return true; }, &observed);
        _exit(!rc && observed.allInitiallyNormal && observed.prefaulted && observed.helperNonRtVerified &&
                      !observed.mlockVerified && !observed.writeEligible && observed.limitBytes == 0
                  ? 0
                  : 8);
    }
    int s;
    CHECK(waitpid(pid, &s, 0) == pid && WIFEXITED(s) && !WEXITSTATUS(s));
}
struct Ingress : AgcDispatchIngress {
    AgcRtCommand cmd;
    ClockUsagePermit p;
    bool lease = true;
    AgcRtCommand command() override { return cmd; }
    ClockUsagePermit permit() override { return p; }
    bool authorized(const AgcRtCommand &c) override {
        return lease && cmd.lease == c.lease && cmd.trace == c.trace;
    }
};
void ringTest(int fault) {
    using namespace station_test;
    Clock clk;
    std::int64_t now = 1000;
    auto guard = std::make_shared<StationClockGuard>(5, [&] { return now; });
    recover(*guard, now);
    clk.t = now * ms;
    Ledger ledger;
    StationAtomicSampleRing ring(64, source(), ledger.path);
    auto epoch = guard->snapshot().clockEpoch;
    auto src = ring.beginSnapshot(2, epoch);
    Ingress in;
    in.p = guard->grant(guard->challenge());
    in.cmd = {1, 1, clk.t, clk.t + 1000 * ms, clk.t + 1000 * ms, 20, 4};
    auto c = config();
    c.pcs.resize(1);
    auto &b = c.pcs[0].points;
    unsigned i = 0;
    for (auto *ref :
         {&c.agc.pccActivePower, &c.avc.pccReactivePower, &c.interlocks.remoteEnable, &c.interlocks.emergencyStop,
          &c.interlocks.fireAlarm, &b.online, &b.ready, &b.soc, &b.actualP, &b.actualQ, &b.chargeAllowed,
          &b.dischargeAllowed, &b.availableChargeKw, &b.availableDischargeKw, &b.dynamicReactiveLimitKvar})
        ref->pointCode = "field" + std::to_string(i++);
    AgcRingAdapter adapter(ring, guard, in, c, clk, 10, 2000);
    AgcAvcRealtimeEngine e(c, adapter, clk);
    e.bootstrapComplete(true);
    const double values[] = {0, 0, 1, 0, 0, 1, 1, 50, 0, 0, 1, 1, 50, 50, 60};
    auto publish = [&](unsigned field, unsigned seq, double value) {
        auto r = sample(src, seq, epoch);
        std::strcpy(r.pointCode, ("field" + std::to_string(field)).c_str());
        r.value = value;
        r.receivedMonotonicMs = now;
        r.maxAgeMs = 1000;
        CHECK(ring.publish(r) == StationRingResult::Ok);
    };
    for (unsigned k = 0; k < 15; ++k)
        publish(k, k + 1, values[k]);
    e.adapt();
    CHECK(e.cycle(clk.t) == R::Queued);
    if (fault == 0)
        guard->collectorStopped();
    else if (fault == 1) {
        now = in.p.deadline();
        clk.t = now * ms;
    } else
        publish(3, 16, 1);
    Outlet out;
    CHECK(e.submitOne(&out) == R::Revoked && !out.calls);
    CHECK(e.cycle(clk.t) == R::Invalid);
}
} // namespace
int main() {
    try {
        std::exception_ptr err;
        std::thread t([&] {
            try {
                cycles();
            } catch (...) {
                err = std::current_exception();
            }
        });
        t.join();
        if (err)
            std::rethrow_exception(err);
        bootstrap();
        for (int f = 0; f < 3; ++f)
            ringTest(f);
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
