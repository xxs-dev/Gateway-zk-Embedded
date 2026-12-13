#include "edge_gateway/station_ups.hpp"
#include "src/maintenance_v2/v2_process.hpp"
#include "src/station_daemon.hpp"
#include "src/station_ups_permit.hpp"
#include <fstream>

namespace {
using namespace edge_gateway;
using namespace daemon;
struct Contact {
    std::string path;
    bool activeLow;
    explicit Contact(const JsonValue &v, bool offline) : path(text(v, "path")), activeLow(field(v, "activeLow").asBool()) {
        fields(v, {"path", "activeLow"});
        require(!path.empty() && path[0] == '/' && path.find('\0') == path.npos);
        const std::string prefix = "/sys/class/gpio/gpio";
        if (!offline) {
            require(path.rfind(prefix, 0) == 0 && path.size() > prefix.size() + 6 &&
                    path.substr(path.size() - 6) == "/value");
            number(path.substr(prefix.size(), path.size() - prefix.size() - 6));
        }
    }
    std::optional<bool> readPin() const {
        Fd f;
        f.n = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        struct stat st{};
        char b[3]{};
        if (f.n < 0 || fstat(f.n, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 002))
            return {};
        auto n = read(f.n, b, sizeof(b));
        if ((n != 1 && !(n == 2 && b[1] == '\n')) || (b[0] != '0' && b[0] != '1'))
            return {};
        return (b[0] == '1') != activeLow;
    }
};
struct Actions {
    bool offline, dry;
    std::string data, run;
    bool drained = false, stopped = false, suppressed = false;
    bool systemctl(std::vector<std::string> args) const {
        require(!offline);
        args.insert(args.begin(), "/usr/bin/systemctl");
        auto r = maintenance_v2::runCommand(args, 15000, 4096, {}, true);
        return r.started && !r.timedOut && !r.exitCode;
    }
    ShutdownActions hooks() {
        ShutdownActions a;
        a.safeState = [this](bool, bool) {
            std::fputs("UPS alarm: local safe state, new dispatch inhibited\n", stderr);
            publish(run + "/dispatch.blocked", "UPS shutdown\n", true);
            return offline || systemctl({"stop", "station-coord@*.service", "station-ccu-gate.service"});
        };
        a.persistCommandsAndSoe = [this](bool) {
            // SIGTERM drains the CCU and collectors before systemctl returns; no unbounded shell hooks.
            if (!offline && !systemctl({"stop", "station-telemetry@*.service", "station-history@*.service"}))
                return false;
            Fd dir;
            openDirectory(dir, data, false);
            drained = syncfs(dir.n) == 0;
            return drained;
        };
        a.stopApplications = [this] {
            stopped = offline || systemctl({"stop", "station-mpst-bridge.service", "station-ha-witness.service"});
            if (stopped)
                publish(run + "/services.blocked", "UPS shutdown\n", true);
            return stopped;
        };
        a.requestOsShutdown = [this] {
            if (dry) {
                suppressed = true;
                std::fputs("UPS: poweroff suppressed\n", stderr);
                return true;
            }
            return systemctl({"--no-block", "poweroff"});
        };
        return a;
    }
};
void run(const Options &o) {
    auto v = config(o.path);
    fields(v, {"mains", "low", "intervalMs", "debounceSamples", "lowHoldMs", "dataDir", "runDir", "offline"});
    const bool offline = field(v, "offline").asBool();
    require(!offline || o.dry);
    Contact mains(field(v, "mains"), offline), low(field(v, "low"), offline);
    require(mains.path != low.path);
    auto interval = positive(v, "intervalMs", 500), debounce = positive(v, "debounceSamples", 100);
    Actions actions{offline, o.dry, text(v, "dataDir"), text(v, "runDir")};
    require(actions.run != actions.data && (offline ? actions.run != stationUpsRunDirectory :
                                                   actions.run == stationUpsRunDirectory));
    Fd data, runtime;
    openDirectory(data, actions.data, false);
    openDirectory(runtime, actions.run, false);
    struct statfs dataFs{}, runtimeFs{};
    require(!fstatfs(data.n, &dataFs) && dataFs.f_type == EXT4_SUPER_MAGIC && !fstatfs(runtime.n, &runtimeFs) &&
            (offline || runtimeFs.f_type == TMPFS_MAGIC));
    std::string boot;
    std::ifstream("/proc/sys/kernel/random/boot_id") >> boot;
    require(validUpsBoot(boot));
    UpsConfig cfg;
    cfg.debounceMs = 0;
    cfg.lowHoldMs = integer(v, "lowHoldMs", 60000);
    if (o.validate) {
        require(mains.readPin().has_value() && low.readPin().has_value());
        return;
    }
    StationDirectory dir(actions.run, offline);
    Fd owner;
    owner.reset(dir.lock("station-safety.owner", true));
    StationUps guard(cfg, actions.data + "/station-ups-shutdown.lock", boot, actions.hooks(), actions.run);
    int candidate = -1, count = 0;
    std::int64_t previous = 0;
    while (!stopping) {
        auto now = stationMonotonicMs();
        auto a = mains.readPin(), b = low.readPin();
        int pins = a && b ? (int(*a) + 2 * int(*b)) : -1;
        if (candidate != pins || now - previous > cfg.maxAgeMs)
            count = 0;
        candidate = pins;
        previous = now;
        if (count < debounce)
            ++count;
        UpsReading r;
        r.qualityGood = pins >= 0 && count >= debounce;
        r.mains = a.value_or(false);
        r.low = b.value_or(false);
        r.sampledMonoMs = now;
        auto h = guard.observe(r, std::nullopt, stationMonotonicMs());
        auto health = Writer().beginObject().field("boot", boot).fieldInt("sampledMonoMs", now)
            .fieldInt("validUntilMonoMs", now + cfg.maxAgeMs).field("state", name(h.state)).field("reason", name(h.reason))
            .fieldBool("allowNewDispatch", h.allowNewDispatch).fieldBool("watchdogBlocked", h.watchdogBlocked)
            .fieldBool("drained", actions.drained).fieldBool("servicesStopped", actions.stopped)
            .fieldBool("poweroffSuppressed", actions.suppressed).endObject().text();
        publish(actions.run + "/ups-health.json", health);
        poll(nullptr, 0, interval);
    }
}
} // namespace
int main(int argc, char **argv) {
    if (argc == 4 && std::string(argv[1]) == "--check-health" && std::string(argv[2]) == "--config") {
        try {
            auto v = config(argv[3]);
            return StationUpsPermit(text(v, "dataDir"), text(v, "runDir")).liveUntil() ? 0 : 1;
        } catch (...) {
            return 1;
        }
    }
    return edge_gateway::daemon::launch(argc, argv, run, false, true);
}
