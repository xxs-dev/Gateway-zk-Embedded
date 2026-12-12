#include "station_telemetry_db.hpp"
#include <algorithm>

namespace edge_gateway::telemetry {
using namespace detail;
struct Receiver::Impl {
    Database db;
    KeyRing &keys;
    Clock clock;
    Impl(std::string path, KeyRing &k, Clock c) : db(path), keys(k), clock(std::move(c)) {
        Transaction tx(db);
        db.tick(clock);
        db.run("CREATE TABLE IF NOT EXISTS sources(g BLOB PRIMARY KEY,high,continuous,floor)");
        db.run("CREATE TABLE IF NOT EXISTS gaps(g,lo,hi,state,since,PRIMARY KEY(g,lo))");
        db.run("CREATE TABLE IF NOT EXISTS evidence(g,through,due,PRIMARY KEY(g,through))");
        db.run("CREATE TABLE IF NOT EXISTS inbox(g,seq,digest,at,PRIMARY KEY(g,seq))");
        db.run("CREATE TABLE IF NOT EXISTS quarantine(g,seq,digest,reason,PRIMARY KEY(g,seq,digest,reason))");
        db.run("CREATE TABLE IF NOT EXISTS outbox(g,seq,frame,born,state,keyId,attempt,PRIMARY KEY(g,seq))");
        db.run("CREATE TABLE IF NOT EXISTS events(g,seq,stream,frame,PRIMARY KEY(g,seq))");
        db.run("CREATE TABLE IF NOT EXISTS snapshots(g PRIMARY KEY,seq,frame)");
        db.run("CREATE TABLE IF NOT EXISTS revoked(keyId INTEGER PRIMARY KEY)");
        // Upgrade existing databases: quarantined keys and superseded snapshots must never retry.
        db.run("UPDATE outbox SET state=2 WHERE state=0 AND EXISTS(SELECT 1 FROM quarantine q "
               "WHERE q.g=outbox.g AND q.seq=outbox.seq AND reason=1)");
        db.run("UPDATE outbox SET state=3 WHERE state=0 AND seq<(SELECT seq FROM snapshots WHERE g=outbox.g)");
        tx.commit();
    }
    void gap(const Bytes &g, Number lo, Number hi, GapState state, Number since) {
        if (lo <= hi)
            db.run("INSERT INTO gaps VALUES(?,?,?,?,?)", {g, lo, hi, Number(state), since});
    }
    void extend(const Bytes &g, Number seq, Number now, GapState state = GapState::Pending) {
        db.run("INSERT OR IGNORE INTO sources VALUES(?,0,0,0)", {g});
        auto high = db.run("SELECT high FROM sources WHERE g=?", {g}).at(0).n();
        if (seq <= high)
            return;
        gap(g, high + 1, seq, state, now);
        db.run("UPDATE sources SET high=? WHERE g=?", {seq, g});
    }
    // Split intervals, never enumerate the absent sequence space. Only a receipt erases a hole.
    void mark(const Bytes &g, Number first, Number last, std::optional<GapState> state, Number now) {
        for (const auto &r :
             db.run("SELECT lo,hi,state,since FROM gaps WHERE g=? AND lo<=? AND hi>=?", {g, last, first})) {
            auto prev = GapState(r.n(2));
            if (prev == GapState::Compromised || prev == GapState::Terminal)
                continue;
            Number lo = std::max(first, r.n()), hi = std::min(last, r.n(1));
            db.run("DELETE FROM gaps WHERE g=? AND lo=?", {g, r.n()});
            gap(g, r.n(), lo - 1, prev, r.n(3));
            if (state)
                gap(g, lo, hi, *state, now);
            gap(g, hi + 1, r.n(1), prev, r.n(3));
        }
    }
    void continuous(const Bytes &g) {
        db.run("UPDATE sources SET continuous=coalesce((SELECT min(lo)-1 FROM gaps WHERE g=?),high) WHERE g=?",
               {g, g});
    }
    void progress(const Bytes &g, Number seq, Number due) {
        // A later authenticated watermark also supplies progress for previously unknown gaps.
        for (const auto &row : db.run("SELECT lo,since FROM gaps WHERE g=? AND lo<=? AND hi>? AND state=?",
                                      {g, seq, seq, Number(GapState::Unknown)}))
            mark(g, row.n(), seq, GapState::Pending, row.n(1));
        db.run("UPDATE gaps SET state=? WHERE g=? AND hi<=? AND state=?",
               {Number(GapState::Pending), g, seq, Number(GapState::Unknown)});
        // Duplicate frames must never restart a deadline.
        db.run("INSERT OR IGNORE INTO evidence VALUES(?,?,?)", {g, seq, due});
        db.run("UPDATE evidence SET due=min(due,?) WHERE g=? AND through=?", {due, g, seq});
    }
    void advance(Number now) {
        for (const auto &r : db.run("SELECT g,max(through) FROM evidence WHERE due<=? GROUP BY g", {now})) {
            const auto &g = r.bytes();
            auto end = r.n(1);
            mark(g, 1, end, GapState::Terminal, now);
            db.run("UPDATE sources SET floor=max(floor,?) WHERE g=?", {end, g});
            db.run("DELETE FROM evidence WHERE g=? AND through<=?", {g, end});
        }
        auto w = keys.windows();
        db.run("UPDATE gaps SET state=? WHERE state=? AND since<? AND NOT EXISTS(SELECT 1 FROM evidence e "
               "WHERE e.g=gaps.g AND e.through>=gaps.hi)",
               {Number(GapState::Unknown), Number(GapState::Pending), now - w.replayMs - w.delayMs});
        db.run("DELETE FROM inbox WHERE at<? AND seq<=(SELECT floor FROM sources WHERE g=inbox.g)",
               {now - w.dedupMs});
    }
    bool closed(const Bytes &g, Number seq) const {
        return !db.run("SELECT 1 FROM sources WHERE g=? AND floor>=?", {g, seq}).empty() ||
               !db.run("SELECT 1 FROM gaps WHERE g=? AND lo<=? AND hi>=? AND state IN (?,?)",
                       {g, seq, seq, Number(GapState::Terminal), Number(GapState::Compromised)})
                    .empty();
    }
    bool revoked(Number id) const { return !db.run("SELECT 1 FROM revoked WHERE keyId=?", {id}).empty(); }
    bool active(const Key &key, Number id, Number now) const {
        auto grant = keys.lookup(key, id);
        return grant && !grant->compromised && !revoked(id) && now >= grant->activeMs &&
               (!grant->retireMs || now < *grant->retireMs);
    }
    void revoke(const Grant &grant, Number now) {
        const auto g = group(grant.source, grant.bootEpoch);
        db.run("INSERT OR IGNORE INTO revoked VALUES(?)", {grant.keyId});
        // Only local, approved scope can establish loss. Never trust a compromised packet's sequence.
        extend(g, grant.lastSeq, now, GapState::Unknown);
        mark(g, grant.firstSeq, grant.lastSeq, GapState::Compromised, now);
        continuous(g);
        db.run("INSERT OR IGNORE INTO quarantine SELECT g,seq,frame,3 FROM outbox WHERE state=0 AND keyId=?",
               {grant.keyId});
        db.run("UPDATE outbox SET state=2 WHERE state=0 AND keyId=?", {grant.keyId});
    }
    void isolate(const Bytes &g, Number seq, const Bytes &digest) {
        db.run("INSERT OR IGNORE INTO quarantine VALUES(?,?,?,1)", {g, seq, digest});
        db.run("UPDATE outbox SET state=2 WHERE g=? AND seq=? AND state=0", {g, seq});
    }
    Receipt admitProgress(const Bytes &g, Number seq, Number due) const {
        if (!db.run("SELECT 1 FROM sources WHERE g=? AND floor>=?", {g, seq}).empty())
            return Receipt::Closed;
        // Data also supplies evidence, but its longer replay deadline need not cover a close.
        if (!db.run("SELECT 1 FROM evidence WHERE g=? AND through>=? AND due<=? LIMIT 1", {g, seq, due}).empty())
            return Receipt::Duplicate;
        return Receipt::Incomplete;
    }
    Receipt admit(const Bytes &g, Number seq, const Bytes &digest) {
        if (!db.run("SELECT 1 FROM quarantine WHERE g=? AND seq=? AND reason=1", {g, seq}).empty())
            return Receipt::Conflict;
        auto prior = db.run("SELECT digest FROM inbox WHERE g=? AND seq=?", {g, seq});
        if (!prior.empty() && prior[0].bytes() != digest) {
            isolate(g, seq, digest);
            return Receipt::Conflict;
        }
        if (closed(g, seq))
            return Receipt::Closed;
        return prior.empty() ? Receipt::Incomplete : Receipt::Duplicate;
    }
    Receipt receive(const Bytes &frame) {
        const auto h = header(frame);
        const auto &key = h.key;
        const auto g = group(key.source, key.bootEpoch);
        const auto seq = key.batchSeq;
        Transaction tx(db);
        const auto now = db.tick(clock);
        check(!revoked(h.keyId));
        auto grant = keys.lookup(key, h.keyId);
        if (grant && grant->compromised) {
            revoke(*grant, now);
            tx.commit();
            return Receipt::Rejected;
        }
        decode(frame, h, keys, now);
        advance(now);
        auto finish = [&tx](Receipt result) {
            tx.commit();
            return result;
        };
        if (h.close) {
            extend(g, seq, now);
            progress(g, seq, now + keys.windows().delayMs);
            advance(now);
            return finish(Receipt::Progress);
        }
        auto digest = sha(frame);
        auto admission = admit(g, seq, digest);
        if (admission != Receipt::Incomplete)
            return finish(admission);
        db.run("INSERT INTO inbox VALUES(?,?,?,?)", {g, seq, digest, now});
        extend(g, seq, now);
        mark(g, seq, seq, std::nullopt, now);
        continuous(g);
        progress(g, seq, now + keys.windows().replayMs + keys.windows().delayMs + 1);
        if (key.source.stream == Stream::Alarm || key.source.stream == Stream::Soe)
            db.run("INSERT INTO events VALUES(?,?,?,?)", {g, seq, Number(key.source.stream), frame});
        if (key.source.stream == Stream::Full) {
            if (!db.run("SELECT 1 FROM snapshots WHERE g=? AND seq>?", {g, seq}).empty())
                return finish(Receipt::Accepted);
            db.run("INSERT OR REPLACE INTO snapshots VALUES(?,?,?)", {g, seq, frame});
            // A retry of a previous Full must not follow the newer snapshot either.
            db.run("UPDATE outbox SET state=3 WHERE g=? AND seq<? AND state=0", {g, seq});
        }
        db.run("INSERT INTO outbox VALUES(?,?,?,?,0,?,-1)", {g, seq, frame, now, h.keyId});
        return finish(Receipt::Accepted);
    }
    Delivery publishOne(const CloudPort &cloud) {
        Transaction tx(db);
        auto now = db.tick(clock);
        auto entries =
            db.run("SELECT g,seq,frame,born FROM outbox WHERE state=0 ORDER BY attempt,rowid LIMIT 1");
        if (entries.empty()) {
            tx.commit();
            return Delivery::Idle;
        }
        const auto &row = entries.front();
        const auto &g = row.bytes(), &frame = row.bytes(2);
        const auto seq = row.n(1);
        auto h = header(frame);
        check(g == group(h.key.source, h.key.bootEpoch) && seq == h.key.batchSeq && !h.close);
        auto grant = keys.lookup(h.key, h.keyId);
        if (now - row.n(3) > keys.windows().retryMs || revoked(h.keyId) || (grant && grant->compromised)) {
            db.run("INSERT OR IGNORE INTO quarantine VALUES(?,?,?,2)", {g, seq, sha(frame)});
            db.run("UPDATE outbox SET state=2 WHERE g=? AND seq=?", {g, seq});
            tx.commit();
            return Delivery::Quarantined;
        }
        db.run("UPDATE outbox SET attempt=? WHERE g=? AND seq=?", {now, g, seq});
        tx.commit(); // No transaction or lock held across the cloud hand-off.
        if (!cloud.publish(h.key, restore(frame, h)))
            return Delivery::Retry;
        Transaction delivered(db);
        db.run("UPDATE outbox SET state=1 WHERE g=? AND seq=? AND state=0", {g, seq});
        delivered.commit();
        return cloud.provenIdempotent ? Delivery::DeliveredByKey : Delivery::DeliveredMayRepeat;
    }
};
Receiver::Receiver(std::string path, KeyRing &keys, Clock clock)
    : impl_(std::make_unique<Impl>(path, keys, std::move(clock))) {
}
Receiver::~Receiver() = default;
Receipt Receiver::receive(const Bytes &frame) {
    try {
        return impl_->receive(frame);
    } catch (const Invalid &) {
        return Receipt::Rejected;
    }
}
void Receiver::revoke(Number keyId) {
    auto &i = *impl_;
    auto grant = i.keys.revoke(keyId);
    Transaction tx(i.db);
    i.revoke(grant, i.db.tick(i.clock));
    tx.commit();
}
void Receiver::advance() {
    Transaction tx(impl_->db);
    impl_->advance(impl_->db.tick(impl_->clock));
    tx.commit();
}
Number Receiver::monotonic() const {
    return time(impl_->clock);
}
bool Receiver::verifyChunk(const Key &k, Number id, const Bytes &packet, const Bytes &tag) const {
    const auto now = monotonic();
    if (!impl_->active(k, id, now))
        return false;
    check(equalTag(tag, impl_->keys.authenticate(k, id, now, "chunk:" + packet)));
    return true;
}
Receipt Receiver::preflight(const Key &key, Number id, const Bytes &digest, bool close) {
    auto &i = *impl_;
    Transaction tx(i.db);
    const auto now = i.db.tick(i.clock);
    if (!i.active(key, id, now))
        return Receipt::Rejected;
    i.advance(now);
    // A signed progress marker is not a data batch with the same sequence number.
    const auto g = group(key.source, key.bootEpoch);
    auto result = close ? i.admitProgress(g, key.batchSeq, now + i.keys.windows().delayMs)
                        : i.admit(g, key.batchSeq, digest);
    tx.commit();
    return result;
}
void Receiver::partial(const Key &key, const Bytes &digest, bool conflict) {
    auto &i = *impl_;
    auto g = group(key.source, key.bootEpoch);
    auto seq = key.batchSeq;
    Transaction tx(i.db);
    auto now = i.db.tick(i.clock);
    i.advance(now);
    if (conflict)
        i.isolate(g, seq, digest);
    else if (!i.closed(g, seq)) {
        i.extend(g, seq, now, GapState::Unknown);
        i.mark(g, seq, seq, GapState::Pending, now);
    }
    tx.commit();
}
Status Receiver::status(Source s, Number epoch) const {
    auto g = group(s, epoch);
    auto &db = impl_->db;
    Transaction tx(db);
    Status result{};
    auto rows = db.run("SELECT continuous,high,floor FROM sources WHERE g=?", {g});
    if (!rows.empty())
        result = {rows[0].n(), rows[0].n(1), rows[0].n(2), {}};
    for (const auto &r : db.run("SELECT lo,hi,state FROM gaps WHERE g=? ORDER BY lo", {g}))
        result.gaps.push_back({r.n(), r.n(1), GapState(r.n(2))});
    tx.commit();
    return result;
}
Number Receiver::conflicts() const {
    return impl_->db.run("SELECT count(*) FROM quarantine WHERE reason=1").at(0).n();
}
Number Receiver::pending() const {
    return impl_->db.run("SELECT count(*) FROM outbox WHERE state=0").at(0).n();
}
Number Receiver::history(Stream s) const {
    return impl_->db.run("SELECT count(*) FROM events WHERE stream=?", {Number(s)}).at(0).n();
}
Delivery Receiver::publishOne(const CloudPort &cloud) {
    return impl_->publishOne(cloud);
}
} // namespace edge_gateway::telemetry
