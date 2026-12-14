#include "station_sample_test_support.hpp"
#include "edge_gateway/agc_rt_bootstrap.hpp"
#include "edge_gateway/config_loader.hpp"
#include "edge_gateway/station_ccu_client_bridge.hpp"
#include "edge_gateway/station_ccu_egress_gate.hpp"
#include "edge_gateway/station_coord_dispatch_ingress.hpp"
#include "../src/station_ccu_ipc_internal.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <sys/utsname.h>
#include <thread>

// Only the test's separate object containing the CLI refers to this fixture. Production
// admission still requires the installed station witness and its initialization fence.
int stationP62Entry(int, char **);
namespace edge_gateway {
AppConfig stationP62FixtureAdmission(const char *name, const std::string &path, const std::string &device,
                                     std::string *bytes) {
    CHECK(std::string(name) == "AgcAvcController" && device.empty() && bytes);
    *bytes = ccu_ipc::readFile(path, false);
    return ConfigLoader::loadAppConfigFromText(*bytes, path);
}
} // namespace edge_gateway

namespace {
using namespace edge_gateway;
using namespace ccu_ipc;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using R = AgcRtResult;

void writeFile(const std::string &path, const std::string &data) {
    std::ofstream out(path, std::ios::binary);
    out << data;
    out.close();
    CHECK(out && !chmod(path.c_str(), 0600));
}

struct Site {
    std::string dir, gate, dispatch, board, key, grant;
    Site() {
        const auto base = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        dir = std::string(base ? base : "/var/tmp") + "/p62-XXXXXX";
        CHECK(mkdtemp(dir.data()));
        for (auto leaf : {"/gate", "/dispatch", "/private"})
            CHECK(!mkdir((dir + leaf).c_str(), 0700));
        gate = dir + "/gate/out";
        dispatch = dir + "/dispatch/in";
        board = dir + "/private/board";
        key = dir + "/dispatch-key";
        grant = dir + "/dispatch-grant";
        writeFile(dir + "/gate-key", randomBytes(32));
        writeFile(key, randomBytes(32));
        writeFile(dir + "/clock", "");
        writeFile(dir + "/gate-grant", R"({"stationId":"station","mappingEpoch":1})");
        writeFile(grant, R"({"stationId":"station","mappingEpoch":1,"allowedPeers":)" + peers() +
                         R"(,"clockEpochLedger":)" + quote(dir + "/clock") + "}");
    }
    ~Site() { fs::remove_all(dir); }
    std::string peers() const {
        return R"([{"peerId":"dispatch","uid":)" + std::to_string(geteuid()) +
               R"(,"gid":)" + std::to_string(getegid()) + "}]";
    }
    std::string app(bool qualified = false, int timeout = 1200) const {
        return std::string(R"({"nodeProfile":"coord","runtimeMode":"agc_avc","nodeDeployment":{
          "stationId":"station","nodeId":"node","manifestGeneration":1,"approvedUnits":["agc-avc@control.service"],
          "allowedConfigScopes":[],"allowedV2Routes":[],"allowV1Listener":false,"allowMqttPublisher":false,
          "approvalLedger":"/var/lib/gateway-station/witness.sqlite","lifecycleState":"starting"},
          "agcAvc":{"enabled":true,"shadowMode":false,"submitWrites":true,"cycleMs":20,"inputMaxAgeMs":1500,
          "stationLimits":{"ratedActivePowerKw":100,"ratedApparentPowerKva":120},
          "agc":{"enabled":true,"riseKwPerSec":10,"fallKwPerSec":10,"pccActivePower":{"pointCode":"f0"}},
          "avc":{"enabled":false,"pccReactivePower":{"pointCode":"f1"}},
          "interlocks":{"remoteEnable":{"pointCode":"f2"},"emergencyStop":{"pointCode":"f3"},
                        "fireAlarm":{"pointCode":"f4"}},
          "pcs":[{"machineCode":"pcs","meterCode":"unit","ratedActivePowerKw":50,"ratedApparentPowerKva":60,
          "riseKwPerSec":1000,"fallKwPerSec":1000,"points":{
          "online":{"pointCode":"f5"},"ready":{"pointCode":"f6"},"soc":{"pointCode":"f7"},
          "actualP":{"pointCode":"f8"},"actualQ":{"pointCode":"f9"},"chargeAllowed":{"pointCode":"f10"},
          "dischargeAllowed":{"pointCode":"f11"},"availableChargeKw":{"pointCode":"f12"},
          "availableDischargeKw":{"pointCode":"f13"},"dynamicReactiveLimitKvar":{"pointCode":"f14"}}}],
          "stationRt":{"sampleRing":"/gz_sas_p62","authenticatedNode":"node-a","logicalDevice":"inverter-a",
          "lockMemory":true,)") +
          (qualified ? R"("boardQualificationFile":)" + quote(board) + "," : "") +
          R"("ccuIpc":{"socketPath":)" + quote(gate) + R"(,"peerId":"client","term":1,"timeoutMs":)" +
          std::to_string(timeout) + R"(,"resource":{"physicalDeviceId":"pcs","controlDimension":"ActivePower"},
          "hmacKeyFile":)" + quote(dir + "/gate-key") + R"(,"commissioningFile":)" + quote(dir + "/gate-grant") +
          R"(},"dispatchIngress":{"socketPath":)" + quote(dispatch) + R"(,"hmacKeyFile":)" + quote(key) +
          R"(,"commissioningFile":)" + quote(grant) + R"(,"allowedPeers":)" + peers() + "}}}}";
    }
    int validate(const std::string &data) const {
        auto path = dir + "/app";
        writeFile(path, data);
        char name[] = "AgcAvcController", option[] = "--app-config", validate[] = "--validate";
        char *args[] = {name, option, path.data(), validate, nullptr};
        return stationP62Entry(4, args);
    }
    bool qualification(bool configured) const {
        const auto data = app(configured);
        const auto root = parseJson(data);
        const auto cfg = ConfigLoader::loadAppConfigFromText(data, dir + "/app").agcAvc;
        StationCoordCcuBridge bridge(root, "station", cfg); // startup constructor, no dispatch or ring reader
        StationCoordDispatchIngress inlet(field(field(root, "agcAvc"), "stationRt"), "station", bridge.mappingEpoch());
        return inlet.boardQualified();
    }
};

struct Probe final : RealtimeBootstrapOps {
    bool helper = true;
    bool initiallyNormal() override { return true; }
    bool prefault() override { return true; }
    bool lockAndProbe(RealtimeBootstrapReport &r) override {
        r.lockAcquired = true;
        r.rssKb = r.vmKb = r.lockedKb = 4;
        r.limitBytes = 4096;
        r.warmupPcs = agcMaxPcs;
        return true;
    }
    void configureAndReadback(RealtimeBootstrapReport &r) override {
        r.schedVerified = r.affinityVerified = r.protectedOnline = true;
    }
    bool helpersNormal() override { return helper; }
    bool helpersIsolated() override { return true; }
    bool restoreControl() override { return true; }
    bool unlockAndVerify() noexcept override { return true; }
};

void boardCases() {
    Site site;
    Probe ops;
    CHECK(site.validate(site.app()) == 0 && !site.qualification(false));
    CHECK(!RealtimeThreadBootstrap::verify(ops, true, site.qualification(false)).writeEligible);
    const auto configured = site.app(true);
    auto reject = [&] {
        CHECK(site.validate(configured) != 0);
        try { (void)site.qualification(true); }
        catch (const std::exception &) { return; }
        throw std::runtime_error("invalid qualification accepted");
    };
    reject(); // explicitly configured, absent file
    utsname host{};
    CHECK(!uname(&host));
    auto sign = [&](const std::string &station, const std::string &machine, const std::string &kernel,
                    const std::string &jitter) {
        // Independent field ordering, with no whitespace or trailing newline.
        const auto body = R"({"kernelRelease":)" + quote(kernel) + R"(,"machine":)" + quote(machine) +
                          R"(,"maxJitterUs":)" + jitter + R"(,"stationId":)" + quote(station) + "}";
        return R"({"hmacSha256":)" + quote(mac(readFile(site.key, true), body)) + "," + body.substr(1);
    };
    const auto good = sign("station", host.machine, host.release, "5000");
    writeFile(site.board, good);
    if (geteuid() != 0) {
        reject();
        std::cout << "Non-root ownership denied. Run as root for positive board qualification cases.\n";
        return;
    }
    CHECK(site.validate(configured) == 0 && site.qualification(true));
    CHECK(!fs::exists(site.dispatch) && !fs::exists(site.gate) && !fs::file_size(site.dir + "/clock"));
    for (auto name : {"ccuIpc", "dispatchIngress", "submitWrites"}) {
        auto missing = configured;
        missing.replace(missing.find(quote(name)), quote(name).size(), quote("absent"));
        CHECK(site.validate(missing) != 0);
    }
    auto shadow = configured;
    shadow.replace(shadow.find("false", shadow.find("shadowMode")), 5, "true");
    CHECK(site.validate(shadow) != 0);
    CHECK(RealtimeThreadBootstrap::verify(ops, true, site.qualification(true)).writeEligible);
    CHECK(!RealtimeThreadBootstrap::verify(ops, false, site.qualification(true)).writeEligible);
    ops.helper = false;
    CHECK(!RealtimeThreadBootstrap::verify(ops, true, site.qualification(true)).writeEligible);
    auto bad = [&](const std::string &bytes) {
        writeFile(site.board, bytes);
        reject();
    };
    bad(sign("different", host.machine, host.release, "5000"));
    bad(sign("station", "different", host.release, "5000"));
    bad(sign("station", host.machine, "different", "5000"));
    for (auto jitter : {"0", "-1", "5001", "1.5", "1.0", "true", "\"5000\""})
        bad(sign("station", host.machine, host.release, jitter));
    auto altered = good;
    altered.replace(altered.find("\"maxJitterUs\":5000") + std::strlen("\"maxJitterUs\":"), 4, "4999");
    bad(altered);
    altered = good;
    auto &last = altered.at(std::strlen("{\"hmacSha256\":\"") + 63);
    last = last == 'a' ? 'b' : 'a';
    bad(altered);
    bad(good + "\n");
    bad("{\"extra\":1," + good.substr(1));
    bad(good.substr(0, good.size() - 1) + ",\"stationId\":\"station\"}");
    writeFile(site.board, good);
    CHECK(!chmod(site.board.c_str(), 0640));
    reject();
    CHECK(!chmod(site.board.c_str(), 0600));
    CHECK(!chmod((site.dir + "/private").c_str(), 01777));
    reject();
    CHECK(!chmod((site.dir + "/private").c_str(), 0700));
    const auto alias = site.dir + "/alias";
    fs::create_hard_link(site.board, alias);
    reject();
    fs::remove(site.board);
    fs::create_symlink(alias, site.board);
    reject();
    fs::remove(site.board);
    fs::rename(alias, site.board);
    CHECK(site.validate(configured) == 0);
    writeFile(site.key, randomBytes(32));
    reject();
    std::cout << "PASS signed board profile, validation, ownership, integrity and RT probes\n";
}

// Advance the Gate's monotonic clock at the durable MaybeSent witness, before physical handoff.
struct TimedAnchor final : IMonotonicAnchor {
    std::shared_ptr<IMonotonicAnchor> inner = makeMemoryCcuAnchorForTesting();
    std::int64_t now = 0, cost = 0;
    std::optional<CcuWatermark> read() override { return inner->read(); }
    bool advance(const std::optional<CcuWatermark> &old, const CcuWatermark &next) override {
        if (!inner->advance(old, next)) return false;
        now += cost;
        cost = 0;
        return true;
    }
};
struct CountingAdapter final : IPhysicalWriteAdapter {
    unsigned calls = 0;
    bool controlledCancellation() const override { return true; }
    bool hiddenQueueOrRetry() const override { return false; }
    void dispatch(const PhysicalAttempt &) override { ++calls; }
    CcuDrainReport cancelUndeliveredAndJoin() override { return {true, {}, {}, {}}; }
    bool verifyTerminalAndDrain(const PhysicalAttempt &a, const ReconciliationEvidence &e) override {
        return a.txId == e.txId && a.attemptNo == e.attemptNo && e.proof == "receipt";
    }
    bool verifyClosedLoop(CcuId, bool abort, const std::string &proof) override {
        return !abort && proof == "stable";
    }
};
void realGateHandoff(std::int64_t wireDeadline, std::int64_t originalDeadline, std::int64_t cost) {
    Site site;
    auto anchor = std::make_shared<TimedAnchor>();
    anchor->now = originalDeadline - 10;
    auto adapter = std::make_shared<CountingAdapter>();
    const CcuAuthority lease{1, 1, 1, 1, "CCU", randomBytes(32), std::string(64, 'a'), originalDeadline + 2000};
    StationPermitClient clock(1, [&] { return anchor->now; });
    CcuChecks checks{[&] { return anchor->now; }, [&](const CcuAuthority &) {
        CcuPermit p{};
        p.exclusiveLease = lease;
        p.fencingEffective = p.protectionAllows = true;
        p.safety.network.allowNewCommands = p.safety.ups.allowNewDispatch = true;
        p.safety.network.dataStale = false;
        p.safetyUntilMonoMs = lease.leaseUntilMonoMs;
        p.clock = clock.acquire(1, 0, [](const auto &req) { return StationPermitReply{req, 1000}; });
        return p;
    }, [](const auto &, const auto &) { return true; }};
    PhysicalResourceKey pcs{"station", "pcs", ControlDimension::ActivePower};
    ConflictGraph graph(1, lease.mappingDigest);
    graph.add(pcs);
    StationCcuEgressGate gate(site.dir + "/private", "station", graph, checks, anchor, true);
    CHECK(gate.healthy() && gate.registerAdapter(adapter) && gate.open(lease));
    CcuIntent intent{"client", "coord-7-1", "coord", {pcs, 0.2, 0}, {}, wireDeadline};
    const auto selection = gate.select(lease, intent, 1000);
    CHECK(selection);
    const auto tx = gate.execute(selection, lease, intent);
    CHECK(tx);
    anchor->cost = cost;
    const auto sent = gate.dispatch(tx, lease, "command");
    if (cost >= 10) {
        CHECK(!sent && !adapter->calls && anchor->now == originalDeadline - 10 + cost);
        const auto row = gate.query(tx);
        CHECK(row && row->state == "ProvenNotSent" && row->reason == "command-deadline-before-handoff");
    } else {
        CHECK(sent && adapter->calls == 1);
        anchor->now += 150;
        const auto row = gate.query(tx);
        CHECK(row && row->state == "MaybeSent");
        CHECK(gate.reconcile(tx, {EvidenceKind::MatchedTerminalReceipt, tx, 1, TerminalResult::Executed,
                                  "command", "receipt"}));
        CHECK(gate.finish(tx, false, "stable") && adapter->calls == 1);
    }
}

enum class Case {
    Slow, Expire, Revoke, Timeout, Nonterminal, LateFinal, RevokeDuring, Fault, LateSubmit,
    BadReason, LeaseDeadline, CommandDeadline, ClockFault, SampleLimit, Paused, InterlockAtAck,
    PausedWithFault, WitnessGap
};

struct Gate {
    const Case scenario;
    std::atomic<bool> stop{false};
    std::atomic<unsigned> submits{0}, queries{0}, reconciles{0}, finishes{0};
    std::atomic<std::int64_t> accepted{0}, sentDeadline{0};
    std::future<void> worker;
    bool reconciled = false, finished = false;
    std::function<void()> revoke;

