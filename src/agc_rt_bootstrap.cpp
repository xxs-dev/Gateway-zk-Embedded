#include "edge_gateway/agc_rt_bootstrap.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#ifdef __linux__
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
    r.allInitiallyNormal = ops.initiallyNormal();
    if (!r.allInitiallyNormal)
        r.reason = "not all workers started SCHED_OTHER";
    else if (!(r.prefaulted = ops.prefault()))
        r.reason = "control working set not prefaulted";
    else if (!lock ||
             !(r.mlockVerified = ops.lockAndProbe(r) && r.rssKb && r.vmKb && r.limitBytes / 1024 >= r.vmKb &&
                                 r.lockedKb >= r.rssKb && !r.minorFaults && !r.majorFaults))
        r.reason = lock ? "memlock quota/coverage/fault verification failed" : "mlock disabled";
    else {
        ops.configureAndReadback(r);
        if (!r.schedVerified || !r.affinityVerified)
            r.reason = "control scheduling/affinity mismatch";
    }
    r.helperNonRtVerified = ops.helpersNormal();
    if (!r.helperNonRtVerified)
        r.reason = "helper scheduling mismatch";
    if (r.reason.empty() && !board)
        r.reason = "missing IRQ/protection/watchdog load qualification";
    r.writeEligible = r.reason.empty();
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
    return r.vmKb && r.rssKb;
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
    std::array<cpu_set_t, 3> initialAffinity{};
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
        return normal(pthread_self()) && helpersNormal();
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
        return true;
    }
    bool lockAndProbe(RealtimeBootstrapReport &r) override {
        rlimit lim{};
        if (getrlimit(RLIMIT_MEMLOCK, &lim) != 0 || !status(r))
            return false;
        r.limitBytes = lim.rlim_cur;
        if (r.vmKb > r.limitBytes / 1024 || mlockall(MCL_CURRENT | MCL_FUTURE) != 0 || !status(r))
            return false;
        rusage before{}, after{};
        if (getrusage(RUSAGE_THREAD, &before) != 0)
            return false;
        engine->pretouch();
        touchStack();
        if (getrusage(RUSAGE_THREAD, &after) != 0)
            return false;
        r.minorFaults = after.ru_minflt - before.ru_minflt;
        r.majorFaults = after.ru_majflt - before.ru_majflt;
        return r.lockedKb && r.lockedKb >= r.rssKb && !r.minorFaults && !r.majorFaults;
    }
    void configureAndReadback(RealtimeBootstrapReport &r) override {
        cpu_set_t allowed, one, actual;
        CPU_ZERO(&allowed);
        CPU_ZERO(&one);
        CPU_ZERO(&actual);
        const int cpu = cfg.cpu, pri = cfg.priority;
        if (cpu < 0 || cpu >= CPU_SETSIZE || cfg.protectedCpus.empty() ||
            pthread_getaffinity_np(pthread_self(), sizeof allowed, &allowed) || !CPU_ISSET(cpu, &allowed))
            return;
        for (int reserved : cfg.protectedCpus)
            if (reserved < 0 || reserved >= CPU_SETSIZE || reserved == cpu)
                return;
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
                  RealtimeBootstrapReport *observed) {
#ifndef __linux__
    (void)cfg;
    (void)bus;
    (void)clock;
    (void)once;
    (void)running;
    (void)observed;
    throw std::runtime_error("station RT bootstrap requires Linux");
#else
    if (!cfg.shadowMode || cfg.submitWrites)
        throw std::invalid_argument("P0 coord requires read-only shadow");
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
                    if (e->submitOne(nullptr, &audit) == AgcRtResult::Shadow)
                        std::cout << "[coord RT shadow] trace=" << audit.snapshot.command.trace
                                  << " snapshot=" << audit.snapshot.sequence << " pcs=" << audit.snapshot.count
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
                report = RealtimeThreadBootstrap::verify(ops, cfg.stationRt.lockMemory,
                                                         false); // no signed board/HIL evidence at P0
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
