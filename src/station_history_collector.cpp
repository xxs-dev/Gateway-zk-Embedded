#include "station_history_codec.hpp"
#include <algorithm>
#include <atomic>
#include <map>
#include <filesystem>

namespace edge_gateway::history {
using namespace detail;
namespace {
constexpr std::uint64_t KiB = 1024;
constexpr std::uint64_t journalFloor = 64 * KiB;
constexpr auto maxCounter = std::numeric_limits<Number>::max();
void addGap(Gap &g, Number first, Number last, Number count) {
    if (!count)
        return;
    g.earliestReceivedMs = g.count ? std::min(g.earliestReceivedMs, first) : first;
    g.latestReceivedMs = std::max(g.latestReceivedMs, last);
    g.count += std::min(count, maxCounter - g.count);
}
struct Item { Sample sample; Number arrived; };
// Each lane has one producer and one consumer; a stalled worker cannot hold any producer lock.
class Ingress {
    static_assert(std::atomic<Number>::is_always_lock_free);
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    std::vector<Item> items;
    std::atomic<std::size_t> head{0}, tail{0};
    std::atomic<Number> first{maxCounter}, last{0}, lost{0};
    Number reported = 0;
  public:
    explicit Ingress(std::size_t size) : items(size + 1) {}
    Admission offer(const Sample &s, Number now, bool daemon) noexcept {
        auto pos = tail.load(std::memory_order_relaxed);
        auto next = (pos + 1) % items.size();
        if (next == head.load(std::memory_order_acquire)) {
            if (daemon) return Admission::Backpressured;
            first.store(std::min(first.load(), s.receivedMs));
            last.store(std::max(last.load(), s.receivedMs));
            if (lost.load() < maxCounter)
                ++lost;
            return Admission::Dropped;
        }
        items[pos] = {s, now};
        tail.store(next, std::memory_order_release);
        return Admission::Buffered;
    }
    const Item *front() const {
        auto pos = head.load(std::memory_order_relaxed);
        return pos == tail.load(std::memory_order_acquire) ? nullptr : &items[pos];
    }
    void pop() { head.store((head.load() + 1) % items.size(), std::memory_order_release); }
    void report(Gap &pending) {
        auto n = lost.load();
        addGap(pending, first.load(), last.load(), n - reported);
        reported = n;
    }
};
struct Lane {
    Ingress ingress;
    std::string path;
    Database db;
    StorageBudget budget;
    std::vector<Sample> forming;
    std::map<decltype(identity(Sample{})), std::size_t> keys;
    Gap pending;
    Number start = 0;
    const bool daemon;
    std::atomic<bool> blocked{false};
    std::atomic<std::uint64_t> accepted{0};
    std::uint64_t formingOffers = 0, persisted = 0;
    bool pressure = false;
    std::string error;

