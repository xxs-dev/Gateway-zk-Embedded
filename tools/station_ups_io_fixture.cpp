#include "edge_gateway/station_ups.hpp"
#include <cerrno>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
using namespace edge_gateway;
namespace fs = std::filesystem;
namespace {
bool failRestore = false;
unsigned injected = 0;
fs::path syncFaultDir, fullDir;
bool markerTemp(int fd, const fs::path &dir) {
    if (dir.empty())
        return false;
    std::error_code ec;
    const auto path = fs::read_symlink("/proc/self/fd/" + std::to_string(fd), ec);
    return !ec && path.parent_path() == dir && path.filename().native().find(".ups-tmp-") == 0;
}
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("UPS I/O fixture invariant");
}
}
// Test executable only: only the selected marker temporary file receives a write/sync fault.
extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" ssize_t __wrap_write(int fd, const void *p, size_t n) {
    if (markerTemp(fd, fullDir)) {
        ++injected;
        errno = ENOSPC;
        return -1;
    }
    return __real_write(fd, p, n);
}
extern "C" int __real_renameat(int, const char *, int, const char *);
extern "C" int __wrap_renameat(int from, const char *old, int to, const char *name) {
    if (failRestore && std::strcmp(name, "station-ups-shutdown.lock") == 0) {
        ++injected;
        errno = EIO;
        return -1;
    }
    return __real_renameat(from, old, to, name);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) {
    if (markerTemp(fd, syncFaultDir)) {
        ++injected;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}
void splitEvents(const fs::path &disk, const fs::path &live, const std::string &boot, const std::string &fault) {
    UpsConfig cfg;
    cfg.source = UpsSource::ModbusReadOnly;
    cfg.stableMainsMs = 100;
    cfg.lowHoldMs = 0;
    const bool complete = fault[5] == '5', mains = fault.find("mains") != fault.npos;
    bool second = false;
    unsigned requests = 0;
    ShutdownActions actions{};
    actions.safeState = [&](bool, bool) { return second; };
    actions.persistCommandsAndSoe = [](bool) { return true; };
    actions.stopApplications = actions.retireOldAuthority = [] { return true; };
    actions.cancelledAndQuiescent = [&] { return !second; };
    actions.requestOsShutdown = [&] { ++requests; return complete; };
    actions.reconcile = [](unsigned) { return StepStatus::Unknown; };
    const auto start = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() - 300;
    auto poll = [&](StationUps &ups, unsigned t, bool powered) {
        UpsReading r;
        r.source = cfg.source;
        r.qualityGood = true;
        r.low = !(r.mains = powered);
        r.sampledMonoMs = start + t;
        auto h = ups.observe(r, false, r.sampledMonoMs);
        require(h.watchdogBlocked && !h.allowNewDispatch);
    };
    auto phase = [&](const fs::path &dir) {
        std::ifstream stream(dir / (disk.filename().string() + ".phase"));
        return std::string(std::istreambuf_iterator<char>(stream), {});
    };
    std::string first, latest;
    {
        StationUps ups(cfg, disk, boot, actions, live);
        poll(ups, 1, false);
        first = ups.eventRecord();
        poll(ups, 50, true);
        poll(ups, 150, true);
        require(!ups.recover({true,true,true,true}, start+150, start+150, [] { return false; }));
        second = true;
        syncFaultDir = disk.parent_path();
        poll(ups, 160, false);
        latest = ups.eventRecord();
        require(injected && first != latest && requests == 1);
        require(phase(disk.parent_path()) == "STEP1 6 " + first);
        require(phase(live) == (complete ? "STEP1 5 " : "STEP1 4 ") + latest);
    }
    syncFaultDir.clear();
    StationUps resumed(cfg, disk, boot, actions, live);
    require(resumed.eventRecord() == latest);
    poll(resumed, 170, mains);
    poll(resumed, 270, mains);
    require(!resumed.recover({true,true,true,true}, start+270, start+270, [] { return true; }));
    require(requests == 1 && resumed.eventRecord() == latest && resumed.health().watchdogBlocked);
    require(fs::exists(disk) && fs::exists(live / stationUpsRuntimeLatch));
    std::cout << "locked" << std::endl;
    require(std::cin.get() == 'x');
}
int main(int argc, char **argv) {
    require(argc == 3);
    const fs::path home = fs::canonical(argv[2]);
    require(home.filename() == "io-fixture" && fs::is_regular_file(home / "fixture-only"));
    const auto data = home / "data";
    auto disk = data / "station-ups-shutdown.lock", live = home / "run";
    std::string boot;
    std::ifstream("/proc/sys/kernel/random/boot_id") >> boot;
    const std::string old = "00000000-0000-4000-8000-000000000abc";
    require(validUpsBoot(boot) && boot != old);
    const std::string fault(argv[1]);
    if (fault.find("split") == 0) {
        splitEvents(disk, live, boot, fault);
        return 0;
    }
    const bool cold = fault == "clear";
    const bool runtimeFault = fault == "runtime_fsync" || fault == "runtime_enospc";
    require(cold || fault == "publish" || runtimeFault || fault == "dual");
    if (cold)
        std::ofstream(disk) << "UPS1 " << old << " Low 42\n"; // prior boot: no current runtime fence
    unsigned syncs = 0;
    auto store = std::make_shared<UpsLatchStore>(disk, boot, live, [&](int fd) {
        ++syncs;
        if (cold && syncs == 2) {
            require(!fs::exists(disk)); // precisely after unlinkat
            failRestore = true;
            errno = EIO;
            return false;
        }
        return fsync(fd) == 0;
    });
    unsigned safe = 0, validations = 0, saved = 0, stopped = 0, os = 0;
    ShutdownActions actions{};
    actions.safeState = [&](bool peer, bool fast) { require(!peer && fast); ++safe; return true; };
    actions.persistCommandsAndSoe = [&](bool fast) { require(fast && safe == 1); ++saved; return true; };
    actions.stopApplications = [&] { require(saved == 1); ++stopped; return true; };
    actions.requestOsShutdown = [&] { require(stopped == 1); ++os; return true; };
    actions.retireOldAuthority = [] { return true; };
    UpsConfig cfg;
    cfg.source = UpsSource::ModbusReadOnly;
    cfg.stableMainsMs = 100;
    cfg.lowHoldMs = 0;
    StationUps ups(cfg, store, boot, actions);
    UpsReading r;
    r.source = cfg.source;
    r.qualityGood = true;
    if (fault == "dual") {
        r.mains = true;
        auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch()).count();
        r.sampledMonoMs = now - 150;
        ups.observe(r, false, r.sampledMonoMs);
        r.sampledMonoMs = now;
        auto first = ups.observe(r, false, now);
        if (first.reason == UpsReason::AwaitRevalidation)
            require(ups.recover({true, true, true, true}, now, now, [] { return true; }));
        require(ups.health().allowNewDispatch);
        std::cout << "permitted" << std::endl;
        require(std::cin.get() == 'x');
        fullDir = live;
        syncFaultDir = data;
        r.mains = false;
        r.low = true;
        for (int i = 1; i <= 13; ++i) {
            r.sampledMonoMs = now + i;
            auto h = ups.observe(r, false, r.sampledMonoMs);
            require(h.reason == UpsReason::LatchIo && h.watchdogBlocked && !h.allowNewDispatch);
        }
        require(injected >= 26 && safe && !saved && !stopped && !os);
        std::cout << "blocked" << std::endl;
        require(std::cin.get() == 'x');
        return 0;
    }
    r.mains = cold;
    r.low = !cold;
    r.sampledMonoMs = 100;
    if (fault == "publish")
        syncFaultDir = data;
    else if (fault == "runtime_fsync")
        syncFaultDir = live;
    else if (fault == "runtime_enospc")
        fullDir = live;
    ups.observe(r, false, r.sampledMonoMs);
    if (cold) {
        require(ups.recoveryPath() == RecoveryPath::ColdRestartRecovery);
        r.sampledMonoMs = 200;
        ups.observe(r, {}, r.sampledMonoMs);
        require(!ups.recover({true,true,true,true}, 200, 200, [&] { ++validations; return true; }));
    }
    require(validations == unsigned(cold) && injected >= 1 && safe == 1);
    if (!cold) {
        for (unsigned i = 1; i < 13; ++i) {
            ++r.sampledMonoMs;
            require(ups.observe(r, false, r.sampledMonoMs).reason == UpsReason::LatchIo);
        }
        require(safe == 1 && saved == 1 && stopped == 1 && os == 1);
        require(ups.recoveryPath() == RecoveryPath::CompletedShutdownRecovery);
    }
    require(ups.health().reason == UpsReason::LatchIo && ups.health().watchdogBlocked && !ups.health().allowNewDispatch);
    if (runtimeFault) {
        const auto record = store->inspect();
        require(syncs == 1 && record.state == LatchState::Valid && record.bytes == "UPS1 " + boot + " Low 100\n");
        require(!fs::exists(live / stationUpsRuntimeLatch));
        std::cout << fault << " durable=1 runtime=0 fast=1\n";
        return 0;
    }
    require(!fs::exists(disk) && store->inspect().state == LatchState::RuntimeOnly);
    std::cout << (cold ? "clear recovered=0" : "publish failed") << " durable=0 runtime=1\n";
}
