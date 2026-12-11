#include "edge_gateway/station_ups.hpp"
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>
using namespace edge_gateway;
namespace fs = std::filesystem;
namespace {
bool failRestore = false, failFileSync = false;
unsigned injected = 0;
fs::path data;
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("UPS I/O fixture invariant");
}
}
// Test executable only: fail syscalls on the disposable persistent directory, never the runtime fence.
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
    if (failFileSync && fs::read_symlink("/proc/self/fd/" + std::to_string(fd)).parent_path() == data) {
        ++injected;
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}
int main(int argc, char **argv) {
    require(argc == 3);
    const fs::path home = fs::canonical(argv[2]);
    require(home.filename() == "io-fixture" && fs::is_regular_file(home / "fixture-only"));
    data = home / "data";
    auto disk = data / "station-ups-shutdown.lock", live = home / "run";
    std::string boot;
    std::ifstream("/proc/sys/kernel/random/boot_id") >> boot;
    const std::string old = "00000000-0000-4000-8000-000000000abc";
    require(validUpsBoot(boot) && boot != old);
    const bool cold = std::string(argv[1]) == "clear";
    require(cold || std::string(argv[1]) == "publish");
    if (cold)
        std::ofstream(disk) << "UPS1 " << old << " Low 42\n"; // prior boot: no current runtime fence
    unsigned syncs = 0;
    auto store = std::make_shared<UpsLatchStore>(disk, boot, live, [&](int fd) {
        if (cold && ++syncs == 2) {
            require(!fs::exists(disk)); // precisely after unlinkat
            failRestore = true;
            errno = EIO;
            return false;
        }
        return fsync(fd) == 0;
    });
    unsigned safe = 0, validations = 0;
    ShutdownActions actions{};
    actions.safeState = [&](bool peer, bool fast) { require(!peer && fast); ++safe; return true; };
    actions.retireOldAuthority = [] { return true; };
    UpsConfig cfg;
    cfg.source = UpsSource::ModbusReadOnly;
    cfg.stableMainsMs = 100;
    cfg.lowHoldMs = 0;
    StationUps ups(cfg, store, boot, actions);
    UpsReading r;
    r.source = cfg.source;
    r.qualityGood = true;
    r.mains = cold;
    r.low = !cold;
    r.sampledMonoMs = 100;
    failFileSync = !cold;
    ups.observe(r, false, r.sampledMonoMs);
    if (cold) {
        require(ups.recoveryPath() == RecoveryPath::ColdRestartRecovery);
        r.sampledMonoMs = 200;
        ups.observe(r, {}, r.sampledMonoMs);
        require(!ups.recover({true,true,true,true}, 200, 200, [&] { ++validations; return true; }));
    }
    require(validations == unsigned(cold) && injected == 1 && safe == 1 && !fs::exists(disk));
    require(ups.health().reason == UpsReason::LatchIo && ups.health().watchdogBlocked && !ups.health().allowNewDispatch);
    require(store->inspect().state == LatchState::RuntimeOnly);
    std::cout << (cold ? "clear recovered=0" : "publish failed") << " durable=0 runtime=1\n";
}
