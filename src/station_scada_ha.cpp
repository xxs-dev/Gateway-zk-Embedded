#include "edge_gateway/station_scada_ha.hpp"
#include "station_telemetry_db.hpp"
#include <algorithm>
#include <filesystem>
#include <set>
#include <stdexcept>

namespace edge_gateway::scada {
namespace wire = telemetry::detail;
using wire::Database;
using wire::Transaction;
namespace {
bool node(const std::string &s) {
    return !s.empty() && s.size() <= 63 && s[0] >= 'a' && s[0] <= 'z' &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == s.npos;
}
bool granted(const Authority &a, const Term &term, bool outlet = false) {
    return a.quorum && a.writer == term && (!outlet || a.sender == term);
}
struct State {
    Term owner;
    std::string standby, system, package, deployment;
    Number timeline, lsn, takeoverWalFloorLsn;
    Number floor() const { return std::max(lsn, takeoverWalFloorLsn); }
    bool vip, rebuilt;
};
std::string replicaRefusal(const Replica &r, const State &s) {
    if (!r.approvedSync || r.node != s.standby)
        return "not-approved-sync-replica";
    if (r.systemId != s.system)
        return "system-id-mismatch";
    if (!r.completeHistory || r.missingSegment || r.diverged || r.recoveryError)
        return "unsafe-wal-history";
    Number parent = s.timeline, floor = s.floor();
    for (auto step : r.history) {
        if (step.parent != parent || step.child <= parent || step.forkLsn < floor || step.forkLsn > r.replay)
            return "timeline-fork-or-gap";
        parent = step.child;
        floor = step.forkLsn;
    }
    if (parent != r.timeline)
        return "timeline-not-descendant";
    if (!r.durable || r.flush < s.floor() || r.replay > r.flush)
        return "flush-not-proven";
    if (r.replay < s.floor())
        return "replay-behind";
    return {};
}
Bytes batchId(Key k) {
    wire::validate(k);
    auto id = wire::group(k.source, k.bootEpoch);
    wire::put(id, k.batchSeq);
    return id;
}
Bytes businessKey(const Change &c) {
    Bytes id(1, static_cast<char>(c.action));
    if (c.action >= Action::Claim)
        id += batchId(c.batch);
    if (c.action < Action::Claim || c.action == Action::Attempt) {
        wire::positive(c.event);
        wire::put(id, c.event);
    }
    return id;
}
// Include types and lengths: two different row sets must not collapse by concatenation.
void appendRows(Bytes &out, const std::vector<wire::Row> &rows) {
    wire::put(out, rows.size());
    for (const auto &row : rows)
        for (const auto &value : row) {
            out.push_back(static_cast<char>(value.index()));
            if (auto n = std::get_if<Number>(&value))
                wire::put(out, *n);
            else {
                auto &bytes = std::get<Bytes>(value);
                wire::put(out, bytes.size());
                out += bytes;
            }
        }
}
} // namespace
bool operator==(const Term &x, const Term &y) { return x.epoch == y.epoch && x.node == y.node; }
std::string syncRefusal(const Wal &w, const Term &owner, const std::string &approved, Number floor) {
    if (!node(owner.node) || owner.epoch <= 0 || !(w.primary == owner) || !node(approved) ||
        approved == owner.node || w.synchronousStandbyNames != approved || w.flushSource != approved)
        return "wrong-term-or-sync-set";
    if (w.synchronousCommit != "on" && w.synchronousCommit != "remote_apply")
        return "not-durable-commit";
    if (!w.fsync || !w.walSpace || !w.connected || !w.flushKnown || floor < 0 || w.commitLsn <= floor ||
        w.localFlush < w.commitLsn || w.replicaFlush < w.commitLsn || w.replay < 0 || w.replay > w.replicaFlush)
        return "dual-flush-not-proven";
    if ((w.immediateRead || w.synchronousCommit == "remote_apply") && w.replay < w.commitLsn)
        return "await-replay";
    return {};
}
TelemetrySla telemetrySla(bool healthy, bool approved, Number watermark, Number lag, bool gap) {
    Service mode = Service::Blocked;
    if (watermark >= 0 && lag >= 0) {
        if (healthy)
            mode = Service::Async;
        else if (approved)
            mode = Service::SingleCopy;
    }
    return {mode, watermark, lag, gap || lag > 5000 || mode == Service::Blocked};
}
LeasedOutlet::LeasedOutlet(Witness w, telemetry::HandOff device)
    : authority_(std::move(w)), device_(std::move(device)) {}
bool LeasedOutlet::operator()(const Term &t, const Bytes &frame, const std::function<bool()> &withinWindow) const {
    return t.epoch > 0 && node(t.node) && authority_ && device_ && granted(authority_(), t, true) &&
           withinWindow && withinWindow() && device_(frame);
}
struct StationScadaHa::Impl {
    Database db;
    const std::string local, deployment;
    PackageStore package;
    Witness witness;
    telemetry::KeyRing &keys;
    telemetry::Clock clock;
    Impl(const std::string &path, std::string name, PackageStore p, Witness w,
         telemetry::KeyRing &k, telemetry::Clock c, Protection protection)
        : db(path), local(std::move(name)), deployment(std::move(protection.deploymentId)), package(std::move(p)),
          witness(std::move(w)), keys(k), clock(std::move(c)) {
        // One rollback-journal transaction spans the independent witness store and this node only.
        const auto &store = protection.path;
        wire::check(!deployment.empty() && store.size() > 1 && store.front() == '/' && store != path &&
                    store.find('\0') == store.npos);
        db.run("ATTACH DATABASE ? AS guard", {store});
        wire::check(!std::filesystem::equivalent(path, store));
        wire::check(db.run("PRAGMA guard.journal_mode=DELETE").at(0).bytes() == "delete");
        db.run("PRAGMA guard.synchronous=EXTRA");
        wire::check(db.run("PRAGMA guard.synchronous").at(0).n() == 3);
        Transaction tx(db);
        db.run("CREATE TABLE IF NOT EXISTS leader(id INTEGER PRIMARY KEY CHECK(id=1),owner,term,standby,"
               "system,digest,timeline,lsn,vip,rebuilt,deployment,walFloor)");
        db.run("CREATE TABLE IF NOT EXISTS guard.anchor(id INTEGER PRIMARY KEY CHECK(id=1),deployment,system,"
               "protectedTimeline,protectedLsn,walFloor,owner,term,digest,lastMs)");
        db.run("CREATE TABLE IF NOT EXISTS journal(k BLOB PRIMARY KEY,digest,lsn UNIQUE)");
        db.run("CREATE TABLE IF NOT EXISTS alarms(event INTEGER PRIMARY KEY,ack)");
        db.run("CREATE TABLE IF NOT EXISTS batches(g,seq,frame,attempts,handed,submitted,born,deadline,"
               "discarded,PRIMARY KEY(g,seq))");
        db.run("CREATE TABLE IF NOT EXISTS cursors(g BLOB PRIMARY KEY,watermark)");
        tx.commit();
    }
    State state() const {
        auto r = db.run("SELECT owner,term,standby,system,digest,timeline,lsn,vip,rebuilt,deployment,walFloor FROM leader").at(0);
        return {{r.bytes(), r.n(1)}, r.bytes(2), r.bytes(3), r.bytes(4), r.bytes(9),
                r.n(5), r.n(6), r.n(10), r.n(7) != 0, r.n(8) != 0};
    }
    bool anchored(const State &s) const {
        return deployment == s.deployment && !db.run(
            "SELECT 1 FROM guard.anchor WHERE deployment=? AND system=? AND protectedTimeline=? AND "
            "protectedLsn=? AND walFloor=? AND owner=? AND term=? AND digest=?",
            {deployment, s.system, s.timeline, s.lsn, s.takeoverWalFloorLsn, s.owner.node, s.owner.epoch, s.package}).empty();
    }
    Number tick() {
        auto now = wire::time(clock);
        wire::check(now >= db.run("SELECT lastMs FROM guard.anchor").at(0).n());
        db.run("UPDATE guard.anchor SET lastMs=?", {now});
        return now;
    }
    bool matchingPackage(const State &s) const {
        try {
            return package.verifiedDigest() == s.package;
        } catch (const std::exception &) {
            return false;
        }
    }
    View snapshot() const {
        auto s = state();
        auto a = witness();
        View v;
        v.registered = s.owner;
        v.timeline = s.timeline;
        v.protectedLsn = s.lsn;
        v.takeoverWalFloorLsn = s.takeoverWalFloorLsn;
        v.pending = db.run("SELECT count(*) FROM guard.head").at(0).n();
        v.rebuilt = s.rebuilt;
        v.writing = s.owner.node == local && granted(a, s.owner) && anchored(s) && matchingPackage(s);
        v.sending = v.writing && a.sender == s.owner && s.rebuilt && !v.pending;
        v.vip = s.vip && v.writing;
        auto alarms = db.run("SELECT event,ack FROM alarms ORDER BY event");
        auto batches = db.run("SELECT g,seq,frame,attempts,submitted,born,deadline,discarded FROM batches ORDER BY g,seq");
        for (auto &r : alarms) {
            v.active.push_back(r.n());
            if (r.n(1))
                v.acknowledgements.push_back(r.n());
        }
        for (auto &r : batches)
            if (r.n(4) || r.n(7)) {
                Bytes id = r.bytes();
                wire::put(id, r.n(1));
                (r.n(7) ? v.discarded : v.submitted).push_back(id);
            }
        Bytes projection;
        appendRows(projection, alarms);
        appendRows(projection, batches);
        appendRows(projection, db.run("SELECT g,watermark FROM cursors ORDER BY g"));
        appendRows(projection, db.run("SELECT k,digest,lsn FROM journal ORDER BY lsn"));
        v.restoredDigest = wire::sha(projection);
        return v;
    }
    Result lookup(const Bytes &key, const Bytes &digest) const {
        auto done = db.run("SELECT digest FROM journal WHERE k=?", {key});
        if (!done.empty())
            return done.front().bytes() == digest ? Result::Confirmed : Result::Rejected;
        auto todo = db.run("SELECT digest FROM guard.head WHERE k=?", {key});
        if (!todo.empty())
            return todo.front().bytes() == digest ? Result::Unconfirmed : Result::Rejected;
        return Result::Absent;
    }
    bool apply(const Change &c, Number born, Number deadline, bool retry) {
        if (c.action == Action::Activate) {
            db.run("INSERT INTO alarms VALUES(?,0)", {c.event});
            return true;
        }
        if (c.action == Action::Acknowledge) {
            db.run("UPDATE alarms SET ack=1 WHERE event=? AND ack=0", {c.event});
            return db.run("SELECT changes()").at(0).n() == 1;
        }
        if (c.action == Action::Audit || c.action == Action::Deduplicate)
            return true; // the journal is the unique record
        auto g = wire::group(c.batch.source, c.batch.bootEpoch);
        Number seq = c.batch.batchSeq;
        if (c.action == Action::Claim) {
            auto h = wire::header(c.frame);
            if (h.close || batchId(h.key) != batchId(c.batch))
                return false;
            wire::decode(c.frame, h, keys, wire::time(clock));
            db.run("INSERT OR IGNORE INTO cursors VALUES(?,0)", {g});
            db.run("INSERT INTO batches VALUES(?,?,?,0,0,0,?,?,0)", {g, seq, c.frame, born, deadline});
            return true;
        }
        if (c.action == Action::Attempt)
            db.run("UPDATE batches SET attempts=?,handed=0 WHERE g=? AND seq=? AND attempts=? AND submitted=0 AND discarded=0",
                   {c.event, g, seq, c.event - 1});
        else if (c.action == Action::Submit)
            // A protected Submit was staged only after the device accepted this batch. The
            // replica can predate the local handed bit, but not the confirmed attempt.
            db.run("UPDATE batches SET submitted=1 WHERE g=? AND seq=? AND attempts>0 AND (handed>0 OR ?) "
                   "AND submitted=0 AND discarded=0", {g, seq, Number(retry)});
        else if (c.action == Action::Advance)
            db.run("UPDATE cursors SET watermark=? WHERE g=? AND watermark=? AND EXISTS"
                   "(SELECT 1 FROM batches WHERE g=? AND seq=? AND submitted=1)", {seq, g, seq - 1, g, seq});
        else
            return false;
        return db.run("SELECT changes()").at(0).n() == 1;
    }
};
StationScadaHa::StationScadaHa(const std::string &path, std::string name, PackageStore p, Witness w,
                               telemetry::KeyRing &keys, telemetry::Clock clock, Protection protection)
    : impl_(new Impl(path, std::move(name), std::move(p), std::move(w), keys, std::move(clock), std::move(protection))) {}
StationScadaHa::~StationScadaHa() = default;
void StationScadaHa::commission(Term t, std::string standby, std::string system, Number timeline) {
    auto &i = *impl_;
    Transaction tx(i.db);
    wire::check(t.node == i.local && node(t.node) && node(standby) && t.node != standby && t.epoch > 0 && timeline > 0 &&
                !system.empty() && granted(i.witness(), t));
    auto digest = i.package.verifiedDigest();
    // A missing head table on recovery must never be interpreted as an empty queue.
    i.db.run("CREATE TABLE guard.head(id INTEGER PRIMARY KEY CHECK(id=1),k,digest,born,deadline)");
    i.db.run("INSERT INTO guard.anchor VALUES(1,?,?,?,0,0,?,?,?,0)",
             {i.deployment, system, timeline, t.node, t.epoch, digest});
    i.db.run("INSERT INTO leader VALUES(1,?,?,?,?,?,?,0,0,1,?,0)",
             {t.node, t.epoch, standby, system, digest, timeline, i.deployment});
    tx.commit();
}
std::string StationScadaHa::promote(const Promotion &p) {
    auto &i = *impl_;
    Transaction tx(i.db);
    auto s = i.state();
    const auto &r = p.candidate;
    auto a = i.witness();
    if (i.local != r.node || !a.quorum || !a.dbIsolated || !a.outletClosed || !(a.fenced == s.owner) || !(p.previous == s.owner) ||
        !(a.writer == Term{}) || !(a.sender == Term{}) || a.successor.node != r.node || a.successor.epoch <= s.owner.epoch)
        return "arbitration-or-fencing-missing";
    if (!s.rebuilt || p.protectedLsn != s.lsn || p.newTimeline <= r.timeline)
        return "unprotected-or-stale-replica";
    if (!i.anchored(s))
        return "protected-anchor-mismatch";
    auto reason = replicaRefusal(r, s);
    if (!reason.empty())
        return reason;
    if (s.package != p.protectedPackageDigest || !i.matchingPackage(s))
        return "signed-package-digest-mismatch";
    if (p.planned && (!p.consumersDrained || !p.watermarksMatched ||
        !i.db.run("SELECT 1 FROM guard.head UNION ALL SELECT 1 FROM batches b JOIN cursors c ON b.g=c.g "
                  "WHERE b.seq>c.watermark LIMIT 1").empty()))
        return "failback-not-drained";
    // replicaRefusal proves every ancestor fork <= replay <= flush, even above the business LSN.
    const Number floor = std::max({s.floor(), r.flush, r.replay});
    i.db.run("UPDATE leader SET owner=?,term=?,standby=?,timeline=?,walFloor=?,vip=0,rebuilt=0",
             {r.node, a.successor.epoch, s.owner.node, p.newTimeline, floor});
    i.db.run("UPDATE guard.anchor SET owner=?,term=?,protectedTimeline=?,walFloor=?",
             {r.node, a.successor.epoch, p.newTimeline, floor});
    tx.commit();
    return {};
}
bool StationScadaHa::rejoin(const Term &t, const Replica &r, bool rebuilt) {
    auto &i = *impl_;
    Transaction tx(i.db);
    auto s = i.state();
    if (!rebuilt || i.local != t.node || !(s.owner == t) || !granted(i.witness(), t) || !replicaRefusal(r, s).empty() ||
        r.timeline != s.timeline || !i.anchored(s) || !i.matchingPackage(s))
        return false;
    i.db.run("UPDATE leader SET rebuilt=1");
    tx.commit();
    return true;
}
bool StationScadaHa::announce(const Term &t, const Probe &p) {
    auto &i = *impl_;
    Transaction tx(i.db);
    auto v = i.snapshot();
    bool ok = t == v.registered && v.writing && p.query && p.alarmDisplay && p.restoredDigest == v.restoredDigest;
    if (i.local == t.node && t == v.registered) {
        i.db.run("UPDATE leader SET vip=?", {Number(ok)});
        tx.commit();
    }
    return ok;
}
View StationScadaHa::view() const {
    Transaction tx(impl_->db);
    auto v = impl_->snapshot();
    tx.commit();
    return v;
}
Cursor StationScadaHa::cursor(const Key &k) const {
    auto rows = impl_->db.run("SELECT attempts,watermark,submitted,discarded,born,deadline FROM batches JOIN cursors USING(g) "
                              "WHERE g=? AND seq=?", {wire::group(k.source, k.bootEpoch), k.batchSeq});
    if (rows.empty())
        return {};
    auto &r = rows.front();
    return {r.n(), r.n(1), r.n(2) != 0, r.n(3) != 0, r.n(4), r.n(5)};
}
Result StationScadaHa::lookup(const Change &c) const {
    Transaction tx(impl_->db);
    Result result = impl_->lookup(businessKey(c), wire::sha(c.frame));
    tx.commit();
    return result;
}
Result StationScadaHa::commit(const Term &t, const Change &c, const Wal &wal) {
    auto &i = *impl_;
    Transaction tx(i.db);
    auto s = i.state();
    const bool outbound = c.action >= Action::Claim;
    if (t.node != i.local || !(t == s.owner) || !granted(i.witness(), t, outbound) || !i.anchored(s) ||
        !i.matchingPackage(s) || (c.action != Action::Claim && !c.frame.empty()) || c.frame.size() > wire::maxFrame)
        return Result::Rejected;
    auto key = businessKey(c), digest = wire::sha(c.frame);
    auto known = i.lookup(key, digest);
    if (known == Result::Confirmed || known == Result::Rejected)
        return known;
    // A single persistent head provides bounded backpressure. Never skip a timed-out key.
    auto head = i.db.run("SELECT born,deadline FROM guard.head");
    if ((known == Result::Absent && !head.empty()) || (wal.commitLsn > 0 && wal.commitLsn <= s.floor()))
        return Result::Rejected;
    Number born = 0, deadline = 0;
    if (c.action == Action::Claim) {
        auto now = i.tick();
        born = head.empty() ? now : head.front().n();
        deadline = head.empty() ? born + i.keys.windows().replayMs : head.front().n(1);
    }
    i.db.run("SAVEPOINT mutation");
    if (!i.apply(c, born, deadline, known == Result::Unconfirmed))
        return Result::Rejected;
    if (!s.rebuilt || !syncRefusal(wal, t, s.standby, s.floor()).empty()) {
        i.db.run("ROLLBACK TO mutation");
        i.db.run("RELEASE mutation");
        if (!granted(i.witness(), t, outbound))
            return Result::Rejected;
        if (head.empty())
            i.db.run("INSERT INTO guard.head VALUES(1,?,?,?,?)", {key, digest, born, deadline});
        tx.commit();
        return Result::Unconfirmed;
    }
    i.db.run("INSERT INTO journal VALUES(?,?,?)", {key, digest, wal.commitLsn});
    i.db.run("UPDATE leader SET lsn=?", {wal.commitLsn});
    i.db.run("UPDATE guard.anchor SET protectedLsn=?", {wal.commitLsn});
    i.db.run("DELETE FROM guard.head WHERE k=? AND digest=?", {key, digest});
    if (!granted(i.witness(), t, outbound))
        return Result::Rejected;
    tx.commit();
    return Result::Confirmed;
}
bool StationScadaHa::handOff(const Term &t, const Key &k, const Wal &wal, const LeasedOutlet &device) {
    auto &i = *impl_;
    auto current = cursor(k);
    if (current.submitted || current.discarded || current.attempts >= wire::maxNumber)
        return false;
    Change attempt{Action::Attempt, current.attempts + 1, k, {}};
    if (commit(t, attempt, wal) != Result::Confirmed)
        return false;
    // A crash after this point may result in a duplicate physical delivery, never a re-key.
    Transaction tx(i.db);
    auto s = i.state();
    auto g = wire::group(k.source, k.bootEpoch);
    auto rows = i.db.run("SELECT frame,born,deadline FROM batches WHERE g=? AND seq=? AND attempts=? AND submitted=0 "
                         "AND handed=0 AND discarded=0 AND NOT EXISTS(SELECT 1 FROM guard.head)", {g, k.batchSeq, attempt.event});
    if (rows.empty() || !(s.owner == t) || !s.rebuilt || !i.anchored(s) || !i.matchingPackage(s))
        return false;
    auto &frame = rows.front().bytes();
    auto h = wire::header(frame);
    if (h.close || batchId(h.key) != batchId(k))
        return false;
    if (!granted(i.witness(), t, true))
        return false;
    const auto withinWindow = [&] {
        const auto now = i.tick();
        wire::check(now >= rows.front().n(1));
        if (now < rows.front().n(2))
            return true;
        // Local loss accounting, not a successful Submit or a cross-zone acknowledgement.
        i.db.run("UPDATE batches SET discarded=1 WHERE g=? AND seq=?", {g, k.batchSeq});
        tx.commit();
        return false;
    };
    if (!withinWindow())
        return false;
    wire::decode(frame, h, i.keys, wire::time(i.clock));
    if (!device(t, frame, withinWindow))
        return false;
    i.db.run("UPDATE batches SET handed=? WHERE g=? AND seq=?", {t.epoch, g, k.batchSeq});
    tx.commit();
    return true;
}
namespace {
template <typename T>
Reconciliation compare(const std::vector<T> &expected, const std::vector<T> &actual) {
    std::set<T> missing(expected.begin(), expected.end()), seen;
    Reconciliation result;
    for (auto &key : actual) {
        if (!seen.insert(key).second)
            ++result.duplicates;
        else if (!missing.erase(key))
            ++result.unexpected;
    }
    result.missing = missing.size();
    return result;
}
} // namespace
StationScadaFailoverMetrics::StationScadaFailoverMetrics(Number start) : t0(start), last_(start) {
    if (start < 0)
        throw std::invalid_argument("negative injection time");
}
void StationScadaFailoverMetrics::observe(Number now, unsigned vip, unsigned writers, bool queryAndDisplay,
                                         bool synchronous, bool sent) {
    if (now < last_)
        throw std::invalid_argument("fault clock moved backwards");
    last_ = now;
    peakVip = std::max(peakVip, vip);
    peakWriters = std::max(peakWriters, writers);
    if (vip == 1 && writers == 1 && queryAndDisplay && !queryMs)
        queryMs = now - t0;
    if (writers == 1 && synchronous && !criticalMs)
        criticalMs = now - t0;
    if (writers == 1 && sent && !senderMs)
        senderMs = now - t0;
}
void StationScadaFailoverMetrics::reconcile(const View &before, const View &expected, const View &actual) {
    lostConfirmed = compare(before.acknowledgements, actual.acknowledgements).missing;
    alarms = compare(expected.acknowledgements, actual.acknowledgements);
    batches = compare(expected.submitted, actual.submitted);
}
bool StationScadaFailoverMetrics::meetsTargets() const {
    return queryMs && *queryMs <= 60000 && criticalMs && senderMs && lostConfirmed && !*lostConfirmed &&
           peakVip <= 1 && peakWriters <= 1 && alarms.exact() && batches.exact();
}
} // namespace edge_gateway::scada
