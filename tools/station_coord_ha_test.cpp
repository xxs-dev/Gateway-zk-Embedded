#include "edge_gateway/station_coord_ha.hpp"
#include "edge_gateway/station_ha_failover.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>

using namespace edge_gateway;
namespace fs = std::filesystem;
namespace {
#define CHECK(x) do { if (!(x)) { std::cerr << __func__ << ':' << __LINE__ << ": " #x "\n"; \
    std::abort(); } } while (false)
using Role = StationHaRole;
using Link = StationHaLink;
using Node = StationHaNode;
using Point = StationMilestone;
using D = ControlDimension;
const std::string config(64, 'a'), mapping(64, 'b'), testBytes(80, static_cast<char>(0xa5));
const PhysicalResourceKey p{"plant", "pcs", D::ActivePower}, q{"plant", "pcs", D::ReactivePower},
    cluster{"plant", "cluster", D::ActivePower}, pcc{"plant", "pcc", D::ProtectionDomain},
    separate{"plant", "isolated", D::Breaker}, unknown{"plant", "unmapped", D::Mode};
struct Temp {
    fs::path path;
    Temp() {
        auto dir = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        auto name = (fs::path(dir ? dir : "/var/tmp") / "ha-XXXXXX").string();
        CHECK(mkdtemp(name.data()));
        path = name;
    }
    void snapshot(const Temp &live) {
        // Quiescent crash image after SQLite COMMIT, before graceful revoke or WAL checkpoint.
        for (auto file : {"ledger.db", "ledger.db-wal"})
            CHECK(fs::copy_file(live.path / file, path / file));
    }
    ~Temp() { fs::remove_all(path); }
};
struct Anchor : IMonotonicAnchor {
    std::optional<CcuWatermark> head;
    bool failTerm = false;
    std::function<void()> afterAdvance;
    std::optional<CcuWatermark> read() override { return head; }
    bool advance(const std::optional<CcuWatermark> &prior, const CcuWatermark &next) override {
        if (!(prior == head) || (head && (next.term < head->term || next.logSeq != head->logSeq + 1 ||
            (failTerm && next.term != head->term))))
            return false;
        head = next;
        if (afterAdvance)
            afterAdvance();
        return true;
    }
};
struct Witness : IStationHaWitness {
    bool online = true, planApproved = false, stale = false;
    StationHaBallot granted;
    CcuId term = 0;
    std::function<void()> duringVote;
    std::optional<CcuId> vote(const StationHaBallot &request) override {
        if (!online || (request.planned && !planApproved))
            return {};
        if (stale)
            return request.predecessor;
        if (duringVote)
            duringVote();
        granted = request;
        return ++term;
    }
    bool current(const StationHaBallot &b, CcuId t) override {
        return online && t == term && granted.candidate == b.candidate && granted.stationId == b.stationId &&
               granted.configDigest == b.configDigest && granted.mappingDigest == b.mappingDigest &&
               granted.snapshotMac == b.snapshotMac && granted.predecessor == b.predecessor &&
               granted.planned == b.planned;
    }
};
struct Bus : IPhysicalWriteAdapter {
    bool joined = true, deviceDrained = true, supportsProof = true;
    std::atomic<unsigned> active{0}, overlap{0};
    std::vector<PhysicalAttempt> wire;
    // Device-side acceptance is not controlled by the local driver's cancellation.
    std::set<CcuId> deviceQueue;
    std::function<void()> atHandoff;
    bool controlledCancellation() const override { return true; }
    bool hiddenQueueOrRetry() const override { return false; }
    void dispatch(const PhysicalAttempt &a) override {
        if (active.fetch_add(1))
            ++overlap;
        if (atHandoff)
            atHandoff();
        wire.push_back(a);
        if (!deviceDrained)
            deviceQueue.insert(a.txId);
        --active;
    }
    CcuDrainReport cancelUndeliveredAndJoin() override {
        return {joined && !active.load(), wire.size(), wire.size(),
                deviceDrained ? std::optional<CcuId>(wire.size()) : std::nullopt};
    }
    static std::string proof(CcuId id, CcuId term) {
        return "terminal-" + std::to_string(term) + "-" + std::to_string(id);
    }
    bool verifyTerminalAndDrain(const PhysicalAttempt &a, const ReconciliationEvidence &e) override {
        return supportsProof && deviceDrained && !deviceQueue.count(a.txId) &&
               e.proof == proof(a.txId, a.term) &&
               e.result == TerminalResult::Executed && a.deviceCommandSeq == e.deviceCommandSeq;
    }
    bool verifyClosedLoop(CcuId id, bool abort, const std::string &proof) override {
        return !abort && proof == "stable-" + std::to_string(id);
    }
};
StationCoordMirrorFrame frame(CcuId term, const std::string &source, CcuId sequence = 1, bool full = true) {
    StationCoordMirrorFrame f{"plant", source, 1, term, sequence, full, config, mapping, "agc", "P",
        11, -3, .25, .5, 1, 2, 10, -2, std::string(64, 'c'), std::string(64, 'd'),
        std::string(64, 'e'), "receipt-0", {}};
    f.mac = stationMirrorMac(f, testBytes);
    return f;
}
struct Rig {
    Temp dir;
    Witness witness;
    std::shared_ptr<Anchor> anchor = std::make_shared<Anchor>();
    std::shared_ptr<Bus> bus = std::make_shared<Bus>();
    bool realTime = false, healthy = true, protection = true, fenced = true, issue = true;
    std::int64_t local = 90000000, ccu = 1000;
    const std::int64_t mirrorMaxAgeMs;
    std::function<void()> duringPermit, onGateClock;
    std::string latest;
    CcuAuthority grant;
    StationPermitClient clock{1, [this] { return ccuTime(); }};
    std::unique_ptr<StationCcuEgressGate> gate;
    std::unique_ptr<StationCoordHa> a, b;
    std::int64_t ccuTime() const { return realTime ? stationMonotonicMs() : ccu; }
    CcuIntent intent(PhysicalResourceKey key = p) const {
        return {"operator", "session", "agc", {std::move(key), 0, 0}, {}, ccuTime() + 500};
    }
    std::unique_ptr<StationCoordHa> makeNode(Node node) {
        StationHaConfig cfg{node, "plant", config, mapping, 60, mirrorMaxAgeMs};
        StationHaInputs inputs;
        inputs.localMonoMs = [this, node] {
            return local + (node == Node::NodeA ? 1 : 700000) + (realTime ? stationMonotonicMs() : 0);
        };
        inputs.healthyMirrorMac = [this] { return healthy ? latest : std::string{}; };
        inputs.lease = [this](const StationHaBallot &vote, CcuId term, bool renew) -> std::optional<CcuAuthority> {
            if (!issue || !witness.current(vote, term) || anchor->head->term != term)
                return {};
            if (renew)
                grant.leaseUntilMonoMs += 500;
            else {
                CHECK(!gate->isOpen());
                grant = {term, term, 1, 1, vote.candidate, "fixture-" + std::to_string(term), mapping,
                         ccuTime() + 500};
            }
            return grant;
        };
        return std::make_unique<StationCoordHa>(cfg, inputs, testBytes, *gate, witness);
    }
    explicit Rig(std::int64_t maxAgeMs = 1000) : mirrorMaxAgeMs(maxAgeMs) { boot(dir, true); }
    void boot(const Temp &disk, bool provision = false) {
        a.reset();
        b.reset();
        gate.reset();
        ConflictGraph graph(1, mapping);
        graph.couple(p, q);
        graph.couple(cluster, p);
        graph.couple(cluster, pcc);
        graph.add(separate);
        CcuChecks checks;
        checks.monoMs = [this] {
            if (onGateClock)
                onGateClock();
            return ccuTime();
        };
        checks.livePermit = [this](const CcuAuthority &) {
            if (duringPermit)
                duringPermit();
            CcuPermit permit;
            permit.exclusiveLease = grant;
            permit.fencingEffective = fenced;
            permit.safetyUntilMonoMs = ccuTime() + 80;
            permit.clock = clock.acquire(1, 0, [](const auto &req) { return StationPermitReply{req, 1000}; });
            permit.protectionAllows = protection;
            permit.safety.network.allowNewCommands = permit.safety.ups.allowNewDispatch = true;
            permit.safety.network.dataStale = false;
            return permit;
        };
        checks.approvedIntent = [](const auto &, const auto &) { return true; };
        gate = std::make_unique<StationCcuEgressGate>(disk.path, "plant", graph, checks, anchor, provision);
        CHECK(!gate->isOpen());
        CHECK(gate->registerAdapter(bus));
        a = makeNode(Node::NodeA);
        b = makeNode(Node::NodeB);
    }
    void mirror(StationCoordHa &node, StationCoordMirrorFrame f) {
        latest = f.mac;
        CHECK(node.receive(f));
    }
    void start() {
        mirror(*a, frame(0, "nodeA"));
        CHECK(a->fence() && !gate->isOpen() && a->activate());
        CHECK(a->role() == Role::Leader && grant.ownerId == "nodeA");
        mirror(*a, frame(1, "nodeA"));
        mirror(*b, frame(1, "nodeA"));
        local += 61;
    }
    void takeover() {
        CHECK(b->fence() && b->role() == Role::Takeover && !gate->isOpen());
        CHECK(!b->submit(intent(), 50, "seq").txId);
        CHECK(b->activate() && grant.ownerId == "nodeB");
    }
    CcuId write(StationCoordHa &node, PhysicalResourceKey key = p) {
        const auto sent = node.submit(intent(key), 50, "seq");
        CHECK(sent.txId && sent.handedOff && sent.txId == bus->wire.back().txId);
        return sent.txId;
    }
    ReconciliationEvidence evidence(CcuId id, EvidenceKind kind = EvidenceKind::MatchedTerminalReceipt) {
        auto row = gate->query(id);
        CHECK(row);
        return {kind, id, 1, TerminalResult::Executed, "seq", Bus::proof(id, row->term)};
    }
    void stable(CcuId id) { CHECK(gate->finish(id, false, "stable-" + std::to_string(id))); }
};
void mirrorExpiry() {
    Rig r(200);
    const auto baseline = r.local;
    r.start();
    r.local = baseline + 199;
    const auto maybeSent = r.anchor->head->logSeq + 3;
    r.duringPermit = [&] {
        if (r.anchor->head->logSeq == maybeSent && r.local == baseline + 199) {
            ++r.local; // CCU live check after durable MaybeSent, before physical handoff
            ++r.ccu;
        }
    };
    const auto denied = r.a->submit(r.intent(), 50, "seq");
    CHECK(r.local == baseline + 200 && denied.txId && !denied.handedOff && r.bus->wire.empty());
    CHECK(r.gate->query(denied.txId)->state == "ProvenNotSent");
    CHECK(r.a->role() == Role::Follower && !r.gate->isOpen() && !r.a->poll());
}
void claimExpiry(bool advance) {
    Rig r(200);
    const auto baseline = r.local;
    r.ccu = baseline + 1 - 500000; // Node A reads local + 1, independent of the CCU epoch.
    r.start();
    r.local = baseline + 199;
    r.ccu += 199;
    const auto maybeSent = r.anchor->head->logSeq + 3;
    int reads = 0;
    r.onGateClock = [&] {
        if (r.anchor->head->logSeq == maybeSent && ++reads == 2 && advance) {
            ++r.local; // allowed() and post-permit HA check saw 199; claim sees 200.
            ++r.ccu;
        }
    };
    const auto result = r.a->submit(r.intent(), 50, "seq");
    r.onGateClock = {};
    CHECK(reads >= 2 && result.txId && r.local == baseline + 199 + advance);
    if (advance) {
        CHECK(!result.handedOff && r.bus->wire.empty());
        CHECK(r.gate->query(result.txId)->state == "ProvenNotSent");
        CHECK(r.a->role() == Role::Follower && !r.gate->isOpen() && !r.a->poll());
    } else {
        CHECK(result.handedOff && r.bus->wire.size() == 1 && r.a->poll());
    }
}
void staleBase() {
    Rig r(200);
    const auto baseline = r.local;
    r.start();
    r.local = baseline + 200;
    auto delta = frame(1, "nodeA", 2, false);
    r.latest = delta.mac;
    CHECK(!r.a->receive(delta) && !r.a->poll() && !r.gate->isOpen());
    CHECK(!r.a->mirror() && !r.a->receive(delta));
    r.mirror(*r.a, frame(1, "nodeA", 2));
    r.local += 199;
    r.mirror(*r.a, frame(1, "nodeA", 3, false));
    CHECK(!r.a->poll() && r.bus->wire.empty());
}
void mirrorChecks() {
    mirrorExpiry();
    claimExpiry(false);
    claimExpiry(true);
    staleBase();
    Rig r;
    auto f = frame(0, "nodeA");
    // Independent Python hashlib oracle over length-prefixed fields and IEEE-754 bits.
    CHECK(f.mac == "7554a36e0db4e5c787286eb1348f569450251b146c461224de9d4c68024faae2");
    CHECK(!verifyStationMirror(f, std::string(80, 'x')));
    CHECK(!verifyStationMirror(f, {}));
    auto altered = f;
    altered.piQ += 1;
    CHECK(!verifyStationMirror(altered, testBytes));
    altered = f;
    altered.pendingDigest[0] = '0';
    CHECK(!verifyStationMirror(altered, testBytes));
    altered.targetP = std::numeric_limits<double>::infinity();
    CHECK(stationMirrorMac(altered, testBytes).empty());
    for (auto member : {&StationCoordMirrorFrame::configDigest, &StationCoordMirrorFrame::mappingDigest,
                        &StationCoordMirrorFrame::stationId}) {
        auto wrong = f;
        (wrong.*member)[0] = 'f';
        r.latest = wrong.mac = stationMirrorMac(wrong, testBytes);
        CHECK(!r.a->receive(wrong) && !r.a->fence() && !r.gate->isOpen());
    }
    r.mirror(*r.a, f);
    CHECK(r.a->mirror()->pccQ == -2 && !r.a->receive(f));
    CHECK(!r.a->mirror());
    r.mirror(*r.a, frame(0, "nodeA", 2));
    r.mirror(*r.a, frame(0, "nodeA", 3, false));
    auto gap = frame(0, "nodeA", 5, false);
    r.latest = gap.mac;
    CHECK(!r.a->receive(gap) && !r.a->fence());
    gap.generation++;
    r.latest = gap.mac = stationMirrorMac(gap, testBytes);
    CHECK(!r.a->receive(gap));
    gap.full = true;
    gap.mac = stationMirrorMac(gap, testBytes);
    r.mirror(*r.a, gap);
    r.latest = f.mac;
    CHECK(!r.a->receive(f));
    gap.sequence++;
    gap.mac = stationMirrorMac(gap, testBytes);
    r.mirror(*r.a, gap);
    r.local += 1000;
    CHECK(!r.a->fence());
    Rig s;
    s.start();
    s.mirror(*s.a, frame(1, "nodeA", 2, false));
    CHECK(s.a->renew());
    s.latest = frame(1, "nodeA", 3, false).mac;
    CHECK(!s.a->poll() && !s.gate->isOpen());
}
void returningLeader() {
    for (bool planned : {false, true}) {
        Rig r;
        r.start();
        CHECK(r.a->heartbeat(Link::Business, 1) && r.a->heartbeat(Link::CrossConnect, 1));
        r.takeover();
        r.a->returnAsFollower();
        r.local += 61; // neither old heartbeat nor time spent resynchronizing counts
        auto full = frame(2, "nodeB");
        r.mirror(*r.b, full);
        r.mirror(*r.a, full);
        CHECK(!r.a->fence() && !r.a->activate() && !r.a->submit(r.intent(), 50, "seq").txId);
        CHECK(r.witness.term == 2 && r.anchor->head->term == 2 && r.b->poll() && r.bus->wire.empty());
        if (planned) {
            CHECK(!r.a->fence(true) && r.b->poll());
            r.witness.planApproved = true;
        } else {
            r.local += 59;
            r.mirror(*r.a, frame(2, "nodeB", 2)); // continuous snapshots are not heartbeat ACKs
            CHECK(!r.a->fence() && r.witness.term == 2 && r.anchor->head->term == 2);
            ++r.local;
        }
        CHECK(r.a->fence(planned) && !r.gate->isOpen() && r.anchor->head->term == 3);
        CHECK(r.a->activate() && !r.b->poll() && r.bus->wire.empty());
        r.write(*r.a);
        CHECK(r.bus->wire.size() == 1 && r.bus->wire.front().term == 3);
    }
}
void quorum() {
    returningLeader();
    Rig r;
    r.start();
    CHECK(r.b->heartbeat(Link::Business, 1));
    r.local += 30;
    CHECK(r.b->heartbeat(Link::CrossConnect, 1));
    CHECK(!r.b->fence() && !r.b->submit(r.intent(), 30, "seq").txId);
    r.witness.online = false;
    CHECK(!r.b->fence(true) && r.b->role() == Role::Candidate); // two live links, still no vote
    r.local += 31;
    CHECK(!r.b->heartbeat(Link::Business, 1) && !r.b->reachable(Link::Business));
    CHECK(r.b->reachable(Link::CrossConnect) && !r.b->fence());
    CHECK(!r.a->renew() && !r.gate->isOpen());
    r.local += 60;
    CHECK(!r.b->fence() && r.b->role() == Role::Candidate);
    CHECK(!r.b->submit(r.intent(), 50, "seq").txId && r.bus->wire.empty());
    r.witness.online = true;
    r.witness.stale = true;
    CHECK(!r.b->fence());
    r.witness.stale = false;
    CHECK(r.b->fence());
    r.fenced = false;
    CHECK(!r.b->activate() && !r.gate->isOpen() && r.anchor->head->term == 2);
    CHECK(!r.gate->open(r.grant)); // staged authority cannot be replayed through legacy open
    Rig noLease;
    noLease.start();
    CHECK(noLease.b->fence());
    noLease.issue = false;
    CHECK(!noLease.b->activate() && !noLease.gate->isOpen() && noLease.bus->wire.empty());
    Rig s;
    s.start();
    auto stale = s.grant;
    CHECK(s.local > stale.leaseUntilMonoMs && s.a->renew() && !s.gate->permits(stale));
    s.ccu = s.grant.leaseUntilMonoMs;
    CHECK(!s.a->poll() && !s.gate->isOpen());
    Rig t;
    t.start();
    t.anchor->failTerm = true;
    CHECK(!t.b->fence() && !t.gate->healthy() && !t.gate->isOpen());
    Rig v;
    v.start();
    v.bus->joined = false;
    CHECK(!v.b->fence() && !v.gate->isOpen());
    Rig h;
    h.start();
    const auto grantStart = h.anchor->head->logSeq;
    h.anchor->afterAdvance = [&] {
        if (h.anchor->head->logSeq == grantStart + 3)
            h.healthy = false; // dependency loss after durable MaybeSent, before handoff
    };
    auto denied = h.a->submit(h.intent(), 50, "seq");
    CHECK(denied.txId && !denied.handedOff && h.bus->wire.empty());
    CHECK(!h.gate->isOpen() && h.a->role() == Role::Follower);
}
void restart() {
    Temp older, crash;
    Rig r;
    r.start();
    older.snapshot(r.dir);
    auto first = r.write(*r.a);
    auto second = r.write(*r.a, separate);
    CHECK(r.gate->query(first)->state == "MaybeSent");
    crash.snapshot(r.dir);
    auto independent = std::make_shared<Anchor>(*r.anchor);
    auto oldGrant = r.grant;
    r.a.reset();
    r.b.reset();
    r.gate.reset(); // original instance's shutdown is NOT in the crash image or its anchor
    r.anchor = independent;
    r.boot(older);
    CHECK(!r.gate->healthy() && !r.gate->open(oldGrant)); // same term, stale sequence and digest
    r.boot(crash);
    CHECK(r.gate->healthy() && !r.gate->isOpen() && !r.gate->open(oldGrant));
    CHECK(r.gate->query(first)->state == "Unknown" && r.gate->query(second)->state == "Unknown");
    CHECK(!r.b->fence());
    r.mirror(*r.b, frame(1, "nodeA", 2));
    r.local += 61;
    r.takeover();
    CHECK(!r.b->ready(p) && !r.b->ready(separate) && r.bus->wire.size() == 2);
    CHECK(r.gate->reconcile(first, r.evidence(first, EvidenceKind::CertifiedTerminalReadback)));
    CHECK(!r.b->ready(q));
    r.stable(first);
    CHECK(r.b->ready(q) && !r.b->ready(separate));
    CHECK(r.gate->reconcile(second, r.evidence(second)));
    r.stable(second);
    CHECK(r.b->ready(separate) && r.bus->wire.size() == 2);
}
void contention() {
    Rig r;
    r.start();
    const auto old = r.grant;
    auto reserved = [&](PhysicalResourceKey key) {
        auto intent = r.intent(key);
        auto tx = r.gate->execute(r.gate->select(old, intent, 50), old, intent);
        CHECK(tx);
        return tx;
    };
    auto inFlight = reserved(p), retry = reserved(separate);
    std::promise<void> entered, begin, release;
    r.bus->atHandoff = [&] { entered.set_value(); release.get_future().wait(); };
    r.witness.duringVote = [&] { begin.set_value(); entered.get_future().wait(); };
    auto oldThread = std::async(std::launch::async, [&] {
        begin.get_future().wait();
        CHECK(r.gate->dispatch(inFlight, old, "seq"));
    });
    auto newThread = std::async(std::launch::async, [&] { return r.b->fence(); });
    while (r.gate->isOpen())
        std::this_thread::yield();
    CHECK(r.bus->active == 1 && newThread.wait_for(std::chrono::milliseconds(1)) == std::future_status::timeout);
    release.set_value();
    oldThread.get();
    CHECK(newThread.get() && !r.gate->isOpen());
    r.witness.duringVote = {};
    r.bus->atHandoff = {};
    CHECK(!r.gate->permits(old) && !r.gate->dispatch(retry, old));
    CHECK(r.gate->query(retry)->state == "ProvenNotSent");
    CHECK(r.b->activate());
    std::atomic<bool> finished{false};
    auto stale = std::async(std::launch::async, [&] {
        unsigned tries = 0;
        do {
            CHECK(!r.gate->select(old, r.intent(separate), 30));
            CHECK(!r.gate->dispatch(retry, old) && !r.gate->dispatch(inFlight, old));
        } while (++tries < 100 || !finished);
    });
    CHECK(!r.a->submit(r.intent(), 50, "seq").txId && r.gate->isOpen());
    CHECK(r.a->role() == Role::Follower && !r.a->mirror() && !r.a->fence());
    auto id = r.write(*r.b, separate);
    finished = true;
    stale.get();
    CHECK(!r.bus->overlap && r.bus->wire.size() == 2);
    CHECK(r.bus->wire[0].term == 1 && r.bus->wire[1].term == 2);
    r.a->returnAsFollower();
    auto delta = frame(2, "nodeB", 2, false);
    r.latest = delta.mac;
    CHECK(!r.a->receive(delta));
    r.mirror(*r.a, frame(2, "nodeB", 3));
    CHECK(r.a->heartbeat(Link::Business, 7));
    CHECK(!r.a->fence() && !r.a->fence(true));
    r.witness.planApproved = true;
    CHECK(r.a->fence(true) && !r.gate->isOpen());
    CHECK(!r.gate->permits(r.grant) && r.a->activate() && r.grant.term == 3);
    CHECK(!r.a->ready(p) && !r.a->ready(separate));
    for (auto tx : {inFlight, id}) {
        CHECK(r.gate->reconcile(tx, r.evidence(tx)));
        r.stable(tx);
    }
    CHECK(r.a->ready(p) && r.bus->wire.size() == 2);
}
void delayed() {
    Rig r;
    r.start();
    r.bus->deviceDrained = false;
    auto old = r.write(*r.a);
    r.takeover();
    CHECK(r.bus->deviceQueue.count(old));
    for (auto key : {p, q, cluster, pcc, unknown})
        CHECK(!r.b->submit(r.intent(key), 50, "seq").txId);
    CHECK(r.b->ready(separate) && r.bus->wire.size() == 1);
    auto seq = r.evidence(old, EvidenceKind::AttributableDeviceSeq);
    CHECK(!r.gate->reconcile(old, seq));
    for (auto kind : {EvidenceKind::LocalQueueCleared, EvidenceKind::Disconnected,
                      EvidenceKind::TransportAckOnly, EvidenceKind::TimedOut})
        CHECK(r.gate->reconcile(old, r.evidence(old, kind)).code == ReconcileCode::UnsupportedEvidence);
    r.bus->deviceDrained = true;
    CHECK(!r.gate->reconcile(old, seq)); // channel clear, original device sequence still outstanding
    CHECK(r.bus->deviceQueue.erase(old) == 1);
    r.bus->supportsProof = false;
    CHECK(!r.gate->reconcile(old, seq) && !r.b->ready(pcc));
    r.bus->supportsProof = true;
    CHECK(r.gate->reconcile(old, seq) && r.gate->hasExecutedReceipt(old));
    CHECK(!r.gate->hasMatchedReceipt(old) && !r.b->ready(q));
    r.stable(old);
    r.write(*r.b, q);
    CHECK(r.bus->wire.size() == 2 && !r.bus->overlap);
    Rig global;
    global.start();
    global.write(*global.a, unknown);
    global.takeover();
    CHECK(!global.b->ready(p) && !global.b->ready(separate));
}
void receipt() {
    Rig r;
    r.start();
    auto old = r.write(*r.a);
    CHECK(r.b->fence());
    CHECK(!r.gate->reconcile(old, r.evidence(old, EvidenceKind::SameValueTelemetry)));
    CHECK(!r.gate->hasExecutedReceipt(old));
    auto proof = r.evidence(old);
    auto wrong = proof;
    ++wrong.attemptNo;
    CHECK(!r.gate->reconcile(old, wrong));
    wrong = proof;
    wrong.deviceCommandSeq = "different";
    CHECK(!r.gate->reconcile(old, wrong));
    CHECK(r.gate->reconcile(old, proof) && r.gate->hasMatchedReceipt(old));
    CHECK(!r.gate->reconcile(old, proof));
    r.stable(old);
    CHECK(!r.b->submit(r.intent(), 50, "seq").txId && !r.gate->isOpen());
    CHECK(!r.a->poll() && r.b->activate());
    auto next = r.write(*r.b);
    CHECK(old != next && !r.gate->reconcile(next, proof));
    proof.txId = next;
    CHECK(!r.gate->reconcile(next, proof) && !r.gate->hasExecutedReceipt(next));
    CHECK(r.gate->query(next)->state == "MaybeSent" && r.bus->wire.size() == 2);
    r.protection = false;
    CHECK(!r.b->poll() && !r.gate->isOpen());
    CHECK(r.gate->reconcile(next, r.evidence(next)));
    r.stable(next);
    CHECK(!r.b->ready(q) && !r.gate->isOpen());
}
void statistics() {
    std::int64_t t = 500;
    StationFailoverTrials trials({{"boundary", true}, {"partition", false}, {"missing", true},
                                  {"slow-PCC", true}, {"drain-unproven", false}}, [&] { return t; });
    auto &late = trials.trial(0);
    CHECK(late.inject());
    t += 100;
    CHECK(!late.inject() && late.mark(Point::FencingEffective));
    t += 100;
    CHECK(!late.inject() && late.mark(Point::NewLeaderReady));
    t += 100;
    CHECK(late.mark(Point::CcuAdmitted) && !late.mark(Point::CcuAdmitted));
    late.close("device not confirmed");
    CHECK(!late.withinLimit() && !late.inject());
    auto &manual = trials.trial(1);
    CHECK(manual.inject());
    manual.close("no witness");
    auto &slow = trials.trial(3);
    CHECK(slow.inject() && slow.mark(Point::FencingEffective) && slow.mark(Point::NewLeaderReady));
    t += 299;
    CHECK(slow.mark(Point::CcuAdmitted));
    t += 300;
    CHECK(slow.mark(Point::DeviceConfirmed) && slow.mark(Point::PccStable) && slow.withinLimit());
    auto &drain = trials.trial(4);
    CHECK(drain.inject() && drain.mark(Point::FencingEffective));
    drain.close("no device drain proof");
    auto report = trials.report();
    CHECK(report.automatic == 3 && report.manual == 2 && report.violations == 2);
    CHECK(report.automaticWorst[2] == 300 && report.automaticWorst[4] == 599);
    CHECK(report.text.find("blocked/unreached(no witness)") != std::string::npos);
    StationFailoverStopwatch backwards([&] { return t; });
    CHECK(backwards.inject());
    --t;
    CHECK(!backwards.mark(Point::FencingEffective) && !backwards.valid());
}
void timing() {
    statistics();
    std::vector<StationFailureCase> plan;
    for (unsigned i = 0; i < 100; ++i)
        plan.push_back({"single-coordinator-loss-" + std::to_string(i + 1), true});
    StationFailoverTrials trials(plan, [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    });
    Rig r;
    r.realTime = true;
    r.start();
    auto leader = r.a.get(), standby = r.b.get();
    for (std::size_t i = 0; i < plan.size(); ++i) {
        const auto term = r.grant.term;
        if (i) {
            auto full = frame(term, r.grant.ownerId);
            r.mirror(*leader, full);
            r.mirror(*standby, full);
        }
        CHECK(standby->heartbeat(Link::Business, term) && standby->heartbeat(Link::CrossConnect, term));
        auto &watch = trials.trial(i);
        CHECK(watch.inject()); // first loss of both links; no more calls to the failed node
        std::this_thread::sleep_for(std::chrono::milliseconds(61));
        CHECK(!watch.inject() && standby->fence() && !r.gate->isOpen());
        CHECK(watch.mark(Point::FencingEffective));
        CHECK(standby->activate() && standby->ready(p) && watch.mark(Point::NewLeaderReady));
        r.bus->atHandoff = [&] { CHECK(watch.mark(Point::CcuAdmitted)); };
        auto tx = r.write(*standby);
        r.bus->atHandoff = {};
        CHECK(r.bus->wire.back().term == term + 1 && r.bus->wire.size() == i + 1);
        CHECK(r.gate->reconcile(tx, r.evidence(tx)) && watch.mark(Point::DeviceConfirmed));
        r.stable(tx);
        CHECK(watch.mark(Point::PccStable));
        leader->returnAsFollower();
        std::swap(leader, standby);
    }
    auto report = trials.report();
    std::cout << report.text << "overlap=" << r.bus->overlap << " handoffs=" << r.bus->wire.size() << std::endl;
    CHECK(report.automatic == 100 && !report.violations && !r.bus->overlap);
    for (auto t : report.automaticWorst)
        CHECK(t);
}
} // namespace
int main(int argc, char **argv) {
    CHECK(argc == 2);
    const std::map<std::string, void (*)()> cases{{"mirror", mirrorChecks}, {"quorum", quorum},
        {"restart", restart}, {"contention", contention}, {"delayed", delayed},
        {"receipt", receipt}, {"timing", timing}};
    cases.at(argv[1])();
}
