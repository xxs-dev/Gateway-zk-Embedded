#include "edge_gateway/station_ccu_egress_gate.hpp"
#include "station_ccu_codec.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace edge_gateway {
using namespace ccu_detail;
namespace {
using Set = std::set<std::string>;
// An unavailable clock denies delivery but cannot prove expiry and retire a reservation.
std::int64_t commandNow(const CcuChecks &checks) noexcept {
    try {
        return checks.monoMs();
    } catch (...) {
        return -1;
    }
}
bool valid(const PhysicalResourceKey &k) {
    return identifier(k.stationId) && identifier(k.physicalDeviceId) &&
           k.controlDimension >= ControlDimension::ActivePower &&
           k.controlDimension <= ControlDimension::ProtectionDomain;
}
std::string key(const PhysicalResourceKey &k) {
    return k.stationId + "/" + k.physicalDeviceId + "/" +
           std::to_string(static_cast<unsigned>(k.controlDimension));
}
std::string encode(const CcuCommand &c) {
    require(valid(c.resource) && std::isfinite(c.target));
    std::uint64_t bits;
    static_assert(sizeof(bits) == sizeof(c.target));
    std::memcpy(&bits, &c.target, sizeof(bits));
    return pack({c.resource.stationId, c.resource.physicalDeviceId,
                 std::to_string(static_cast<unsigned>(c.resource.controlDimension)), std::to_string(bits),
                 std::to_string(c.qualifier)});
}
CcuCommand decode(const std::string &s) {
    auto f = unpack(s);
    require(f.size() == 5);
    auto bits = number(f[3]);
    double target;
    std::memcpy(&target, &bits, sizeof(bits));
    return {{f[0], f[1], static_cast<ControlDimension>(number(f[2]))},
            target,
            static_cast<unsigned>(number(f[4]))};
}
struct Binding {
    std::string subject, session, source, command;
    std::vector<std::string> steps;
    CcuId selectUntilMonoMs = 0, leaseEpoch = 0, mappingEpoch = 0, clockEpoch = 0;
    std::int64_t commandDeadlineMonoMs = 0;
    std::string encodeBody() const {
        return pack({subject, session, source, command, pack(steps), std::to_string(selectUntilMonoMs),
                     std::to_string(leaseEpoch), std::to_string(mappingEpoch), std::to_string(clockEpoch),
                     std::to_string(commandDeadlineMonoMs)});
    }
};
Binding binding(const CcuLedgerRow &r) {
    auto f = unpack(r.body);
    // Old nine-field bindings remain readable for attribution, never for a new handoff.
    require(f.size() == 9 || f.size() == 10);
    auto deadline = f.size() == 10 ? number(f[9]) : 0;
    require(deadline <= INT64_MAX);
    return {f[0], f[1], f[2], f[3], unpack(f[4]), number(f[5]), number(f[6]), number(f[7]), number(f[8]),
            static_cast<std::int64_t>(deadline)};
}
Binding bindIntent(const CcuIntent &i, const CcuAuthority &a, CcuId selectUntil) {
    require(identifier(i.subjectId) && identifier(i.sessionId) && identifier(i.source) &&
            i.steps.size() <= 256 && i.commandDeadlineMonoMs >= 0);
    Binding b{i.subjectId, i.sessionId, i.source, encode(i.command), {}, selectUntil, a.leaseEpoch,
              a.mappingEpoch, a.clockEpoch, i.commandDeadlineMonoMs};
    for (const auto &c : i.steps)
        b.steps.push_back(encode(c));
    return b;
}
bool terminal(const std::string &s) { return s == "Rejected" || s == "ProvenNotSent" || s == "Completed"; }
bool same(const CcuAuthority &a, const CcuAuthority &b) {
    return std::tie(a.term, a.leaseEpoch, a.mappingEpoch, a.clockEpoch, a.ownerId, a.leaseToken,
                    a.mappingDigest, a.leaseUntilMonoMs) == std::tie(b.term, b.leaseEpoch, b.mappingEpoch,
                                                                     b.clockEpoch, b.ownerId, b.leaseToken,
                                                                     b.mappingDigest, b.leaseUntilMonoMs);
}
bool validDigest(const std::string &s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == s.npos;
}
PhysicalAttempt attempt(const CcuLedgerRow &r) {
    return {r.txId,
            r.parentTxId,
            r.attemptNo,
            r.term,
            r.mappingDigest,
            r.deviceCommandSeq,
            decode(binding(r).command)};
}
std::string drainAudit(const CcuDrainReport &d) {
    auto seq = [](const std::optional<CcuId> &s) { return s ? std::to_string(*s) : std::string(); };
    return pack({d.joined ? "joined" : "unproven", seq(d.driverSequence), seq(d.linkSequence),
                 seq(d.deviceSequence)});
}
bool proofRef(const std::string &s) {
    return identifier(s);
} // opaque certified evidence handle, not unbounded/raw payload
bool generation(const CcuLedgerRow &r, const CcuAuthority &a) {
    return r.term == a.term && r.mappingDigest == a.mappingDigest;
}
} // namespace
void ConflictGraph::add(const PhysicalResourceKey &k) {
    require(valid(k));
    adjacent_.try_emplace(k);
}
void ConflictGraph::couple(const PhysicalResourceKey &a, const PhysicalResourceKey &b) {
    require(a.stationId == b.stationId);
    add(a);
    add(b);
    adjacent_[a].insert(b);
    adjacent_[b].insert(a);
}
Set ConflictGraph::expand(const std::string &station, const std::vector<PhysicalResourceKey> &keys) const {
    bool unknown = keys.empty();
    Set seen;
    auto todo = keys;
    while (!todo.empty()) {
        auto k = todo.back();
        todo.pop_back();
        require(valid(k) && k.stationId == station);
        if (!seen.insert(key(k)).second)
            continue;
        auto i = adjacent_.find(k);
        if (i == adjacent_.end()) {
            unknown = true;
            continue;
        }
        todo.insert(todo.end(), i->second.begin(), i->second.end());
    }
    return unknown ? Set{"*"} : seen;
}
StationCcuEgressGate::StationCcuEgressGate(std::string directory, std::string station, ConflictGraph graph,
                                           CcuChecks checks, std::shared_ptr<IMonotonicAnchor> anchor,
                                           bool provision)
    : station_(std::move(station)), graph_(std::move(graph)), checks_(std::move(checks)),
      ledger_(directory, station_, std::move(anchor), provision,
              [this](const CcuLedgerRow &r) { project(r); }) {
    lifecycleTerm_ = ledger_.meta_.term;
    if (ledger_.healthy_)
        recover("boot");
}
StationCcuEgressGate::~StationCcuEgressGate() {
    try {
        revoke();
    } catch (...) {
    }
}
bool StationCcuEgressGate::healthy() const {
    std::lock_guard<std::mutex> l(barrier_);
    return ledger_.healthy_;
}
bool StationCcuEgressGate::isOpen() const { return admitting_.load(); }
void StationCcuEgressGate::project(const CcuLedgerRow &r) {
    if (r.state == "Gate")
        return;
    const auto k = r.parentTxId ? r.txId : r.selectId;
    require(k != 0);
    if (r.parentTxId) {
        if (!records_.count(k))
            children_[r.parentTxId].push_back(k);
    } else if (terminal(r.state))
        liveRoots_.erase(k);
    else
        liveRoots_.insert(k);
    if (r.txId && r.attemptNo == 1 && (r.state == "ConfirmedUnstable" || r.state == "Completed") &&
        r.reason == "attributable-terminal") {
        auto evidence = unpack(r.evidence);
        if (evidence.size() == 5 &&
            (evidence[0] == std::to_string(int(EvidenceKind::MatchedTerminalReceipt)) ||
             evidence[0] == std::to_string(int(EvidenceKind::AttributableDeviceSeq)) ||
             evidence[0] == std::to_string(int(EvidenceKind::CertifiedTerminalReadback))) &&
            evidence[1] == std::to_string(int(TerminalResult::Executed))) {
            executedReceipts_.insert(r.txId);
            if (evidence[0] == std::to_string(int(EvidenceKind::MatchedTerminalReceipt)))
                matchedReceipts_.insert(r.txId);
        }
    }
    if (r.state == "ConfirmedUnstable" && r.reason == "allocation-executed") {
        const auto &steps = children_.at(r.txId);
        if (steps.size() == binding(r).steps.size() && !steps.empty() &&
            std::all_of(steps.begin(), steps.end(), [this](auto id) { return executedReceipts_.count(id); }))
            executedReceipts_.insert(r.txId);
    }
    if (r.state == "Completed" && r.reason == "approved-safe-abort") {
        executedReceipts_.erase(r.txId);
        matchedReceipts_.erase(r.txId);
    }
    records_[k] = r;
    if (r.txId)
        txKeys_[r.txId] = k;
}
bool StationCcuEgressGate::store(CcuLedgerRow r, const CcuMeta &m) {
    try {
        ledger_.append(r, m);
        project(r);
        return true;
    } catch (...) {
        ledger_.healthy_ = false;
        admitting_ = false;
        return false;
    }
}
bool StationCcuEgressGate::recover(const std::string &reason, const CcuDrainReport &drain) {
    auto m = ledger_.meta_;
    m.egressOpen = false;
    CcuLedgerRow ev;
    ev.state = "Gate";
    ev.term = m.term;
    ev.reason = reason;
    ev.evidence = drainAudit(drain);
    if (!store(ev, m))
        return false;
    for (const auto &item : records_) {
        auto r = item.second;
        if (r.state == "Selected")
            r.state = "Rejected";
        else if (r.state == "MaybeSent")
            r.state = "Unknown";
        else if (r.state == "Accepted" && binding(r).steps.empty())
            r.state = "ProvenNotSent"; // never handed off
        else if (r.state == "Accepted") {
            // A crash can leave the final child's witnessed completion ahead of the parent projection.
            if (!confirmCompletedAllocation(r))
                return false;
            continue; // neither confirmation nor an incomplete allocation releases the parent's locks
        } else
            continue;
        r.reason = reason;
        if (!store(r, m))
            return false;
    }
    return true;
}
bool StationCcuEgressGate::registerAdapter(std::shared_ptr<IPhysicalWriteAdapter> a) {
    std::lock_guard<std::mutex> l(barrier_);
    try {
        if (adapter_ || !a || !a->controlledCancellation() || a->hiddenQueueOrRetry())
            return false;
        adapter_ = std::move(a);
        return true;
    } catch (...) {
        return false;
    }
}
bool StationCcuEgressGate::witnessed() {
    if (ledger_.witnessed())
        return true;
    admitting_ = false;
    return false;
}
bool StationCcuEgressGate::allowed(const CcuAuthority &a, bool requireOpen, std::int64_t *safeUntil) {
    if (!witnessed())
        return false;
    if (!adapter_ || (requireOpen && (!admitting_ || !same(a, active_))))
        return false;
    try {
        auto p = checks_.livePermit(a);
        if (safeUntil)
            *safeUntil = p.safetyUntilMonoMs;
        auto now = checks_.monoMs();
        return now >= 0 && now < a.leaseUntilMonoMs && now < p.safetyUntilMonoMs &&
               same(p.exclusiveLease, a) && p.fencingEffective && p.protectionAllows &&
               p.safety.network.allowNewCommands && !p.safety.network.dataStale &&
               p.safety.ups.allowNewDispatch && !p.safety.ups.watchdogBlocked &&
               p.clock.clientUsable(a.clockEpoch) && (!requireOpen || admitting_.load());
    } catch (...) {
        return false;
    }
}
bool StationCcuEgressGate::permits(const CcuAuthority &a) {
    std::lock_guard<std::mutex> l(barrier_);
    return allowed(a);
}
bool StationCcuEgressGate::open(const CcuAuthority &a) { return openImpl(a, false); }
bool StationCcuEgressGate::openImpl(const CcuAuthority &a, bool staged) {
    std::lock_guard<std::mutex> cycle(lifecycle_);
    std::lock_guard<std::mutex> l(barrier_);
    const auto &m = ledger_.meta_;
    if (staged ? (!stagedTerm_ || a.term != stagedTerm_ || a.term != m.term || a.ownerId != m.ownerId)
               : a.term <= m.term)
        return false;
    if (a.mappingEpoch != graph_.mappingEpoch_ || a.mappingDigest != graph_.mappingDigest_ || admitting_ ||
        !identifier(a.ownerId) || a.leaseToken.empty() || !validDigest(a.mappingDigest) ||
        a.term > INT64_MAX || a.leaseEpoch <= m.leaseEpoch || a.leaseEpoch > INT64_MAX || !a.mappingEpoch ||
        a.mappingEpoch < m.mappingEpoch || a.mappingEpoch > INT64_MAX ||
        (a.mappingEpoch == m.mappingEpoch && a.mappingDigest != m.mappingDigest) || !a.clockEpoch ||
        a.clockEpoch < m.clockEpoch || a.clockEpoch > INT64_MAX || !allowed(a, false))
        return false;
    CcuDrainReport drain;
    try {
        drain = adapter_->cancelUndeliveredAndJoin();
        if (!drain.joined)
            return false;
    } catch (...) {
        return false;
    }
    CcuLedgerRow ev;
    ev.state = "Gate";
    ev.reason = "new-authority";
    ev.evidence = drainAudit(drain);
    ev.term = a.term;
    if (!store(ev, {a.term, a.leaseEpoch, a.mappingEpoch, a.clockEpoch, a.ownerId, a.mappingDigest, true}))
        return false;
    lifecycleTerm_ = a.term;
    stagedTerm_ = 0;
    active_ = a;
    if (!expireReservations()) return false;
    admitting_ = true;
    return true;
}
bool StationCcuEgressGate::revoke() {
    std::lock_guard<std::mutex> cycle(lifecycle_);
    return revokeLocked();
}
bool StationCcuEgressGate::revokeLocked() {
    stagedTerm_ = 0;
    {
        std::lock_guard<std::mutex> close(handoff_);
        admitting_ = false;
    }
    std::lock_guard<std::mutex> l(barrier_);
    active_ = {};
    CcuDrainReport drain;
    try {
        if (adapter_)
            drain = adapter_->cancelUndeliveredAndJoin();
        else
            drain.joined = true;
    } catch (...) {
    }
    return ledger_.healthy_ &&
           recover(drain.joined ? "revoked-local-drain" : "revoked-drain-unproven", drain) && drain.joined;
}
std::optional<CcuMeta> StationCcuEgressGate::haView(const std::string &station, const std::string &mapping) {
    std::lock_guard<std::mutex> l(barrier_);
    if (station != station_ || mapping != graph_.mappingDigest_ || !witnessed() ||
        (ledger_.meta_.mappingEpoch && (ledger_.meta_.mappingEpoch != graph_.mappingEpoch_ ||
                                       ledger_.meta_.mappingDigest != mapping)))
        return {};
    return ledger_.meta_;
}
bool StationCcuEgressGate::haFence(const CcuMeta &previous, CcuId term, const std::string &owner) {
    std::lock_guard<std::mutex> cycle(lifecycle_);
    // Don't wait behind a physical handoff before publishing closure. lifecycle_
    // serializes every term transition, including legacy open and staged activation.
    if (lifecycleTerm_ != previous.term || term <= previous.term || term > INT64_MAX || !identifier(owner))
        return false;
    if (!revokeLocked())
        return false;
    std::lock_guard<std::mutex> l(barrier_);
    auto m = ledger_.meta_;
    m.term = term;
    m.ownerId = owner;
    CcuLedgerRow row;
    row.state = "Gate";
    row.reason = "ha-fenced-closed";
    row.term = term;
    if (!store(row, m))
        return false;
    lifecycleTerm_ = stagedTerm_ = term;
    return true;
}
void StationCcuEgressGate::withdraw(CcuId term) {
    std::lock_guard<std::mutex> cycle(lifecycle_);
    if (!term || term != lifecycleTerm_)
        return; // a delayed step-down must not close a successor's gate
    revokeLocked();
}
bool StationCcuEgressGate::haRenew(const CcuAuthority &previous, const CcuAuthority &next) {
    std::lock_guard<std::mutex> l(barrier_);
    auto extended = previous;
    extended.leaseUntilMonoMs = next.leaseUntilMonoMs;
    if (!admitting_ || !same(active_, previous) || !same(extended, next) ||
        next.leaseUntilMonoMs <= previous.leaseUntilMonoMs || !allowed(next, false) ||
        !beforeCommandDeadline(previous.leaseUntilMonoMs) || !admitting_)
        return false;
    active_ = next;
    return true;
}
bool StationCcuEgressGate::haReady(const CcuAuthority &a, const PhysicalResourceKey &key) {
    std::lock_guard<std::mutex> l(barrier_);
    return valid(key) && key.stationId == station_ && allowed(a) && expireReservations() &&
           !blocked(graph_.expand(station_, {key}));
}
void StationCcuEgressGate::disconnect(const std::string &session) {
    std::lock_guard<std::mutex> l(barrier_);
    for (auto it = liveRoots_.begin(); it != liveRoots_.end();) {
        auto r = records_.at(*it++);
        if (r.state == "Selected" && binding(r).session == session) {
            r.state = "Rejected";
            r.reason = "session-disconnected";
            if (!store(r, ledger_.meta_))
                return;
        }
    }
}
bool StationCcuEgressGate::expireReservations() {
    const auto now = commandNow(checks_);
    if (now < 0)
        return false;
    for (auto it = liveRoots_.begin(); it != liveRoots_.end();) {
        auto r = records_.at(*it++);
        if (r.state != "Selected" && (r.state != "Accepted" || r.attemptNo))
            continue;
        const auto b = binding(r);
        if (r.state == "Selected") {
            if (static_cast<CcuId>(now) < b.selectUntilMonoMs && now < b.commandDeadlineMonoMs)
                continue;
            r.state = "Rejected";
            r.reason = "select-expired";
        } else {
            // SBO expiry does not retire Accepted. Only its command or issuing lease can.
            if (now < b.commandDeadlineMonoMs && r.term == active_.term && now < active_.leaseUntilMonoMs)
                continue;
            auto children = children_.find(r.txId);
            if (children != children_.end()) {
                const auto &ids = children->second;
                if (std::any_of(ids.begin(), ids.end(), [&](auto id) {
                        const auto &child = records_.at(id);
                        return child.attemptNo || (child.state != "Accepted" && child.state != "ProvenNotSent");
                    }))
                    continue; // even one attempted child keeps the whole conflict domain reserved
                for (auto id : ids) {
                    auto child = records_.at(id);
                    if (child.state == "Accepted") {
                        child.state = "ProvenNotSent";
                        child.reason = "parent-expired";
                        if (!store(child, ledger_.meta_)) return false;
                    }
                }
            }
            r.state = "ProvenNotSent";
            r.reason = "command-or-lease-expired";
        }
        // project() removes the root only after a witnessed append succeeds.
        if (!store(r, ledger_.meta_)) return false;
    }
    return true;
}
bool StationCcuEgressGate::blocked(const Set &keys) const {
    for (auto id : liveRoots_) {
        const auto &r = records_.at(id);
        // Changed topology cannot prove an old conflict set independent of the new map.
        if (r.mappingDigest != active_.mappingDigest || binding(r).mappingEpoch != active_.mappingEpoch ||
            keys.count("*"))
            return true;
        for (const auto &k : unpack(r.conflictSet))
            if (k == "*" || keys.count(k))
                return true;
    }
    return false;
}
bool StationCcuEgressGate::approved(const CcuAuthority &a, const CcuIntent &i) const {
    try {
        return checks_.approvedIntent && checks_.approvedIntent(a, i);
    } catch (...) {
        return false;
    }
}
CcuId StationCcuEgressGate::select(const CcuAuthority &a, const CcuIntent &i, std::int64_t ttl) {
    std::lock_guard<std::mutex> l(barrier_);
    try {
        if (!allowed(a) || !approved(a, i) || !expireReservations())
            return 0;
        auto now = checks_.monoMs();
        if (now < 0 || now >= i.commandDeadlineMonoMs || ttl <= 0 || ttl > INT64_MAX - now)
            return 0;
        auto b = bindIntent(i, a, std::min(now + ttl, a.leaseUntilMonoMs));
        std::vector<PhysicalResourceKey> keys{i.command.resource};
        for (const auto &c : i.steps)
            keys.push_back(c.resource);
        auto set = graph_.expand(station_, keys);
        if (blocked(set))
            return 0;
        CcuLedgerRow r;
        r.selectId = ledger_.head_.logSeq + 1;
        r.term = a.term;
        r.state = "Selected";
        r.mappingDigest = a.mappingDigest;
        r.conflictSet = pack({set.begin(), set.end()});
        r.body = b.encodeBody();
        return store(r, ledger_.meta_) ? r.selectId : 0;
    } catch (...) {
        return 0;
    }
}
CcuId StationCcuEgressGate::execute(CcuId id, const CcuAuthority &a, const CcuIntent &i) {
    std::lock_guard<std::mutex> l(barrier_);
    try {
        auto it = records_.find(id);
        if (it == records_.end() || it->second.selectId != id || !allowed(a))
            return 0;
        auto r = it->second;
        auto b = binding(r);
        if (!generation(r, a) || bindIntent(i, a, b.selectUntilMonoMs).encodeBody() != b.encodeBody())
            return 0;
        if (r.txId)
            return r.txId; // read-only idempotent reply, including a terminal transaction
        if (r.state != "Selected" || !approved(a, i) || !expireReservations() || it->second.state != "Selected")
            return 0;
        r.txId = ledger_.head_.logSeq + 1;
        r.state = "Accepted";
        r.reason = "select-consumed";
        // One durable snapshot supersedes Selected, preserving its entire conflict set with no unlocked gap.
        return store(r, ledger_.meta_) ? r.txId : 0;
    } catch (...) {
        return 0;
    }
}
bool StationCcuEgressGate::beforeCommandDeadline(std::int64_t deadline) const {
    const auto now = commandNow(checks_);
    return now >= 0 && now < deadline;
}
CcuId StationCcuEgressGate::child(CcuId parent, std::size_t index, const CcuAuthority &a) {
    std::lock_guard<std::mutex> l(barrier_);
    auto it = txKeys_.find(parent);
    if (!allowed(a) || it == txKeys_.end())
        return 0;
    auto r = records_.at(it->second);
    if (r.parentTxId || !generation(r, a) || r.state != "Accepted")
        return 0;
    auto b = binding(r);
    if (index >= b.steps.size())
        return 0;
    std::size_t n = 0;
    for (auto id : children_[parent]) {
        const auto &c = records_.at(id);
        if (n++ == index)
            return c.txId; // same approved step, never manufacture a replacement
        if (c.state != "Completed")
            return 0;
    }
    if (n != index || !beforeCommandDeadline(b.commandDeadlineMonoMs))
        return 0;
    r.parentTxId = parent;
    r.txId = ledger_.head_.logSeq + 1;
    r.selectId = 0;
    b.command = b.steps[index];
    b.steps.clear();
    r.body = b.encodeBody();
    r.reason = "approved-child";
    if (!store(r, ledger_.meta_))
        return 0;
    if (!beforeCommandDeadline(b.commandDeadlineMonoMs)) {
        r.state = "ProvenNotSent";
        r.reason = "child-deadline-before-handoff";
        store(r, ledger_.meta_);
        return 0;
    }
    return r.txId;
}
bool StationCcuEgressGate::dispatch(CcuId id, const CcuAuthority &a, const std::string &seq) {
    return dispatchChecked(id, a, seq, {});
}
bool StationCcuEgressGate::dispatchChecked(CcuId id, const CcuAuthority &a, const std::string &seq,
                            const std::function<bool(const CcuAuthority &,const CcuIntent &)> &finalCheck,
                            std::int64_t stepDeadlineMonoMs) {
    return dispatchChecked(id, a, seq, finalCheck, stepDeadlineMonoMs, {}, {});
}
bool StationCcuEgressGate::dispatchChecked(CcuId id, const CcuAuthority &a, const std::string &seq,
                            const std::function<bool(const CcuAuthority &, const CcuIntent &)> &finalCheck,
                            std::int64_t stepDeadlineMonoMs,
                            const std::function<bool(const CcuAuthority &, const CcuIntent &)> &afterPermit,
                            const std::function<bool()> &mirrorFreshAtClaim) {
    std::lock_guard<std::mutex> l(barrier_);
    auto it = txKeys_.find(id);
    if (!same(a, active_) || !witnessed() || it == txKeys_.end() || (!seq.empty() && !identifier(seq)))
        return false;
    auto r = records_.at(it->second);
    if (r.state != "Accepted" || r.attemptNo || !generation(r, a) || !binding(r).steps.empty())
        return false;
    const auto &root = r.parentTxId ? records_.at(txKeys_.at(r.parentTxId)) : r;
    auto b = binding(root);
    CcuIntent intent{b.subject, b.session, b.source, decode(b.command), {}, b.commandDeadlineMonoMs};
    for (const auto &command : b.steps)
        intent.steps.push_back(decode(command));
    const auto deadline = std::min(b.commandDeadlineMonoMs, stepDeadlineMonoMs);
    auto expired = [&] {
        const auto now = commandNow(checks_);
        if (now < 0)
            return true;
        if (now < deadline && now < a.leaseUntilMonoMs)
            return false;
        r.state = "ProvenNotSent";
        r.reason = "command-deadline-expired";
        store(r, ledger_.meta_); // child terminal never releases a partially executed parent
        return true;
    };
    if (expired())
        return false;
    const bool admitted = allowed(a) && approved(a, intent);
    if (expired() || !admitted)
        return false;
    r.state = "MaybeSent";
    r.attemptNo = 1;
    r.deviceCommandSeq = seq;
    r.reason = "before-handoff";
    auto physical = attempt(r);
    if (!store(r, ledger_.meta_))
        return false;
    bool permitted = approved(a, intent);
    if (permitted && finalCheck) {
        try { permitted = finalCheck(a, intent); } catch (...) { permitted = false; }
    }
    std::int64_t safeUntil = 0;
    permitted = permitted && allowed(a, true, &safeUntil);
    if (permitted && afterPermit) {
        try { permitted = afterPermit(a, intent); } catch (...) { permitted = false; }
    }
    // Only bounded, non-reentrant clock reads under handoff_; never call witness or permit providers.
    // The durable attempt and barrier_ make this one-shot. Later revoke must join and reconcile.
    bool claimed;
    {
        std::lock_guard<std::mutex> claim(handoff_);
        const auto now = commandNow(checks_);
        if (permitted && mirrorFreshAtClaim) {
            try { permitted = mirrorFreshAtClaim(); } catch (...) { permitted = false; }
        }
        claimed = permitted && admitting_ && same(a, active_) && generation(r, a) &&
                  b.mappingEpoch == a.mappingEpoch && b.clockEpoch == a.clockEpoch && b.leaseEpoch == a.leaseEpoch && now >= 0 &&
                  now < safeUntil && now < a.leaseUntilMonoMs && now < deadline;
    }
    if (!claimed) {
        r.state = "ProvenNotSent";
        r.reason = permitted ? "command-deadline-before-handoff" : "denied-before-handoff";
        store(r, ledger_.meta_);
        return false;
    }
    try {
        adapter_->dispatch(physical);
        return true;
    } catch (...) {
        r.state = "Unknown";
        r.reason = "handoff-exception";
        store(r, ledger_.meta_);
        return false;
    }
}
bool StationCcuEgressGate::markUnknown(CcuId id, const std::string &reason) {
    std::lock_guard<std::mutex> l(barrier_);
    auto it = txKeys_.find(id);
    if (it == txKeys_.end() || !identifier(reason))
        return false;
    auto r = records_.at(it->second);
    if (r.state != "MaybeSent")
        return false;
    r.state = "Unknown";
    r.reason = reason;
    return store(r, ledger_.meta_);
}
ReconcileResult StationCcuEgressGate::reconcile(CcuId id, const ReconciliationEvidence &e) {
    std::lock_guard<std::mutex> l(barrier_);
    auto it = txKeys_.find(id);
    using Code = ReconcileCode;
    if (!witnessed())
        return {Code::StorageUnavailable};
    if (it == txKeys_.end())
        return {Code::NotPending};
    auto r = records_.at(it->second);
    if (r.state != "Unknown" && r.state != "MaybeSent")
        return {Code::NotPending};
    if (id != e.txId || !r.attemptNo || r.attemptNo != e.attemptNo ||
        (!r.deviceCommandSeq.empty() && !e.deviceCommandSeq.empty() &&
         r.deviceCommandSeq != e.deviceCommandSeq))
        return {Code::MismatchedAttempt};
    switch (e.kind) {
    case EvidenceKind::AttributableDeviceSeq:
        if (r.deviceCommandSeq.empty() || e.deviceCommandSeq != r.deviceCommandSeq)
            return {Code::MismatchedAttempt};
        break;
    case EvidenceKind::MatchedTerminalReceipt:
    case EvidenceKind::CertifiedTerminalReadback:
        break;
    default:
        return {Code::UnsupportedEvidence};
    }
    if (!adapter_ || !proofRef(e.proof))
        return {Code::UnverifiedEvidence};
    CcuDrainReport drain;
    try {
        drain = adapter_->cancelUndeliveredAndJoin();
        if (!drain.joined)
            return {Code::DrainUnproven};
        if (!adapter_->verifyTerminalAndDrain(attempt(r), e))
            return {Code::UnverifiedEvidence};
    } catch (...) {
        return {Code::UnverifiedEvidence};
    }
    switch (e.result) {
    case TerminalResult::Executed:
        r.state = r.parentTxId ? "Completed" : "ConfirmedUnstable";
        break;
    case TerminalResult::ProvenNotSent:
        r.state = "ProvenNotSent";
        break;
    case TerminalResult::Rejected:
        r.state = "Rejected";
        break;
    default:
        return {Code::UnverifiedEvidence};
    }
    r.reason = "attributable-terminal";
    r.evidence = pack({std::to_string(static_cast<int>(e.kind)), std::to_string(static_cast<int>(e.result)),
                       e.deviceCommandSeq, e.proof, drainAudit(drain)});
    if (!store(r, ledger_.meta_))
        return {Code::StorageUnavailable};
    if (r.parentTxId && r.state == "Completed" &&
        !confirmCompletedAllocation(records_.at(txKeys_.at(r.parentTxId))))
        return {Code::StorageUnavailable};
    return {Code::Recorded};
}
bool StationCcuEgressGate::confirmCompletedAllocation(CcuLedgerRow root) {
    const auto steps = binding(root).steps;
    auto it = children_.find(root.txId);
    if (root.state != "Accepted" || steps.empty() || it == children_.end() ||
        it->second.size() != steps.size())
        return true;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const auto &child = records_.at(it->second[i]);
        if (child.state != "Completed" || binding(child).command != steps[i])
            return true;
    }
    root.state = "ConfirmedUnstable";
    root.reason = "allocation-executed";
    return store(root, ledger_.meta_);
}
bool StationCcuEgressGate::finish(CcuId id, bool abort, const std::string &proof) {
    std::lock_guard<std::mutex> l(barrier_);
    auto it = txKeys_.find(id);
    if (!witnessed() || !adapter_ || it == txKeys_.end() || !proofRef(proof))
        return false;
    auto r = records_.at(it->second);
    if (r.parentTxId || (r.state != "ConfirmedUnstable" && r.state != "Accepted"))
        return false;
    auto b = binding(r);
    if (r.state == "Accepted" && b.steps.empty())
        return false;
    std::size_t done = 0;
    for (auto child : children_[id]) {
        const auto &c = records_.at(child);
        if (!terminal(c.state))
            return false;
        if (c.state == "Completed")
            ++done;
    }
    if (!abort && done != b.steps.size())
        return false;
    try {
        if (!adapter_->verifyClosedLoop(id, abort, proof))
            return false;
    } catch (...) {
        return false;
    }
    r.state = "Completed";
    r.reason = abort ? "approved-safe-abort" : "pcc-stable";
    r.evidence = proof;
    return store(r, ledger_.meta_);
}
bool StationCcuEgressGate::hasMatchedReceipt(CcuId id) const {
    std::lock_guard<std::mutex> l(barrier_);
    return ledger_.healthy_ && matchedReceipts_.count(id);
}
bool StationCcuEgressGate::hasExecutedReceipt(CcuId id) const {
    std::lock_guard<std::mutex> l(barrier_);
    return ledger_.healthy_ && executedReceipts_.count(id);
}
std::optional<CcuLedgerRow> StationCcuEgressGate::query(CcuId id) {
    std::lock_guard<std::mutex> l(barrier_);
    if (ledger_.healthy_ && !liveRoots_.empty() && witnessed())
        expireReservations();
    auto it = txKeys_.find(id);
    if (!ledger_.healthy_ || it == txKeys_.end())
        return {};
    return records_.at(it->second);
}
} // namespace edge_gateway
