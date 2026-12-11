#include "edge_gateway/station_safety_runtime.hpp"
#include "edge_gateway/station_ups.hpp"
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/file.h>
#include <unistd.h>
#include <vector>
using namespace edge_gateway;
namespace fs = std::filesystem;
void ck(bool b, const char *why) {
    if (!b)
        throw std::runtime_error(why);
}
int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--fixture-sampler") {
        ck(fs::exists("/p04-empty-test-root") && !fs::exists("/bin/sh") && !fs::exists("/sbin/shutdown"),
           "empty chroot required");
        StationSafetyRuntime runtime("fixture-node", 7, argv[2]);
        std::string line;
        while (std::getline(std::cin, line)) {
            auto h = runtime.snapshot();
            std::cout << name(h.ups.state) << " " << name(h.ups.reason) << " " << h.ups.allowNewDispatch << " "
                      << h.ups.watchdogBlocked << " " << h.ups.telemetryMeasured << std::endl;
        }
        return 0;
    }
    if (argc == 3 && std::string(argv[1]) == "--fixture-return") {
        // The private watchdog namespace bind-mounts its data directory in a disposable /tmp tree.
        auto dir = fs::canonical(argv[2]);
        ck(dir.string().rfind("/tmp/", 0) == 0 && dir.filename() == "ups-return-fixture",
           "private fixture required");
        auto path = dir / "station-ups-shutdown.lock";
        std::ifstream marker(path);
        std::string token;
        std::getline(marker, token);
        ck(token == "UPS1 abc Low 123", "not a test latch");
        UpsConfig cfg;
        cfg.debounceMs = 0;
        cfg.stableMainsMs = 20;
        ShutdownActions stub{};
        stub.retireOldAuthority = [] { return true; };
        StationUps reboot(cfg, path.string(), "def", stub);
        UpsReading mains;
        mains.qualityGood = mains.mains = true;
        mains.sampledMonoMs = 1;
        reboot.observe(mains, {}, 1);
        ck(!reboot.recover({true, true, true, true}, 1, 1), "no early recovery");
        mains.sampledMonoMs = 21;
        reboot.observe(mains, {}, 21);
        ck(!reboot.recover({true, true, true, false}, 21, 21) && fs::exists(path), "no partial revalidation");
        ck(reboot.recover({true, true, true, true}, 21, 21) && !fs::exists(path), "controlled latch clear");
        return 0;
    }
    ck(argc == 1, "unsupported fixture mode");
    char dir[] = "/tmp/station-ups-XXXXXX";
    ck(mkdtemp(dir), "fixture");
    struct Clean {
        fs::path p;
        ~Clean() { fs::remove_all(p); }
    } cleanup{dir};
    auto path = (cleanup.p / "shutdown.lock").string();
    std::vector<int> calls;
    bool expectFast = false, expectPeer = false;
    std::string trigger;
    ShutdownActions hooks{[&](bool peer, bool fast) {
                              std::ifstream f(path);
                              std::string s;
                              getline(f, s);
                              ck(s.find("UPS1 abc " + trigger + " ") == 0,
                                 "first: durable identified latch before safe state");
                              ck(peer == expectPeer && fast == expectFast, "safe path without blind handover");
                              calls.push_back(2);
                              return true;
                          },
                          [&](bool fast) {
                              ck(fast == expectFast, "bounded journal");
                              calls.push_back(3);
                              return true;
                          },
                          [&]() {
                              calls.push_back(4);
                              return true;
                          },
                          [&] {
                              calls.push_back(5);
                              return true;
                          },
                          [] { return true; }};
    UpsConfig cfg;
    cfg.debounceMs = 50;
    cfg.maxAgeMs = 1000;
    cfg.lowHoldMs = 50;
    cfg.stableMainsMs = 100;
    UpsReading r;
    r.qualityGood = true;
    r.mains = true;
    r.remainingSeconds = 99;
    StationUps u(cfg, path, "abc", hooks);
    auto poll = [&](StationUps &x, unsigned t, std::optional<bool> peer = {}) {
        r.sampledMonoMs = t;
        return x.observe(r, peer, t);
    };
    ck(poll(u, 0).state == UpsState::InputLost, "startup contact unproven");
    ck(poll(u, 55).allowNewDispatch, "stable mains");
    r.mains = false;
    ck(poll(u, 70).state == UpsState::Normal, "short bounce");
    r.mains = true;
    ck(poll(u, 90).state == UpsState::Normal && !fs::exists(path), "no bounce trip");
    r.mains = false;
    poll(u, 100);
    auto h = poll(u, 151);
    ck(h.state == UpsState::OnBattery && !h.telemetryMeasured && !h.remainingSeconds && !h.bypass &&
           !h.allowNewDispatch,
       "dry contact never invents telemetry");
    poll(u, 850);
    ck(poll(u, 1200).outageSeconds == 1, "elapsed not remaining");
    r.qualityGood = false;
    h = poll(u, 1220);
    ck(h.state == UpsState::InputLost && !h.outageSeconds && !h.allowNewDispatch, "lost input not mains");
    r.qualityGood = true;
    r.low = true;
    poll(u, 1240);
    ck(poll(u, 1291).state == UpsState::LowBattery, "filtered low");
    trigger = "DualLow";
    h = poll(u, 1300, true);
    ck(h.watchdogBlocked && !h.allowNewDispatch && h.state == UpsState::OrderedShutdown &&
           calls == std::vector<int>{2, 3, 4, 5},
       "ordered shutdown both local");
    const auto peerLatch = (cleanup.p / "peer.lock").string();
    std::vector<int> peerCalls;
    ShutdownActions peerHooks{[&](bool handover, bool) {
                                  ck(!handover && fs::exists(peerLatch), "peer must enter its own safe state");
                                  peerCalls.push_back(2);
                                  return true;
                              },
                              [&](bool) {
                                  peerCalls.push_back(3);
                                  return true;
                              },
                              [&] {
                                  peerCalls.push_back(4);
                                  return true;
                              },
                              [&] {
                                  peerCalls.push_back(5);
                                  return true;
                              },
                              [] { return true; }};
    StationUps peerUps(cfg, peerLatch, "dcc", peerHooks);
    poll(peerUps, 1240, true);
    ck(poll(peerUps, 1300, true).reason == UpsReason::DualLow && peerCalls == calls,
       "both low nodes finish local sequence without handover");
    poll(u, 1310);
    ck(calls.size() == 4, "no action replay");
    StationUps reboot(cfg, path, "def", hooks);
    ck(reboot.health().state == UpsState::RecoveryBlocked && !reboot.health().allowNewDispatch,
       "restart with interrupted latch");
    r.mains = true;
    r.low = false;
    poll(reboot, 1);
    poll(reboot, 52);
    poll(reboot, 152);
    UpsRevalidation all{true, true, true, true};
    ck(!reboot.recover(all, 152, 51), "old confirmations rejected");
    for (unsigned mask = 0; mask < 15; ++mask)
        ck(!reboot.recover({bool(mask & 1), bool(mask & 2), bool(mask & 4), bool(mask & 8)}, 152, 152) &&
               fs::exists(path),
           "each proof required");
    ck(reboot.recover(all, 152, 152) && !fs::exists(path) && reboot.health().allowNewDispatch &&
           calls.size() == 4,
       "explicit return, no command/permit replay");
    for (auto src : {UpsSource::ModbusReadOnly, UpsSource::SnmpV3ReadOnly}) {
        cfg.source = r.source = src;
        r.mains = false;
        r.low = true;
        r.remainingSeconds = 100;
        r.bypass = true;
        StationUps m(cfg, path, "abc", hooks);
        calls.clear();
        h = poll(m, 205);
        ck(h.telemetryMeasured && h.remainingSeconds == 100 && h.bypass == true &&
               h.state == UpsState::LowBattery,
           "modbus/snmp measured input");
        r.remainingSeconds = 5;
        expectFast = true;
        expectPeer = false;
        trigger = "RuntimeCritical";
        h = poll(m, 206, false);
        ck(h.reason == UpsReason::RuntimeCritical && calls == std::vector<int>{2, 3, 4, 5},
           "critical: safety precedes bounded persistence and OS hook");
        fs::remove(path);
    }
    cfg.source = r.source = UpsSource::ModbusReadOnly;
    r.qualityGood = true;
    r.remainingSeconds = 0;
    calls.clear();
    ShutdownActions broken{[&](bool, bool) {
                               calls.push_back(2);
                               return false;
                           },
                           hooks.persistCommandsAndSoe, hooks.stopApplications, hooks.requestOsShutdown,
                           hooks.retireOldAuthority};
    StationUps failed(cfg, path, "abc", broken);
    h = poll(failed, 400);
    ck(h.reason == UpsReason::ActionFailed && h.watchdogBlocked && calls == std::vector<int>{2},
       "do not stop before safe acknowledgement");
    StationUps interrupted(cfg, path, "def", hooks);
    ck(poll(interrupted, 2).state == UpsState::RecoveryBlocked && calls.size() == 1,
       "interrupted safe action never replayed");
    fs::remove(path);
    // A manager call already in flight cannot delay durable fencing or the local safe action.
    int shared = open(dir, O_RDONLY | O_DIRECTORY);
    ck(shared >= 0 && flock(shared, LOCK_SH) == 0, "inflight launch");
    bool safe = false;
    ShutdownActions shortHooks{[&](bool handover, bool fast) {
                                   safe = fast && !handover && fs::exists(path + ".pending");
                                   return safe;
                               },
                               [](bool) { return true; }, [] { return true; }, [] { return true; },
                               [] { return false; }};
    StationUps urgent(cfg, path, "abd", shortHooks);
    h = poll(urgent, 500);
    ck(safe && h.watchdogBlocked, "priority persistent intent");
    close(shared);
    StationUps after(cfg, path, "def", shortHooks);
    r.mains = true;
    r.low = false;
    r.remainingSeconds = 300;
    poll(after, 1);
    poll(after, 101);
    ck(!after.recover(all, 101, 101) && fs::exists(path + ".pending"),
       "do not clear until old authority retired");
    fs::remove(path + ".pending");
    cfg.source = r.source = UpsSource::DioDryContact;
    cfg.debounceMs = 0;
    cfg.conservativeBudgetSeconds = 1;
    r.mains = false;
    r.remainingSeconds = 999;
    calls.clear();
    trigger = "EstimateExpired";
    expectFast = true;
    StationUps estimated(cfg, path, "abc", hooks);
    poll(estimated, 0);
    h = poll(estimated, 1000);
    ck(h.reason == UpsReason::EstimateExpired && !h.remainingSeconds && !h.telemetryMeasured &&
           calls == std::vector<int>{2, 3, 4, 5},
       "DIO conservative deadline without SOC");
    std::cout << "UPS offline inputs, durable ordering, controlled recovery verified; >=30 min requires a "
                 "full-load discharge test\n";
}
