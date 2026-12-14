#include "station_telemetry_db.hpp"
#include <algorithm>

namespace edge_gateway::telemetry {
using namespace detail;
namespace {
void validateLimit(RingLimit l, Windows w) {
    positive(l.capacityBytes);
    positive(l.eventReserveBytes);
    positive(l.peakBytesPerSecond);
    positive(l.bytesPerTick);
    positive(l.replayBytesPerTick);
    positive(l.tickMs);
    check(l.eventReserveBytes < l.capacityBytes && l.marginPercent >= 100 && l.marginPercent <= 10000);
    check(l.replayBytesPerTick < l.bytesPerTick && l.tickMs <= w.replayMs);
    // ceil(peak * replayMs * marginPercent / 100000), without overflowing intermediates.
    check(l.peakBytesPerSecond <= maxNumber / w.replayMs / l.marginPercent);
    check(l.capacityBytes >= (l.peakBytesPerSecond * w.replayMs * l.marginPercent + 99999) / 100000);
}
} // namespace
struct StationSender::Impl {
    Database db;
    Number station, source, epoch;
    RingLimit limit;
    Number reservationEnd = -1, observed = -1;
    KeyRing &keys;
    Clock clock;
    std::array<Number, 4> signing{};
    Impl(std::string path, Number stationId, Number sourceId, RingLimit limits, KeyRing &k, Clock c,
         const AllocateEpoch &allocate)
        : db(path), station(stationId), source(sourceId), limit(limits), keys(k), clock(std::move(c)) {
        positive(station);
        positive(source);
        validateLimit(limit, keys.windows());
        Transaction tx(db);
        observed = db.tick(clock);
        db.run("CREATE TABLE IF NOT EXISTS sender(id INTEGER PRIMARY KEY,station,source,epoch,lastTick)");
        db.run("CREATE TABLE IF NOT EXISTS sequences(stream INTEGER PRIMARY KEY,seq)");
        db.run("CREATE TABLE IF NOT EXISTS ring(stream,epoch,seq,born,frame,attempt,PRIMARY "
               "KEY(stream,epoch,seq))");
        db.run("CREATE TABLE IF NOT EXISTS discarded(stream,epoch,first,last,n,PRIMARY KEY(stream,epoch))");
        auto rows = db.run("SELECT station,source,epoch FROM sender WHERE id=1");
        Number previous = 0;
        if (rows.empty())
            db.run("INSERT INTO sender VALUES(1,?,?,0,-1)", {station, source});
        else {
            check(rows[0].n() == station && rows[0].n(1) == source);
            previous = rows[0].n(2);
            positive(previous);
        }
        check(previous < maxNumber);
        epoch = previous + 1;
        db.run("UPDATE sender SET epoch=?", {epoch});
        db.run("DELETE FROM sequences");
        // An interrupted reservation burns an epoch; an old disk can never silently reallocate it.
        check(allocate && allocate(station, source, previous, epoch));
        tx.commit();
    }
    Number checkedTime() {
        const auto t = time(clock);
        check(t >= observed && db.run("SELECT epoch FROM sender").at(0).n() == epoch &&
              t >= db.run("SELECT ms FROM elapsed WHERE id=1").at(0).n());
        observed = t;
        return t;
    }
    void markTick(Number t) {
        db.run("UPDATE elapsed SET ms=max(ms,?) WHERE id=1", {t});
        db.run("UPDATE sender SET lastTick=?", {t});
    }
    Number now() {
        auto t = checkedTime();
        db.run("UPDATE elapsed SET ms=? WHERE id=1", {t});
        return t;
    }
    void prune(Number t) {
        const auto before = t - keys.windows().replayMs;
        auto expired = db.run(
            "SELECT stream,epoch,min(seq),max(seq),count(*) FROM ring WHERE born<? GROUP BY stream,epoch",
            {before});
        for (const auto &r : expired) {
            db.run("INSERT OR IGNORE INTO discarded VALUES(?,?,?,?,0)", {r.n(), r.n(1), r.n(2), r.n(3)});
            db.run("UPDATE discarded SET last=?,n=n+? WHERE stream=? AND epoch=?",
                   {r.n(3), r.n(4), r.n(), r.n(1)});
        }
        if (!expired.empty())
            db.run("DELETE FROM ring WHERE born<?", {before});
    }
    Result submit(const Batch &b) {
        validate(b.source);
        check(b.source.stationId == station && b.source.sourceId == source);
        Transaction tx(db);
        auto t = now();
        prune(t);
        const auto stream = Number(b.source.stream);
        db.run("INSERT OR IGNORE INTO sequences VALUES(?,0)", {stream});
        auto seq = db.run("SELECT seq FROM sequences WHERE stream=?", {stream}).at(0).n() + 1;
        const auto *grant = keys.lookup({b.source, epoch, seq}, signing.at(stream));
        // Never originate a batch whose full replay and transit window the old key cannot cover.
        check(grant &&
              (!grant->retireMs || t + keys.windows().replayMs + keys.windows().delayMs < *grant->retireMs));
        auto frame =
            encode({{b.source, epoch, seq}, signing.at(stream), b.mappingEpoch, 0, false}, b.points, keys, t);
        auto size = Number(frame.size());
        auto used = db.run("SELECT coalesce(sum(length(frame)),0),coalesce(sum(CASE WHEN stream IN (0,3) "
                           "THEN length(frame) ELSE 0 END),0) FROM ring")
                        .at(0);
        const bool ordinary = b.source.stream == Stream::Telemetry || b.source.stream == Stream::Full;
        if (size > limit.replayBytesPerTick || used.n() + size > limit.capacityBytes ||
            (ordinary && used.n(1) + size > limit.capacityBytes - limit.eventReserveBytes)) {
            tx.commit();
            return Result::RateLimited;
        }
        db.run("UPDATE sequences SET seq=? WHERE stream=?", {seq, stream});
        db.run("INSERT INTO ring VALUES(?,?,?,?,?,-1)", {stream, epoch, seq, t, frame});
        bool reserve = false;
        if (limit.reserveTickOnSubmit) {
            auto last = db.run("SELECT lastTick FROM sender").at(0).n();
            reserve = last < 0 || t - last >= limit.tickMs;
            // Fence the entire reservation window durably. A crash before the attempt commit
            // can only delay the next budget, even if we hand off at the very end of the window.
            if (reserve) db.run("UPDATE sender SET lastTick=?", {t + limit.tickMs});
        }
        tx.commit();
        if (reserve) reservationEnd = t + limit.tickMs;
        return Result::PersistedLocally;
    }
    Result schedule(const HandOff &send) {
        Transaction tx(db);
        const auto t = checkedTime(); // even an empty or rate-limited poll must check epoch and rollback
        if (limit.reserveTickOnSubmit && db.run("SELECT 1 FROM ring LIMIT 1").empty())
            return Result::RateLimited;
        const auto last = db.run("SELECT lastTick FROM sender").at(0).n();
        const bool reserved = reservationEnd >= 0 && last == reservationEnd;
        if (!reserved && last >= 0 && t - last < limit.tickMs) {
            if (!limit.reserveTickOnSubmit) {
                db.run("UPDATE elapsed SET ms=? WHERE id=1", {t});
                prune(t);
                tx.commit();
            }
            return Result::RateLimited;
        }
        // Consume once. Within the fenced window, combine the actual tick with attempt
        // bookkeeping. A later scheduler must persist its own fence before any callback.
        const bool finishReservation = reserved && t <= last;
        reservationEnd = -1;
        if (!finishReservation) markTick(t);
        prune(t);
        Number remaining = limit.bytesPerTick;
        struct Attempt {
            Number id, born;
            Bytes frame;
        };
        std::vector<Attempt> attempts;
        // Rank metadata only; load payloads within the tick budget, without marking them sent.
        for (bool live : {true, false}) {
            if (!live)
                remaining = std::min(remaining, limit.replayBytesPerTick);
            if (!remaining)
                break;
            auto rows = live ? db.run("SELECT rowid,born,length(frame) FROM ring WHERE attempt<0 AND epoch=? "
                                      "ORDER BY stream IN (1,2) DESC,born,rowid", {epoch})
                             : db.run("SELECT rowid,born,length(frame) FROM ring WHERE (attempt>=0 OR epoch<>?) "
                                      "AND attempt<? ORDER BY attempt,stream IN (1,2) DESC,rowid", {epoch, t});
            for (const auto &row : rows) {
                if (row.n(2) > remaining)
                    continue;
                auto payload = db.run("SELECT frame FROM ring WHERE rowid=?", {row.n()});
                attempts.push_back({row.n(), row.n(1), payload.at(0).bytes()});
                remaining -= row.n(2);
                if (!remaining)
                    break;
            }
        }
        tx.commit();
        if (attempts.empty())
            return Result::RateLimited;
        std::vector<const Attempt *> delivered;
        delivered.reserve(attempts.size());
        for (const auto &attempt : attempts) {
            const auto &frame = attempt.frame;
            try {
                auto handoffTime = time(clock);
                check(handoffTime >= t && handoffTime - attempt.born <= keys.windows().replayMs);
                decode(frame, header(frame), keys, handoffTime);
                if (send(frame))
                    delivered.push_back(&attempt);
            } catch (...) {
                // Keep failed first deliveries ahead of replays.
            }
        }
        if (!delivered.empty() || finishReservation) {
            Transaction record(db);
            if (finishReservation) {
                // Never overwrite a newer scheduler's fence after a long callback.
                auto owner = db.run("SELECT epoch,lastTick FROM sender").at(0);
                check(owner.n() == epoch);
                if (owner.n(1) == last) markTick(t);
            }
            // A callback can outlive pruning and rowid reuse.
            for (auto a : delivered)
                db.run("UPDATE ring SET attempt=? WHERE rowid=? AND frame=? AND attempt<?",
                       {t, a->id, a->frame, t});
            record.commit();
        }
        return delivered.size() == attempts.size() ? Result::HandedToDevice : Result::Failed;
    }
};
StationSender::StationSender(std::string db, Number station, Number source, RingLimit limit, KeyRing &keys,
                             Clock clock, AllocateEpoch allocate)
    : impl_(std::make_unique<Impl>(db, station, source, limit, keys, std::move(clock), allocate)) {
}
StationSender::~StationSender() = default;
Number StationSender::epoch() const {
    return impl_->epoch;
}
void StationSender::selectKey(Stream s, Number id) {
    impl_->signing.at(static_cast<unsigned>(s)) = id;
}
Result StationSender::submit(const Batch &b) {
    try {
        return impl_->submit(b);
    } catch (...) {
        return Result::Failed;
    }
}
Result StationSender::schedule(const HandOff &send) {
    try {
        return impl_->schedule(send);
    } catch (...) {
        return Result::Failed;
    }
}
std::vector<Discard> StationSender::discards() const {
    std::vector<Discard> out;
    for (const auto &r : impl_->db.run("SELECT stream,epoch,first,last,n FROM discarded ORDER BY epoch,stream"))
        out.push_back({Stream(r.n()), r.n(1), r.n(2), r.n(3), r.n(4)});
    return out;
}
Bytes StationSender::closeFrame(Stream stream, Number epoch, Number id) const {
    Transaction tx(impl_->db);
    auto t = impl_->now();
    auto seq = impl_->db.run("SELECT last FROM discarded WHERE stream=? AND epoch=?", {Number(stream), epoch})
                   .at(0)
                   .n();
    auto frame =
        encode({{{impl_->station, impl_->source, stream}, epoch, seq}, id, 0, 0, true}, {}, impl_->keys, t);
    tx.commit();
    return frame;
}
} // namespace edge_gateway::telemetry
