#include "edge_gateway/station_scada_ha.hpp"
#include "../src/station_telemetry_db.hpp"
#include "station_sample_test_support.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>

namespace fs = std::filesystem;
namespace transport = edge_gateway::telemetry;
namespace wire = transport::detail;
using namespace edge_gateway::scada;
namespace {
// Public verification vectors only. The signing key is not part of the test or package.
constexpr auto publicHex = "6cfc646041d2dea69daf02c14fbfe1222687ffce750537f6e338777534de7761";
const SignedPackage approved{{{"mapping", "1:20"}, {"screen", "2:30"}},
    "af544039a808cd92ef1b8cc28059457b94de62c3c43b4a7b2fcfbc68c4f593e2"
    "1dc6b3075730829309f1dc91a02dda78dc4e490acb148c32593756c6001fa206"};
const SignedPackage other{{{"mapping", "1:21"}, {"screen", "2:31"}},
    "cb34d71005e7c7796cafb4622b18340c4d1d10d751f8d8d3b716fdca0889a2f8"
    "9d5bb523bc63d07f2cf1b0b11cb0178d35d4cbd982c0b26139a330f57431ff08"};
const Term first{"alpha", 1}, second{"beta", 2}, third{"alpha", 3};
constexpr transport::Source source{7, 8, transport::Stream::Alarm};
constexpr Key one{source, 1, 1}, two{source, 1, 2};
Number now() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
Change event(Action a, Number n) { return {a, n, {}, {}}; }
Change batch(Action a, Key k) { return {a, 0, k, {}}; }
Replica replica(const Term &t, const View &v) {
    auto floor = std::max(v.protectedLsn, v.takeoverWalFloorLsn);
    return {t.node, "S1", v.timeline, floor, floor, {}, true, true, true,
            false, false, false};
}
Authority active(Term t) { return {t, t, {}, {}, true, false, false}; }
struct Temp {
    std::string dir = (fs::temp_directory_path() / "scada-ha-XXXXXX").string();
    Temp() {
        CHECK(mkdtemp(dir.data()));
        CHECK(fs::create_directory(dir + "/alpha") && fs::create_directory(dir + "/beta"));
    }
    ~Temp() { fs::remove_all(dir); }
};
struct Site : Temp {
    Authority authority = active(first);
    Witness witness = [this] { return authority; };
    Number tick = 0;
    transport::Clock clock = [this] { return tick; };
    transport::KeyRing keys{{100, 20, 150, 140}, [](Number) { return transport::Secret{}; }};
    transport::Receiver receiver{dir + "/zone3", keys, clock};
    PackageStore a{dir + "/alpha", publicHex}, b{dir + "/beta", publicHex};
    std::string digest, path = dir + "/db";
    Protection protection{dir + "/protected", "station-a"};
    StationScadaHa old{path, first.node, a, witness, keys, clock, protection};
    std::unique_ptr<StationScadaHa> next;
    Number lsn = 100;
    std::vector<Bytes> deliveries;
    LeasedOutlet adapter{witness, [this](const Bytes &frame) {
        deliveries.push_back(frame); // one-way: receipt never travels back into the sender
        return true;
    }};
    Wal wal(Term t = first) {
        auto peer = t.node == first.node ? second.node : first.node;
        ++lsn;
        return {t, peer, peer, "on", lsn, lsn, lsn, lsn, true, true, true, true, false};
    }
    Change claim(Key key, Number value = 9) {
        return {Action::Claim, 0, key, wire::encode({key, 1, 8, 0, false}, {{42, value, 100, 0}}, keys, 1)};
    }
    explicit Site(bool minimal = false) {
        keys.provision({source, transport::Direction::ZoneIIToIII, 1, 1, 1, 99, 0, std::nullopt, false});
        digest = a.install(approved);
        CHECK(digest == "a6afe44bbd2f02d9655b700620da0cf1f1bbd4ce573a37d524af69a2eab2dba9");
        CHECK(b.install(approved) == digest);
        old.commission(first, second.node, "S1", minimal ? 7 : 1);
        if (minimal) {
            lsn = 90;
            CHECK(old.commit(first, event(Action::Activate, 101), wal()) == Result::Confirmed);
            return;
        }
        CHECK(old.announce(first, {old.view().restoredDigest, true, true}));
        for (auto c : {event(Action::Activate, 10), event(Action::Acknowledge, 10), event(Action::Activate, 11),
                       event(Action::Activate, 12), event(Action::Audit, 10), event(Action::Deduplicate, 10), claim(one)})
            CHECK(old.commit(first, c, wal()) == Result::Confirmed);
        CHECK(old.handOff(first, one, wal(), adapter));
        CHECK(receiver.receive(deliveries.at(0)) == transport::Receipt::Accepted);
        CHECK(old.commit(first, batch(Action::Submit, one), wal()) == Result::Confirmed);
        CHECK(old.commit(first, batch(Action::Advance, one), wal()) == Result::Confirmed);
        CHECK(old.commit(first, claim(two), wal()) == Result::Confirmed);
        CHECK(old.commit(first, claim(two, 99), wal()) == Result::Rejected);
        CHECK(old.commit(first, batch(Action::Advance, two), wal()) == Result::Rejected);
        CHECK(old.view().vip && old.view().writing && old.view().sending);
    }
    Promotion isolate(const View &v, const Term &target) {
        authority = {{}, {}, v.registered, target, true, true, true};
        return {v.registered, replica(target, v), v.protectedLsn, v.timeline + 1, digest};
    }
    void deny(StationScadaHa &db, const Promotion &p, const std::string &why) {
        CHECK(db.promote(p) == why);
        auto v = db.view();
        CHECK(v.registered == p.previous && !v.writing && !v.sending && !v.vip);
    }
    void retired(StationScadaHa &db) {
        auto n = deliveries.size();
        auto before = db.view();
        for (auto c : {event(Action::Acknowledge, 11), claim({source, 1, 3}), batch(Action::Submit, two),
                       batch(Action::Advance, two)})
            CHECK(db.commit(first, c, wal()) == Result::Rejected);
        CHECK(!db.handOff(first, two, wal(), adapter));
        CHECK(!db.announce(first, {before.restoredDigest, true, true}));
        CHECK(n == deliveries.size() && db.view().protectedLsn == before.protectedLsn);
    }
};
struct Frozen : Site {
    const std::string copy = dir + "/frozen";
    Frozen() : Site(true) {}
    void freeze() { CHECK(fs::copy_file(path, copy)); }
    StationScadaHa &open() {
        next.reset();
        next = std::make_unique<StationScadaHa>(copy, second.node, b, witness, keys, clock, protection);
        return *next;
    }
    StationScadaHa &takeOver() {
        const auto before = old.view();
        auto &db = open();
        CHECK(db.promote(isolate(before, second)).empty());
        authority = active(second);
        CHECK(db.announce(second, {before.restoredDigest, true, true}));
        CHECK(db.rejoin(second, replica(first, db.view()), true));
        return db;
    }
};
void disconnected(bool pendingFrame) {
    Frozen s;
    const auto a = s.claim(one), b = s.claim(one, 777), ack = event(Action::Acknowledge, 101);
    const auto head = pendingFrame ? a : ack;
    if (!pendingFrame) {
        CHECK(s.old.commit(first, a, s.wal()) == Result::Confirmed);
        CHECK(s.old.handOff(first, one, s.wal(), s.adapter));
        CHECK(s.old.commit(first, batch(Action::Submit, one), s.wal()) == Result::Confirmed);
    }
    s.freeze(); // No local changes after this point can possibly reach the replica.
    auto down = s.wal();
    down.connected = false;
    CHECK(s.old.commit(first, head, down) == Result::Unconfirmed);
    CHECK(s.old.commit(first, b, s.wal()) == Result::Rejected);
    auto &db = s.takeOver();
    CHECK(db.view().vip && !db.view().sending && db.view().pending == 1);
    CHECK(db.lookup(head) == Result::Unconfirmed && db.lookup(b) == Result::Rejected);
    const auto advance = batch(Action::Advance, one);
    CHECK(db.commit(second, advance, s.wal(second)) == Result::Rejected && db.cursor(one).watermark == 0);
    CHECK(db.commit(second, event(Action::Audit, 101), s.wal(second)) == Result::Rejected);
    CHECK(db.commit(second, b, s.wal(second)) == Result::Rejected);
    CHECK(!db.handOff(second, one, s.wal(second), s.adapter));
    s.tick = 20;
    auto &again = s.open();
    CHECK(again.lookup(head) == Result::Unconfirmed && again.commit(second, head, s.wal(second)) == Result::Confirmed);
    CHECK(again.view().pending == 0 && again.lookup(head) == Result::Confirmed);
    if (pendingFrame) {
        CHECK(again.cursor(one).createdMonoMs == 0 && again.cursor(one).replayDeadlineMs == 100);
        CHECK(again.handOff(second, one, s.wal(second), s.adapter));
        CHECK(s.deliveries.size() == 1 && s.deliveries.front() == a.frame);
        CHECK(s.receiver.receive(s.deliveries.front()) == transport::Receipt::Accepted);
        CHECK(again.commit(second, batch(Action::Submit, one), s.wal(second)) == Result::Confirmed);
    } else {
        CHECK(again.view().acknowledgements == std::vector<Number>{101});
    }
    CHECK(again.commit(second, advance, s.wal(second)) == Result::Confirmed && again.cursor(one).watermark == 1);
}
void pendingSubmit() {
    Frozen s;
    CHECK(s.old.commit(first, s.claim(one), s.wal()) == Result::Confirmed);
    LeasedOutlet freezeAtDevice{s.witness, [&](const Bytes &frame) {
        s.freeze(); // The confirmed attempt is synced; the local hand-off bit is not.
        s.deliveries.push_back(frame);
        return true;
    }};
    CHECK(s.old.handOff(first, one, s.wal(), freezeAtDevice));
    auto down = s.wal();
    down.connected = false;
    const auto submit = batch(Action::Submit, one);
    CHECK(s.old.commit(first, submit, down) == Result::Unconfirmed);
    auto &db = s.takeOver();
    CHECK(!db.handOff(second, one, s.wal(second), s.adapter) && s.deliveries.size() == 1);
    CHECK(db.commit(second, submit, s.wal(second)) == Result::Confirmed);
    CHECK(db.cursor(one).submitted && db.cursor(one).attempts == 1);
}
void lineage() {
    Frozen s;
    s.freeze();
    auto p = s.isolate(s.old.view(), second);
    CHECK(p.protectedLsn == 91);
    p.candidate.history = {{7, 8, 170}};
    p.candidate.timeline = 8;
    p.candidate.flush = p.candidate.replay = 180;
    p.newTimeline = 9;
    CHECK(s.open().promote(p).empty());
    s.authority = active(second);
    auto &db = s.open();
    auto v = db.view();
    CHECK(v.protectedLsn == 91 && v.timeline == 9 && v.takeoverWalFloorLsn == 180);
    auto r = replica(first, v);
    r.flush = r.replay = 91;
    CHECK(!db.rejoin(second, r, true));
    r.flush = 180;
    r.replay = 179;
    CHECK(!db.rejoin(second, r, true));
    r.replay = 180;
    CHECK(db.rejoin(second, r, true));
    auto ack = event(Action::Acknowledge, 101);
    CHECK(db.commit(second, ack, s.wal(second)) == Result::Rejected);
    s.lsn = 179;
    CHECK(db.commit(second, ack, s.wal(second)) == Result::Rejected && db.view().protectedLsn == 91);
    CHECK(db.commit(second, ack, s.wal(second)) == Result::Confirmed && db.view().protectedLsn == 181);
    CHECK(db.commit(second, event(Action::Audit, 101), s.wal(second)) == Result::Confirmed);
}
void foreignCluster() {
    Frozen s;
    auto before = s.old.view();
    for (int i = 0; i < 4; ++i) {
        const auto path = s.dir + "/foreign" + std::to_string(i);
        Protection otherStore{path + ".anchor", i == 3 ? "station-b" : "station-a"};
        auto system = i == 0 || i == 1 ? "S2" : "S1";
        Number timeline = i == 0 || i == 2 ? 42 : 7;
        s.authority = active(first);
        StationScadaHa foreign(path, first.node, s.a, s.witness, s.keys, s.clock, otherStore);
        foreign.commission(first, second.node, system, timeline);
        s.lsn = 90;
        CHECK(foreign.commit(first, event(Action::Activate, 101), s.wal()) == Result::Confirmed);
        CHECK(foreign.view().restoredDigest == before.restoredDigest && foreign.view().protectedLsn == 91);
        StationScadaHa candidate(path, second.node, s.b, s.witness, s.keys, s.clock, s.protection);
        StationScadaHa impostor(path, first.node, s.a, s.witness, s.keys, s.clock, s.protection);
        CHECK(!impostor.announce(first, {before.restoredDigest, true, true}) && !impostor.view().vip);
        auto p = s.isolate(before, second);
        p.candidate.systemId = system;
        p.candidate.timeline = timeline;
        p.newTimeline = timeline + 1;
        s.deny(candidate, p, "protected-anchor-mismatch");
        s.authority = active(second);
        CHECK(!candidate.announce(second, {before.restoredDigest, true, true}) && !candidate.view().vip);
    }
}
void replayWindow(Number when, bool crossAtOutlet = false) {
    Frozen s;
    CHECK(s.old.commit(first, s.claim(one), s.wal()) == Result::Confirmed);
    CHECK(s.old.handOff(first, one, s.wal(), s.adapter));
    CHECK(s.receiver.receive(s.deliveries.front()) == transport::Receipt::Accepted);
    s.freeze();
    s.tick = when;
    s.takeOver();
    if (when == 100) {
        s.next.reset();
        auto child = fork();
        CHECK(child >= 0);
        if (!child) {
            auto &restored = s.open();
            _exit(restored.commit(second, s.claim(one), s.wal(second)) == Result::Confirmed &&
                  restored.cursor(one).replayDeadlineMs == 100 ? 0 : 1);
        }
        int status = 0;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    auto &db = s.open();
    CHECK(db.cursor(one).createdMonoMs == 0 && db.cursor(one).replayDeadlineMs == 100);
    CHECK(db.commit(second, s.claim(one), s.wal(second)) == Result::Confirmed);
    LeasedOutlet outlet{[&] {
        if (crossAtOutlet)
            s.tick = 100;
        return s.authority;
    }, [&](const Bytes &f) { s.deliveries.push_back(f); return true; }};
    bool expected = when < 100 && !crossAtOutlet;
    CHECK(db.handOff(second, one, s.wal(second), outlet) == expected);
    if (expected) {
        CHECK(s.deliveries.size() == 2 && s.deliveries.front() == s.deliveries.back());
        CHECK(s.receiver.receive(s.deliveries.back()) == transport::Receipt::Duplicate);
        CHECK(db.view().discarded.empty());
        s.tick = 100;
        CHECK(!db.handOff(second, one, s.wal(second), outlet));
    }
    auto &again = s.open();
    auto c = again.cursor(one);
    CHECK(c.discarded && !c.submitted && !c.watermark && c.replayDeadlineMs == 100);
    CHECK(!again.handOff(second, one, s.wal(second), outlet));
    CHECK(again.commit(second, batch(Action::Submit, one), s.wal(second)) == Result::Rejected);
    CHECK(again.commit(second, batch(Action::Advance, one), s.wal(second)) == Result::Rejected);
    auto id = wire::group(source, 1);
    wire::put(id, 1);
    CHECK(again.view().discarded == std::vector<Bytes>{id} && again.view().submitted.empty());
    CHECK(s.deliveries.size() == (expected ? 2u : 1u));
}
void verifyWal(Site &s) {
    const auto w = s.wal();
    auto refused = [&](Wal x) { return !syncRefusal(x, first, "beta", 1).empty(); };
    CHECK(!refused(w));
    for (auto names : {"", "*", "beta,gamma", "ANY 1 (beta,gamma)", "alpha"}) {
        auto bad = w;
        bad.synchronousStandbyNames = names;
        CHECK(refused(bad));
    }
    for (auto mode : {"local", "off", "remote_write"}) {
        auto bad = w;
        bad.synchronousCommit = mode;
        CHECK(refused(bad));
    }
    auto read = w;
    --read.replay;
    CHECK(!refused(read));
    read.immediateRead = true;
    CHECK(refused(read));
    read.synchronousCommit = "remote_apply";
    CHECK(refused(read));
    ++read.replay;
    CHECK(!refused(read));
    read.synchronousCommit = "on";
    CHECK(!refused(read));
    for (int fault = 0; fault < 8; ++fault) {
        auto bad = s.wal();
        switch (fault) {
        case 0: bad.connected = false; break;
        case 1: bad.walSpace = false; break;
        case 2: bad.flushKnown = false; break;
        case 3: --bad.localFlush; break;
        case 4: --bad.replicaFlush; --bad.replay; break;
        case 5: bad.flushSource = "gamma"; break;
        case 6: bad.fsync = false; break;
        case 7: bad.primary = second; break;
        }
        auto c = event(Action::Audit, 50 + fault);
        auto floor = s.old.view().protectedLsn;
        CHECK(s.old.commit(first, c, bad) == Result::Unconfirmed);
        CHECK(s.old.lookup(c) == Result::Unconfirmed && s.old.view().protectedLsn == floor);
        CHECK(s.old.commit(first, event(Action::Deduplicate, 99), s.wal()) == Result::Rejected);
        CHECK(s.old.view().pending == 1 && s.old.commit(first, c, s.wal()) == Result::Confirmed);
        CHECK(s.old.view().pending == 0 && s.old.lookup(c) == Result::Confirmed);
    }
    CHECK(telemetrySla(false, false, 11, 1, false).service == Service::Blocked);
    auto degraded = telemetrySla(false, true, 11, 5001, false);
    CHECK(degraded.service == Service::SingleCopy && degraded.watermark == 11 && degraded.gapOrOverdue);
    auto normal = telemetrySla(true, false, 12, 5000, false);
    CHECK(normal.service == Service::Async && !normal.gapOrOverdue);
    CHECK(telemetrySla(true, false, 12, 0, true).gapOrOverdue);
}
void lag(Site &s, const Promotion &p) {
    for (int fault = 0; fault < 12; ++fault) {
        auto q = p;
        auto &r = q.candidate;
        auto why = "unsafe-wal-history";
        switch (fault) {
        case 0: r.approvedSync = false; why = "not-approved-sync-replica"; break;
        case 1: r.systemId = "other"; why = "system-id-mismatch"; break;
        case 2: r.completeHistory = false; break;
        case 3: r.diverged = true; break;
        case 4: r.missingSegment = true; break;
        case 5: r.recoveryError = true; break;
        case 6: --r.flush; --r.replay; why = "flush-not-proven"; break;
        case 7: --r.replay; why = "replay-behind"; break;
        case 8: r.durable = false; why = "flush-not-proven"; break;
        case 9: r.timeline = 2; q.newTimeline = 3; why = "timeline-not-descendant"; break;
        case 10: r.history = {{1, 2, r.flush - 1}}; why = "timeline-fork-or-gap"; break;
        case 11: ++q.protectedLsn; why = "unprotected-or-stale-replica"; break;
        }
        s.deny(*s.next, q, why);
    }
}
void package(Site &s, const Promotion &p) {
    std::ifstream previous(s.dir + "/beta/active");
    CHECK(s.b.install(other) != s.digest);
    std::string line;
    CHECK(std::getline(previous, line) && line == "1:20"); // open readers retain the intact old inode
    s.deny(*s.next, p, "signed-package-digest-mismatch");
    CHECK(s.b.install(approved) == s.digest);
    for (int fault = 0; fault < 6; ++fault) {
        auto bad = approved;
        switch (fault) {
        case 0: bad.files["extra.key"] = "private-material-marker"; break;
        case 1: bad.files["mapping"] = "private-material-marker"; break;
        case 2: bad.files["screen"] = Bytes(50, '\0'); break;
        case 3: bad.signatureHex[0] = '0'; break;
        case 4: bad.files["screen"] = "2:33"; break;
        case 5: bad.files.erase("mapping"); break;
        }
        bool rejected = false;
        try {
            s.b.install(bad);
        } catch (const std::runtime_error &) {
            rejected = true;
        }
        CHECK(rejected && s.b.verifiedDigest() == s.digest);
        CHECK(std::distance(fs::directory_iterator(s.dir + "/beta"), fs::directory_iterator{}) == 1);
    }
    std::ofstream(s.dir + "/beta/active", std::ios::app) << 'x';
    s.deny(*s.next, p, "signed-package-digest-mismatch");
    s.b.install(approved);
}
void zoneOne() {
    using namespace station_test;
    Ledger l;
    StationAtomicSampleRing ring(8, station_test::source(), l.path);
    auto epoch = ring.beginSnapshot(2, 1);
    for (unsigned seq = 1; seq <= 8; ++seq) {
        CommittedStationSample local;
        CHECK(ring.publish(sample(epoch, seq)) == StationRingResult::Ok);
        CHECK(ring.consume(local) == StationRingResult::Ok && local.current() && local.record().sampleSeq == seq);
    }
}
void failback(Site &s, StationScadaHa &rebuilt, const View &recovered) {
    StationScadaFailoverMetrics m(now());
    auto record = [&](bool query, bool critical, bool sent) {
        auto old = s.next->view(), current = rebuilt.view();
        m.observe(now(), old.vip + current.vip, old.writing + current.writing, current.vip && query, critical, sent);
    };
    record(false, false, false);
    auto p = s.isolate(recovered, third);
    record(false, false, false);
    p.planned = true;
    s.deny(rebuilt, p, "failback-not-drained");
    p.consumersDrained = true;
    s.deny(rebuilt, p, "failback-not-drained");
    p.watermarksMatched = true;
    CHECK(rebuilt.promote(p).empty());
    record(false, false, false);
    s.authority = active(third);
    CHECK(rebuilt.announce(third, {recovered.restoredDigest, true, true}));
    auto display = rebuilt.view();
    CHECK(display.vip && display.active == recovered.active && display.acknowledgements == recovered.acknowledgements);
    CHECK(display.submitted == recovered.submitted && rebuilt.cursor(two).watermark == 2);
    record(true, false, false);
    CHECK(rebuilt.rejoin(third, replica(second, display), true));
    CHECK(rebuilt.view().vip && rebuilt.cursor(two).watermark == 2);
    CHECK(rebuilt.commit(first, event(Action::Audit, 91), s.wal()) == Result::Rejected);
    CHECK(s.next->commit(second, event(Action::Audit, 91), s.wal(second)) == Result::Rejected);
    CHECK(rebuilt.commit(third, event(Action::Audit, 91), s.wal(third)) == Result::Confirmed);
    record(false, true, false);
    CHECK(rebuilt.commit(third, event(Action::Activate, 13), s.wal(third)) == Result::Confirmed);
    CHECK(rebuilt.commit(third, event(Action::Acknowledge, 13), s.wal(third)) == Result::Confirmed);
    const Key three{source, 1, 3};
    CHECK(rebuilt.commit(third, s.claim(three), s.wal(third)) == Result::Confirmed);
    CHECK(rebuilt.handOff(third, three, s.wal(third), s.adapter));
    record(false, false, true);
    CHECK(s.receiver.receive(s.deliveries.back()) == transport::Receipt::Accepted);
    CHECK(rebuilt.commit(third, batch(Action::Submit, three), s.wal(third)) == Result::Confirmed);
    CHECK(rebuilt.commit(third, batch(Action::Advance, three), s.wal(third)) == Result::Confirmed);
    record(false, false, false);
    auto after = rebuilt.view(), expected = recovered;
    expected.acknowledgements.push_back(13);
    auto id = wire::group(source, 1);
    wire::put(id, 3);
    expected.submitted.push_back(id);
    m.reconcile(recovered, expected, after);
    CHECK(m.meetsTargets() && !after.pending && after.discarded.empty() && after.registered == third);
    CHECK(rebuilt.cursor(three).watermark == 3 && after.protectedLsn > recovered.protectedLsn);
    std::cout << "restore_failback term=2->3 peaks=model_samples t0_ms=" << m.t0 << " vip_max=" << m.peakVip
              << " writer_max=" << m.peakWriters << " query_ms=" << *m.queryMs << " critical_ms=" << *m.criticalMs
              << " sender_ms=" << *m.senderMs << " rpo=" << *m.lostConfirmed << " ack_missing/dup="
              << m.alarms.missing << '/' << m.alarms.duplicates << " batch_missing/dup=" << m.batches.missing
              << '/' << m.batches.duplicates << " timeline=" << recovered.timeline << "->" << after.timeline
              << " protected=" << recovered.protectedLsn << "->" << after.protectedLsn << " pending=" << after.pending
              << " ack=" << after.acknowledgements.size() << " batches=" << after.submitted.size()
              << " watermark=2->" << rebuilt.cursor(three).watermark << '\n';
}
void metricsChecks(const View &v) {
    StationScadaFailoverMetrics m(5);
    m.observe(10, 1, 1, false, false, false);
    CHECK(!m.queryMs && !m.meetsTargets());
    m.reconcile(v, v, v);
    m.observe(60005, 1, 1, true, true, true);
    CHECK(m.meetsTargets());
    m.observe(60006, 2, 2, true, true, true);
    CHECK(!m.meetsTargets() && *m.queryMs == 60000);
    StationScadaFailoverMetrics slow(0);
    slow.reconcile(v, v, v);
    slow.observe(60001, 1, 1, true, true, true);
    CHECK(!slow.meetsTargets());
    auto wrong = v;
    wrong.acknowledgements = {99, 99};
    wrong.submitted = {"other", "other"};
    m.reconcile(v, v, wrong);
    CHECK(*m.lostConfirmed && m.alarms.duplicates && m.alarms.unexpected && m.batches.duplicates && m.batches.missing);
}
void powerLoss(Site &s) {
    // Lose the active process between staged SQLite mutation and COMMIT. No destructor runs.
    auto child = fork();
    CHECK(child >= 0);
    if (!child) {
        unsigned checks = 0;
        Witness interrupted = [&] {
            if (++checks == 2)
                _exit(42);
            return s.authority;
        };
        StationScadaHa actor(s.path, first.node, s.a, interrupted, s.keys, s.clock, s.protection);
        actor.commit(first, event(Action::Acknowledge, 12), s.wal());
        _exit(1);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 42);
    CHECK(s.old.lookup(event(Action::Acknowledge, 12)) == Result::Absent);
}
void drill(const std::string &scenario) {
    Site s;
    if (scenario == "lag")
        verifyWal(s);
    const bool boundary = scenario == "boundary";
    const bool restore = scenario == "restore";
    const auto ack = event(Action::Acknowledge, 11), last = event(Action::Acknowledge, 12);
    if (boundary) {
        CHECK(s.old.handOff(first, two, s.wal(), s.adapter));
        CHECK(s.receiver.receive(s.deliveries.back()) == transport::Receipt::Accepted);
    }
    if (restore)
        CHECK(fs::copy_file(s.path, s.dir + "/stale"));
    CHECK(s.old.commit(first, ack, s.wal()) == Result::Confirmed);
    const View before = s.old.view();
    // Snapshot is taken before loss of power, not copied from a dead primary.
    auto copy = s.dir + "/replica";
    CHECK(fs::copy_file(s.path, copy));
    StationScadaFailoverMetrics m(now());
    if (scenario == "power")
        powerLoss(s);
    if (boundary) {
        auto broken = s.wal();
        broken.connected = false;
        CHECK(s.old.commit(first, last, broken) == Result::Unconfirmed);
        CHECK(s.old.view().pending == 1 && s.old.lookup(last) == Result::Unconfirmed);
        CHECK(s.old.commit(first, batch(Action::Submit, two), s.wal()) == Result::Rejected);
        CHECK(s.old.commit(first, batch(Action::Advance, two), s.wal()) == Result::Rejected);
        CHECK(s.old.cursor(two).watermark == 1 && s.old.view().protectedLsn == before.protectedLsn);
    }
    auto p = s.isolate(before, second);
    // The disconnected DB stays open with its old term and VIP bit.
    s.next = std::make_unique<StationScadaHa>(copy, second.node, s.b, s.witness, s.keys, s.clock, s.protection);
    auto &db = *s.next;
    auto record = [&](bool query, bool critical, bool sent) {
        auto old = s.old.view(), current = db.view();
        m.observe(now(), old.vip + current.vip, old.writing + current.writing, current.vip && query, critical, sent);
    };
    record(false, false, false);
    CHECK(!s.old.view().vip && !s.old.view().writing && !db.view().writing);
    if (scenario == "partition" || restore) {
        auto good = s.authority;
        for (int i = 0; i < 5; ++i) {
            s.authority = good;
            if (i == 0) s.authority.quorum = false;
            if (i == 1) s.authority.dbIsolated = false;
            if (i == 2) s.authority.outletClosed = false;
            if (i == 3) s.authority.sender = first;
            if (i == 4) s.authority.fenced = third;
            s.deny(db, p, "arbitration-or-fencing-missing");
        }
        s.authority = good;
        s.retired(s.old);
        if (restore) {
            StationScadaHa stale(s.dir + "/stale", second.node, s.b, s.witness, s.keys, s.clock, s.protection);
            s.deny(stale, p, "unprotected-or-stale-replica");
            zoneOne();
        }
    } else if (scenario == "lag") {
        lag(s, p);
        p.candidate.history = {{1, 2, p.protectedLsn}};
        p.candidate.timeline = 2;
        p.newTimeline = 3;
    } else if (scenario == "package") {
        package(s, p);
    } else {
        CHECK(scenario == "power" || boundary);
    }
    CHECK(!m.queryMs && !m.lostConfirmed && !m.meetsTargets());
    CHECK(db.promote(p).empty());
    CHECK(!db.view().vip && !db.view().writing);
    s.authority = active(second);
    s.authority.sender = {};
    CHECK(!db.announce(second, {"wrong", true, true}));
    CHECK(!db.announce(second, {before.restoredDigest, false, true}));
    CHECK(!db.announce(second, {before.restoredDigest, true, false}));
    CHECK(!db.view().vip && db.view().writing && !db.view().sending);
    CHECK(db.announce(second, {before.restoredDigest, true, true}));
    record(false, false, false); // VIP alone is not a successful query
    CHECK(!m.queryMs);
    auto display = db.view();
    CHECK(display.vip && display.active == before.active && display.acknowledgements == before.acknowledgements);
    CHECK(db.lookup(ack) == Result::Confirmed && db.lookup(event(Action::Deduplicate, 10)) == Result::Confirmed);
    CHECK(db.cursor(one).watermark == 1 && db.cursor(two).attempts == (boundary ? 1 : 0));
    record(true, false, false);
    CHECK(m.queryMs && !m.criticalMs && !m.senderMs);
    s.retired(s.old);
    s.retired(db);
    CHECK(db.lookup(last) == (boundary ? Result::Unconfirmed : Result::Absent));
    CHECK(db.commit(second, last, s.wal(second)) == Result::Unconfirmed);
    auto r = replica(first, display);
    CHECK(!db.rejoin(second, r, false));
    --r.replay;
    CHECK(!db.rejoin(second, r, true));
    ++r.replay;
    CHECK(db.rejoin(second, r, true));
    CHECK(db.commit(second, last, s.wal(second)) == Result::Confirmed);
    record(false, true, false);
    CHECK(db.commit(second, last, s.wal(second)) == Result::Confirmed && db.view().pending == 0);
    CHECK(!db.handOff(second, two, s.wal(second), s.adapter));
    s.authority.sender = second;
    CHECK(db.handOff(second, two, s.wal(second), s.adapter));
    record(false, false, true);
    CHECK(s.receiver.receive(s.deliveries.back()) == (boundary ? transport::Receipt::Duplicate : transport::Receipt::Accepted));
    if (boundary)
        CHECK(s.deliveries.at(1) == s.deliveries.at(2) && db.cursor(two).attempts == 2);
    CHECK(s.receiver.history(source.stream) == 2 && s.receiver.pending() == 2 && s.receiver.conflicts() == 0);
    CHECK(db.commit(second, batch(Action::Submit, two), s.wal(second)) == Result::Confirmed);
    auto advance = batch(Action::Advance, two);
    auto full = s.wal(second);
    full.walSpace = false;
    CHECK(db.commit(second, advance, full) == Result::Unconfirmed && db.cursor(two).watermark == 1);
    CHECK(db.commit(second, advance, s.wal(second)) == Result::Confirmed && db.cursor(two).watermark == 2);
    auto after = db.view();
    auto expected = before;
    expected.acknowledgements.push_back(12);
    auto id = wire::group(source, 1);
    wire::put(id, 2);
    expected.submitted.push_back(id);
    CHECK(after.pending == 0 && after.protectedLsn > before.protectedLsn);
    if (restore) {
        // Rebuild from the new primary, never restart the disconnected old database as primary.
        CHECK(fs::copy_file(copy, s.dir + "/rebuilt"));
        StationScadaHa rebuilt(s.dir + "/rebuilt", third.node, s.a, s.witness, s.keys, s.clock, s.protection);
        CHECK(!rebuilt.view().writing && !rebuilt.view().vip && rebuilt.view().restoredDigest == after.restoredDigest);
        auto q = s.isolate(after, third);
        CHECK(s.old.promote(q) == "arbitration-or-fencing-missing" && !s.old.view().writing);
        s.authority = active(second);
        failback(s, rebuilt, after);
    }
    m.reconcile(before, expected, after);
    CHECK(m.meetsTargets());
    metricsChecks(after);
    std::cout << scenario << " term=1->2 peaks=model_samples t0_ms=" << m.t0 << " vip_max=" << m.peakVip << " writer_max=" << m.peakWriters
              << " query_ms=" << *m.queryMs << " critical_ms=" << *m.criticalMs << " sender_ms=" << *m.senderMs
              << " rpo=" << *m.lostConfirmed << " ack_missing/dup=" << m.alarms.missing << '/' << m.alarms.duplicates
              << " batch_missing/dup=" << m.batches.missing << '/' << m.batches.duplicates
              << " timeline=" << before.timeline << "->" << after.timeline << " flush/replay=" << p.candidate.flush
              << '/' << p.candidate.replay << " protected=" << before.protectedLsn << "->" << after.protectedLsn
              << " pending=" << display.pending << "->" << after.pending << " ack=" << after.acknowledgements.size()
              << " watermark=" << db.cursor(two).watermark << " attempts=" << db.cursor(two).attempts << '\n';
}
} // namespace
int main(int argc, char **argv) try {
    CHECK(argc == 2);
    std::string scenario = argv[1];
    if (scenario == "lag") {
        lineage();
        foreignCluster();
    }
    if (scenario == "boundary") {
        disconnected(false);
        disconnected(true);
        pendingSubmit();
        Frozen s;
        CHECK(s.old.commit(first, s.claim(one), s.wal()) == Result::Confirmed);
        LeasedOutlet revoked{[] { return Authority{}; }, [](const Bytes &) { CHECK(false); return true; }};
        CHECK(!s.old.handOff(first, one, s.wal(), revoked));
        CHECK(s.old.commit(first, batch(Action::Submit, one), s.wal()) == Result::Rejected);
        for (auto t : {99, 100, 101})
            replayWindow(t);
        replayWindow(99, true);
    }
    drill(scenario);
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
