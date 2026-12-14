#include "edge_gateway/agc_rt_bootstrap.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#ifdef __linux__
#include "edge_gateway/station_coord_dispatch_ingress.hpp"
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#endif
namespace edge_gateway {
RealtimeBootstrapReport RealtimeThreadBootstrap::verify(RealtimeBootstrapOps &ops, bool lock, bool board) {
    RealtimeBootstrapReport r;
    const char *reason = nullptr;
    bool configured = false;
    try {
        r.allInitiallyNormal = ops.initiallyNormal();
        if (!r.allInitiallyNormal)
            reason = "not all workers started SCHED_OTHER";
        else if (!(r.prefaulted = ops.prefault()))
            reason = "control working set not prefaulted";
        else if (!lock ||
                 !(r.mlockVerified = ops.lockAndProbe(r) && r.lockAcquired && r.rssKb && r.vmKb &&
                                     r.limitBytes / 1024 >= r.vmKb &&
                                     r.lockedKb >= r.rssKb && !r.minorFaults && !r.majorFaults && r.warmupPcs == agcMaxPcs))
            reason = lock ? "memlock quota/coverage/fault verification failed" : "mlock disabled";
        else {
            configured = true;
            ops.configureAndReadback(r);
            if (!r.schedVerified || !r.affinityVerified || !r.protectedOnline)
                reason = "control scheduling/affinity or protected CPU online mismatch";
        }
        r.helperNonRtVerified = ops.helpersNormal();
        r.helperAffinityVerified = ops.helpersIsolated();
        if (!reason && (!r.helperNonRtVerified || !r.helperAffinityVerified))
            reason = "helper policy/affinity mismatch";
        if (!reason && !board)
            reason = "missing IRQ/protection/watchdog load qualification";
    } catch (...) {
        reason = "bootstrap probe failed";
    }
    if (configured && reason) {
        r.rollbackAttempted = true;
        try {
            r.rollbackVerified = ops.restoreControl();
        } catch (...) {
            r.rollbackVerified = false;
        }
        if (!r.rollbackVerified) reason = "cannot restore SCHED_OTHER/original control affinity";
    }
    if (reason && r.lockAcquired) {
        r.unlockAttempted = true;
        r.unlockVerified = ops.unlockAndVerify();
        if (!r.unlockVerified) reason = "cannot verify memlock rollback";
    }
    r.writeEligible = !reason;
    if (reason) r.reason = reason;
    return r;
}
#ifdef __linux__
namespace {
using Handle = pthread_t;
void touchStack() {
    // Reserved control stack budget (includes fixed PCS solver scratch); do not touch a guard page.
    volatile unsigned char pages[256 * 1024];
    for (std::size_t i = 0; i < sizeof pages; i += 4096)
        pages[i] = 0;
    pages[sizeof pages - 1] = 0;
}
bool normal(Handle h) {
    int policy = -1;
    sched_param p{};
    return pthread_getschedparam(h, &policy, &p) == 0 && policy == SCHED_OTHER && p.sched_priority == 0;
}
bool status(RealtimeBootstrapReport &r) {
    r.lockedKb = UINT64_MAX;
    r.vmKb = r.rssKb = 0;
    auto f = std::fopen("/proc/self/status", "r");
    if (!f)
        return false;
    char line[256];
    unsigned long long n;
    while (std::fgets(line, sizeof line, f)) {
        if (std::sscanf(line, "VmLck: %llu kB", &n) == 1)
            r.lockedKb = n;
        if (std::sscanf(line, "VmRSS: %llu kB", &n) == 1)
            r.rssKb = n;
        if (std::sscanf(line, "VmSize: %llu kB", &n) == 1)
            r.vmKb = n;
    }
    std::fclose(f);
    return r.vmKb && r.rssKb && r.lockedKb != UINT64_MAX;
}
// Private, outlet-less working set. Warm and measure the real 32-PCS cycle without touching
// the commissioned controller, consuming a dispatch, or manufacturing a production grant.
struct Warmup final : AgcRtBus, AgcRtClock {
    AgcRealtimeSnapshot s{};
    std::optional<AgcAvcRealtimeEngine> engine;
    AgcNs now() const noexcept override { return 1000000000; }
    AgcRealtimeSnapshot read() override { return s; }
    bool current(const AgcRealtimeSnapshot &, AgcNs) const noexcept override { return true; }
    bool outletPermitted(const AgcRealtimeSnapshot &, AgcNs) override { return false; }
    void prepare() {
        AgcAvcConfig c;
        c.enabled = c.shadowMode = true;
        c.submitWrites = false;
        c.stationLimits.ratedActivePowerKw = c.stationLimits.ratedApparentPowerKva = 100;
        c.pcs.resize(agcMaxPcs);
        for (auto &p : c.pcs) {
            p.ratedActivePowerKw.commissionedLimit = 50;
            p.ratedApparentPowerKva.commissionedLimit = 60;
        }
        s.count = c.pcs.size();
        s.pcs.fill({50, 0, 0, 50, 50, 60, true});
        s.permit = s.epoch = 1;
        s.quality = true;
        s.sampled = now();
        s.permitUntil = s.sampleUntil = now() * 2;
        s.command = {0, 1, now(), s.sampleUntil, s.sampleUntil, 25, 7};
        engine.emplace(std::move(c), *this, *this);
    }
    bool exercise() {
        ++s.command.trace;
        ++s.observationVersion;
        engine->adapt();
        return engine->cycle(now()) == AgcRtResult::Shadow && engine->submitOne(nullptr) == AgcRtResult::Shadow;
    }
};
// Parse the kernel's online cpulist, not _SC_NPROCESSORS_ONLN (a count cannot identify holes).
bool onlineCpus(cpu_set_t &set) {
    CPU_ZERO(&set);
    std::ifstream f("/sys/devices/system/cpu/online");
    for (int first, last; f >> first;) {
        last = first;
        if (f.peek() == '-') {
            f.get();
            if (!(f >> last)) return false;
        }
        if (first < 0 || last < first) return false;
        for (int i = first; i <= std::min(last, CPU_SETSIZE - 1); ++i) CPU_SET(i, &set);
        if (f.peek() == '\n' || f.eof()) return true;
        if (f.get() != ',') return false;
    }
    return false;
}
struct LinuxOps final : RealtimeBootstrapOps {
    const AgcStationRtConfig &cfg;
    std::array<Handle, 3> helpers;
    std::optional<AgcAvcRealtimeEngine> &engine;
    const AgcAvcConfig &profile;
    AgcRtBus &bus;
    const AgcRtClock &clock;
    LinuxOps(const AgcAvcConfig &c, std::array<Handle, 3> h, std::optional<AgcAvcRealtimeEngine> &e, AgcRtBus &b,
             const AgcRtClock &t)
        : cfg(c.stationRt), helpers(h), engine(e), profile(c), bus(b), clock(t) {}
    Warmup warmup;
    cpu_set_t original{};
    std::array<cpu_set_t, 3> initialAffinity{};
    bool helpersIsolated() override {
        if (cfg.cpu < 0 || cfg.cpu >= CPU_SETSIZE) return false;
        for (auto h : helpers) {
            cpu_set_t actual{};
            if (pthread_getaffinity_np(h, sizeof actual, &actual) || CPU_ISSET(cfg.cpu, &actual)) return false;
        }
        return true;
    }
    bool restoreControl() override {
        sched_param other{};
        const auto self = pthread_self();
        const bool ordinary = !pthread_setschedparam(self, SCHED_OTHER, &other) && normal(self);
        cpu_set_t actual{};
        const bool affinity = !pthread_setaffinity_np(self, sizeof original, &original) &&
                              !pthread_getaffinity_np(self, sizeof actual, &actual) && CPU_EQUAL(&actual, &original);
        return ordinary && affinity;
    }
    bool helpersNormal() override {
        for (std::size_t i = 0; i < helpers.size(); ++i) {
            cpu_set_t actual{};
            if (!normal(helpers[i]) || pthread_getaffinity_np(helpers[i], sizeof actual, &actual) ||
                !CPU_EQUAL(&actual, &initialAffinity[i]))
                return false;
        }
        return true;
    }
    bool initiallyNormal() override {
        for (std::size_t i = 0; i < helpers.size(); ++i)
            if (pthread_getaffinity_np(helpers[i], sizeof(cpu_set_t), &initialAffinity[i]))
                return false;
        return !pthread_getaffinity_np(pthread_self(), sizeof original, &original) && normal(pthread_self()) && helpersNormal();
    }
    bool prefault() override {
        pthread_attr_t attr;
        void *base = nullptr;
        size_t bytes = 0;
        if (pthread_getattr_np(pthread_self(), &attr))
            return false;
        int rc = pthread_attr_getstack(&attr, &base, &bytes);
        pthread_attr_destroy(&attr);
        // An instrumented local variable can live on ASan's fake stack; inspect the native frame itself.
        const auto here = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
        const auto low = reinterpret_cast<std::uintptr_t>(base);
        if (rc || here < low || here - low < 320 * 1024 || here - low >= bytes)
            return false;
        engine.emplace(profile, bus, clock, cfg.missLimit);
        engine->pretouch();
        touchStack();
        warmup.prepare();
        return warmup.exercise();
    }
    bool lockAndProbe(RealtimeBootstrapReport &r) override {
        rlimit lim{};
        if (getrlimit(RLIMIT_MEMLOCK, &lim) != 0 || !status(r))
            return false;
        r.limitBytes = lim.rlim_cur;
        // Exclusive process startup barrier: helpers are parked. Refuse ownership if pages were
        // already locked; a fresh mapping also detects a pre-existing MCL_FUTURE-only policy.
        if (r.lockedKb || r.vmKb > r.limitBytes / 1024) return false;
        auto probe = mmap(nullptr, 1, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (probe == MAP_FAILED) return false;
        const bool clear = status(r) && !r.lockedKb;
        if (munmap(probe, 1) || !clear || mlockall(MCL_CURRENT | MCL_FUTURE) != 0) return false;
        r.lockAcquired = true; // before every fallible post-lock operation
        if (!status(r)) return false;
        rusage before{}, after{};
        if (getrusage(RUSAGE_THREAD, &before) != 0)
            return false;
        engine->pretouch();
        touchStack();
        if (!warmup.exercise()) return false;
        r.warmupPcs = agcMaxPcs;
        if (getrusage(RUSAGE_THREAD, &after) != 0)
            return false;
        r.minorFaults = after.ru_minflt - before.ru_minflt;
        r.majorFaults = after.ru_majflt - before.ru_majflt;
        return r.lockedKb && r.lockedKb >= r.rssKb && !r.minorFaults && !r.majorFaults;
    }
    bool unlockAndVerify() noexcept override {
        RealtimeBootstrapReport after;
        return munlockall() == 0 && status(after) && after.lockedKb == 0;
    }
    void configureAndReadback(RealtimeBootstrapReport &r) override {
        cpu_set_t online, one, actual;
        CPU_ZERO(&one);
        CPU_ZERO(&actual);
        const int cpu = cfg.cpu, pri = cfg.priority;
        if (cpu < 0 || cpu >= CPU_SETSIZE || cfg.protectedCpus.empty() ||
            !onlineCpus(online) || !CPU_ISSET(cpu, &online))
            return;
        for (int reserved : cfg.protectedCpus)
            if (reserved < 0 || reserved >= CPU_SETSIZE || reserved == cpu || !CPU_ISSET(reserved, &online))
                return;
        r.protectedOnline = true;
        CPU_SET(cpu, &one);
        sched_param p{};
        p.sched_priority = pri;
        if (pthread_setaffinity_np(pthread_self(), sizeof one, &one) == 0 &&
            pthread_getaffinity_np(pthread_self(), sizeof actual, &actual) == 0)
            r.affinityVerified = CPU_EQUAL(&actual, &one);
        if (!r.affinityVerified)
            return;
        r.cpu = cpu;
        int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
        if (!pthread_getschedparam(pthread_self(), &r.policy, &p)) {
            r.priority = p.sched_priority;
            r.schedVerified = !rc && r.policy == SCHED_FIFO && r.priority == pri;
        }
    }
};
bool waitUntil(AgcNs due) noexcept {
    timespec t{static_cast<time_t>(due / 1000000000), static_cast<long>(due % 1000000000)};
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr);
    } while (rc == EINTR);
    return rc == 0;
}
} // namespace
#endif
int runStationAgc(const AgcAvcConfig &cfg, AgcRtBus &bus, const AgcRtClock &clock, bool once, bool (*running)(),
                  RealtimeBootstrapReport *observed, AgcRtOutlet *outlet,
                  const StationCoordDispatchIngress *dispatch) {
#ifndef __linux__
    (void)cfg;
    (void)bus;
    (void)clock;
    (void)once;
    (void)running;
    (void)observed;
    (void)outlet;
    (void)dispatch;
    throw std::runtime_error("station RT bootstrap requires Linux");
#else
    if (outlet ? (cfg.shadowMode || !cfg.submitWrites) : (!cfg.shadowMode || cfg.submitWrites))
        throw std::invalid_argument("P0 coord requires read-only shadow");
    const bool qualified = cfg.enabled && !cfg.shadowMode && cfg.submitWrites && outlet && dispatch &&
                           dispatch->boardQualified();
    // systemd must not lend FIFO to its helpers, even with a misconfigured site drop-in.
    if (!normal(pthread_self())) {
        sched_param ordinary{};
        if (pthread_setschedparam(pthread_self(), SCHED_OTHER, &ordinary) || !normal(pthread_self()))
            throw std::runtime_error("cannot start station workers under SCHED_OTHER");
    }
    std::optional<AgcAvcRealtimeEngine> e;
    std::atomic<bool> start{false}, stop{false}, reported{false}, failed{false};
    RealtimeBootstrapReport report;
    std::thread adapter, submitter, control;
    auto work = [&](bool adapt) {
        try {
            while (!start.load() && !stop.load())
                std::this_thread::yield();
            for (auto due = clock.now(); !stop.load() && e;) {
                if (adapt)
                    e->adapt();
                else {
                    AgcSubmission audit;
                    if (e->submitOne(outlet, &audit) == AgcRtResult::Shadow)
                        std::cout << "[coord RT shadow] trace=" << audit.snapshot.command.trace
                                  << " snapshot=" << audit.snapshot.observationVersion << " pcs=" << audit.snapshot.count
                                  << " t1=" << audit.computed << '\n';
                }
                due = nextAgcRelease(due, clock.now(), std::min<AgcNs>(e->period(), 10000000));
                if (!waitUntil(due)) {
                    failed = true;
                    stop = true;
                    break;
                }
            }
        } catch (...) {
            failed = true;
            stop = true;
        }
    };
    auto join = [&] {
        stop = true;
        for (auto *t : {&control, &adapter, &submitter})
            if (t->joinable())
                t->join();
    };
    try {
        adapter = std::thread(work, true);
        submitter = std::thread(work, false);
        std::array<Handle, 3> helpers{pthread_self(), adapter.native_handle(), submitter.native_handle()};
        control = std::thread([&, helpers] {
            try {
                LinuxOps ops(cfg, helpers, e, bus, clock);
                report = RealtimeThreadBootstrap::verify(ops, cfg.stationRt.lockMemory, qualified);
                if ((report.rollbackAttempted && !report.rollbackVerified) ||
                    (report.unlockAttempted && !report.unlockVerified)) {
                    failed = true;
                    reported = true;
                    stop = true;
                    return; // never keep a thread with unverified scheduling alive, even in shadow
                }
                if (e)
                    e->bootstrapComplete(report.writeEligible);
                reported = true;
                start = true;
                auto due = clock.now();
                do {
                    if (!waitUntil(due)) {
                        failed = true;
                        stop = true;
                        break;
                    }
                    if (e)
                        e->cycle(due);
                    const auto now = clock.now();
                    // Skip missed releases, never drift or execute a burst of catch-up commands.
                    due = nextAgcRelease(due, now, e ? e->period() : 100000000);
                } while (!once && !stop.load() && running());
            } catch (...) {
                failed = true;
            }
            stop = true;
        });
        while (!reported.load() && !stop.load())
            std::this_thread::yield();
        if (reported)
            finishProcessRoleAdmission();
        if (reported)
            std::cout << "[coord RT] {\"mlockVerified\":" << std::boolalpha << report.mlockVerified
                      << ",\"schedVerified\":" << report.schedVerified
                      << ",\"affinityVerified\":" << report.affinityVerified
                      << ",\"helperNonRtVerified\":" << report.helperNonRtVerified
                      << ",\"allInitiallyNormal\":" << report.allInitiallyNormal << ",\"prefaulted\":" << report.prefaulted
                      << ",\"helperAffinityVerified\":" << report.helperAffinityVerified << ",\"protectedOnline\":" << report.protectedOnline
                      << ",\"rollbackAttempted\":" << report.rollbackAttempted << ",\"rollbackVerified\":" << report.rollbackVerified
                      << ",\"lockAcquired\":" << report.lockAcquired << ",\"unlockAttempted\":" << report.unlockAttempted
                      << ",\"unlockVerified\":" << report.unlockVerified
                      << ",\"limitBytes\":" << report.limitBytes << ",\"vmKb\":" << report.vmKb
                      << ",\"minorFaults\":" << report.minorFaults << ",\"majorFaults\":" << report.majorFaults
                      << ",\"warmupPcs\":" << report.warmupPcs << ",\"policy\":" << report.policy
                      << ",\"priority\":" << report.priority << ",\"cpu\":" << report.cpu
                      << ",\"writeEligible\":" << report.writeEligible << ",\"vmLockedKb\":" << report.lockedKb
                      << ",\"rssKb\":" << report.rssKb << ",\"reason\":\"" << report.reason << "\"}" << std::endl;
        control.join();
        join();
    } catch (...) {
        join();
        throw;
    }
    if (observed)
        *observed = report;
    return failed ? 1 : 0;
#endif
}
} // namespace edge_gateway
