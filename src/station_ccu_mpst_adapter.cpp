#include "edge_gateway/station_ccu_mpst_adapter.hpp"
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/writeback_outcome.hpp"
#include "memory_point_store_layout.hpp"
#include "ota_query_sha256.hpp"
#include "station_ccu_ipc_internal.hpp"
#include <cmath>
#include <sys/mman.h>

namespace edge_gateway {
namespace {
using namespace ccu_ipc;
using Binding = MpstSouthboundBinding;
using maintenance_v2::Writer;
struct Segment {
    Fd pinned;
    std::unique_ptr<MemoryPointStore> store;
    const std::string name;
    explicit Segment(const std::string &n) : name(n) {
        pinned.reset(shm_open(name.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0));
        check();
        store = std::make_unique<MemoryPointStore>(name, MemoryStoreOpenMode::OpenExisting);
        check();
    }
    void check() const {
        struct stat st{}, current{};
        Fd named;
        named.reset(shm_open(name.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0));
        // A removed/replaced name must not silently redirect a commissioned mapping.
        require(!fstat(pinned.n, &st) && !fstat(named.n, &current) && st.st_dev == current.st_dev &&
                st.st_ino == current.st_ino && S_ISREG(st.st_mode) && st.st_uid == 0 && !(st.st_mode & 022) &&
                st.st_nlink == 1 && st.st_size == sizeof(memory_layout::SharedStoreLayout));
        memory_layout::SharedStoreHeader h{};
        require(pread(pinned.n, &h, sizeof(h), 0) == sizeof(h) && h.magic == memory_layout::kSharedStoreMagic &&
                h.version == 11 && memory_layout::hasValidRingCursors(h));
    }
};
struct Record {
    PhysicalAttempt attempt;
    MpstEvidence evidence;
    PendingWriteCommand original, rollback;
    std::int64_t completed = 0, deadline = 0, rollbackDeadline = 0;
    bool reconciled = false, failed = false, finished = false, converged = false;
};
std::string commandId(const PhysicalAttempt &a, const char *kind) {
    auto hash = ota_query_detail::sha256Hex(pack({kind, std::to_string(a.term), std::to_string(a.txId),
        std::to_string(a.attemptNo), a.deviceCommandSeq, a.mappingDigest, randomBytes(16)}));
    return std::string(kind) + "-" + hash.substr(0, 48); // fits MPST's 64-byte, NUL-terminated slot
}
bool sameAttempt(const PhysicalAttempt &a, const PhysicalAttempt &b) {
    return a.txId == b.txId && a.term == b.term && a.attemptNo == b.attemptNo && a.parentTxId == b.parentTxId &&
           a.mappingDigest == b.mappingDigest && a.deviceCommandSeq == b.deviceCommandSeq &&
           !(a.command.resource < b.command.resource) && !(b.command.resource < a.command.resource) &&
           a.command.target == b.command.target && a.command.qualifier == b.command.qualifier;
}
std::string receipt(MemoryPointStore &store, const PendingWriteCommand &c, std::int64_t &completed) {
    auto r = store.getWritebackResult(c.cmdId, c.index);
    if (!r)
        return "pending";
    if (r->cmdId != c.cmdId || r->index != c.index || r->highPriority || r->value != c.value ||
        r->requestedAt != c.ts || r->acceptedAt != c.acceptedAt || r->completedAt < c.ts ||
        r->completedAt > stationWallMs() || (completed && completed != r->completedAt))
        return "mismatched";
    if (r->outcomeUnknown || r->feedbackMismatch || isUnknownOutcomeStage(r->stage))
        return "unknown";
    if (!r->success)
        return "failed";
    if (r->stage != kWritebackSucceededStage || (r->verifyAttempted && !r->verifyPassed))
        return "unconfirmed";
    for (const auto &queued : store.peekPendingWriteCommands())
        if (queued.cmdId == c.cmdId)
            return "pending";
    completed = r->completedAt;
    return "succeeded";
}
std::string readback(MemoryPointStore &store, const Binding &b, const PendingWriteCommand &c,
                     std::int64_t completed, std::optional<double> &value) {
    value.reset();
    auto p = store.getLatestByIndex(b.readbackIndex, stationWallMs());
    const auto now = stationWallMs();
    if (!p || p->index != b.readbackIndex || !std::isfinite(p->value))
        return "missing-or-invalid";
    value = p->value;
    if (p->quality != 1 || p->sourceStale || p->stale || p->origin != LatestValueOrigin::Ordinary)
        return "bad-quality";
    if (p->ts <= c.ts || p->ts < completed || p->ts > now || now - p->ts > b.maxReadbackAgeMs ||
        (p->expireAt && now >= p->expireAt))
        return "stale";
    return std::abs(p->value - c.value) <= b.readbackTolerance ? "matched" : "deviation";
}
} // namespace

struct StationCcuMpstAdapter::Impl {
    std::string station, digest, approval;
    CcuId epoch = 0;
    Fd audit;
    std::function<bool(CcuId)> live;
    std::map<PhysicalResourceKey, Binding> bindings;
    std::map<std::string, Segment> segments;
    std::map<CcuId, Record> records;
    std::set<CcuId> monitoring;

