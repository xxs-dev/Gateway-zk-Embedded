#include "station_sample_test_support.hpp"
#include "../src/station_time_witness.hpp"
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
using namespace station_test;
namespace {
void save(const std::string &path, const std::string &contents) {
    auto tmp = path + ".tmp";
    {
        std::ofstream f(tmp);
        f << contents;
        f.close();
        CHECK(f);
    }
    CHECK(rename(tmp.c_str(), path.c_str()) == 0);
}
struct Rig {
    Ledger ledger;
    char dir[64] = "/tmp/gz-time-witness-XXXXXX";
    StationWitnessPaths p;
    pid_t child = -1;
    unsigned seq = 1, sw = 0;
    Rig() {
        CHECK(mkdtemp(dir));
        std::string d = dir;
        p = {d + "/hw", d + "/events", ledger.path, d + "/chronyc", d + "/pmc"};
        save(p.chronyc, "#!/bin/sh\ncase \"$4\" in sources) echo '#* PHC0 0 0 377 0';; tracking) echo 'Reference "
                        "ID : 50484330 (PHC0)\nLeap status : Normal\nSystem time : 0.001 seconds fast of NTP "
                        "time';; *) exit 1;; esac\n");
        save(p.pmc, "#!/bin/sh\necho 'portState SLAVE\nmaster_offset 1\ngmTimeBaseIndicator 1\ngmPresent "
                    "true'\nprintf 'gmIdentity '; cat '" +
                        d + "/gm'\n");
        CHECK(chmod(p.chronyc.c_str(), 0700) == 0 && chmod(p.pmc.c_str(), 0700) == 0);
        gm("A");
    }
    void gm(const std::string &id) { save(std::string(dir) + "/gm", id + "\n"); }
    void hardware() {
        save(p.hardware, "HWC1 9 " + std::to_string(seq) + " 0 " + std::to_string(sw) + " " +
                             std::to_string(stationMonotonicMs()) + "\n");
    }
    void start() {
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            try {
                runStationTimeWitness(p, [] { return true; });
            } catch (...) {
                _exit(2);
            }
            _exit(0);
        }
    }
    void stop() {
        if (child > 0) {
            kill(child, SIGKILL);
            int status;
            waitpid(child, &status, 0);
            child = -1;
        }
    }
    ~Rig() {
        stop();
        std::filesystem::remove_all(dir);
    }
    StationEventWatermark wait(const std::function<bool(const StationEventWatermark &)> &pred, bool feed = true) {
        auto end = stationMonotonicMs() + 4000;
        while (stationMonotonicMs() < end) {
            if (feed)
                hardware();
            auto m = readStationWitness(p.output, stationMonotonicMs(), geteuid());
            if (pred(m))
                return m;
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        throw std::runtime_error("witness state did not arrive");
    }
};
} // namespace
int main() {
    try {
        Rig r;
        r.start();
        // Good snapshots without a commissioned continuous-event input never certify time.
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK(!readStationWitness(r.p.output, stationMonotonicMs(), geteuid()).healthy);
        auto a = r.wait([](auto m) { return m.healthy; });
        std::int64_t observed = stationMonotonicMs();
        StationClockGuard g(31, [&] { return observed; });
        g.observeEvents(a);
        for (int i = 0; i < 10; ++i) {
            auto o = normal(++observed);
            o.collectorEpoch = a.collector;
            o.eventSeq = a.seq;
            o.clockStepEpoch = a.step;
            o.sourceSwitchEpoch = a.switched;
            o.eventProofUntil = a.proofUntil;
            g.observe(o);
        }
        auto old = g.grant(g.challenge());
        CHECK(old.epoch());
        r.gm("B");
        ++r.seq;
        ++r.sw;
        auto b = r.wait([&](auto m) { return m.switched > a.switched; });
        r.gm("A");
        ++r.seq;
        ++r.sw;
        auto c = r.wait([&](auto m) { return m.healthy && m.switched > b.switched; });
        CHECK(a.collector == c.collector && c.seq >= a.seq + 2 && c.switched >= a.switched + 2);
        // The slower guard sees A at both ends, no intermediate notifications.
        observed = std::max(observed, stationMonotonicMs());
        g.observeEvents(c);
        CHECK(!g.challenge().nonce && !g.usable(old, old.epoch()));
        // Even a complete round trip BETWEEN witness polls cannot disappear behind unchanged tool output.
        r.seq += 2;
        r.sw += 2;
        auto gap = r.wait([&](auto m) { return !m.healthy && m.switched >= c.switched + 2; });
        ++r.seq;
        ++r.sw;
        auto rejoined = r.wait([&](auto m) { return m.healthy && m.seq > gap.seq; });
        // Hardware claims no switch. The fast read-only tool monitor itself observes B and then A;
        // neither normal-looking final output nor a fresh hardware heartbeat may silently reopen the gate.
        r.gm("B");
        auto blind = r.wait([&](auto m) { return !m.healthy && m.switched > rejoined.switched; });
        r.gm("A");
        auto back = r.wait([&](auto m) { return !m.healthy && m.switched > blind.switched; });
        ++r.seq; ++r.sw;
        rejoined = r.wait([&](auto m) { return m.healthy && m.seq > back.seq; });
        CHECK(kill(r.child, SIGSTOP) == 0);
        int status;
        CHECK(waitpid(r.child, &status, WUNTRACED) == r.child && WIFSTOPPED(status));
        std::this_thread::sleep_for(std::chrono::milliseconds(81));
        CHECK(!readStationWitness(r.p.output, stationMonotonicMs(), geteuid()).healthy);
        r.stop();
        r.start();
        auto restarted = r.wait([&](auto m) { return m.healthy && m.collector > rejoined.collector; });
        g.observeEvents(restarted);
        CHECK(!g.challenge().nonce);
        CHECK(unlink(r.p.hardware.c_str()) == 0);
        r.wait([&](auto m) { return !m.healthy && m.seq > restarted.seq; }, false);
        std::cout << "witness process: missing hardware, A/B/A, counter gap, stop and new incarnation fenced\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
