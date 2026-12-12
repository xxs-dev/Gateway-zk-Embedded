#include "edge_gateway/station_coord_point_bus.hpp"
#include <algorithm>
namespace edge_gateway {
namespace {
bool eq(const PhysicalResourceKey &a, const PhysicalResourceKey &b) { return !(a < b) && !(b < a); }
} // namespace
bool StationCoordCcuPolicy::permitsStep(const CcuAuthority &a, const CcuIntent &i) const {
    if (!lookup || !liveFrame || !allocator || !i.steps.empty() || i.command.qualifier ||
        i.source.compare(0, 6, "coord-") != 0)
        return false;
    auto t = lookup(i.source.substr(6));
    if (!t)
        return false;
    const auto &r = t->request;
    const auto &g = t->authority;
    const auto f = liveFrame();
    if (!liveSource || !t->sourceSeal)
        return false;
    auto source = liveSource();
    if (!t->sourceSeal->permits(source, a, i.subjectId, i.sessionId, f.request) ||
        f.request.p != t->allocation.request.p || f.request.q != t->allocation.request.q)
        return false;
    if (source.grant.mode == StationSoftMode::LossRamp) {
        const auto &v = t->vector;
        auto group = f.groups.find(v.pcsGroupId);
        if (!f.request.ramp || f.request.ramp != t->allocation.request.ramp || group == f.groups.end() ||
            !towardZero(v.from, v.target) || !towardZero(group->second.actual, v.target))
            return false;
        StationPq total{0, 0};
        for (const auto &entry : f.groups) {
            total.p += entry.second.actual.p;
            total.q += entry.second.actual.q;
        }
        if (total.p != source.actual.p || total.q != source.actual.q || !towardZero(total, f.request))
            return false;
    }
    return r.cmdId == i.source.substr(6) && r.point.access == CoordAccess::Intent &&
           !r.catalogDigest.empty() && g.ownerId == a.ownerId && g.leaseEpoch == a.leaseEpoch &&
           g.mappingDigest == a.mappingDigest && g.clockEpoch == a.clockEpoch &&
           r.mappingEpoch == a.mappingEpoch && r.mappingEpoch == t->allocation.mappingEpoch &&
           r.term == a.term && g.term == a.term && t->subject == i.subjectId && t->session == i.sessionId &&
           i.commandDeadlineMonoMs <= t->ccuDeadlineMs && f.nowMs < i.commandDeadlineMonoMs &&
           eq(r.point.resource, i.command.resource) && r.value == i.command.target &&
           t->vector.pcsGroupId == r.point.resource.physicalDeviceId &&
           allocator->permitsComponent(f, t->allocation, t->vector,
                                       r.point.resource.controlDimension == ControlDimension::ReactivePower,
                                       r.value);
}
namespace {
std::vector<CcuCommand> commands(const CoordTicket &t) {
    std::vector<CcuCommand> list;
    if (!t.allocation.feasible)
        return list;
    for (const auto &v : t.allocation.vectors) {
        if (v.from.p == v.target.p && v.from.q == v.target.q)
            continue;
        if (v.order == StationComponentOrder::Atomic)
            return {}; // no scalar emulation
        auto append = [&](bool q) {
            if ((q ? v.from.q : v.from.p) != (q ? v.target.q : v.target.p))
                list.push_back({{t.request.point.resource.stationId, v.pcsGroupId,
                                 q ? ControlDimension::ReactivePower : ControlDimension::ActivePower},
                                q ? v.target.q : v.target.p,
                                0});
        };
        bool q = v.order == StationComponentOrder::QThenP;
        append(q);
        append(!q);
    }
    return list;
}
bool eq(const CcuCommand &a, const CcuCommand &b) {
    return eq(a.resource, b.resource) && a.target == b.target && a.qualifier == b.qualifier;
}
bool equalSteps(const std::vector<CcuCommand> &a, const std::vector<CcuCommand> &b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](const auto &x, const auto &y) { return eq(x, y); });
}
} // namespace
bool StationCoordCcuPolicy::approves(const CcuAuthority &a, const CcuIntent &i) const {
    if (!lookup || i.source.compare(0, 6, "coord-") != 0)
        return false;
    auto t = lookup(i.source.substr(6));
    if (!t)
        return false;
    auto plan = commands(*t);
    if (plan.empty() || !eq(plan.front(), i.command))
        return false;
    if (plan.size() == 1)
        return i.steps.empty() && permitsStep(a, i);
    if (t->firstCmdId != t->request.cmdId || !equalSteps(plan, i.steps) || !liveFrame || !liveSource ||
        !allocator || !t->sourceSeal)
        return false;
    auto frame = liveFrame();
    auto source = liveSource();
    if (!t->sourceSeal->permits(source, a, i.subjectId, i.sessionId, frame.request) ||
        t->subject != i.subjectId || t->session != i.sessionId || t->request.term != a.term ||
        t->request.mappingEpoch != a.mappingEpoch || t->allocation.request.p != frame.request.p ||
        t->allocation.request.q != frame.request.q || frame.nowMs >= i.commandDeadlineMonoMs ||
        i.commandDeadlineMonoMs > t->ccuDeadlineMs)
        return false;
    for (const auto &v : t->allocation.vectors)
        for (bool q : {false, true})
            if (allocator->permitsComponent(frame, t->allocation, v, q, q ? v.target.q : v.target.p))
                return true;
    return false;
}
namespace {
class GatePort final : public IStationCoordIntentPort {
    StationCcuEgressGate &gate_;
    StationCoordCcuPolicy policy_;
    std::set<std::string> used_;
    struct Parent {
        CcuId tx;
        std::shared_ptr<const StationDispatchSeal> seal;
        std::vector<CcuCommand> steps;
        std::int64_t deadline;
    };
    std::map<std::string, Parent> parents_;