    void checkApproval() const {
        require(geteuid() == 0);
        // readFile(true) walks parents and opens the single-link owner-only 0600 leaf without following links.
        auto v = parseJson(readFile(approval, true), 8);
        fields(v, {"stationId", "mappingEpoch"});
        require(id(v, "stationId") == station && static_cast<CcuId>(integer(v, "mappingEpoch")) == epoch);
    }
    void log(const Record &r, const char *event) const {
        const auto &e = r.evidence;
        const auto &b = bindings.at(r.attempt.command.resource);
        Writer w;
        w.beginObject().field("event", event).fieldInt("monoMs", stationMonotonicMs())
            .field("term", std::to_string(r.attempt.term)).field("txId", std::to_string(r.attempt.txId))
            .field("attemptNo", std::to_string(r.attempt.attemptNo)).field("mappingDigest", digest)
            .fieldInt("writeIndex", b.writeIndex).fieldInt("readbackIndex", b.readbackIndex)
            .fieldNum("target", r.attempt.command.target).fieldNum("safeFallbackValue", b.safeFallbackValue)
            .fieldInt("deliveredMonoMs", e.deliveredMonoMs).fieldInt("receiptCompletedMs", r.completed)
            .field("commandId", e.commandId).field("receiptStatus", e.receiptStatus)
            .field("readbackStatus", e.readbackStatus).field("rollbackCommandId", e.rollbackCommandId)
            .field("rollbackStatus", e.rollbackStatus);
        if (e.readbackValue)
            w.fieldNum("readbackValue", *e.readbackValue);
        if (e.rollbackReadbackValue)
            w.fieldNum("rollbackReadbackValue", *e.rollbackReadbackValue);
        auto line = w.endObject().text() + "\n";
        require(write(audit.n, line.data(), line.size()) == static_cast<ssize_t>(line.size()) && !fdatasync(audit.n));
    }
    void enqueue(Record &r, const Binding &b, bool fallback) {
        auto &c = fallback ? r.rollback : r.original;
        c.cmdId = fallback ? r.evidence.rollbackCommandId : r.evidence.commandId;
        c.index = b.writeIndex;
        c.value = fallback ? b.safeFallbackValue : r.attempt.command.target;
        c.source = "StationCcuGate";
        c.highPriority = false;
        require(std::isfinite(c.value) && c.value >= b.minValue && c.value <= b.maxValue);
        log(r, fallback ? "rollback-intent" : "handoff-intent");
        checkApproval();
        auto &segment = segments.at(b.shmName);
        require(live && live(r.attempt.term));
        segment.check();
        c.ts = c.acceptedAt = stationWallMs();
        require(c.ts > 0);
        segment.store->submitWriteCommand(c);
    }
    void fallback(Record &r, const Binding &b) {
        r.failed = true; // latch before any fallible operation; never retry an ambiguous handoff
        auto &e = r.evidence;
        e.closedLoopProof.clear();
        e.rollbackCommandId = commandId(r.attempt, "safe");
        e.rollbackStatus = "requested";
        try {
            enqueue(r, b, true);
            r.rollbackDeadline = stationMonotonicMs() + b.readbackTimeoutMs;
            e.rollbackStatus = "pending";
        } catch (...) {
            e.rollbackStatus = "handoff-failed";
        }
        log(r, "rollback-handoff");
    }
    void observeRollback(Record &r, const Binding &b, Segment &s) {
        auto &e = r.evidence;
        if (e.rollbackStatus != "pending")
            return;
        std::int64_t completed = 0;
        std::string status;
        try {
            s.check();
            status = receipt(*s.store, r.rollback, completed);
            if (status == "succeeded") {
                status = readback(*s.store, b, r.rollback, completed, e.rollbackReadbackValue);
                if (status != "matched" && stationMonotonicMs() < r.rollbackDeadline)
                    return;
            } else if (status == "pending" && stationMonotonicMs() < r.rollbackDeadline)
                return;
        } catch (...) {
            status = "unavailable";
        }
        e.rollbackStatus = status == "pending" ? "receipt-timeout" : status;
        log(r, "rollback-result");
    }
    void observe(Record &r) {
        auto &e = r.evidence;
        const auto &b = bindings.at(r.attempt.command.resource);
        auto &s = segments.at(b.shmName);
        if (r.failed)
            return observeRollback(r, b, s);
        if (!r.completed) {
            std::string status;
            try {
                s.check();
                status = receipt(*s.store, r.original, r.completed);
            } catch (...) {
                status = "unavailable";
            }
            if (status != e.receiptStatus) {
                e.receiptStatus = status;
                log(r, "receipt");
            }
            if (!r.completed)
                return;
            r.deadline = stationMonotonicMs() + b.readbackTimeoutMs;
        }
        try {
            s.check();
            e.readbackStatus = readback(*s.store, b, r.original, r.completed, e.readbackValue);
        } catch (...) {
            e.readbackStatus = "unavailable";
            e.readbackValue.reset();
        }
        const bool expired = stationMonotonicMs() >= r.deadline;
        if (e.readbackStatus == "matched" && !expired)
            r.converged = true;
        if (expired && (!r.converged || e.readbackStatus != "matched")) {
            if (e.readbackStatus == "matched")
                e.readbackStatus = "late";
            fallback(r, b);
        }
    }
};
StationCcuMpstAdapter::StationCcuMpstAdapter(const std::string &station, CcuId epoch,
        const std::string &digest, const std::string &file, const std::set<PhysicalResourceKey> &resources,
        const std::vector<Binding> &bindings) : impl_(std::make_unique<Impl>()) {
    auto &p = *impl_;
    require(identifier(station) && epoch && digest.size() == 64 && !resources.empty() &&
            bindings.size() == resources.size());
    p.station = station;
    p.epoch = epoch;
    p.digest = digest;
    p.approval = file;
    p.checkApproval();
    std::set<std::pair<std::string, std::uint32_t>> writes, reads;
    for (auto b : bindings) {
        require(b.resource.stationId == station && resources.count(b.resource));
        if (!b.shmName.empty() && b.shmName.front() != '/')
            b.shmName.insert(0, "/");
        require(!b.shmName.empty() && identifier(b.shmName.substr(1)) && b.writeIndex && b.readbackIndex &&
                writes.emplace(b.shmName, b.writeIndex).second && reads.emplace(b.shmName, b.readbackIndex).second);
        require(std::isfinite(b.minValue) && std::isfinite(b.maxValue) && std::isfinite(b.safeFallbackValue) &&
                b.minValue <= b.safeFallbackValue && b.safeFallbackValue <= b.maxValue &&
                std::isfinite(b.readbackTolerance) && b.readbackTolerance >= 0 &&
                b.readbackTimeoutMs >= 50 && b.readbackTimeoutMs <= 15000 &&
                b.maxReadbackAgeMs >= 1 && b.maxReadbackAgeMs <= 60000);
        require(p.bindings.emplace(b.resource, b).second);
        p.segments.try_emplace(b.shmName, b.shmName);
    }
}
StationCcuMpstAdapter::~StationCcuMpstAdapter() = default;
void StationCcuMpstAdapter::arm(const std::string &dir, std::function<bool(CcuId)> live) {
    require(live && !impl_->live);
    Fd parent;
    openDirectory(parent, dir, true);
    impl_->audit.reset(openat(parent.n, "mpst-audit.jsonl", O_NOFOLLOW | O_NONBLOCK | O_APPEND | O_CREAT |
                             O_CLOEXEC | O_WRONLY, 0600));
    struct stat st{};
    require(!fstat(impl_->audit.n, &st) && S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_nlink == 1 &&
            (st.st_mode & 07777) == 0600 && !fsync(parent.n));
    impl_->live = std::move(live);
}
bool StationCcuMpstAdapter::approves(const CcuCommand &c) const {
    auto it = impl_->bindings.find(c.resource);
    return it != impl_->bindings.end() && std::isfinite(c.target) && c.target >= it->second.minValue &&
           c.target <= it->second.maxValue;
}
void StationCcuMpstAdapter::deliver(const PhysicalAttempt &a) {
    require(a.txId && a.term && a.attemptNo && !a.parentTxId && identifier(a.deviceCommandSeq) &&
            a.mappingDigest == impl_->digest && approves(a.command));
    auto item = impl_->records.try_emplace(a.txId);
    require(item.second);
    auto &r = item.first->second;
    r.attempt = a;
    auto &e = r.evidence;
    e.commandId = commandId(a, "ccu");
    e.receiptStatus = "requested";
    e.readbackStatus = "not-verified";
    impl_->monitoring.insert(a.txId);
    try {
        impl_->enqueue(r, impl_->bindings.at(a.command.resource), false);
    } catch (...) {
        impl_->monitoring.erase(a.txId);
        e.receiptStatus = "handoff-failed";
        impl_->log(r, "handoff-failed");
        throw;
    }
    e.deliveredMonoMs = stationMonotonicMs();
    e.receiptStatus = "pending";
    impl_->log(r, "queued");
}
CcuDrainReport StationCcuMpstAdapter::cancelUndeliveredAndJoin() {
    // Synchronous handoff. Already handed-off MPST entries are not cancellable here. No claim
    // about driver/link/device drain; only an attributable terminal result can establish that.
    return {true, {}, {}, {}};
}
void StationCcuMpstAdapter::tick() {
    auto &active = impl_->monitoring;
    for (auto i = active.begin(); i != active.end();) {
        auto &r = impl_->records.at(*i);
        impl_->observe(r);
        if (r.failed && r.evidence.rollbackStatus != "pending")
            i = active.erase(i);
        else
            ++i;
    }
}
bool StationCcuMpstAdapter::verifyTerminalAndDrain(const PhysicalAttempt &a, const ReconciliationEvidence &e) {
    if (!impl_->records.count(a.txId))
        return false;
    auto &r = impl_->records.at(a.txId);
    if (!sameAttempt(a, r.attempt) || !r.evidence.deliveredMonoMs || r.failed || r.reconciled ||
        e.txId != a.txId || e.attemptNo != a.attemptNo || e.deviceCommandSeq != a.deviceCommandSeq ||
        e.kind != EvidenceKind::MatchedTerminalReceipt || e.result != TerminalResult::Executed ||
        e.proof != r.evidence.commandId)
        return false;
    impl_->observe(r);
    if (!r.completed || r.failed)
        return false;
    auto &s = impl_->segments.at(impl_->bindings.at(a.command.resource).shmName);
    s.check();
    if (receipt(*s.store, r.original, r.completed) != "succeeded")
        return false;
    r.reconciled = true;
    r.evidence.closedLoopProof = "read-" + r.evidence.commandId;
    return true;
}
bool StationCcuMpstAdapter::verifyClosedLoop(CcuId tx, bool abort, const std::string &proof) {
    if (!impl_->records.count(tx))
        return false;
    auto &r = impl_->records.at(tx);
    if (abort || r.failed || r.finished || !r.reconciled || proof.empty() || proof != r.evidence.closedLoopProof)
        return false;
    auto &s = impl_->segments.at(impl_->bindings.at(r.attempt.command.resource).shmName);
    s.check();
    if (receipt(*s.store, r.original, r.completed) != "succeeded")
        return false;
    impl_->observe(r);
    if (r.failed || r.evidence.readbackStatus != "matched" || !impl_->live(r.attempt.term))
        return false;
    impl_->log(r, "readback-verified");
    r.finished = true;
    impl_->monitoring.erase(tx);
    return true;
}
std::optional<MpstEvidence> StationCcuMpstAdapter::query(CcuId tx) const {
    auto i = impl_->records.find(tx);
    if (i == impl_->records.end())
        return {};
    return i->second.evidence;
}
} // namespace edge_gateway