    Gate(const Site &site, Case c, std::function<void()> withdraw) : scenario(c), revoke(std::move(withdraw)) {
        std::promise<void> started;
        auto ready = started.get_future();
        worker = std::async(std::launch::async, [this, &site, signal = std::move(started)]() mutable {
            volatile std::sig_atomic_t done = 0;
            bool running = false;
            try {
                serve(site.gate, {{"client", {geteuid(), getegid()}}}, readFile(site.dir + "/gate-key", true),
                      [this](const auto &, const auto &op, const auto &body) { return handle(op, body); },
                      false, done, [&] {
                          if (!running) {
                              signal.set_value();
                              running = true;
                          }
                          if (stop.load()) done = 1;
                      });
            } catch (...) {
                if (!running) signal.set_exception(std::current_exception());
                throw;
            }
        });
        ready.get();
    }
    ~Gate() {
        stop.store(true);
        if (worker.valid()) worker.wait();
    }
    CcuIpcReply handle(const std::string &op, const JsonValue &body) {
        const auto ok = [](const std::string &s) { return CcuIpcReply{true, {}, s}; };
        if (op == "health")
            return ok(R"({"stationId":"station","mappingEpoch":1,"adapterMode":"mpstControlled"})");
        if (op == "open") return ok("{}");
        if (op == "select") {
            sentDeadline.store(integer(field(body, "intent"), "deadlineMonoMs"));
            if (scenario == Case::Expire) std::this_thread::sleep_for(110ms);
            if (scenario == Case::Revoke) revoke();
            return ok(R"({"selectId":"1"})");
        }
        if (op == "submit") {
            ++submits;
            accepted.store(stationMonotonicMs());
            CHECK(integer(field(body, "intent"), "deadlineMonoMs") == sentDeadline.load());
            reconciled = finished = false;
            if (scenario == Case::LateSubmit) std::this_thread::sleep_for(110ms);
            return ok(R"({"txId":)" + quote(std::to_string(submits.load())) + "}");
        }
        CHECK(number(text(body, "txId")) == submits.load());
        if (op == "reconcile") {
            CHECK(text(body, "proof") == "receipt" && !reconciled);
            reconciled = true;
            ++reconciles;
            return ok("{}");
        }
        if (op == "finish") {
            CHECK(reconciled && !finished && text(body, "proof") == "stable");
            finished = true;
            ++finishes;
            return ok("{}");
        }
        CHECK(op == "query");
        ++queries;
        const auto elapsed = stationMonotonicMs() - accepted.load();
        const bool delayed = scenario == Case::Slow || scenario == Case::WitnessGap ||
                             scenario == Case::RevokeDuring || scenario == Case::Fault ||
                             scenario == Case::ClockFault || scenario == Case::LeaseDeadline ||
                             scenario == Case::CommandDeadline;
        const bool receipt = scenario != Case::Timeout && (!delayed || elapsed >= 150);
        if (scenario == Case::LateFinal && finished) std::this_thread::sleep_for(350ms);
        const auto state = finished && scenario != Case::Nonterminal ? "Completed" : "Pending";
        return ok(maintenance_v2::Writer().beginObject()
                  .field("txId", std::to_string(submits.load())).field("term", "1").field("attemptNo", "1")
                  .field("deviceCommandSeq", "command").field("state", state)
                  .field("reason", scenario == Case::BadReason ? "unconfirmed" : "pcc-stable")
                  .field("receipt", receipt ? "receipt" : "").field("stable", reconciled ? "stable" : "")
                  .endObject().text());
    }
};

// Production workers poll the two evidence sources independently. A heartbeat never
// renews the measurement or an already issued local command ticket.
struct FiniteWitness final : StationTimeCollector {
    std::atomic<std::int64_t> cutoff{INT64_MAX};
    std::atomic<unsigned> samples{0};
    std::mutex mutex;
    std::map<std::thread::id, unsigned> beats;
    std::thread::id sampler;
    StationEventWatermark events() override {
        std::lock_guard<std::mutex> lock(mutex);
        ++beats[std::this_thread::get_id()];
        const auto now = stationMonotonicMs();
        const auto end = std::min(now + 80, cutoff.load());
        return {now < end, 4, 10, 0, 0, end};
    }
    StationTimeObservation sample() override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            sampler = std::this_thread::get_id();
        }
        if (++samples == 2) std::this_thread::sleep_for(120ms); // longer than one witness lease
        auto o = station_test::normal(stationMonotonicMs());
        o.eventProofUntil = events().proofUntil;
        return o;
    }
    bool independentHeartbeats() {
        std::lock_guard<std::mutex> lock(mutex);
        // The IPC server also reads events on its 25 ms tick. It cannot stand in for clockWorker.
        return std::count_if(beats.begin(), beats.end(), [&](const auto &entry) {
            return entry.first != sampler && entry.second >= 2 * samples.load();
        }) >= 2;
    }
};

