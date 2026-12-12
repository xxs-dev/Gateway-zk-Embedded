#include "edge_gateway/station_ccu_egress_gate.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <iostream>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

using namespace edge_gateway;
namespace fs = std::filesystem;
namespace {
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::cerr << __func__ << ":" << __LINE__ << ": " #x "\n";                                        \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (false)
struct Temp {
    fs::path path;
    Temp() {
        const char *root = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        std::string s = (fs::path(root ? root : "/var/tmp") / "ccu-XXXXXX").string();
        CHECK(mkdtemp(s.data()));
        path = s;
    }
    ~Temp() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};
// Independent SQLite connection: observes *committed* MaybeSent and introduces a real SQLITE_BUSY write
// fault.
struct sqlite3;
class SqlReader {
    void *lib = dlopen("libsqlite3.so.0", RTLD_NOW);
    sqlite3 *db = nullptr;
    template <class F> F sym(const char *name) {
        auto p = reinterpret_cast<F>(dlsym(lib, name));
        CHECK(p);
        return p;
    }

  public:
    explicit SqlReader(const fs::path &p) {
        CHECK(lib);
        CHECK(sym<int (*)(const char *, sqlite3 **)>("sqlite3_open")(p.c_str(), &db) == 0);
    }
    ~SqlReader() {
        CHECK(sym<int (*)(sqlite3 *)>("sqlite3_close")(db) == 0);
        dlclose(lib);
    }
    std::vector<std::string> run(const std::string &sql) {
        using Callback = int (*)(void *, int, char **, char **);
        std::vector<std::string> rows;
        auto cb = [](void *dst, int n, char **values, char **) {
            for (int i = 0; i < n; ++i)
                static_cast<std::vector<std::string> *>(dst)->emplace_back(values[i] ? values[i] : "");
            return 0;
        };
        CHECK(sym<int (*)(sqlite3 *, const char *, Callback, void *, char **)>("sqlite3_exec")(
                  db, sql.c_str(), cb, &rows, nullptr) == 0);
        return rows;
    }
};
struct Witness : IMonotonicAnchor {
    std::optional<CcuWatermark> head;
    bool fail = false;
    std::function<void(const CcuWatermark &)> afterNextAdvance;
    std::optional<CcuWatermark> read() override { return head; }
    bool advance(const std::optional<CcuWatermark> &old, const CcuWatermark &next) override {
        if (fail || !(old == head) || (head && (next.logSeq != head->logSeq + 1 || next.term < head->term)))
            return false;
        head = next;
        if (auto hook = std::exchange(afterNextAdvance, {}))
            hook(next);
        return true;
    }
};
struct Adapter : IPhysicalWriteAdapter {
    std::atomic<unsigned> calls{0}, drains{0};
    bool cancel = true, hidden = false, drained = true, verifiedDrain = true;
    std::function<void(const PhysicalAttempt &)> during;
    bool controlledCancellation() const override { return cancel; }
    bool hiddenQueueOrRetry() const override { return hidden; }
    void dispatch(const PhysicalAttempt &a) override {
        ++calls;
        if (during)
            during(a);
    }
    CcuDrainReport cancelUndeliveredAndJoin() override {
        ++drains;
        return {drained, 71, 72, 73};
    }
    bool verifyTerminalAndDrain(const PhysicalAttempt &a, const ReconciliationEvidence &e) override {
        return verifiedDrain && e.proof == "cert-" + std::to_string(a.txId) + "-" +
                                               std::to_string(a.attemptNo) + "-" +
                                               std::to_string(static_cast<int>(e.result));
    }
    bool verifyClosedLoop(CcuId id, bool abort, const std::string &proof) override {
        return proof == (abort ? "approved-abort-" : "stable-") + std::to_string(id);
    }
};
using D = ControlDimension;
const PhysicalResourceKey p{"site", "pcs1", D::ActivePower}, q{"site", "pcs1", D::ReactivePower},
    cluster{"site", "cluster1", D::ActivePower}, isolated{"site", "breaker9", D::Breaker},
    unmapped{"site", "unclassified", D::ProtectionDomain};
CcuIntent intent(PhysicalResourceKey res = p, std::string source = "104") {
    return {"operator", "s1", std::move(source), {std::move(res), 12.5, 2}, {}, 1900};
}
ReconciliationEvidence receipt(CcuId tx, EvidenceKind k = EvidenceKind::MatchedTerminalReceipt,
                               TerminalResult result = TerminalResult::Executed) {
    return {k,      tx,   1,
            result, "73", "cert-" + std::to_string(tx) + "-1-" + std::to_string(static_cast<int>(result))};
}
struct Rig {
    Temp dir;
    std::shared_ptr<IMonotonicAnchor> anchor = makeMemoryCcuAnchorForTesting();
    CcuAuthority a{1, 1, 1, 1, "CCU", "short-lived-test-token", std::string(64, 'a'), 10000};
    std::int64_t now = 1000;
    StationPermitClient clock{1, [this] { return now; }};
    CcuPermit permit;
    bool approve = true;
    std::function<void()> onPermit;
    std::shared_ptr<Adapter> adapter = std::make_shared<Adapter>();
    std::unique_ptr<StationCcuEgressGate> g;
    Rig() {
        permit.exclusiveLease = a;
        permit.fencingEffective = true;
        permit.safetyUntilMonoMs = 10000;
        refresh();
        permit.protectionAllows = permit.safety.network.allowNewCommands =
            permit.safety.ups.allowNewDispatch = true;
        permit.safety.network.dataStale = false;
    }
    void refresh() {
        permit.clock =
            clock.acquire(a.clockEpoch, 0, [](const auto &req) { return StationPermitReply{req, 1000}; });
    }
    void boot(bool provision = true) {
        ConflictGraph graph(a.mappingEpoch, a.mappingDigest);
        graph.couple(p, q);
        graph.couple(cluster, p);
        graph.add(isolated);
        CcuChecks checks{[this] { return now; },
                         [this](const CcuAuthority &) {
                             if (onPermit)
                                 onPermit();
                             return permit;
                         },
                         [this](const CcuAuthority &, const CcuIntent &) { return approve; }};
        g = std::make_unique<StationCcuEgressGate>(dir.path, "site", graph, checks, anchor, provision);
    }
    void start() {
        boot();
        CHECK(g->healthy() && !g->isOpen());
        CHECK(g->registerAdapter(adapter));
        CHECK(g->open(a));
    }
    CcuId accepted(CcuIntent i = intent()) {
        auto s = g->select(a, i, 50);
        CHECK(s);
        auto t = g->execute(s, a, i);
        CHECK(t);
        return t;
    }
    void next() {
        ++a.term;
        ++a.leaseEpoch;
        a.leaseToken += "x";
        permit.exclusiveLease = a;
    }
};
void sboAndGroups() {
    Rig f;
    f.start();
    auto &g = *f.g;
    auto i = intent();
    auto s = g.select(f.a, i, 5);
    CHECK(s && f.adapter->calls == 0);
    for (const char *channel : {"104-alias", "MMS", "local-ramp", "one-shot-test"})
        for (auto res : {q, p, cluster})
            CHECK(!g.select(f.a, intent(res, channel), 9));
    for (int n = 0; n < 6; ++n) {
        auto changed = i;
        if (n == 0)
            changed.sessionId = "s2";
        if (n == 1)
            changed.subjectId = "other";
        if (n == 2)
            changed.command.target += 1;
        if (n == 3)
            ++changed.command.qualifier;
        if (n == 4)
            changed.command.resource = q;
        if (n == 5)
            ++changed.commandDeadlineMonoMs;
        CHECK(!g.execute(s, f.a, changed));
    }
    for (int n = 0; n < 6; ++n) {
        auto a = f.a;
        if (n == 0)
            ++a.term;
        if (n == 1)
            ++a.mappingEpoch;
        if (n == 2)
            ++a.leaseEpoch;
        if (n == 3)
            a.leaseToken += "x";
        if (n == 4)
            ++a.clockEpoch;
        if (n == 5)
            a.ownerId = "follower";
        CHECK(!g.execute(s, a, i));
    }
    f.now += 5;
    CHECK(!g.execute(s, f.a, i));
    s = g.select(f.a, i, 50);
    CHECK(s);
    g.disconnect(i.sessionId);
    CHECK(!g.execute(s, f.a, i));
    s = g.select(f.a, i, 50);
    CHECK(s);
    std::array<CcuId, 12> ids{};
    std::vector<std::thread> threads;
    for (auto &e : ids)
        threads.emplace_back([&g, s, &f, &i, &e] { e = g.execute(s, f.a, i); });
    for (auto &t : threads)
        t.join();
    for (auto id : ids)
        CHECK(id && id == ids[0]);
    CHECK(f.adapter->calls == 0);
    auto unknown = intent(unmapped);
    CHECK(!g.select(f.a, unknown, 50));
    CHECK(g.select(f.a, intent(isolated), 50));
    std::atomic<unsigned> successes{0};
    threads.clear();
    for (int n = 0; n < 10; ++n)
        threads.emplace_back([&] {
            if (g.dispatch(ids[0], f.a, "73"))
                ++successes;
        });
    for (auto &t : threads)
        t.join();
    CHECK(successes == 1 && f.adapter->calls == 1 && g.execute(s, f.a, i) == ids[0]);
    CHECK(g.reconcile(ids[0], receipt(ids[0])) && g.query(ids[0])->state == "ConfirmedUnstable");
    CHECK(!g.select(f.a, i, 1));
    CHECK(!g.finish(ids[0], false, "unrelated"));
    CHECK(g.finish(ids[0], false, "stable-" + std::to_string(ids[0])));
    CHECK(g.select(f.a, i, 1));
    g.disconnect(i.sessionId);
    CHECK(g.select(f.a, unknown, 30));
    CHECK(!g.select(f.a, intent(isolated), 50));
}
void allocations() {
    Rig f;
    f.start();
    auto i = intent();
    i.steps = {{q, 1.25, 1}, {isolated, 1, 2}};
    auto t = f.accepted(i);
    auto &g = *f.g;
    CHECK(!g.select(f.a, intent(isolated), 20) && !g.dispatch(t, f.a) && !g.child(t, 1, f.a));
    auto c = g.child(t, 0, f.a);
    CHECK(c && g.child(t, 0, f.a) == c && g.query(c)->parentTxId == t);
    CHECK(!g.child(t, 1, f.a) && g.dispatch(c, f.a, "73") && g.markUnknown(c, "timeout"));
    CHECK(!g.finish(t, true, "approved-abort-" + std::to_string(t)) && !g.child(t, 1, f.a));
    CHECK(g.child(t, 0, f.a) == c && !g.dispatch(c, f.a));
    CHECK(!g.select(f.a, intent(q, "ramp"), 50));
    CHECK(g.reconcile(c, receipt(c, EvidenceKind::AttributableDeviceSeq)));
    auto d = g.child(t, 1, f.a);
    CHECK(d && d != c && g.dispatch(d, f.a));
    CHECK(g.reconcile(d, receipt(d, EvidenceKind::CertifiedTerminalReadback)));
    CHECK(g.hasExecutedReceipt(c) && g.hasExecutedReceipt(d) && g.hasExecutedReceipt(t));
    CHECK(g.query(t)->state == "ConfirmedUnstable" && !g.select(f.a, intent(q), 50));
    CHECK(g.finish(t, false, "stable-" + std::to_string(t)));
    CHECK(g.select(f.a, intent(q), 50) && f.adapter->calls == 2);
}
void commandDeadlines() {
    auto i = intent();
    i.commandDeadlineMonoMs = 1050;
    {
        Rig f;
        f.a.leaseUntilMonoMs = f.permit.exclusiveLease.leaseUntilMonoMs = 1040;
        f.start();
        auto tx = f.accepted(i);
        f.now = 1040;
        CHECK(f.g->query(tx)->state == "ProvenNotSent" && !f.adapter->calls);
    }
    for (bool plan : {false, true}) {
        Rig f;
        f.start();
        auto request = i;
        if (plan) request.steps = {{q, 1.25, 1}, {isolated, 1, 2}};
        auto root = f.accepted(request);
        auto tx = plan ? f.g->child(root, 0, f.a) : root;
        f.now = 1049;
        f.approve = false;
        CHECK(tx && !f.g->dispatch(tx, f.a) && f.g->query(tx)->state == "Accepted");
        f.approve = true;
        f.now = 1050;
        CHECK(f.g->query(tx)->state == "ProvenNotSent" && f.g->query(root)->state == "ProvenNotSent");
        CHECK(f.g->select(f.a, intent(q), 80) && !f.adapter->calls);
        f.now = 1051;
        CHECK(!f.g->dispatch(tx, f.a) && !f.g->query(tx)->attemptNo);
    }
    {
        Rig f;
        f.start();
        auto missing = i;
        missing.commandDeadlineMonoMs = 0;
        CHECK(!f.g->select(f.a, missing, 80));
        auto s = f.g->select(f.a, i, 80);
        auto tx = f.g->execute(s, f.a, i);
        CHECK(tx);
        f.now = 1050; // Select and lease would both still be valid
        CHECK(!f.g->dispatch(tx, f.a) && f.adapter->calls == 0 && f.g->query(tx)->attemptNo == 0);
        SqlReader db(f.dir.path / "ledger.db");
        auto rows = db.run("SELECT state,attemptNo,reason FROM tx_ledger WHERE txId=" + std::to_string(tx) +
                           " ORDER BY logSeq");
        CHECK((rows == std::vector<std::string>{"Accepted", "0", "select-consumed",
                                                "ProvenNotSent", "0", "command-deadline-expired"}));
        CHECK(f.g->execute(s, f.a, i) == tx); // history is not a new intent
        CHECK(f.g->select(f.a, intent(q, "MMS"), 80)); // same physical conflict domain, no revoke/reopen
    }
    {
        Rig f;
        f.start();
        auto s = f.g->select(f.a, i, 5);
        auto tx = f.g->execute(s, f.a, i);
        f.now = 1049; // already accepted: the expired SBO window does not invalidate the command
        CHECK(tx && f.g->dispatch(tx, f.a) && f.adapter->calls == 1);
    }
    {
        Rig f;
        f.start();
        auto plan = i;
        plan.steps = {{q, 1.25, 1}, {isolated, 1, 2}};
        auto s = f.g->select(f.a, plan, 80);
        auto root = f.g->execute(s, f.a, plan);
        auto c = f.g->child(root, 0, f.a);
        CHECK(c && f.g->dispatch(c, f.a, "73") && f.g->markUnknown(c, "timeout"));
        f.now = 1050;
        CHECK(f.g->query(c)->state == "Unknown" && !f.g->select(f.a, intent(q), 80));
        CHECK(f.g->reconcile(c, receipt(c, EvidenceKind::AttributableDeviceSeq)));
        CHECK(f.g->query(c)->state == "Completed" && f.g->child(root, 0, f.a) == c);
        CHECK(!f.g->child(root, 1, f.a) && !f.g->select(f.a, intent(q), 80) && f.adapter->calls == 1);
        CHECK(f.g->revoke() && f.g->query(root)->state == "Accepted"); // incomplete plan, still reserved
    }
    for (bool childReservation : {false, true}) {
        Rig f;
        auto witness = std::make_shared<Witness>();
        f.anchor = witness;
        f.start();
        auto plan = i;
        if (childReservation)
            plan.steps = {{q, 1.25, 1}};
        auto s = f.g->select(f.a, plan, 80);
        auto root = f.g->execute(s, f.a, plan);
        CHECK(root);
        f.now = 1049;
        witness->afterNextAdvance = [&](const auto &head) {
            SqlReader db(f.dir.path / "ledger.db");
            auto row = db.run("SELECT state,digest FROM tx_ledger ORDER BY logSeq DESC LIMIT 1");
            CHECK(row.size() == 2 && row[0] == (childReservation ? "Accepted" : "MaybeSent") &&
                  row[1] == head.digest);
            f.now = 1050;
        };
        if (childReservation)
            CHECK(!f.g->child(root, 0, f.a));
        else
            CHECK(!f.g->dispatch(root, f.a));
        auto tx = childReservation ? f.g->child(root, 0, f.a) : root;
        CHECK(tx && f.now == 1050 && !f.g->dispatch(tx, f.a) && f.adapter->calls == 0);
        CHECK(f.g->query(tx)->state == "ProvenNotSent");
        SqlReader db(f.dir.path / "ledger.db");
        auto states = db.run("SELECT state FROM tx_ledger WHERE txId=" + std::to_string(tx) +
                             " ORDER BY logSeq DESC LIMIT 1");
        CHECK(states == std::vector<std::string>{"ProvenNotSent"});
    }
}
void durability() {
    Rig f;
    auto witness = std::make_shared<Witness>();
    f.anchor = witness;
    f.start();
    auto t = f.accepted();
    f.adapter->during = [&](const PhysicalAttempt &at) {
        SqlReader db(f.dir.path / "ledger.db");
        auto r = db.run("SELECT state,attemptNo,txId,mappingDigest,deviceCommandSeq,conflictSet,digest FROM "
                        "tx_ledger ORDER BY logSeq DESC LIMIT 1");
        CHECK(r.size() == 7 && r[0] == "MaybeSent" && r[1] == "1" && r[2] == std::to_string(t) &&
              r[3] == f.a.mappingDigest && r[4] == "73" && r[5].find("pcs1") != r[5].npos &&
              r[6] == witness->head->digest && at.txId == t);
    };
    CHECK(f.g->dispatch(t, f.a, "73"));
    Rig disk;
    disk.start();
    t = disk.accepted();
    SqlReader db(disk.dir.path / "ledger.db");
    db.run("BEGIN IMMEDIATE");
    CHECK(!disk.g->dispatch(t, disk.a) && disk.adapter->calls == 0 && !disk.g->healthy());
    db.run("ROLLBACK");
    // Real kernel file-size failure on the next WAL frame (no mock SQLite and no host filesystem fills).
    Rig full;
    full.start();
    auto unattempted = full.accepted();
    struct rlimit oldLimit{};
    CHECK(getrlimit(RLIMIT_FSIZE, &oldLimit) == 0);
    auto priorSignal = std::signal(SIGXFSZ, SIG_IGN);
    CHECK(priorSignal != SIG_ERR);
    auto limited = oldLimit;
    limited.rlim_cur = 1;
    CHECK(setrlimit(RLIMIT_FSIZE, &limited) == 0);
    auto delivered = full.g->dispatch(unattempted, full.a);
    CHECK(setrlimit(RLIMIT_FSIZE, &oldLimit) == 0 && std::signal(SIGXFSZ, priorSignal) != SIG_ERR);
    CHECK(!delivered && !full.g->healthy() && full.adapter->calls == 0);
    full.g.reset();
    full.boot(false);
    CHECK(full.g->healthy() && full.g->query(unattempted)->state == "ProvenNotSent");
    Rig failed;
    auto w = std::make_shared<Witness>();
    failed.anchor = w;
    failed.start();
    t = failed.accepted();
    w->fail = true;
    CHECK(!failed.g->dispatch(t, failed.a) && !failed.g->healthy() && failed.adapter->calls == 0);
    failed.g.reset();
    w->fail = false;
    failed.boot(false);
    CHECK(!failed.g->healthy() && !failed.g->isOpen());
}
void staleDisk() {
    Rig f;
    f.start();
    auto t = f.accepted();
    Temp snap;
    // VACUUM INTO takes a consistent SQLite snapshot, including committed WAL frames.
    SqlReader(f.dir.path / "ledger.db").run("VACUUM INTO '" + (snap.path / "old").string() + "'");
    CHECK(f.g->dispatch(t, f.a, "73"));
    f.g.reset();
    fs::copy_file(snap.path / "old", f.dir.path / "ledger.db", fs::copy_options::overwrite_existing);
    CHECK(chmod((f.dir.path / "ledger.db").c_str(), 0600) == 0);
    f.boot(false);
    CHECK(!f.g->healthy() && !f.g->isOpen());
    CHECK(f.g->registerAdapter(f.adapter));
    f.next();
    CHECK(!f.g->open(f.a) && !f.g->select(f.a, intent(), 10));
    Rig corrupt;
    corrupt.start();
    corrupt.accepted();
    corrupt.g.reset();
    SqlReader(corrupt.dir.path / "ledger.db")
        .run("UPDATE tx_ledger SET state='Completed' WHERE state='Accepted'");
    corrupt.boot(false);
    CHECK(!corrupt.g->healthy());
    Rig unsafe;
    fs::create_symlink("/dev/null", unsafe.dir.path / "ledger.db-wal");
    unsafe.boot();
    CHECK(!unsafe.g->healthy());
    Rig uncommissioned;
    uncommissioned.boot(false);
    CHECK(!uncommissioned.g->healthy());
}
// Export only the independently witnessed head over a pipe. _exit deliberately skips gate/SQLite destructors.
struct CrashObservation {
    CcuId tx, related, term, logSeq;
    char digest[64];
};
void crashRecovery() {
    Rig f;
    int fd[2];
    CHECK(pipe(fd) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(fd[0]);
        auto witness = std::make_shared<Witness>();
        f.anchor = witness;
        f.start();
        auto t = f.accepted();
        auto selected = f.g->select(f.a, intent(isolated), 50);
        CHECK(selected && f.g->dispatch(t, f.a, "73"));
        auto w = witness->read();
        CHECK(w);
        CrashObservation o{t, selected, w->term, w->logSeq, {}};
        std::copy_n(w->digest.begin(), 64, o.digest);
        CHECK(write(fd[1], &o, sizeof(o)) == sizeof(o));
        _exit(0);
    }
    close(fd[1]);
    CrashObservation o{};
    CHECK(read(fd[0], &o, sizeof(o)) == sizeof(o));
    close(fd[0]);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    auto witness = std::make_shared<Witness>();
    witness->head = CcuWatermark{"site", o.term, o.logSeq, {o.digest, 64}};
    f.anchor = witness;
    f.boot(false);
    CHECK(f.g->healthy() && !f.g->isOpen() && f.g->query(o.tx)->state == "Unknown");
    CHECK(f.g->registerAdapter(f.adapter));
    CHECK(!f.g->open(f.a));
    f.next();
    CHECK(f.g->open(f.a));
    CHECK(!f.g->execute(o.related, f.a, intent(isolated)));
    for (auto source : {"104", "MMS", "ramp", "one-shot"}) {
        auto i = intent(q, source);
        i.sessionId = "new";
        CHECK(!f.g->select(f.a, i, 50));
    }
    CHECK(!f.g->dispatch(o.tx, f.a));
    auto e = receipt(o.tx);
    for (auto k : {EvidenceKind::SameValueTelemetry, EvidenceKind::LateTelemetry,
                   EvidenceKind::TransportAckOnly, EvidenceKind::TimedOut, EvidenceKind::Disconnected,
                   EvidenceKind::LocalQueueCleared, EvidenceKind::OperatorObservation}) {
        e.kind = k;
        CHECK(f.g->reconcile(o.tx, e).code == ReconcileCode::UnsupportedEvidence &&
              !f.g->select(f.a, intent(), 50));
    }
    e = receipt(o.tx);
    ++e.txId;
    CHECK(!f.g->reconcile(o.tx, e));
    e = receipt(o.tx);
    ++e.attemptNo;
    CHECK(!f.g->reconcile(o.tx, e));
    e = receipt(o.tx, EvidenceKind::AttributableDeviceSeq);
    e.deviceCommandSeq = "other";
    CHECK(!f.g->reconcile(o.tx, e));
    CHECK(f.g->revoke());
    f.adapter->verifiedDrain = false;
    e = receipt(o.tx, EvidenceKind::MatchedTerminalReceipt, TerminalResult::ProvenNotSent);
    CHECK(!f.g->reconcile(o.tx, e));
    f.adapter->verifiedDrain = true;
    CHECK(f.g->reconcile(o.tx, e));
    CHECK(f.g->query(o.tx)->state == "ProvenNotSent");
    CHECK(!f.g->select(f.a, intent(), 50) && !f.g->open(f.a));
    f.next();
    CHECK(f.g->open(f.a) && f.g->select(f.a, intent(), 50) && f.adapter->calls == 0);
}
void finalChildCrashRecovery() {
    Rig f;
    int fd[2];
    CHECK(pipe(fd) == 0);
    auto pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(fd[0]);
        auto witness = std::make_shared<Witness>();
        f.anchor = witness;
        f.start();
        auto i = intent();
        i.steps = {{q, 1.25, 1}, {isolated, 1, 2}};
        auto root = f.accepted(i);
        auto first = f.g->child(root, 0, f.a);
        CHECK(first && f.g->dispatch(first, f.a) && f.g->reconcile(first, receipt(first)));
        auto last = f.g->child(root, 1, f.a);
        CHECK(last && f.g->dispatch(last, f.a));
        witness->afterNextAdvance = [&](const auto &head) {
            SqlReader db(f.dir.path / "ledger.db");
            auto row = db.run("SELECT state,txId,digest FROM tx_ledger ORDER BY logSeq DESC LIMIT 1");
            CHECK((row == std::vector<std::string>{"Completed", std::to_string(last), head.digest}));
            CrashObservation o{last, root, head.term, head.logSeq, {}};
            std::copy_n(head.digest.begin(), 64, o.digest);
            CHECK(write(fd[1], &o, sizeof(o)) == sizeof(o));
            _exit(75); // final child is witnessed; no opportunity to update its parent
        };
        f.g->reconcile(last, receipt(last));
        _exit(1);
    }
    close(fd[1]);
    CrashObservation o{};
    CHECK(read(fd[0], &o, sizeof(o)) == sizeof(o));
    close(fd[0]);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 75);
    auto witness = std::make_shared<Witness>();
    witness->head = CcuWatermark{"site", o.term, o.logSeq, {o.digest, 64}};
    f.anchor = witness;
    f.boot(false);
    const auto root = o.related;
    CHECK(f.g->healthy() && !f.g->isOpen() && f.g->query(o.tx)->state == "Completed");
    CHECK(f.g->query(root)->state == "ConfirmedUnstable");
    f.next();
    CHECK(f.g->registerAdapter(f.adapter) && f.g->open(f.a));
    CHECK(!f.g->finish(root, false, "unverified") && !f.g->select(f.a, intent(isolated), 20));
    CHECK(f.g->finish(root, false, "stable-" + std::to_string(root)));
    CHECK(f.g->select(f.a, intent(isolated), 20));
    CHECK(f.adapter->calls == 0);
}
void revokeBarrier() {
    Rig f;
    f.boot();
    auto bad = std::make_shared<Adapter>();
    bad->hidden = true;
    CHECK(!f.g->registerAdapter(bad));
    bad->hidden = false;
    bad->cancel = false;
    CHECK(!f.g->registerAdapter(bad));
    CHECK(f.g->registerAdapter(f.adapter) && f.g->open(f.a));
    auto t = f.accepted();
    auto waiting = f.accepted(intent(isolated));
    std::mutex m;
    std::condition_variable cv;
    bool entered = false, release = false;
    std::atomic<bool> returned{false};
    f.adapter->during = [&](const auto &) {
        std::unique_lock<std::mutex> l(m);
        entered = true;
        cv.notify_all();
        cv.wait(l, [&] { return release; });
    };
    std::thread active([&] { CHECK(f.g->dispatch(t, f.a)); });
    {
        std::unique_lock<std::mutex> l(m);
        cv.wait(l, [&] { return entered; });
    }
    std::thread revoke([&] {
        CHECK(f.g->revoke());
        returned = true;
    });
    while (f.g->isOpen())
        std::this_thread::yield();
    CHECK(!returned);
    std::vector<std::thread> queued;
    for (int i = 0; i < 10; ++i)
        queued.emplace_back([&] { CHECK(!f.g->dispatch(waiting, f.a)); });
    {
        std::lock_guard<std::mutex> l(m);
        release = true;
        cv.notify_all();
    }
    active.join();
    revoke.join();
    for (auto &th : queued)
        th.join();
    CHECK(returned && f.adapter->calls == 1 && f.g->query(t)->state == "Unknown" &&
          f.g->query(waiting)->state == "ProvenNotSent");
    CHECK(!f.g->open(f.a));
    auto old = f.a;
    f.next();
    CHECK(f.g->open(f.a));
    CHECK(!f.g->dispatch(t, old) && !f.g->dispatch(waiting, old));
}
void generationsAndFaults() {
    Rig f;
    f.start();
    // Second live owner of the same directory is never admitted, even with the correct anchor.
    StationCcuEgressGate second(f.dir.path, "site", ConflictGraph(1, f.a.mappingDigest), {}, f.anchor);
    CHECK(!second.healthy());
    auto id = f.accepted();
    f.approve = false;
    CHECK(!f.g->dispatch(id, f.a) && f.adapter->calls == 0);
    f.approve = true;
    f.adapter->during = [](const auto &) { throw std::runtime_error("link"); };
    CHECK(!f.g->dispatch(id, f.a, "73") && f.g->query(id)->state == "Unknown");
    CHECK(!f.g->select(f.a, intent(q), 50));
    CHECK(f.g->revoke());
    auto drains = SqlReader(f.dir.path / "ledger.db")
                      .run("SELECT evidence FROM tx_ledger WHERE reason='revoked-local-drain' AND "
                           "state='Gate' ORDER BY logSeq DESC LIMIT 1");
    CHECK(drains.size() == 1 && drains[0].find("2:712:722:73") != std::string::npos);
    f.next();
    f.a.mappingEpoch = 2;
    f.a.mappingDigest = std::string(64, 'b');
    f.permit.exclusiveLease = f.a;
    CHECK(!f.g->open(f.a)); // cannot use an old graph with new mapping permissions
    f.g.reset();
    f.boot(false);
    CHECK(f.g->registerAdapter(f.adapter) && f.g->open(f.a));
    CHECK(!f.g->select(f.a, intent(isolated), 50)); // old unresolved topology -> station-wide reservation
    auto e = receipt(id, EvidenceKind::MatchedTerminalReceipt, TerminalResult::Rejected);
    f.adapter->drained = false;
    CHECK(!f.g->reconcile(id, e));
    f.adapter->drained = true;
    CHECK(f.g->reconcile(id, e) && f.g->query(id)->state == "Rejected");
    CHECK(f.g->select(f.a, intent(isolated), 50));
    CHECK(f.g->revoke());
    f.next();
    f.a.mappingEpoch = 1;
    f.permit.exclusiveLease = f.a;
    f.g.reset();
    f.boot(false);
    CHECK(f.g->registerAdapter(f.adapter) && !f.g->open(f.a));
}
void handoffRace() {
    for (int mode : {0, 1, 2, 3}) {
        Rig f;
        f.permit.exclusiveLease.leaseUntilMonoMs = f.a.leaseUntilMonoMs = mode == 0 ? 1020 : 1100;
        f.start();
        auto i = intent();
        i.commandDeadlineMonoMs = 1050;
        auto tx = f.accepted(i);
        std::thread revoke;
        CHECK(!f.g->dispatchChecked(tx, f.a, {}, [&](const auto &, const auto &) {
            if (mode == 1) {
                revoke = std::thread([&] { CHECK(f.g->revoke()); });
                while (f.g->isOpen())
                    std::this_thread::yield();
            } else if (mode == 3)
                f.permit.safetyUntilMonoMs = f.now;
            else
                f.now = mode == 0 ? 1020 : 1050;
            return true;
        }));
        if (revoke.joinable())
            revoke.join();
        CHECK(!f.adapter->calls && f.g->query(tx)->state == "ProvenNotSent");
    }
    Rig f;
    f.start();
    auto i = intent();
    i.commandDeadlineMonoMs = 1010;
    auto tx = f.accepted(i);
    f.now = 1010;
    f.approve = false;
    CHECK(!f.g->dispatch(tx, f.a) && f.g->query(tx)->attemptNo == 0 &&
          f.g->query(tx)->state == "ProvenNotSent");
    f.approve = true;
    i.commandDeadlineMonoMs = 1020;
    auto pending = f.accepted(i);
    CHECK(f.g->dispatch(pending, f.a) && f.g->markUnknown(pending, "lost"));
    f.now = 1020;
    CHECK(!f.g->dispatch(pending, f.a) && !f.g->select(f.a, intent(q), 20));
    f.g.reset();
    f.boot(false);
    CHECK(f.g->query(tx)->state == "ProvenNotSent" && f.g->query(pending)->state == "Unknown");
}
void p0LiveGuards() {
    for (int n = 0; n < 10; ++n) {
        Rig f;
        f.start();
        auto id = f.accepted();
        int checks = 0;
        // Revoke one necessary condition AFTER durable MaybeSent, immediately before handoff.
        f.onPermit = [&] {
            if (++checks != 2)
                return;
            switch (n) {
            case 0:
                f.clock.invalidate();
                break;
            case 1:
                f.permit.safety.network.allowNewCommands = false;
                break;
            case 2:
                f.permit.safety.ups.allowNewDispatch = false;
                break;
            case 3:
                f.permit.protectionAllows = false;
                break;
            case 4:
                f.now = f.a.leaseUntilMonoMs;
                break;
            case 5:
                f.permit.safety.ups.watchdogBlocked = true;
                break;
            case 6:
                f.permit.exclusiveLease.leaseToken = "retired";
                break;
            case 7:
                ++f.permit.exclusiveLease.mappingEpoch;
                break;
            case 8:
                f.permit.fencingEffective = false;
                break;
            default:
                f.permit.safetyUntilMonoMs = f.now;
            }
        };
        CHECK(!f.g->dispatch(id, f.a) && checks == 2 && f.adapter->calls == 0 &&
              f.g->query(id)->state == "ProvenNotSent");
    }
}
} // namespace
int main() {
    sboAndGroups();
    allocations();
    commandDeadlines();
    durability();
    staleDisk();
    crashRecovery();
    finalChildCrashRecovery();
    revokeBarrier();
    handoffRace();
    generationsAndFaults();
    p0LiveGuards();
    std::cout << "CCU durable egress invariants passed\n";
}
