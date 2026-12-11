#include "agc_rt_fixture.hpp"
#include "edge_gateway/agc_rt_bootstrap.hpp"
#include "station_sample_test_support.hpp"
#include <condition_variable>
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
        if (f) CHECK(!o.currentFifo && o.originalMask);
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
    const auto before = adapter.read();
    Outlet out;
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
        for (int f = 0; f < 12; ++f)
            ringTest(f);
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
