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
void restartCases(const fs::path &root) {
    const std::string boot = "00000000-0000-4000-8000-000000000abc";
    const auto live = root / "continuity-run";
    UpsConfig cfg;
    cfg.source = UpsSource::ModbusReadOnly;
    cfg.stableMainsMs = 100;
    cfg.debounceMs = 50;
    UpsReading r;
    r.source = cfg.source;
    r.qualityGood = true;
    auto sample = [&](StationUps &ups, unsigned t, bool mains, bool low = false) {
        r.sampledMonoMs = t;
        r.mains = mains;
        r.low = low;
        r.remainingSeconds = low ? 0 : 100;
        return ups.observe(r, false, t);
    };
    const UpsRevalidation all{true, true, true, true};
    unsigned safe = 0, save = 0, stop = 0, shutdown = 0, retired = 0;
    bool ack = false;
    ShutdownActions actions{
        [&](bool handover, bool fast) { ck(!handover && fast, "local emergency only"); ++safe; return ack; },
        [&](bool fast) { ck(fast, "bounded save"); ++save; return true; },
        [&] { ++stop; return true; }, [&] { ++shutdown; return true; },
        [&] { ++retired; return true; }, [] { return true; }};
    const auto path = (root / "outage").string();
    {
        StationUps first(cfg, path, boot, actions, live);
        ck(sample(first, 1, false).state == UpsState::OnBattery, "A02 outage");
        ck(sample(first, 50, true).reason == UpsReason::AwaitRevalidation, "A02 short return");
    }
    StationUps next(cfg, path, boot, actions, live);
    auto h = sample(next, 55, true);
    ck(h.reason == UpsReason::AwaitRevalidation && !h.allowNewDispatch && h.watchdogBlocked,
       "A02 same boot retains return duty");
    sample(next, 154, true);
    ck(!next.recover(all, 154, 154, [] { return true; }), "A02 full window");
    sample(next, 155, true);
    ck(!next.recover({true, true, true, false}, 155, 155, [] { return true; }) && !retired,
       "A02 no retirement before four proofs");
    ck(next.recover(all, 155, 155, [] { return true; }) && retired == 1 && next.health().allowNewDispatch,
       "A02 retire and revalidate");
    for (bool cancel : {false, true}) {
        auto file = (root / (cancel ? "cancel" : "retry")).string();
        auto run = root / (cancel ? "cancel-live" : "retry-live");
        ack = false;
        safe = save = stop = shutdown = 0;
        std::string event;
        {
            StationUps first(cfg, file, boot, actions, run);
            sample(first, 10, false, true);
            event = first.eventRecord();
            if (cancel) {
                sample(first, 11, true);
                sample(first, 111, true);
                ck(!first.recover(all, 111, 111, [] { return false; }), "A03 revoked after cancellation");
            }
        }
        ack = true;
        auto before = safe;
        StationUps again(cfg, file, boot, actions, run);
        sample(again, 112, false, true);
        sample(again, 113, false, true);
        ck((again.eventRecord() != event) == cancel && safe == before + 1 && save == 1 && stop == 1 && shutdown == 1,
           "A03 retry unconfirmed step or start new event, no replay");
        StationUps completed(cfg, file, boot, actions, run);
        sample(completed, 114, false, true);
        ck(safe == before + 1 && save == 1 && stop == 1 && shutdown == 1, "A03 terminal retained");
    }
    // No ACK was durably observed. Query by event before issuing any further steps.
    auto file = (root / "lost-ack").string();
    auto run = root / "ack-live";
    ack = false;
    safe = save = stop = shutdown = 0;
    {
        StationUps first(cfg, file, boot, actions, run);
        sample(first, 1, false, true);
    }
    unsigned queries = 0;
    actions.reconcile = [&](unsigned stage) {
        if (!queries++) return StepStatus::Unknown;
        return stage == 1 ? StepStatus::Done : StepStatus::Pending;
    };
    StationUps resumed(cfg, file, boot, actions, run);
    sample(resumed, 2, false, true);
    ck(safe == 1 && !save && !shutdown, "A03 unknown does not replay");
    sample(resumed, 3, false, true);
    sample(resumed, 4, false, true);
    ck(queries == 3 && safe == 1 && save == 1 && stop == 1 && shutdown == 1, "A03 lost ACK reconciled");
    ack = true;
    cfg.source = r.source = UpsSource::DioDryContact;
    cfg.stableMainsMs = 30000;
    cfg.conservativeBudgetSeconds = 2;
    for (bool flicker : {false, true}) {
        auto file = (root / (flicker ? "brief" : "rebuild")).string();
        auto run = root / (flicker ? "brief-live" : "rebuild-live");
        safe = 0;
        {
            StationUps first(cfg, file, boot, actions, run);
            sample(first, 1, false);
            sample(first, 51, false);
            sample(first, 950, false);
            sample(first, 1600, flicker);
            sample(first, 1650, flicker);
            sample(first, 1750, false);
            sample(first, 1800, false);
            ck(!safe, "A05 too early");
        }
        StationUps again(cfg, file, boot, actions, run);
        sample(again, 1850, false);
        auto limit = sample(again, 2051, false);
        ck(limit.reason == UpsReason::EstimateExpired && limit.outageSeconds == 2 && safe == 1,
           "A05 monotonic budget spans flicker and monitor restart");
    }
}
int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--fixture-sampler") {
        ck(fs::exists("/p04-empty-test-root") && !fs::exists("/bin/sh") && !fs::exists("/sbin/shutdown"),
           "empty chroot required");
        StationSafetyRuntime runtime("fixture-node", 7, argv[2]);
        std::string line;
        while (std::getline(std::cin, line)) {
            auto h = runtime.snapshot();
            std::cout << name(h.ups.state) << " " << name(h.ups.reason) << " " << h.ups.allowNewDispatch
                      << " " << h.ups.watchdogBlocked << " " << h.ups.telemetryMeasured << " "
                      << name(h.network.reason) << " " << h.network.allowNewCommands << std::endl;
        }
        return 0;
    }
    if (argc == 3 && std::string(argv[1]) == "--fixture-publish") {
        auto dir = fs::path(argv[2]);
        ck(dir.filename() == "data" && dir.parent_path().filename() == "ordering-fixture" &&
               fs::exists(dir / "fixture-only"),
           "private fixture required");
        std::string boot;
        std::ifstream("/proc/sys/kernel/random/boot_id") >> boot;
        UpsLatchStore store((dir / "station-ups-shutdown.lock").string(), boot, (dir.parent_path() / "run").string());
        std::cout << "ready" << std::endl;
        ck(store.publish("UPS1 00000000-0000-4000-8000-000000000abc Low 123\n"), "order fixture publish");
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
        ck(token == "UPS1 00000000-0000-4000-8000-000000000abc Low 123", "not a test latch");
        UpsConfig cfg;
        cfg.debounceMs = 0;
        cfg.stableMainsMs = 20;
        ShutdownActions stub{};
        stub.retireOldAuthority = [] { return true; };
        std::string boot;
        std::ifstream("/proc/sys/kernel/random/boot_id") >> boot;
        StationUps reboot(cfg, path.string(), boot, stub);
        UpsReading mains;
        mains.qualityGood = mains.mains = true;
        mains.sampledMonoMs = 1;
        reboot.observe(mains, {}, 1);
        ck(!reboot.recover({true, true, true, true}, 1, 1, [] { return true; }), "no early recovery");
        mains.sampledMonoMs = 21;
        reboot.observe(mains, {}, 21);
        ck(!reboot.recover({true, true, true, false}, 21, 21, [] { return true; }) && fs::exists(path),
           "no partial revalidation");
        ck(reboot.recover({true, true, true, true}, 21, 21, [] { return true; }) && !fs::exists(path),
           "controlled latch clear");
        return 0;
    }
    ck(argc == 1, "unsupported fixture mode");
    char dir[] = "/tmp/station-ups-XXXXXX";
    ck(mkdtemp(dir), "fixture");
    struct Clean {
        fs::path p;
        ~Clean() { fs::remove_all(p); }
    } cleanup{dir};
    restartCases(cleanup.p);
    auto path = (cleanup.p / "shutdown.lock").string();
    const auto live = cleanup.p / "run", peerLive = cleanup.p / "peer-run", brokenLive = cleanup.p / "io-run";
    for (const auto &d : {live, peerLive, brokenLive})
        fs::create_directory(d);
    const auto fence = live / stationUpsRuntimeLatch;
    std::vector<int> calls;
    bool expectFast = false, expectPeer = false;
    std::string trigger;
    ShutdownActions hooks{[&](bool peer, bool fast) {
                              std::ifstream f(path);
                              std::string s;
                              getline(f, s);
                              ck(s.find("UPS1 00000000-0000-4000-8000-000000000abc " + trigger + " ") == 0,
                                 "first: durable identified latch before safe state");
                              ck(peer == expectPeer && fast == expectFast,
                                 "safe path without blind handover");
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
    StationUps u(cfg, path, "00000000-0000-4000-8000-000000000abc", hooks, live);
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
                                  ck(!handover && fs::exists(peerLatch),
                                     "peer must enter its own safe state");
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
    StationUps peerUps(cfg, peerLatch, "00000000-0000-4000-8000-000000000dcc", peerHooks, peerLive);
    poll(peerUps, 1240, true);
    ck(poll(peerUps, 1300, true).reason == UpsReason::DualLow && peerCalls == calls,
       "both low nodes finish local sequence without handover");
    poll(u, 1310);
    ck(calls.size() == 4, "no action replay");
    StationUps reboot(cfg, path, "00000000-0000-4000-8000-000000000def", hooks, live);
    ck(reboot.recoveryPath() == RecoveryPath::ColdRestartRecovery &&
           reboot.health().state == UpsState::RecoveryBlocked && !reboot.health().allowNewDispatch,
       "restart with interrupted latch");
    r.mains = true;
    r.low = false;
    poll(reboot, 1);
    poll(reboot, 52);
    poll(reboot, 152);
    UpsRevalidation all{true, true, true, true};
    ck(!reboot.recover(all, 152, 51, [] { return true; }), "old confirmations rejected");
    for (unsigned mask = 0; mask < 15; ++mask)
        ck(!reboot.recover({bool(mask & 1), bool(mask & 2), bool(mask & 4), bool(mask & 8)}, 152, 152,
                           [] { return true; }) &&
               fs::exists(path),
           "each proof required");
    ck(reboot.recover(all, 152, 152, [] { return true; }) && !fs::exists(path) &&
           reboot.health().allowNewDispatch && calls.size() == 4,
       "explicit return, no command/permit replay");
    for (auto src : {UpsSource::ModbusReadOnly, UpsSource::SnmpV3ReadOnly}) {
        cfg.source = r.source = src;
        r.mains = false;
        r.low = true;
        r.remainingSeconds = 100;
        r.bypass = true;
        StationUps m(cfg, path, "00000000-0000-4000-8000-000000000abc", hooks, live);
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
        r.mains = true;
        r.low = false;
        poll(m, 207);
        poll(m, 307);
        ck(m.recoveryPath() == RecoveryPath::CompletedShutdownRecovery &&
               m.recover(all, 307, 307, [] { return true; }) && !fs::exists(path),
           "fully acknowledged shutdown recovery");
    }
    cfg.source = r.source = UpsSource::ModbusReadOnly;
    r.qualityGood = true;
    r.remainingSeconds = 0;
    r.low = true;
    r.mains = false;
    calls.clear();
    ShutdownActions broken{[&](bool, bool) {
                               calls.push_back(2);
                               return false;
                           },
                           hooks.persistCommandsAndSoe, hooks.stopApplications, hooks.requestOsShutdown,
                           hooks.retireOldAuthority};
    StationUps failed(cfg, path, "00000000-0000-4000-8000-000000000abc", broken, live);
    h = poll(failed, 400);
    ck(h.reason == UpsReason::ActionFailed && h.watchdogBlocked && calls == std::vector<int>{2},
       "do not stop before safe acknowledgement");
    r.mains = true;
    r.low = false;
    r.remainingSeconds = 50;
    poll(failed, 401);
    poll(failed, 501);
    ck(!failed.recover(all, 501, 501, [] { return true; }) && fs::exists(path) &&
           !failed.health().allowNewDispatch,
       "unacknowledged safe action is not cancellation; never reopen");
    r.mains = false;
    r.low = true;
    r.remainingSeconds = 0;
    StationUps sameBoot(cfg, path, "00000000-0000-4000-8000-000000000abc", hooks, live);
    r.mains = true;
    r.low = false;
    poll(sameBoot, 10);
    poll(sameBoot, 110);
    ck(sameBoot.recoveryPath() == RecoveryPath::None && !sameBoot.recover(all, 110, 110, [] { return true; }),
       "process restart is not cold node restart");
    r.mains = false;
    r.low = true;
    const auto attempts = calls.size();
    StationUps interrupted(cfg, path, "00000000-0000-4000-8000-000000000def", hooks, live);
    ck(poll(interrupted, 2).state == UpsState::RecoveryBlocked && calls.size() == attempts,
       "interrupted safe action never replayed");
    fs::remove(path);
    // The unrelated maintenance/directory lock never participates in UPS publication.
    int shared = open(dir, O_RDONLY | O_DIRECTORY);
    ck(shared >= 0 && flock(shared, LOCK_SH) == 0, "inflight launch");
    bool safe = false;
    ShutdownActions shortHooks{
        [&](bool handover, bool fast) {
            safe = fast && !handover && fs::exists(path) && !fs::exists(path + ".pending");
            return safe;
        },
        [](bool) { return true; }, [] { return true; }, [] { return true; }, [] { return false; }};
    StationUps urgent(cfg, path, "00000000-0000-4000-8000-000000000abd", shortHooks, live);
    h = poll(urgent, 500);
    ck(safe && h.watchdogBlocked, "dedicated lock independent of maintenance; single durable marker");
    close(shared);
    fs::rename(path, path + ".pending"); // previously installed version: recover this valid legacy marker
    StationUps after(cfg, path, "00000000-0000-4000-8000-000000000def", shortHooks, live);
    r.mains = true;
    r.low = false;
    r.remainingSeconds = 300;
    poll(after, 1);
    poll(after, 101);
    ck(!after.recover(all, 101, 101, [] { return true; }) && fs::exists(path + ".pending"),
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
    StationUps estimated(cfg, path, "00000000-0000-4000-8000-000000000abc", hooks, live);
    poll(estimated, 0);
    h = poll(estimated, 1000);
    ck(h.reason == UpsReason::EstimateExpired && !h.remainingSeconds && !h.telemetryMeasured &&
           calls == std::vector<int>{2, 3, 4, 5},
       "DIO conservative deadline without SOC");
    fs::remove(path);
    fs::remove(fence); // isolated event reset
    cfg.source = r.source = UpsSource::ModbusReadOnly;
    cfg.lowHoldMs = 1000;
    cfg.maxAgeMs = 1000;
    r.remainingSeconds.reset();
    r.qualityGood = true;
    r.low = true;
    r.mains = false;
    StationUps low(cfg, path, "00000000-0000-4000-8000-000000000abc", hooks, live);
    ck(poll(low, 1000).state == UpsState::LowBattery, "first low");
    r.qualityGood = false;
    ck(poll(low, 1400).state == UpsState::InputLost, "broken low evidence");
    r.qualityGood = true;
    ck(poll(low, 2000).state == UpsState::LowBattery && !fs::exists(path),
       "lost interval cannot confirm continuous low");
    r.low = false;
    ck(poll(low, 2001).state == UpsState::OnBattery &&
           low.health().outageTimingBasis == OutageTiming::ElapsedMonotonic && !low.health().remainingSeconds,
       "outage elapsed locally, not measured remaining");
    r.mains = true;
    ck(!poll(low, 2010).allowNewDispatch && !low.recover(all, 2010, 2010, [] { return true; }),
       "first returned mains not reauthorized");
    ck(!poll(low, 2110).allowNewDispatch &&
           !low.recover({true, true, false, true}, 2110, 2110, [] { return true; }),
       "stable but no interlock proof");
    ck(low.recover(all, 2110, 2110, [] { return true; }) &&
           low.health().outageTimingBasis == OutageTiming::NoOutage,
       "confirmed nonlatched power return");
    r.mains = false;
    r.low = true;
    r.remainingSeconds = 0;
    bool cancelled = false, retired = false, proofStillCurrent = false;
    unsigned retries = 0, emergency = 0;
    ShutdownActions pending{[](bool, bool) { return false; },
                            {},
                            {},
                            {},
                            [&] {
                                retired = true;
                                return true;
                            },
                            [&] {
                                ++retries;
                                return cancelled;
                            }};
    StationUps uncleared(cfg, path, "00000000-0000-4000-8000-000000000abc", pending, live);
    poll(uncleared, 1);
    r.mains = true;
    r.low = false;
    poll(uncleared, 10);
    poll(uncleared, 110);
    ck(!uncleared.recover(all, 110, 110, [] { return true; }) && retries == 1 && !retired,
       "timeout is not explicit cancellation");
    cancelled = true;
    ck(!uncleared.recover(all, 110, 110,
                          [&] {
                              ck(retired, "final check follows old authority retirement");
                              int other = open((live / "station-ups-latch.lock").c_str(), O_RDONLY);
                              ck(other >= 0 && flock(other, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK,
                                 "final check inside publication lock");
                              close(other);
                              return proofStillCurrent;
                          }) &&
           uncleared.recoveryPath() == RecoveryPath::CancelledShutdownRecovery && fs::exists(path) &&
           !uncleared.health().allowNewDispatch,
       "new evidence revoked at actual removal");
    proofStillCurrent = true;
    ck(uncleared.recover(all, 110, 110, [&] { return proofStillCurrent; }),
       "explicit terminal cancellation and final proof");
    ShutdownActions fast{};
    fast.safeState = [&](bool peer, bool hurry) {
        ck(!peer && hurry, "disk fault requires local emergency safe");
        ++emergency;
        return true;
    };
    r.mains = false;
    r.low = true;
    r.remainingSeconds = 0;
    StationUps missing(cfg, path + "/missing/marker", "00000000-0000-4000-8000-000000000abc", fast, brokenLive);
    auto fault = poll(missing, 1);
    ck(fault.reason == UpsReason::LatchIo && fault.watchdogBlocked && !fault.allowNewDispatch &&
           emergency == 1,
       "missing parent still calls emergency safe");
    unsigned syncCalls = 0, failAt = 1;
    auto media = std::make_shared<UpsLatchStore>(
        path, "00000000-0000-4000-8000-000000000abc", live, [&](int fd) { return ++syncCalls != failAt && fsync(fd) == 0; });
    StationUps io(cfg, media, "00000000-0000-4000-8000-000000000abc", fast);
    fault = poll(io, 2);
    ck(fault.reason == UpsReason::LatchIo && fault.watchdogBlocked && emergency == 2 && fs::exists(path),
       "failed directory sync after publish still fenced");
    auto bytes = media->inspect().bytes;
    failAt = syncCalls + 2;
    ck(!media->clear(bytes, [] { return true; }) && media->inspect().bytes == bytes,
       "restore marker under lock after removal fsync failure");
    ck(media->clear(bytes, [] { return true; }) && !fs::exists(fence), "successful durable retry releases runtime fence");
    // Noncritical low power with a healthy peer would normally request handover. A failed publish
    // commits this event to LOCAL_SAFE_FAST, including the retry after persistent storage recovers.
    cfg.lowHoldMs = 0;
    r.remainingSeconds = 100;
    failAt = syncCalls + 1;
    std::vector<std::pair<bool, bool>> safeModes;
    ShutdownActions record{};
    record.safeState = [&](bool handover, bool fastStop) {
        safeModes.emplace_back(handover, fastStop);
        return true;
    };
    StationUps sticky(cfg, media, "00000000-0000-4000-8000-000000000abc", record);
    ck(poll(sticky, 10, false).reason == UpsReason::LatchIo && safeModes.size() == 1, "first publish sync failed");
    poll(sticky, 11, false);
    ck(safeModes == std::vector<std::pair<bool, bool>>{{false, true}}, "no handover or replay after emergency ACK");
    ck(media->clear(sticky.eventRecord(), [] { return true; }), "reset isolated event");
    for (auto bad :
         {std::string("UPS1 bad Low 12\n"),
          std::string("UPS1 ") + "00000000-0000-4000-8000-000000000abc" + " Unapproved 12\n", bytes + "x"}) {
        std::ofstream(path) << bad;
        StationUps invalid(cfg, path, "00000000-0000-4000-8000-000000000def", hooks, live);
        r.mains = true;
        r.low = false;
        poll(invalid, 10);
        poll(invalid, 110);
        ck(invalid.health().reason == UpsReason::InvalidLatch &&
               !invalid.recover(all, 110, 110, [] { return true; }) && fs::exists(path),
           "corrupt identity cannot clear");
        fs::remove(path);
    }
    auto target = cleanup.p / "outside";
    std::ofstream(target) << bytes;
    fs::create_symlink(target, path);
    ck(media->inspect().state == LatchState::Invalid && !media->publish(bytes) &&
           !media->clear(bytes, [] { return true; }),
       "marker symlink never followed");
    fs::remove(path);
    StationDirectory privateDir(dir, true);
    auto owner = cleanup.p / "station-safety.owner";
    fs::create_symlink(target, owner);
    ck(privateDir.lock("station-safety.owner", true) < 0, "owner symlink refused");
    fs::remove(owner);
    std::ofstream(owner) << "";
    fs::permissions(owner, fs::perms::others_write, fs::perm_options::add);
    ck(privateDir.lock("station-safety.owner", true) < 0, "writable owner refused");
    fs::create_directory_symlink(cleanup.p, cleanup.p / "link");
    UpsLatchStore indirect((cleanup.p / "link" / "elsewhere").string(), "00000000-0000-4000-8000-000000000abc", live);
    ck(!indirect.publish(bytes), "parent symlink refused");
    std::cout << "UPS offline inputs, durable ordering, controlled recovery verified; >=30 min requires a "
                 "full-load discharge test\n";
}