struct AckIngress final : AgcDispatchIngress {
    StationCoordDispatchIngress &inlet;
    std::function<void()> onCheck;
    explicit AckIngress(StationCoordDispatchIngress &i) : inlet(i) {}
    AgcRtCommand command() override { return inlet.command(); }
    ClockUsagePermit permit() override { return inlet.permit(); }
    bool authorized(const AgcRtCommand &c) override { return inlet.authorized(c); }
    bool settlementCurrent(const AgcRtCommand &c) override {
        const auto live = inlet.settlementCurrent(c);
        if (onCheck) onCheck();
        return live;
    }
};
struct AckPause final : AgcRtOutlet {
    StationCoordCcuBridge &outlet;
    std::function<void(const Receipt &)> after;
    explicit AckPause(StationCoordCcuBridge &o) : outlet(o) {}
    bool accept(const AgcSubmission &tx, const AgcAvcRealtimeEngine &e) override { return outlet.accept(tx, e); }
    Receipt deliver(const AgcSubmission &tx, const AgcAvcRealtimeEngine &e) override {
        const auto receipt = outlet.deliver(tx, e);
        if (receipt.state == Receipt::Confirmed && after) after(receipt);
        return receipt;
    }
};

void control(Case scenario) {
    Site site;
    const bool paused = scenario == Case::Paused || scenario == Case::PausedWithFault;
    const bool finite = scenario == Case::Slow || scenario == Case::WitnessGap;
    const int timeout = scenario == Case::Timeout || scenario == Case::LateFinal || paused ? 220 : 1200;
    const auto data = site.app(false, timeout);
    const auto root = parseJson(data);
    const auto cfg = ConfigLoader::loadAppConfigFromText(data, site.dir + "/app").agcAvc;
    const auto &rt = field(field(root, "agcAvc"), "stationRt");
    std::shared_ptr<StationClockGuard> guard;
    std::unique_ptr<FiniteWitness> source;
    if (finite) {
        source = std::make_unique<FiniteWitness>();
    } else {
        guard = std::make_shared<StationClockGuard>(7);
        auto past = stationMonotonicMs() - 11;
        station_test::recover(*guard, past);
    }
    auto *witness = source.get();
    StationCoordCcuBridge outlet(root, "station", cfg);
    StationCoordDispatchIngress inlet(rt, "station", outlet.mappingEpoch(), guard, std::move(source));
    inlet.start();
    if (finite) {
        guard = inlet.clockGuard();
        const auto limit = stationMonotonicMs() + 3500;
        while (guard->snapshot().state != StationTimeState::Normal) {
            CHECK(stationMonotonicMs() < limit);
            std::this_thread::sleep_for(5ms);
        }
        CHECK(witness->samples >= 10 && witness->independentHeartbeats());
    }
    StationCoordDispatchClient client(site.dispatch, "dispatch", site.key);
    std::atomic<bool> revoked{false};
    Gate gate(site, scenario, [&] { revoked.store(client.revoke(7).ok); });
    station_test::Ledger ledger;
    StationAtomicSampleRing ring(64, station_test::source(), ledger.path);
    const auto epoch = guard->snapshot().clockEpoch;
    const auto src = ring.beginSnapshot(1, epoch);
    auto publish = [&](unsigned k, unsigned seq, double value) {
        auto sample = station_test::sample(src, seq, epoch);
        std::strcpy(sample.pointCode, ("f" + std::to_string(k)).c_str());
        sample.mappingEpoch = 1;
        sample.value = value;
        sample.maxAgeMs = scenario == Case::SampleLimit ? 60 : 1500;
        sample.receivedMonotonicMs = stationMonotonicMs();
        CHECK(ring.publish(sample) == StationRingResult::Ok);
    };
    const double values[] = {0, 0, 1, 0, 0, 1, 1, 50, 0, 0, 1, 1, 50, 50, 60};
    for (unsigned k = 0; k < 15; ++k) publish(k, k + 1, values[k]);
    AgcSystemClock clock;
    AckIngress authorization(inlet);
    AgcRingAdapter bus(ring, guard, authorization, cfg, clock, 0, 0);
    bus.bindMapping(1);
    AgcAvcRealtimeEngine engine(cfg, bus, clock);
    engine.bootstrapComplete(true); // isolated IPC fixture, never qualifies the host
    std::int64_t shortDeadline = 0;
    auto queue = [&](unsigned trace) {
        const auto now = stationMonotonicMs();
        StationCoordDispatch d{25, 0, trace, "dispatch", now + 3000, 7, now + 2400};
        shortDeadline = now + 130;
        if (scenario == Case::CommandDeadline) d.deadlineMonoMs = shortDeadline;
        if (scenario == Case::LeaseDeadline) d.permitUntilMonoMs = shortDeadline;
        CHECK(client.dispatch(d).ok);
        const auto until = inlet.permit().deadline();
        CHECK(until && until <= stationMonotonicMs() + 80);
        engine.adapt();
        CHECK(engine.cycle(clock.now()) == R::Queued);
        return until;
    };
    const auto until = queue(1);
    AgcSubmission first;
    AckPause ack(outlet);
    bool crossedTimeout = false, inserted = false;
    auto interlock = [&] {
        if (inserted) return;
        publish(3, 16, 1);
        publish(3, 17, 0);
        inserted = true; // intentionally leave both records unread through the ACK
    };
    ack.after = [&](const AgcRtOutlet::Receipt &receipt) {
        if (scenario == Case::InterlockAtAck) authorization.onCheck = interlock;
        if (!paused) return;
        if (scenario == Case::PausedWithFault) interlock();
        if (receipt.settleDeadlineMs <= 0 || receipt.settleDeadlineMs > gate.accepted.load() + timeout) return;
        while (stationMonotonicMs() <= receipt.settleDeadlineMs) std::this_thread::sleep_for(1ms);
        crossedTimeout = clock.now() < std::min(first.snapshot.command.deadline, first.snapshot.command.leaseUntil);
    };
    auto pending = std::async(std::launch::async, [&] { return engine.submitOne(&ack, &first); });
    if (finite || scenario == Case::RevokeDuring || scenario == Case::Fault ||
        scenario == Case::ClockFault) {
        while (!gate.queries.load() && pending.wait_for(1ms) != std::future_status::ready)
            CHECK(stationMonotonicMs() < until + 500);
        CHECK(gate.queries.load() && gate.accepted.load() < until);
        if (scenario == Case::WitnessGap) witness->cutoff.store(stationMonotonicMs() + 80);
        while (stationMonotonicMs() <= until) std::this_thread::sleep_for(1ms);
        CHECK(!inlet.command().trace && !inlet.permit().serial());
        // Both production loops keep polling during settle, including the naturally empty inlet.
        if (scenario != Case::WitnessGap) {
            CHECK(engine.cycle(clock.now()) == R::Idle);
            engine.adapt();
            CHECK(engine.cycle(clock.now()) == R::Idle && !engine.counters.barriers);
        }
        if (scenario == Case::ClockFault) guard->notifyEvent(4, 11, 1, 0);
        if (scenario == Case::RevokeDuring) CHECK(client.revoke(7).ok); // no adapter poll before ACK
        if (scenario == Case::Fault) {
            publish(3, 16, 1);
            publish(3, 17, 0);
            engine.adapt();
            CHECK(engine.counters.faultEpoch && engine.counters.barriers);
        }
    }
    const auto result = pending.get();
    CHECK(!engine.ticketLive(first));
    if (scenario == Case::Expire || scenario == Case::Revoke) {
        CHECK(gate.sentDeadline.load() && !gate.submits && !gate.queries && result == R::Revoked);
        CHECK(scenario != Case::Revoke || revoked.load());
        CHECK(!engine.counters.submissions && engine.submitOne(&outlet) == R::Idle);
    } else if (scenario == Case::SampleLimit) {
        const auto sampleDeadline = first.snapshot.sampleUntil / 1000000;
        CHECK(result == R::Submitted && sampleDeadline < until && gate.sentDeadline.load() == sampleDeadline);
        realGateHandoff(gate.sentDeadline.load(), sampleDeadline, 10); // exact boundary
    } else if (scenario == Case::Slow) {
        CHECK(result == R::Submitted && stationMonotonicMs() - gate.accepted.load() >= 150);
        CHECK(gate.sentDeadline.load() == until && until < gate.accepted.load() + timeout);
        CHECK(guard->snapshot().state == StationTimeState::Normal && guard->snapshot().clockEpoch == epoch);
        const auto wireDeadline = gate.sentDeadline.load();
        CHECK(gate.submits == 1 && gate.reconciles == 1 && gate.finishes == 1);
        CHECK(!engine.counters.barriers && engine.counters.submissions == 1);
        queue(2);
        AgcSubmission second;
        CHECK(engine.submitOne(&outlet, &second) == R::Submitted && second.confirmedGen == first.transaction);
        CHECK(std::abs(first.outputs[0].p - 0.2) < 1e-8 && std::abs(second.outputs[0].p - 0.4) < 1e-8);
        CHECK(gate.submits == 2 && gate.reconciles == 2 && gate.finishes == 2);
        realGateHandoff(wireDeadline, until, 30); // from t=70 to t=100 for an 80 ms ticket
        realGateHandoff(wireDeadline, until, 0);  // timely write, readback 150 ms later
    } else {
        CHECK(result == R::Unknown && engine.cycle(clock.now()) == R::Frozen);
        CHECK(!engine.counters.submissions && engine.counters.drainThrough == first.transaction);
        CHECK(engine.confirmedGeneration() == first.confirmedGen);
        CHECK(engine.submitOne(&outlet) == R::Idle && gate.submits == 1);
        if (paused) CHECK(crossedTimeout && gate.finishes == 1);
        if (scenario == Case::InterlockAtAck || scenario == Case::PausedWithFault) {
            CHECK(inserted && !engine.counters.faultEpoch && gate.finishes == 1);
            engine.adapt();
            CHECK(engine.counters.faultEpoch && engine.confirmedGeneration() == first.confirmedGen);
        }
        if (scenario == Case::WitnessGap) {
            CHECK(stationMonotonicMs() >= witness->cutoff.load() && !guard->localFenceOpen(epoch, stationMonotonicMs()));
            CHECK(guard->snapshot().state == StationTimeState::Desync && !gate.reconciles && !gate.finishes);
        }
        if (scenario == Case::Timeout) CHECK(gate.queries > 1 && !gate.reconciles);
        if (scenario == Case::LeaseDeadline || scenario == Case::CommandDeadline) {
            CHECK(gate.sentDeadline.load() == until && until < shortDeadline && gate.queries && !gate.reconciles);
            CHECK(stationMonotonicMs() >= shortDeadline);
        }
        if (scenario == Case::BadReason) CHECK(gate.finishes == 1);
        if (scenario == Case::LateSubmit) CHECK(!gate.queries);
        if (scenario == Case::Nonterminal || scenario == Case::LateFinal) CHECK(gate.finishes == 1);
    }
    gate.stop.store(true);
    gate.worker.get();
}
} // namespace

int main() {
    try {
        umask(0077);
        boardCases();
        for (auto test : {Case::Expire, Case::Revoke, Case::Slow, Case::Timeout, Case::Nonterminal,
                          Case::LateFinal, Case::RevokeDuring, Case::Fault, Case::LateSubmit, Case::BadReason,
                          Case::LeaseDeadline, Case::CommandDeadline, Case::ClockFault, Case::SampleLimit,
                          Case::Paused, Case::InterlockAtAck, Case::PausedWithFault, Case::WitnessGap})
            control(test);
        std::cout << "PASS 80 ms submit guard, 150 ms readback, confirmed ramp, barriers and unknown freeze\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