    Lane(std::string name, const QueueConfig &cfg, std::size_t k, StorageBudget limits, bool retain)
        : ingress(cfg.batchSize * 2), path(std::move(name)), db(path), budget(limits), daemon(retain) {
        db.run("PRAGMA busy_timeout=0");
        // DELETE journal + EXTRA sync. Cap the main file below half so a rollback journal fits too.
        auto page = db.run("PRAGMA page_size").at(0).n();
        auto cap = Number((budget.maxBytes / 2 - journalFloor) / page);
        auto pragma = "PRAGMA max_page_count=" + std::to_string(cap);
        if (page != 4096 || db.run(pragma.c_str()).at(0).n() != cap)
            throw std::runtime_error("history disk quota");
        Transaction tx(db);
        db.run("CREATE TABLE IF NOT EXISTS history_state(id INTEGER PRIMARY KEY,q INTEGER,k INTEGER,"
               "issued INTEGER,cursor INTEGER,attempt INTEGER,lost INTEGER,first INTEGER,last INTEGER)");
        db.run("CREATE TABLE IF NOT EXISTS history_spool(n INTEGER PRIMARY KEY,body BLOB NOT NULL,"
               "digest BLOB NOT NULL,rejected INTEGER DEFAULT 0,reason BLOB)");
        // Reuse the old index page even when upgrading a full spool. No secondary index has to
        // grow on rejection. Existing inline batches stay readable without a bulk copy.
        db.run("DROP INDEX IF EXISTS history_ready");
        db.run("CREATE TABLE IF NOT EXISTS history_payload(n INTEGER PRIMARY KEY,body BLOB NOT NULL)");
        db.run("INSERT OR IGNORE INTO history_state VALUES(1,?,?,0,0,-1,0,0,0)", {cfg.queueId, Number(k)});
        auto row = db.run("SELECT q,k FROM history_state WHERE id=1").at(0);
        if (row.n() != cfg.queueId || row.n(1) != Number(k))
            throw std::runtime_error("history spool identity");
        tx.commit();
    }
    Gap saved() const {
        auto row = db.run("SELECT lost,first,last FROM history_state").at(0);
        return {row.n(), row.n(1), row.n(2)};
    }
    bool metadataSpace(const QueueConfig &cfg, std::uint64_t extra = 0) const {
        return checkStorageWriteAdmission(budget, path, journalFloor + extra, cfg.probe).allowed;
    }
    void recordGap(const QueueConfig &cfg) {
        if (!pending.count)
            return;
        try {
            if (!metadataSpace(cfg))
                return;
            Transaction tx(db);
            auto g = saved();
            addGap(g, pending.earliestReceivedMs, pending.latestReceivedMs, pending.count);
            db.run("UPDATE history_state SET lost=?,first=?,last=?", {g.count, g.earliestReceivedMs, g.latestReceivedMs});
            tx.commit();
            pending = {};
        } catch (const std::exception &) {
            error = "gap pending: storage unavailable";
        }
    }
    void persist(const QueueConfig &cfg) {
        if (forming.empty())
            return;
        try {
            auto body = encode(forming);
            // Allow both main-file growth and rollback/checkpoint scratch, including current sidecars.
            // SQLite keeps freed pages in the main file after replay. The footprint already
            // includes them: charge growth only beyond the freelist, but keep full journal room.
            auto pages = (body.size() + 4095) / 4096 + 4;
            auto reusable = std::size_t(db.run("PRAGMA freelist_count").at(0).n());
            auto cost = journalFloor + estimateStorageWriteBytes(pages + (pages - std::min(pages, reusable)));
            auto admission = checkStorageWriteAdmission(budget, path, cost, cfg.probe);
            if (!admission.allowed)
                throw std::runtime_error(admission.reason);
            Transaction tx(db);
            auto n = db.run("SELECT issued FROM history_state").at(0).n();
            if (n == maxCounter)
                throw std::overflow_error("history sequence exhausted");
            // Reserve the complete disposition at enqueue. Only this small row changes on rejection;
            // SQLite stores integers 0 and 1 at the same width, and the reason can only shrink.
            db.run("INSERT INTO history_payload VALUES(?,?)", {n+1, body});
            db.run("INSERT INTO history_spool(n,body,digest,reason) VALUES(?,zeroblob(0),?,zeroblob(256))",
                   {n+1, sha(body)});
            db.run("UPDATE history_state SET issued=?", {n+1});
            tx.commit();
            if (daemon) {
                persisted += formingOffers;
                formingOffers = 0;
                blocked.store(false);
            }
            pressure = false;
            error.clear();
        } catch (const std::exception &) {
            pressure = true;
            error = "history spool quota or write failure";
            if (daemon) {
                blocked.store(true);
                return; // retain the exact batch, its deduplication index and the untouched ingress tail
            }
            for (const auto &s : forming)
                addGap(pending, s.receivedMs, s.receivedMs, 1);
        }
        forming.clear();
        keys.clear();
    }
    void drain(const QueueConfig &cfg, Number now, bool flush) {
        ingress.report(pending);
        if (blocked.load()) {
            persist(cfg);
            if (blocked.load()) return;
        }
        // Bound work per poll even if the producer keeps filling the ring.
        for (std::size_t i = 0; i < cfg.batchSize * 2; ++i) {
            auto item = ingress.front();
            if (!item)
                break;
            if (!forming.empty() && item->arrived - start >= cfg.delayMs) {
                persist(cfg);
                if (blocked.load()) return;
                if (!daemon) break;
            }
            if (forming.empty())
                start = item->arrived;
            const auto &s = item->sample;
            auto key = keys.emplace(identity(s), forming.size());
            if (key.second)
                forming.push_back(s);
            else if (encode(forming[key.first->second]) != encode(s)) {
                // Keep conflicting deliveries separate so the sink can quarantine the conflicting batch.
                persist(cfg);
                if (blocked.load()) return;
                if (!daemon) break;
                keys.emplace(identity(s), 0);
                forming.push_back(s);
                start = item->arrived;
            }
            if (daemon) ++formingOffers;
            ingress.pop();
            if (forming.size() == cfg.batchSize) {
                persist(cfg);
                if (blocked.load()) return;
                if (!daemon) break;
            }
        }
        if (!forming.empty() && (flush || now - start >= cfg.delayMs))
            persist(cfg);
        recordGap(cfg);
    }
};
} // namespace

struct Collector::Impl {
    QueueConfig cfg;
    std::array<std::unique_ptr<Lane>, 3> lanes;
    Impl(const std::string &base, QueueConfig config, Profile profile) : cfg(std::move(config)) {
        const bool daemon = profile == Profile::StationDaemon;
        if (cfg.queueId <= 0 || cfg.batchSize < (daemon ? 1U : 1000U) ||
            cfg.batchSize > (daemon ? 2048U : 5000U) || cfg.delayMs < (daemon ? 100 : 1) ||
            cfg.delayMs > (daemon ? 10000 : 100) || cfg.replayIntervalMs <= 0 || !cfg.highPercent || cfg.highPercent > 100 ||
            cfg.minFreeBytes > (1ULL << 60) || base.empty() || base.front() != '/' || base.find('\0') != base.npos)
            throw std::invalid_argument("history queue configuration");
        // Reserve schema/index overhead and a full rollback journal even at maximum batch size.
        for (auto limit : cfg.bytes)
            if (limit < 2 * (journalFloor + cfg.batchSize * sampleBytes + 64 * KiB) || limit > (1ULL << 42))
                throw std::invalid_argument("history queue quotas");
        const auto filename = [&](std::size_t k) { return base + "." + std::to_string(k) + ".db"; };
        const bool reopen = std::filesystem::exists(filename(0));
        for (std::size_t k = 0; k < lanes.size(); ++k) {
            if (std::filesystem::exists(filename(k)) != reopen ||
                (reopen && std::filesystem::file_size(filename(k)) == 0))
                throw std::runtime_error("incomplete history spool: verify queue generation");
        }
        for (std::size_t k = 0; k < lanes.size(); ++k) {
            // Conservative independent reservations. Neither event lane can spend the other's budget.
            auto reserve = cfg.minFreeBytes;
            for (std::size_t j : {1U, 2U})
                if (j != k)
                    reserve += cfg.bytes[j];
            StorageBudget budget{cfg.bytes[k], reserve};
            auto path = filename(k);
            if (!reopen && !checkStorageWriteAdmission(budget, path, journalFloor, cfg.probe).allowed)
                throw std::runtime_error("history startup space");
            lanes[k] = std::make_unique<Lane>(path, cfg, k, budget, daemon);
        }
    }
};
Collector::Collector(std::string path, QueueConfig cfg, Profile profile)
    : impl_(std::make_unique<Impl>(path, std::move(cfg), profile)) {}
Collector::~Collector() = default;
Admission Collector::offer(const Sample &s, Number now) noexcept {
    if (!valid(s) || now < 0)
        return Admission::Invalid;
    auto &lane = *impl_->lanes[std::size_t(s.stream)];
    if (lane.blocked.load()) return Admission::Backpressured;
    auto result = lane.ingress.offer(s, now, lane.daemon);
    if (lane.daemon && result == Admission::Buffered) ++lane.accepted;
    return result;
}
DaemonProgress Collector::daemonProgress(Stream stream) const {
    const auto &lane = *impl_->lanes.at(std::size_t(stream));
    return {lane.accepted.load(), lane.persisted, lane.blocked.load()};
}
void Collector::collect(Number now, bool flush) {
    if (now < 0)
        throw std::invalid_argument("history elapsed time");
    for (std::size_t k : {1U, 2U, 0U})
        impl_->lanes[k]->drain(impl_->cfg, now, flush);
}
Status Collector::status(Stream stream) const {
    auto &lane = *impl_->lanes.at(std::size_t(stream));
    auto &db = lane.db;
    Status s;
    s.queued = db.run("SELECT count(*) FROM history_spool WHERE rejected=0").at(0).n();
    s.quarantined = db.run("SELECT count(*) FROM history_spool WHERE rejected=1").at(0).n();
    s.cursor = db.run("SELECT cursor FROM history_state").at(0).n();
    s.dropped = lane.saved();
    addGap(s.dropped, lane.pending.earliestReceivedMs, lane.pending.latestReceivedMs, lane.pending.count);
    s.gapPending = lane.pending.count > 0;
    auto used = db.run("PRAGMA page_count").at(0).n() - db.run("PRAGMA freelist_count").at(0).n();
    s.high = lane.pressure || s.gapPending || std::uint64_t(used) * 4096 * 100 >=
             (lane.budget.maxBytes / 2 - journalFloor) * impl_->cfg.highPercent;
    s.lastError = lane.error;
    auto rejected = db.run("SELECT reason,length(body) FROM history_spool WHERE rejected=1 ORDER BY n DESC LIMIT 1");
    if (!rejected.empty()) {
        s.lastRejection = rejected.front().bytes();
        if (rejected.front().n(1)) {
            while (!s.lastRejection.empty() && s.lastRejection.back() == '\0')
                s.lastRejection.pop_back();
        }
    }
    return s;
}
std::optional<Result> Collector::replay(Stream stream, Number now, HistorySink &sink) {
    auto &lane = *impl_->lanes.at(std::size_t(stream));
    auto &db = lane.db;
    try {
        Transaction attempt(db);
        auto last = db.run("SELECT attempt FROM history_state").at(0).n();
        if (now < 0 || now < last)
            return Retryable{"history clock rollback"};
        if (last >= 0 && now - last < impl_->cfg.replayIntervalMs)
            return {};
        auto rows = db.run("SELECT s.n,coalesce(p.body,s.body),s.digest,length(s.body) FROM history_spool s "
                           "LEFT JOIN history_payload p ON p.n=s.n WHERE s.rejected=0 ORDER BY s.n LIMIT 1");
        if (rows.empty())
            return {};
        const auto &row = rows.front();
        auto n = row.n();
        if (sha(row.bytes(1)) != row.bytes(2))
            return Retryable{"history spool checksum"};
        Batch b{{impl_->cfg.queueId, stream, n}, decode(row.bytes(1))};
        if (!valid(b))
            return Retryable{"history spool format"};
        if (!lane.metadataSpace(impl_->cfg, row.bytes(1).size()))
            return Retryable{"insufficient history acknowledgement space"};
        db.run("UPDATE history_state SET attempt=?", {now});
        attempt.commit(); // never hold a local transaction while calling the backend
        Result result;
        try {
            result = sink.submit(b);
        } catch (...) {
            return Retryable{"history backend exception"};
        }
        if (std::holds_alternative<Retryable>(result))
            return result;
        Transaction ack(db);
        if (auto commit = std::get_if<CommittedWatermark>(&result)) {
            auto key = commit->durable;
            if (key.queueId != b.key.queueId || key.stream != stream || key.sequence != n)
                return Retryable{"wrong commit watermark"};
            db.run("DELETE FROM history_payload WHERE n=?", {n});
            db.run("DELETE FROM history_spool WHERE n=?", {n});
            db.run("UPDATE history_state SET cursor=max(cursor,?)", {n});
        } else {
            auto &rejection = std::get<PermanentReject>(result);
            if (rejection.reason.find_first_not_of(" \t\n\r\f\v") == std::string::npos)
                rejection.reason = "permanent_reject_unspecified";
            auto reason = rejection.reason.substr(0, 256);
            // Old inline rows already reserved 256 bytes. Preserve their exact record size so
            // SQLite can overwrite in place instead of allocating a second overflow chain.
            if (row.n(3))
                reason.resize(256, '\0');
            db.run("UPDATE history_spool SET rejected=1,reason=? WHERE n=?", {reason, n});
        }
        ack.commit();
        lane.pressure = false;
        return result;
    } catch (const std::exception &) {
        return Retryable{"history replay or local acknowledgement failed"};
    }
}
} // namespace edge_gateway::history