  public:
    GatePort(StationCcuEgressGate &g, StationCoordCcuPolicy p) : gate_(g), policy_(std::move(p)) {}
    CcuId submit(const CoordRequest &r) override {
        if (!policy_.lookup || !policy_.authenticateBudget || !policy_.ccuNow ||
            policy_.maxCommandTtlMs <= 0 || r.remainingTtlMs <= 0 || used_.count(r.cmdId))
            return 0;
        auto t = policy_.lookup(r.cmdId);
        if (!t || !t->sourceSeal)
            return 0;
        const auto &b = t->request;
        if (r.catalogDigest != b.catalogDigest || r.mappingEpoch != b.mappingEpoch || r.term != b.term ||
            r.point.index != b.point.index || r.point.node != b.point.node ||
            r.point.device != b.point.device || r.point.code != b.point.code ||
            !eq(r.point.resource, b.point.resource))
            return 0;
        auto proof = policy_.authenticateBudget(r);
        const auto now = policy_.ccuNow();
        if (!proof || proof->challengeStartMs < 0 || proof->challengeStartMs > now ||
            proof->uncertaintyMs < 0 || proof->uncertaintyMs >= r.remainingTtlMs)
            return 0;
        // Charge the full CCU-measured RTT, including queue time. Never import a remote epoch.
        const auto elapsed = now - proof->challengeStartMs;
        const auto remaining = r.remainingTtlMs - proof->uncertaintyMs;
        if (elapsed >= remaining)
            return 0;
        const auto budget = std::min(policy_.maxCommandTtlMs, remaining - elapsed);
        if (budget > INT64_MAX - now)
            return 0;
        CcuIntent i{
            t->subject,
            t->session,
            "coord-" + r.cmdId,
            {r.point.resource, r.value, 0},
            {},
            std::min({now + budget, t->ccuDeadlineMs, t->sourceSeal->deadline(), t->allocation.validUntilMs})};
        auto plan = commands(*t);
        if (plan.empty() || !policy_.permitsStep(t->authority, i))
            return 0;
        used_.insert(r.cmdId);
        CcuId tx = 0;
        if (plan.size() == 1) {
            auto s = gate_.select(t->authority, i, 250);
            tx = s ? gate_.execute(s, t->authority, i) : 0;
        } else {
            if (t->firstCmdId.empty())
                return 0;
            auto pos =
                std::find_if(plan.begin(), plan.end(), [&](const auto &c) { return eq(c, i.command); });
            if (pos == plan.end())
                return 0;
            const auto idx = static_cast<std::size_t>(pos - plan.begin());
            auto root = parents_.find(t->firstCmdId);
            if (root == parents_.end()) {
                if (idx != 0 || r.cmdId != t->firstCmdId)
                    return 0;
                auto parent = i;
                parent.steps = plan;
                auto sel = gate_.select(t->authority, parent, 250);
                auto id = sel ? gate_.execute(sel, t->authority, parent) : 0;
                if (!id)
                    return 0;
                root =
                    parents_
                        .emplace(t->firstCmdId, Parent{id, t->sourceSeal, plan, parent.commandDeadlineMonoMs})
                        .first;
            }
            if (root->second.seal != t->sourceSeal || !equalSteps(plan, root->second.steps))
                return 0;
            tx = gate_.child(root->second.tx, idx, t->authority);
        }
        if (tx)
            gate_.dispatchChecked(tx, t->authority, {},
                                  [&](const auto &a, const auto &) { return policy_.permitsStep(a, i); },
                                  i.commandDeadlineMonoMs);
        return tx;
    }
    CoordOutcome query(CcuId tx) override {
        auto r = gate_.query(tx);
        if (!r || r->state == "Unknown")
            return CoordOutcome::Unknown;
        if (r->state == "Rejected" || r->state == "ProvenNotSent")
            return CoordOutcome::Failed;
        if (gate_.hasExecutedReceipt(tx))
            return CoordOutcome::Executed;
        return r->state == "Completed" ? CoordOutcome::Failed : CoordOutcome::Pending;
    }
};
} // namespace
std::unique_ptr<IStationCoordIntentPort> makeStationCoordGatePort(StationCcuEgressGate &g,
                                                                  StationCoordCcuPolicy p) {
    return std::make_unique<GatePort>(g, std::move(p));
}
} // namespace edge_gateway
