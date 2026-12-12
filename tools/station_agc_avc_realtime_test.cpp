#include "agc_rt_fixture.hpp"
#include "edge_gateway/agc_rt_bootstrap.hpp"
#include "station_sample_test_support.hpp"
#include <condition_variable>
#include <cstdlib>
#include <cmath>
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
struct Pause {
    std::atomic<int> stage{0};
    void hold() {
        stage.store(1);
        while (stage.load() == 1) std::this_thread::yield();
    }
    void wait() const { while (!stage.load()) std::this_thread::yield(); }
};
thread_local Pause *afterDenial = nullptr;
struct Clock : AgcRtClock {
    AgcNs t = 1000 * ms;
    AgcNs now() const noexcept override {
        if (afterDenial) {
            afterDenial->hold();
            afterDenial = nullptr;
        }
        return t;
    }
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
    ++stale.bus.s.observationVersion;
    stale.e.adapt();
    CHECK(stale.cycle() == R::Invalid && stale.e.submitOne(&stale.out) == R::Revoked);
    stale.cmd(2);
    CHECK(stale.cycle() == R::Revoked);
    ++stale.bus.s.command.lease;
    ++stale.bus.s.permit;
    ++stale.bus.s.observationVersion;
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
// Pause inside the simulated terminal. With an early write its positive ACK is irrevocable;
// otherwise it may write only after the final ticket check.
struct HeldReceipt final : AgcRtOutlet {
    std::mutex m;
    std::condition_variable cv;
    bool entered{}, release{}, liveAfter{}, earlyWrite{};
    unsigned writes{};
    bool accept(const AgcSubmission &tx, const AgcAvcRealtimeEngine &e) override {
        std::unique_lock<std::mutex> lock(m);
        if (earlyWrite && e.ticketLive(tx)) ++writes;
        entered = true;
        cv.notify_one();
        cv.wait(lock, [&] { return release; });
        liveAfter = e.ticketLive(tx);
        if (!earlyWrite && liveAfter) ++writes;
        return writes != 0;
    }
    template <class F> void whileHeld(F action) {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
        action();
        release = true;
        cv.notify_one();
    }
};
// Keep accept suspended across the original deadline, even as a newer command extends its own.
void inFlightDeadline(bool lateAck) {
    HeldReceipt outlet;
    Rig a;
    a.bus.command(a.clock.t, 1, 20, 4);
    const auto deadline = a.bus.s.command.deadline = a.clock.t + 40 * ms;
    a.e.adapt();
    CHECK(a.cycle() == R::Queued);
    outlet.earlyWrite = lateAck;
    R submitted{}, atDeadline{}, next{};
    std::thread submit([&] { submitted = a.e.submitOne(&outlet); });
    bool latched;
    outlet.whileHeld([&] {
        if (lateAck) a.cmd(2);
        a.clock.t = deadline;
        atDeadline = a.cycle();
        next = a.cycle();
        latched = a.e.counters.deadlines >= 1 && a.e.counters.barriers >= 1 && a.e.counters.drainThrough == 1;
    });
    submit.join();
    CHECK(atDeadline == R::Deadline && next == R::Frozen && latched && !outlet.liveAfter);
    CHECK(submitted == R::Unknown && a.e.counters.submissions == 0);
}
struct Ops : RealtimeBootstrapOps {
    std::string order;
    bool helper = true, fifo = true, affinity = true;
    unsigned locked = 8;
    bool prelocked{}, postLockFailure{}, unlocked{};
    bool unlockAndVerify() noexcept override { return unlocked = true; }
    bool isolated = true, online = true, restored = false, currentFifo = false, originalMask = true;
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
        if (prelocked) return false;
        r.lockAcquired = true;
        if (postLockFailure) return false;
        r.warmupPcs = agcMaxPcs;
        r.rssKb = 8;
        r.lockedKb = locked;
        r.vmKb = 8;
        r.limitBytes = 8192;
        return true;
    }
    void configureAndReadback(RealtimeBootstrapReport &r) override {
        order += "4";
        r.protectedOnline = online;
        originalMask = false;
        currentFifo = fifo;
        r.schedVerified = fifo;
        r.affinityVerified = affinity;
    }
    bool helpersNormal() override {
        order += "5";
        return helper;
    }
    bool helpersIsolated() override { return isolated; }
    bool restoreControl() override {
        currentFifo = false;
        originalMask = restored = true;
        return true;
    }
};
void bootstrap() {
    for (unsigned f = 0; f < 8; ++f) {
        Ops o;
        o.helper = f != 1;
        o.online = f != 6;
        o.isolated = f != 7;
        o.fifo = f != 2;
        o.affinity = f != 3;
        o.locked = f == 4 ? 7 : 8;
        auto r = RealtimeThreadBootstrap::verify(o, true, f != 5);
        CHECK(r.writeEligible == (f == 0));
        CHECK(o.restored == (f != 0 && f != 4) && r.rollbackAttempted == o.restored && r.rollbackVerified == o.restored);
        CHECK(r.helperAffinityVerified == o.isolated);
        CHECK(r.lockAcquired && o.unlocked == (f != 0));
        CHECK(r.unlockAttempted == o.unlocked && r.unlockVerified == o.unlocked);
        if (f) CHECK(!o.currentFifo && o.originalMask);
        CHECK(o.order == (f == 4 ? "1235" : "12345"));
        if (!f)
            CHECK(r.mlockVerified && r.schedVerified && r.affinityVerified && r.helperNonRtVerified);
    }
    for (bool prior : {false, true}) {
        Ops o;
        o.prelocked = prior;
        o.postLockFailure = true;
        auto r = RealtimeThreadBootstrap::verify(o, true, true);
        CHECK(!r.writeEligible && !r.mlockVerified && !o.restored && r.lockAcquired == !prior);
        CHECK(o.unlocked == !prior && r.unlockVerified == !prior);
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
void races() {
    struct Race : Bus {
        int calls{}, fault{};
        Clock clk;
        bool outletPermitted(const AgcRealtimeSnapshot &old, AgcNs now) override {
            ++calls;
            if (fault == 1 && calls == 2) return false;
            if (fault >= 2 && calls == 1) {
                clk.t = old.command.deadline + (fault == 4);
                if (fault == 3) throw std::runtime_error("live ingress");
            }
            return Bus::outletPermitted(old, now);
        }
    };
    for (int i = 1; i <= 4; ++i) {
        Race b;
        b.fault = i;
        Outlet out;
        AgcAvcRealtimeEngine e(config(), b, b.clk);
        e.bootstrapComplete(true);
        b.command(b.clk.t, 1, 20);
        e.adapt();
        CHECK(e.cycle(b.clk.t) == R::Queued);
        CHECK(e.submitOne(&out) == (i == 1 ? R::Revoked : R::Deadline));
        CHECK(e.counters.barriers == 1 && e.counters.deadlines == unsigned(i != 1));
        b.command(b.clk.t, 2, 21);
        if (i != 1) {
            ++b.s.permit;
            ++b.s.command.lease;
        }
        e.adapt();
        CHECK(e.cycle(b.clk.t) == (i == 1 ? R::Revoked : R::Frozen));
        CHECK(e.submitOne(&out) == R::Idle && !out.calls);
        if (i == 1) {
            ++b.s.permit;
            ++b.s.observationVersion;
            e.adapt();
            CHECK(e.cycle(b.clk.t) == R::Revoked);
            ++b.s.command.lease;
            ++b.s.observationVersion;
            e.adapt();
            CHECK(e.cycle(b.clk.t) == R::Queued && e.submitOne(&out) == R::Submitted);
        }
    }
    for (int i = 0; i < 3; ++i) {
        Rig x;
        x.bus.command(x.clock.t, 1, 20);
        auto &cmd = x.bus.s.command;
        cmd.deadline = x.clock.t + 20 * ms;
        x.e.adapt();
        CHECK(x.cycle() == R::Queued && x.e.submitOne(&x.out) == R::Submitted);
        if (!i) x.clock.t += 25 * ms;
        if (i != 1) cmd.deadline += 200 * ms;
        if (i != 2) cmd.p = -20;
        ++x.bus.s.observationVersion;
        x.e.adapt();
        CHECK(x.e.counters.conflicts == 1 && x.e.counters.barriers >= 1);
        CHECK(x.cycle() == R::Invalid && x.e.submitOne(&x.out) == R::Idle && x.out.calls == 1);
    }
}
void crossTraceAck() {
    struct AckBus : Bus {
        mutable Pause pause;
        unsigned reads = 0;
        bool outletPermitted(const AgcRealtimeSnapshot &s, AgcNs now) override {
            const bool allowed = Bus::outletPermitted(s, now);
            ++reads;
            return allowed;
        }
        bool current(const AgcRealtimeSnapshot &s, AgcNs now) const noexcept override {
            const bool ok = Bus::current(s, now);
            if (reads == 4 && !pause.stage.load()) pause.hold(); // after the positive ACK, before publication
            return ok;
        }
    } bus;
    Clock clk;
    Outlet out;
    auto c = config();
    c.agc.riseKwPerSec = c.agc.fallKwPerSec = 10;
    AgcAvcRealtimeEngine engine(c, bus, clk);
    engine.bootstrapComplete(true);
    bus.command(clk.t, 1, 50);
    engine.adapt();
    CHECK(engine.cycle(clk.t) == R::Queued);
    AgcSubmission a, b;
    R first{};
    std::thread submit([&] { first = engine.submitOne(&out, &a); });
    bus.pause.wait();
    clk.t += 20 * ms;
    bus.command(clk.t, 2, -50);
    engine.adapt();
    auto during = engine.cycle(clk.t);
    bus.pause.stage.store(2);
    submit.join();
    CHECK(first == R::Submitted && during == R::Idle && engine.submitOne(&out) == R::Idle);
    clk.t += 20 * ms;
    CHECK(engine.cycle(clk.t) == R::Queued && engine.submitOne(&out, &b) == R::Submitted);
    const double p = a.outputs[0].p + a.outputs[1].p, next = b.outputs[0].p + b.outputs[1].p;
    CHECK(b.confirmedGen == a.transaction && std::abs(p - .2) < 1e-9 && std::abs(next) < 1e-9);
}
void leaseIdentity() {
    for (int variant : {0, 1, 2}) {
        Rig x;
        x.bus.command(x.clock.t, 1, 20);
        auto &cmd = x.bus.s.command;
        cmd.deadline = x.clock.t + 20 * ms;
        x.e.adapt();
        CHECK(x.cycle() == R::Queued && x.e.submitOne(&x.out) == R::Submitted);
        x.clock.t += 25 * ms;
        ++cmd.lease;
        cmd.p = -20;
        cmd.deadline += 200 * ms;
        if (variant == 1) ++cmd.trace;
        if (variant == 2) cmd.received = x.clock.t;
        ++x.bus.s.observationVersion;
        x.e.adapt();
        if (!variant) {
            CHECK(x.e.counters.conflicts && x.e.counters.faultEpoch && x.e.counters.barriers);
            CHECK(x.cycle() == R::Invalid && x.e.submitOne(&x.out) == R::Idle && x.out.calls == 1);
        } else CHECK(x.cycle() == R::Queued && x.e.submitOne(&x.out) == R::Submitted);
    }
}
void rampAndParity() {
    auto c = config();
    c.agc.riseKwPerSec = 10;
    Rig x(c);
    x.bus.command(x.clock.t, 1, 50);
    for (int i = 0; i <= 5; ++i) {
        if (i == 5) ++x.bus.s.observationVersion;
        x.e.adapt();
        AgcSubmission tx;
        if (i == 0 || i == 5) {
            CHECK(x.cycle() == R::Queued && x.e.submitOne(&x.out, &tx) == R::Submitted);
            CHECK(std::abs(tx.outputs[0].p + tx.outputs[1].p - (i ? .4 : .2)) < 1e-9);
        } else CHECK(x.cycle() == R::Idle && x.e.submitOne(&x.out) == R::Idle);
        x.clock.t += 20 * ms;
    }
    // Superseded (never sent) proposals cannot advance the next trace either.
    x.bus.command(x.clock.t, 2, 50);
    x.e.adapt();
    CHECK(x.cycle() == R::Queued);
    x.clock.t += 20 * ms;
    x.bus.command(x.clock.t, 3, 50);
    x.e.adapt();
    AgcSubmission next;
    CHECK(x.cycle() == R::Queued && x.e.submitOne(&x.out) == R::Revoked);
    CHECK(x.e.submitOne(&x.out, &next) == R::Submitted);
    CHECK(std::abs(next.outputs[0].p + next.outputs[1].p - .6) < 1e-9);
    c.pcs.resize(agcMaxPcs, c.pcs[0]);
    Rig full(c);
    AgcAvcController a(c), b(c);
    AgcAvcCycleInput in;
    in.pcs.resize(agcMaxPcs);
    for (auto &v : in.pcs) {
        v.online = v.ready = v.chargeAllowed = v.dischargeAllowed = true;
        v.hasAvailableDischarge = v.hasAvailableCharge = v.hasAvailableReactive = true;
        v.availableChargeKw = v.availableDischargeKw = 50;
        v.availableReactiveKvar = 60;
        v.soc = 50;
    }
    for (int i = 1; i <= 200; ++i) {
        in.nowMs = in.command.issuedAtMs = 1000 + i * 20;
        in.command.sequence = i;
        in.command.targetPkw = i % 161 - 80;
        in.command.targetQkvar = i % 71 - 35;
        in.pcs[i % agcMaxPcs].availableDischargeKw = i % 12;
        auto y = a.step(in);
        counting = true;
        auto z = b.stepBounded(in);
        counting = false;
        CHECK(y.state == z.state && y.pcs.size() == agcMaxPcs && z.pcs.size() == agcMaxPcs);
        CHECK(y.effectiveTargetPkw == z.effectiveTargetPkw && y.effectiveTargetQkvar == z.effectiveTargetQkvar);
        for (std::size_t j = 0; j < agcMaxPcs; ++j)
            CHECK(y.pcs[j].targetPkw == z.pcs[j].targetPkw && y.pcs[j].targetQkvar == z.pcs[j].targetQkvar);
        full.clock.t += 20 * ms;
        full.bus.command(full.clock.t, i, in.command.targetPkw, in.command.targetQkvar);
        full.bus.s.count = agcMaxPcs;
        full.bus.s.pcs.fill(full.bus.s.pcs[0]);
        full.e.adapt();
        CHECK(full.cycle() == R::Queued && full.e.submitOne(&full.out) == R::Submitted);
    }
    std::cout << "32x200 exact step/stepBounded P/Q, hot allocations: " << allocations << '\n';
}
struct Ingress : AgcDispatchIngress {
    AgcRtCommand cmd;
    ClockUsagePermit p;
    bool lease = true;
    Pause pause;
    int denyAt = 0;
    AgcRtCommand command() override { return cmd; }
    ClockUsagePermit permit() override { return p; }
    bool authorized(const AgcRtCommand &c) override {
        if (denyAt && !--denyAt) {
            afterDenial = &pause;
            return false;
        }
        return lease && cmd.lease == c.lease && cmd.trace == c.trace;
    }
};
void ringTest(int fault, int renewal = -1, bool restart = false, unsigned authority = 78) {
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
    auto unsupported = [&](AgcAvcPointRefConfig &ref) {
        for (int form = 0; form < 3; ++form) {
            if (form == 0) ref.index = 77;
            if (form == 1) ref.required = true;
            if (form == 2) ref.pointCode = "temperature";
            bool rejected = false;
            try { (void)AgcRingAdapter::bindings(c); } catch (const std::invalid_argument &) { rejected = true; }
            CHECK(rejected);
            ref = {};
        }
    };
    unsupported(b.temperature);
    unsupported(c.pcs[0].ratedActivePowerKw.sourcePoint);
    unsupported(c.avc.pccVoltage);
    c.inputMaxAgeMs = 100;
    AgcRingAdapter adapter(ring, guard, in, c, clk, 10, 2000);
    AgcAvcRealtimeEngine e(c, adapter, clk);
    e.bootstrapComplete(true);
    const double values[] = {0, 0, 1, 0, 0, 1, 1, 50, 0, 0, 1, 1, 50, 50, 60};
    constexpr int ages[] = {500, 99, 100, 101, 99};
    const int age = fault >= 12 && fault <= 16 ? ages[fault - 12] : 0;
    auto publish = [&](unsigned field, unsigned seq, double value, bool good = true, unsigned id = 78) {
        auto r = sample(src, seq, epoch);
        std::strcpy(r.pointCode, ("field" + std::to_string(field)).c_str());
        r.value = value;
        r.receivedMonotonicMs = now;
        r.maxAgeMs = 1000;
        r.deviceTsMs -= age;
        r.authorityId = id;
        if (seq == 16 && (fault == 20 || fault == 24)) r.errorBoundUs = 2001;
        if (seq == 16 && fault == 21) ++r.authorityId;
        r.quality = good ? 1 : 0;
        CHECK(ring.publish(r) == StationRingResult::Ok);
    };
    for (unsigned k = 0; k < 15; ++k)
        publish(k, k + 1, values[k]);
    e.adapt();
    Outlet out;
    if (age >= c.inputMaxAgeMs) {
        CHECK(e.cycle(clk.t) == R::Invalid && e.submitOne(&out) == R::Idle && !out.calls);
        return;
    }
    CHECK(e.cycle(clk.t) == R::Queued);
    const auto before = adapter.read();
    if (fault == 13 || fault == 16) {
        CHECK(before.sampleUntil == clk.t + ms);
        if (fault == 16) clk.t += ms;
        CHECK(e.submitOne(&out) == (fault == 13 ? R::Submitted : R::Revoked));
        return;
    }
    if (fault >= 17) {
        CHECK(e.submitOne(&out) == R::Submitted && out.calls == 1);
        ++in.cmd.trace;
        if (fault == 25) { // First view in a new window: cached, PCC refreshed, or full refresh.
            ++in.cmd.lease;
            in.p = guard->grant(guard->challenge());
            for (int k = 0; k < renewal; ++k) publish(k, 16 + k, values[k]);
            e.adapt();
            CHECK(e.cycle(clk.t) == R::Queued && e.submitOne(&out) == R::Submitted && out.calls == 2);
            ++in.cmd.trace;
            clk.t = ++now * ms;
            in.cmd.received = clk.t;
            for (unsigned k = 0; k < 15; ++k) publish(k, 16 + renewal + k, values[k], true, authority);
            e.adapt();
            if (authority == 78) {
                CHECK(!e.counters.faultEpoch && e.cycle(clk.t) == R::Queued && e.submitOne(&out) == R::Submitted);
            } else {
                CHECK(e.counters.faultEpoch && e.counters.barriers && e.counters.drainThrough == 2);
                CHECK(e.cycle(clk.t) == R::Invalid && e.submitOne(&out) == R::Idle && out.calls == 2);
            }
            return;
        }
        e.adapt();
        CHECK(e.cycle(clk.t) == R::Queued);
        if (fault == 22 || fault == 23) {
            if (fault == 22) {
                in.lease = false;
                e.adapt();
                in.lease = true;
                e.adapt();
                CHECK(e.counters.faultEpoch && e.submitOne(&out) == R::Revoked);
            } else {
                in.denyAt = 2;
                R result{};
                std::thread submit([&] { result = e.submitOne(&out); });
                in.pause.wait();
                publish(0, 16, values[0]);
                e.adapt();
                in.pause.stage.store(2);
                submit.join();
                CHECK(result == R::Revoked && e.counters.drainThrough == 2);
            }
            ++in.cmd.trace;
            e.adapt();
            CHECK(e.counters.barriers && e.cycle(clk.t) == R::Revoked && out.calls == 1);
            return;
        }
        const unsigned field = fault == 17 ? 3 : fault == 18 ? 4 : 7;
        publish(field, 16, 1, fault != 19);
        if (fault == 17 || fault == 24) e.adapt(); // fault and clear cross two publications, no intervening RT cycle
        publish(field, 17, values[field]);
        ++in.cmd.trace;
        e.adapt();
        CHECK(e.counters.faultEpoch == 1 && e.counters.barriers >= 1 && e.counters.drainThrough == 1);
        CHECK(e.submitOne(&out) == R::Revoked && out.calls == 1);
        CHECK(e.cycle(clk.t) == R::Invalid); // cannot reuse the pre-fault cache
        if (renewal >= 0) { // Renew together, lease first, or permit first; no samples between renewals.
            if (renewal == 2) in.p = guard->grant(guard->challenge());
            else ++in.cmd.lease;
            if (renewal) e.adapt();
            if (renewal == 2) ++in.cmd.lease;
            else in.p = guard->grant(guard->challenge());
            ++in.cmd.trace;
            clk.t = ++now * ms;
            in.cmd.received = clk.t;
            if (restart) { ring.readerRestart(); src = ring.beginSnapshot(2, epoch); }
            for (unsigned k = 0; k < 15; ++k) publish(k, (restart ? 1 : 18) + k, values[k], true, authority);
            e.adapt();
            CHECK(e.counters.faultEpoch == 1 && e.cycle(clk.t) == R::Queued);
            CHECK(e.submitOne(&out) == R::Submitted && out.calls == 2);
            return;
        }
        for (unsigned k = 0; k < 15; ++k) publish(k, 18 + k, values[k]);
        e.adapt();
        CHECK(e.cycle(clk.t) == R::Invalid); // new sequences but capture still overlaps the fault
        ++now;
        clk.t = now * ms;
        for (unsigned k = 0; k < 15; ++k) publish(k, 33 + k, values[k]);
        e.adapt();
        CHECK(e.cycle(clk.t) == R::Revoked); // complete view, but old lease and permit
        ++in.cmd.lease;
        e.adapt();
        CHECK(e.cycle(clk.t) == R::Revoked);
        in.p = guard->grant(guard->challenge());
        e.adapt();
        CHECK(e.cycle(clk.t) == R::Queued && e.submitOne(&out) == R::Submitted && out.calls == 2);
        return;
    }
    if (fault == 3) {
        const auto tail = ring.publishedCount();
        now += 10;
        clk.t = now * ms;
        e.adapt();
        AgcSubmission audit;
        CHECK(e.submitOne(&out, &audit) == R::Submitted && out.calls == 1 && audit.snapshot.command.trace == 1);
        CHECK(!e.ticketLive(audit)); // even a successfully retired ticket is no longer executable
        const auto after = adapter.read();
        CHECK(tail == ring.publishedCount() && guard->usable(in.p, epoch) && before.pollSeq + 2 == after.pollSeq &&
              before.observationVersion == after.observationVersion && before.sampleUntil == after.sampleUntil);
        CHECK(e.cycle(clk.t) == R::Idle);
        return;
    }
    if (fault == 10 || fault == 11) {
        CHECK(e.submitOne(&out) == R::Submitted && out.calls == 1);
        ++in.cmd.trace;
        in.cmd.p += 5;
        e.adapt();
        CHECK(e.cycle(clk.t) == R::Queued);
        HeldReceipt outlet;
        outlet.earlyWrite = fault == 11;
        R result{};
        AgcSubmission second;
        std::thread submit([&] { result = e.submitOne(&outlet, &second); });
        // Revoke *only* the ingress lease: no adapt(), new samples, clock tick or permit change.
        outlet.whileHeld([&] { in.lease = false; });
        submit.join();
        CHECK(second.snapshot.command.trace == 2 && adapter.current(second.snapshot, clk.t) && guard->usable(in.p, epoch));
        CHECK(!outlet.liveAfter && outlet.writes == unsigned(outlet.earlyWrite));
        CHECK(result == R::Unknown && e.counters.submissions == 1 && e.counters.drainThrough == second.transaction);
        CHECK(e.cycle(clk.t) == R::Frozen);
        return;
    }
    if (fault == 8 || fault == 9) {
        struct Receipt final : AgcRtOutlet {
            Clock &clock;
            std::int64_t &now;
            bool late;
            Receipt(Clock &c, std::int64_t &n, bool l) : clock(c), now(n), late(l) {}
            bool accept(const AgcSubmission &tx, const AgcAvcRealtimeEngine &engine) override {
                CHECK(engine.ticketLive(tx));
                if (!late) return false;
                now = tx.snapshot.permitUntil / ms;
                clock.t = now * ms;
                return true; // late receipt after expiry of the original SAS1 permit
            }
        } receipt(clk, now, fault == 9);
        AgcSubmission ticket;
        CHECK(e.submitOne(&receipt, &ticket) == R::Unknown && !e.ticketLive(ticket));
        CHECK(e.cycle(clk.t) == R::Frozen && e.counters.drainThrough == ticket.transaction && !e.counters.submissions);
        return;
    }
    if (fault == 0)
        guard->collectorStopped();
    else if (fault == 1) {
        now = in.p.deadline();
        clk.t = now * ms;
    } else if (fault == 2 || fault == 4) {
        publish(3, 16, fault == 2 ? 1 : 0); // new publication invalidates even with the same payload
    } else if (fault == 5) {
        in.p = {};
    } else if (fault == 6) {
        in.cmd.p += 1;
    } else {
        in.lease = false;
    }
    if (fault >= 4) e.adapt();
    CHECK(e.submitOne(&out) == R::Revoked && !out.calls);
    if (fault != 4 && fault != 6) CHECK(e.cycle(clk.t) == R::Invalid);
    CHECK(adapter.read().observationVersion > before.observationVersion);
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
        inFlightDeadline(false);
        inFlightDeadline(true);
        bootstrap();
        races();
        crossTraceAck();
        leaseIdentity();
        rampAndParity();
        for (int f = 0; f < 24; ++f)
            ringTest(f);
        for (unsigned authority : {78, 79}) {
            for (int f : {20, 21, 24}) // S6, S7, S10
                for (bool restart : {false, true})
                    for (int order : {0, 1, 2}) ringTest(f, order, restart, authority);
            for (int refreshed : {0, 1, 15}) ringTest(25, refreshed, false, authority);
        }
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
