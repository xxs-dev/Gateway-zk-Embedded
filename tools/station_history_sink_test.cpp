#include "edge_gateway/station_history_sink.hpp"
#include "edge_gateway/station_history_policy.hpp"
#include "../src/station_history_codec.hpp"
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <sys/statvfs.h>
#include <unistd.h>
#include <fcntl.h>

namespace {
using namespace edge_gateway::history;
constexpr auto T = Stream::Telemetry, A = Stream::Alarm, S = Stream::Soe;
constexpr Bytes MiB = 1 << 20;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::string(#x) + " line " + std::to_string(__LINE__)); } while (false)
template<class F> void refuses(F fn) {
    try { fn(); } catch (const std::exception &) { return; }
    throw std::runtime_error("accepted invalid input");
}
struct Temp {
    std::string root;
    explicit Temp(std::string dir = "/tmp") {
        root = dir + "/p22.XXXXXX";
        CHECK(mkdtemp(root.data()));
    }
    ~Temp() { std::filesystem::remove_all(root); }
    std::string operator()(const char *name) const { return root + "/" + name; }
};
Sample sample(Number seq, Stream stream = T) {
    return {5, 7, 12, 13, seq,-1.25, 1000+seq, 2000+seq, 0, 0, stream};
}
QueueConfig config() {
    QueueConfig c;
    c.queueId = 19;
    c.minFreeBytes = 0;
    c.bytes = {MiB, MiB, MiB};
    return c;
}
struct Fake : HistorySink {
    enum Mode { Accept, Offline, Reject, Wrong, Crash } mode = Accept;
    Batch last{};
    Result submit(const Batch &b) override {
        last = b;
        if (mode == Offline) return Retryable{"offline"};
        if (mode == Reject) return PermanentReject{"unsupported point"};
        if (mode == Wrong) return CommittedWatermark{{b.key.queueId, T, b.key.sequence+1}};
        if (mode == Crash) throw std::runtime_error("lost reply");
        return CommittedWatermark{b.key};
    }
};
template<class R> bool is(const std::optional<Result> &result) {
    return result && std::holds_alternative<R>(*result);
}
void sink() {
    Temp tmp;
    Batch b{{19, T, 1}, {sample(1), sample(2)}};
    b.samples[0].deviceTsMs.reset();
    b.samples[1].timeQuality = UINT32_MAX;
    {
        ReferenceSink db(tmp("ref"));
        CHECK(is<CommittedWatermark>(db.submit(b)));
        CHECK(db.rows() == 2 && db.watermark(19, T) == 1);
    }
    ReferenceSink db(tmp("ref"));
    CHECK(is<CommittedWatermark>(db.submit(b)) && db.rows() == 2);
    auto conflict = b;
    conflict.samples[1].engineeringValue = 10;
    CHECK(is<PermanentReject>(db.submit(conflict)));
    conflict.key.sequence = 2;
    conflict.samples.front() = sample(3);
    CHECK(is<PermanentReject>(db.submit(conflict)));
    CHECK(db.rows() == 2 && db.watermark(19, T) == 1); // new row before conflict rolled back
    b.key.sequence = 2;
    CHECK(is<CommittedWatermark>(db.submit(b)) && db.rows() == 2);
    b.key.sequence = 3;
    ++b.samples[0].sourceEpoch;
    ++b.samples[1].mappingEpoch;
    CHECK(is<CommittedWatermark>(db.submit(b)) && db.rows() == 4);
    b.samples.clear();
    CHECK(is<PermanentReject>(db.submit(b)));
}
void batch() {
    Temp tmp;
    auto c = config();
    for (auto n : {999, 5001}) {
        c.batchSize = n;
        refuses([&]{ Collector bad(tmp("bad"), c); });
    }
    c.batchSize = 5000;
    c.delayMs = 0;
    refuses([&]{ Collector bad(tmp("bad"), c); });
    c.delayMs = 100;
    Collector large(tmp("large"), c);
    for (Number n = 1; n <= 5000; ++n) CHECK(large.offer(sample(n), 1) == Admission::Buffered);
    large.collect(1);
    Fake accepted;
    CHECK(is<CommittedWatermark>(large.replay(T, 1, accepted)) && accepted.last.samples.size() == 5000);
    // At a 1 MiB quota the second maximum batch must reuse freed pages, not pay twice for them.
    for (Number n = 5001; n <= 10000; ++n) CHECK(large.offer(sample(n), 101) == Admission::Buffered);
    large.collect(101);
    CHECK(is<CommittedWatermark>(large.replay(T, 101, accepted)) && accepted.last.key.sequence == 2);
    CHECK(!large.status(T).dropped.count);
    c = config();
    Collector q(tmp("spool"), c);
    Fake f;
    auto bad = sample(1);
    bad.engineeringValue = std::numeric_limits<double>::infinity();
    CHECK(q.offer(bad, 0) == Admission::Invalid);
    auto a = sample(1);
    a.deviceTsMs.reset();
    a.valueQuality = UINT32_MAX;
    a.timeQuality = 4;
    CHECK(q.offer(a, 0) == Admission::Buffered);
    CHECK(q.offer(a, 1) == Admission::Buffered);
    ++a.mappingEpoch;
    CHECK(q.offer(a, 2) == Admission::Buffered);
    q.collect(99);
    CHECK(q.status(T).queued == 0 && !q.replay(T, 99, f));
    q.collect(100);
    CHECK(q.status(T).queued == 1 && !q.status(T).cursor);
    CHECK(is<CommittedWatermark>(q.replay(T, 100, f)));
    CHECK(f.last.samples.size() == 2 && !f.last.samples[0].deviceTsMs);
    CHECK(f.last.samples[0].engineeringValue == -1.25 && f.last.samples[0].valueQuality == UINT32_MAX);
    CHECK(f.last.samples[1].timeQuality == 4 && f.last.samples[1].mappingEpoch == a.mappingEpoch);
    for (Number i = 1; i < 1000; ++i) CHECK(q.offer(sample(i), 101) == Admission::Buffered);
    q.collect(101);
    CHECK(!q.status(T).queued);
    CHECK(q.offer(sample(1000), 102) == Admission::Buffered);
    q.collect(102);
    CHECK(q.status(T).queued == 1);
    CHECK(is<CommittedWatermark>(q.replay(T, 200, f)) && f.last.samples.size() == 1000);
    CHECK(q.offer(sample(7), 300) == Admission::Buffered);
    CHECK(q.offer(sample(8), 400) == Admission::Buffered);
    q.collect(400);
    CHECK(q.status(T).queued == 1);
    q.collect(500);
    CHECK(q.status(T).queued == 2);
}
void outage() {
    Temp tmp;
    Fake f;
    auto path = tmp("outage");
    {
        Collector q(path, config());
        for (Number n : {1, 2, 3}) {
            CHECK(q.offer(sample(n), n) == Admission::Buffered);
            q.collect(n, true);
        }
        f.mode = Fake::Offline;
        CHECK(is<Retryable>(q.replay(T, 10, f)) && q.status(T).cursor == 0);
        CHECK(q.status(T).queued == 3 && f.last.key.sequence == 1);
        CHECK(!q.replay(T, 109, f));
        f.mode = Fake::Wrong;
        CHECK(is<Retryable>(q.replay(T, 110, f)) && !q.status(T).cursor);
        f.mode = Fake::Crash;
        CHECK(is<Retryable>(q.replay(T, 210, f)) && !q.status(T).cursor);
        ReferenceSink ref(tmp("lost-ack"));
        CHECK(is<CommittedWatermark>(ref.submit(f.last))); // backend committed, no local ack
    }
    {
        Collector q(path, config());
        ReferenceSink ref(tmp("lost-ack"));
        CHECK(!q.replay(T, 309, ref));
        CHECK(is<CommittedWatermark>(q.replay(T, 310, ref)) && ref.rows() == 1);
        CHECK(q.status(T).cursor == 1 && q.status(T).queued == 2);
        f.mode = Fake::Reject;
        CHECK(is<PermanentReject>(q.replay(T, 410, f)));
        CHECK(q.status(T).cursor == 1 && q.status(T).quarantined == 1);
        CHECK(is<CommittedWatermark>(q.replay(T, 510, ref)));
        CHECK(q.status(T).cursor == 3 && ref.rows() == 2);
    }
    Collector q(path, config());
    CHECK(q.status(T).quarantined == 1 && !q.status(T).queued && q.status(T).cursor == 3);
    CHECK(q.status(T).lastRejection == "unsupported point");
    auto wrong = config();
    ++wrong.queueId;
    refuses([&]{ Collector another(path, wrong); });
}
void fullDisk(const char *dir) {
    Temp tmp(dir);
    struct statvfs info{};
    CHECK(!statvfs(tmp.root.c_str(), &info) && info.f_blocks * info.f_frsize == MiB);
    auto c = config();
    c.probe = [](const std::string &){ return 16 * MiB; }; // force actual SQLite write after preflight
    Collector q(tmp("full"), c);
    int fd = open(tmp("filler").c_str(), O_WRONLY|O_CREAT|O_EXCL, 0600);
    CHECK(fd >= 0);
    char block[4096]{};
    while (write(fd, block, sizeof(block)) > 0) {}
    CHECK(errno == ENOSPC);
    CHECK(q.offer(sample(20), 0) == Admission::Buffered);
    q.collect(100);
    auto d = q.status(T);
    CHECK(d.dropped.count == 1 && d.gapPending && !d.cursor && !d.queued);
    CHECK(!close(fd) && !unlink(tmp("filler").c_str()));
    q.collect(101);
    CHECK(!q.status(T).gapPending && q.status(T).dropped.count == 1);
    CHECK(q.offer(sample(21), 101) == Admission::Buffered);
    q.collect(201);
    Fake f;
    CHECK(is<CommittedWatermark>(q.replay(T, 201, f)) && f.last.key.sequence == 1);
    std::cout << "1 MiB tmpfs ENOSPC and recovery passed\n";
}
void disk() {
    Temp tmp;
    auto c = config();
    Bytes available = 8 * MiB;
    int probes = 0;
    c.probe = [&](const std::string &){ ++probes; return available; };
    c.minFreeBytes = 128 * 1024;
    {
        Collector q(tmp("quota"), c);
        available = 2 * MiB;
        for (auto k : {T, A, S}) CHECK(q.offer(sample(1, k), 0) == Admission::Buffered);
        q.collect(100);
        CHECK(!q.status(T).queued && q.status(A).queued && q.status(S).queued);
        CHECK(q.status(T).high && q.status(T).dropped.count == 1);
        available = 8 * MiB;
        auto beforeOffer = probes;
        for (Number n = 1; n <= 2000; ++n) CHECK(q.offer(sample(n), 101) == Admission::Buffered);
        CHECK(q.offer(sample(2001), 101) == Admission::Dropped);
        CHECK(q.offer(sample(2002), 101) == Admission::Dropped);
        CHECK(probes == beforeOffer); // no disk probe even on overflow
        q.collect(101);
        q.collect(101);
        auto gap = q.status(T).dropped;
        CHECK(gap.count == 3 && gap.earliestReceivedMs == 2001 && gap.latestReceivedMs == 4002);
        bool warned = false;
        for (Number n = 3; n <= 9; ++n) {
            for (Number i = 1; i <= 1000; ++i) CHECK(q.offer(sample(n*1000+i), 102) == Admission::Buffered);
            q.collect(102);
            if (q.status(T).high && q.status(T).dropped.count == 3) warned = true;
        }
        CHECK(warned && q.status(T).dropped.count > 3 && q.status(T).high);
        for (auto k : {A, S}) CHECK(q.offer(sample(2, k), 200) == Admission::Buffered);
        q.collect(300);
        CHECK(q.status(A).queued == 2 && q.status(S).queued == 2);
    }
    Collector q(tmp("quota"), c);
    CHECK(q.status(T).dropped.count > 3);
    auto path = tmp("quota.0.db");
    CHECK(std::filesystem::file_size(path) < MiB);
    for (auto suffix : {"-wal","-shm"}) {
        std::ofstream extra(path+suffix);
        extra.seekp(MiB/2-1);
        extra.put('x');
    }
    CHECK(!edge_gateway::checkStorageWriteAdmission({MiB, 0}, path, 1).allowed);
    if (auto dir = std::getenv("P22_DISK_TMP")) fullDisk(dir);
}
void sql() {
    Backend pg{Engine::Timescale,"16.3","2.15.1","test-only", 1, true, true, true};
    Backend td{Engine::TDengine,"3.2.1","","test-only", 1, true, true, true};
    CHECK(compatible(pg, pg) && compatible(td, td) && !compatible(pg, td));
    auto other = pg;
    other.extensionVersion = "latest";
    CHECK(!compatible(pg, other) && !compatible(other, other));
    other = pg;
    other.schema = 2;
    CHECK(!compatible(pg, other));
    td.haLicensed = false;
    CHECK(!compatible(td, td));
    auto ddl = timescaleSchema();
    for (auto word : {"create_hypertable","time_bucket","1 minute","bad_count","history_gap",
                      "history_archive","history_watermark","history_ids","history_commits"})
        CHECK(ddl.find(word) != ddl.npos);
    auto insert = timescaleInsert(5000);
    CHECK(insert.find("$55004::bytea") != insert.npos && insert.find("$55005") == insert.npos);
    CHECK(insert.find("ON CONFLICT") != insert.npos && insert.find("batch_guard") != insert.npos);
    refuses([]{ timescaleInsert(0); });
    refuses([]{ timescaleInsert(5001); });
}
void capacity() {
    auto normal = onlineBudget({}, 365);
    CHECK(normal.samples == 315360000000 && normal.windows == 5256000000);
    CHECK(normal.raw == 10091520000000 && normal.usablePerNode == 19948772571429);
    auto leap = onlineBudget({});
    CHECK(leap.samples == 316224000000 && leap.windows == 5270400000);
    CHECK(leap.usablePerNode == 20003426742858 && leap.usableTwoReplicas == 40006853485716);
    Density custom{10, 2, 40, 64, 0, 0};
    auto d = onlineBudget(custom);
    CHECK(d.samples == 632448000 && d.usablePerNode == d.samples*40 + d.windows*64);
    custom.points = UINT64_MAX;
    refuses([&]{ onlineBudget(custom); });
    refuses([]{ onlineBudget({1, 1, 1, 1, 35, 100}); });
    RecoveryInput x{86400, 1000, 10000, 1000, 2000, 3000, 10000000, 30000000000, 200, 1000000000000000, 20, 150};
    auto r = recoveryBudget({}, x);
    CHECK(r.outagePayload == 27648000000 && r.spoolRequired == 33177600000);
    CHECK(r.walBacklog == 10000000 && r.walPeak == 10006000 && r.rebuildRequired && r.replayOverQuota);
    CHECK(r.dailyPhysicalWrites == (330000ULL*86400+10000*1440*48+200)*3/2);
    CHECK(r.enduranceDays == x.ratedWriteBytes / r.dailyPhysicalWrites);
    auto b = backupBudget(10000, 400, 2, 1, 1000);
    CHECK(b.independentMedia == 8000002 && b.restoreSeconds == 4001);
    auto p = pressure(720, 1000, 100, 400);
    CHECK(p.alarm && p.stopNoncriticalDerivation && p.stopBackfill && p.keepDays == 400);
    CHECK(!pressure(719, 1000, 100).alarm && pressure(1100, 1000, 100).keepDays == 366);
    refuses([]{ pressure(1, 1000, 100, 365); });
}
void archive() {
    std::string hash(64,'a');
    auto day = summarize(0, 100, 3, 1, 2, 120, 100, 8000, hash, hash, hash);
    CHECK(day.lagMs == 20 && day.inventoryBytes == 8000);
    Partition p{0, dayMs, 100, {day}};
    Manifest m{0, dayMs, 100, hash, hash, true};
    Restore r{hash, true, true, 200, 200, 6000, {day}};
    AggregateProof a{0, dayMs, true, true};
    auto now = 367*dayMs;
    CHECK(compressCold(p, 8*dayMs, 7) && !compressCold(p, 8*dayMs-1, 7));
    CHECK(mayDeleteRaw(p, m, r, a, now));
    CHECK(!mayDeleteRaw(p, m, r, a, now-1) && !mayDeleteRaw(p, m, r, a, now, 365));
    CHECK(!mayDeleteRaw(p, m, r, a, now, 400));
    auto ok = [&]{ return mayDeleteRaw(p, m, r, a, now); };
    m.offline = false; CHECK(!ok()); m.offline = true;
    ++m.rows; CHECK(!ok()); --m.rows;
    m.verifiedSha256.clear(); CHECK(!ok()); m.verifiedSha256 = hash;
    r.isolated = false; CHECK(!ok()); r.isolated = true;
    r.succeeded = false; CHECK(!ok()); r.succeeded = true;
    --r.restoredWatermark; CHECK(!ok()); ++r.restoredWatermark;
    for (auto field : {&Daily::rows, &Daily::badValues, &Daily::badTimes, &Daily::missing}) {
        ++(r.days[0].*field); CHECK(!ok()); --(r.days[0].*field);
    }
    for (auto field : {&Daily::qualityDigest, &Daily::gapDigest, &Daily::minuteDigest}) {
        (r.days[0].*field).clear(); CHECK(!ok()); r.days[0].*field = hash;
    }
    a.finalized = false; CHECK(!ok()); a.finalized = true;
    a.refreshExcludesRange = false; CHECK(!ok()); a.refreshExcludesRange = true;
    CHECK(ok());
}
void migration() {
    Migration m(41);
    CHECK(!m.oldWritable() && !m.newWritable() && !m.switchWriter());
    CHECK(!m.freeze(41) && !m.reconcile(41, true) && m.importReplica(41));
    CHECK(!m.appendDelta(43) && m.appendDelta(42));
    CHECK(m.reconcile(42, true) && !m.switchWriter());
    CHECK(m.appendDelta(43) && !m.freeze(42));
    CHECK(m.reconcile(43, true) && m.freeze(43) && !m.appendDelta(44));
    CHECK(m.switchWriter() && !m.oldWritable() && m.newWritable());
    CHECK(m.appendDelta(44));
    m.fail();
    CHECK(m.original() == 41 && m.deltaEnd() == 44 && !m.oldWritable() && !m.newWritable());
    CHECK(!m.mergeBack(43, true) && !m.mergeBack(44, false) && !m.oldWritable());
    CHECK(m.mergeBack(44, true) && m.oldWritable() && !m.newWritable());
    Migration shadow(41);
    CHECK(shadow.importReplica(41) && !shadow.reconcile(41, false));
    CHECK(shadow.phase() == Phase::Failed && !shadow.oldWritable() && !shadow.switchWriter());
}
struct RejectFirst : HistorySink {
    std::string reason;
    Result submit(const Batch &b) override {
        CHECK(b.key.sequence == 1);
        return PermanentReject{reason};
    }
};
void quota(bool defaults) {
    for (auto length : {0, 1, 9, 256}) {
        Temp tmp;
        auto path = tmp("spool");
        QueueConfig c;
        if (!defaults) {
            c = config();
            c.batchSize = 5000;
        }
        c.queueId = 19;
        ReferenceSink sink(tmp("backend"));
        auto conflict = sample(1);
        conflict.engineeringValue = 22;
        CHECK(is<CommittedWatermark>(sink.submit({{20,T,1},{conflict}})));
        RejectFirst reject;
        reject.reason.assign(length, 'x');
        const std::string expected = length ? reject.reason : "sample key conflict";
        Number queued = 0;
        std::vector<Sample> first;
        {
            Collector q(path, c);
            Number seq = 0;
            for (int batch = 0; batch < 600; ++batch) {
                for (std::size_t i = 0; i < c.batchSize; ++i) {
                    auto s = sample(++seq);
                    if (!batch) first.push_back(s);
                    CHECK(q.offer(s, batch) == Admission::Buffered);
                }
                q.collect(batch);
                if (!defaults) {
                    CHECK(q.offer(sample(++seq), 1) == Admission::Buffered);
                    q.collect(1, true);
                    break;
                }
                if (q.status(T).dropped.count) break;
            }
            auto s = q.status(T);
            queued = s.queued;
            CHECK(s.high && !s.cursor && !s.quarantined);
            if (defaults) CHECK(queued > 440 && s.dropped.count == 1000);
            else CHECK(queued == 2 && !s.dropped.count);
            auto result = length ? q.replay(T, 1000, reject) : q.replay(T, 1000, sink);
            CHECK(is<PermanentReject>(result) && std::get<PermanentReject>(*result).reason == expected);
            s = q.status(T);
            CHECK(s.quarantined == 1 && s.lastRejection == expected && !s.cursor && s.queued == queued - 1);
        }
        {
            Collector q(path, c);
            CHECK(q.status(T).lastRejection == expected && q.status(T).quarantined == 1);
            CHECK(is<CommittedWatermark>(q.replay(T, 1100, sink)));
            auto s = q.status(T);
            CHECK(s.cursor == 2 && s.queued == queued - 2 && s.quarantined == 1);
            CHECK(sink.rows() == (defaults ? 1001 : 2));
            std::cout << "queued=" << queued << " reason bytes=" << expected.size() << " cursor=" << s.cursor << '\n';
        }
        detail::Database db(path + ".0.db");
        auto row = db.run("SELECT p.body,s.digest FROM history_spool s "
                          "JOIN history_payload p USING(n) WHERE n=1").at(0);
        CHECK(row.bytes() == detail::encode(first) && row.bytes(1) == detail::sha(row.bytes()));
        if (defaults) break; // one full 64 MiB run, using the real conflicting reference sink
    }
}
// A previously filled spool has no spare room to bulk-copy bodies into a new layout.
void inlineUpgrade() {
    Temp tmp;
    const auto path = tmp("inline");
    QueueConfig c;
    c.queueId = 19;
    { Collector empty(path, c); }
    std::vector<Sample> batch;
    for (Number i = 1; i <= 1000; ++i) batch.push_back(sample(i));
    auto body = detail::encode(batch), digest = detail::sha(body);
    {
        detail::Database db(path + ".0.db");
        detail::Transaction tx(db);
        db.run("DROP TABLE history_payload");
        db.run("CREATE INDEX history_ready ON history_spool(rejected,n)");
        for (Number n = 1; n <= 453; ++n)
            db.run("INSERT INTO history_spool(n,body,digest,reason) VALUES(?,?,?,zeroblob(256))", {n, body, digest});
        db.run("UPDATE history_state SET issued=453");
        tx.commit();
    }
    RejectFirst reject;
    reject.reason = "permanent";
    {
        Collector q(path, c);
        CHECK(q.status(T).queued == 453 && q.status(T).high);
        CHECK(is<PermanentReject>(q.replay(T, 0, reject)));
    }
    Collector q(path, c);
    CHECK(q.status(T).lastRejection == reject.reason && q.status(T).quarantined == 1);
    Fake next;
    CHECK(is<CommittedWatermark>(q.replay(T, 100, next)) && next.last.key.sequence == 2);
    CHECK(q.status(T).cursor == 2 && q.status(T).queued == 451);
    detail::Database db(path + ".0.db");
    auto row = db.run("SELECT body,digest FROM history_spool WHERE n=1").at(0);
    CHECK(row.bytes() == body && row.bytes(1) == digest);
}
void emptyReason() {
    for (const char *reason : {"", " \t\r\n"}) {
        Temp tmp;
        Collector q(tmp("queue"), config());
        for (int i : {1, 2}) {
            CHECK(q.offer(sample(i), 0) == Admission::Buffered);
            q.collect(0, true);
        }
        RejectFirst f;
        f.reason = reason;
        auto result = q.replay(T, 0, f);
        CHECK(is<PermanentReject>(result));
        CHECK(std::get<PermanentReject>(*result).reason == "permanent_reject_unspecified");
        CHECK(q.status(T).quarantined == 1 && q.status(T).lastRejection == "permanent_reject_unspecified");
        Fake next;
        CHECK(is<CommittedWatermark>(q.replay(T, 100, next)) && next.last.key.sequence == 2);
        CHECK(q.status(T).cursor == 2 && !q.status(T).queued);
    }
}
void backendException() {
    struct Throwing : HistorySink {
        Result submit(const Batch &) override { throw 17; }
    } bad;
    Temp tmp;
    Collector q(tmp("exception"), config());
    CHECK(q.offer(sample(1), 0) == Admission::Buffered);
    q.collect(0, true);
    CHECK(is<Retryable>(q.replay(T, 0, bad)));
    CHECK(!q.status(T).cursor && q.status(T).queued == 1 && !q.status(T).quarantined);
    Fake next;
    CHECK(!q.replay(T, 99, next) && is<CommittedWatermark>(q.replay(T, 100, next)));
    CHECK(next.last.key.sequence == 1 && q.status(T).cursor == 1);
}
void persistent() {
    Temp tmp;
    auto spool = tmp("persistent");
    {
        Collector q(spool, config());
        CHECK(q.offer(sample(1), 0) == Admission::Buffered);
        q.collect(0, true);
        for (auto path : {":memory:", "file::memory:?cache=shared", "file:x?mode=memory", " \t\n",
                          ":MeMoRy:", "FILE:x?MODE=MEMORY", "file:x?mode=me%6dory"}) {
            refuses([&]{ LegacyHistorySink disabled(path, 5, 12, {{7, 1}}); });
        }
    }
    Collector q(spool, config());
    CHECK(!q.status(T).cursor && q.status(T).queued == 1);
    LegacyHistorySink disk(tmp("target"), 5, 12, {{7, 1}});
    CHECK(is<CommittedWatermark>(q.replay(T, 100, disk)) && q.status(T).cursor == 1);
}
void legacy() {
    Temp tmp;
    refuses([]{ LegacyHistorySink disabled("", 5, 12, {{7, 1}}); });
    Bytes free = 0;
    LegacyHistorySink writer(tmp("legacy"), 5, 12, {{7, 1}}, 30,[&](const std::string &){ return free; });
    Batch b{{1, T, 1}, {sample(1)}};
    CHECK(is<Retryable>(writer.submit(b)));
    free = 512*MiB;
    CHECK(is<CommittedWatermark>(writer.submit(b)) && is<CommittedWatermark>(writer.submit(b)));
    b.samples[0].pointCode = 8;
    CHECK(is<PermanentReject>(writer.submit(b)));
    b.samples[0].pointCode = 7;
    b.samples[0].timeQuality = 1;
    CHECK(is<PermanentReject>(writer.submit(b)));
}
} // namespace
int main(int argc, char **argv) {
    try {
        CHECK(argc == 2);
        std::string name = argv[1];
        if (name == "sink") sink();
        else if (name == "batch") batch();
        else if (name == "outage") outage();
        else if (name == "disk") disk();
        else if (name == "sql") sql();
        else if (name == "capacity") capacity();
        else if (name == "archive") archive();
        else if (name == "migration") migration();
        else if (name == "quota" || name == "defaultquota") quota(name == "defaultquota");
        else if (name == "inlineupgrade") inlineUpgrade();
        else if (name == "emptyreason") emptyReason();
        else if (name == "exception") backendException();
        else if (name == "persistent") persistent();
        else if (name == "legacy") legacy();
        else return 2;
        std::cout << "station history " << name << " passed\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
