#include "edge_gateway/station_cluster_allocator.hpp"
#include "edge_gateway/station_ccu_egress_gate.hpp"
#include <algorithm>
#include <cmath>
namespace edge_gateway {
namespace {
bool nn(double x) { return std::isfinite(x) && x >= 0; }
bool finite(StationPq v) { return std::isfinite(v.p) && std::isfinite(v.q); }
bool valid(const StationEnvelope &e) {
    return nn(e.chargeKw) && nn(e.dischargeKw) && nn(e.kvar) && nn(e.kva) && nn(e.maxAcAmps) &&
           nn(e.lineVolts) && e.lineVolts > 0;
}
double radius(const StationEnvelope &e) {
    return std::min(e.kva, (e.lineVolts / 1000) * std::sqrt(3.) * e.maxAcAmps);
}
bool inside(const StationEnvelope &e, StationPq v) {
    return valid(e) && finite(v) && v.p >= -e.chargeKw && v.p <= e.dischargeKw && std::abs(v.q) <= e.kvar &&
           std::hypot(v.p, v.q) <= radius(e);
}
StationPq plus(StationPq a, StationPq b) { return {a.p + b.p, a.q + b.q}; }
StationPq minus(StationPq a, StationPq b) { return {a.p - b.p, a.q - b.q}; }
double spare(double r, double x) {
    if (r <= 0 || std::abs(x) >= r)
        return 0;
    return r * std::sqrt(std::max(0., (1 - std::abs(x) / r) * (1 + std::abs(x) / r)));
}
StationPq clip(const StationEnvelope &e, StationPq x, StationPqPriority priority) {
    x.p = std::clamp(x.p, -e.chargeKw, e.dischargeKw);
    x.q = std::clamp(x.q, -e.kvar, e.kvar);
    double r = radius(e);
    if (priority == StationPqPriority::ActiveFirst) {
        x.p = std::clamp(x.p, -r, r);
        double k = spare(r, x.p);
        x.q = std::clamp(x.q, -k, k);
    } else {
        x.q = std::clamp(x.q, -r, r);
        double k = spare(r, x.q);
        x.p = std::clamp(x.p, -k, k);
    }
    return x;
}
struct Group {
    std::string id;
    StationGroupSample pcs;
    StationEnvelope e;
    StationPq ideal{0, 0}, target{0, 0};
    double wp = 0, wq = 0;
};
StationClusterLimit observe(const std::string &id, const std::string &pcs, const StationClusterSample &s,
                            std::int64_t now) {
    StationClusterLimit l{id, pcs, 0, 0, 0, true, {}};
    if (!s.online)
        l.excludeReason = "offline";
    else if (s.fault)
        l.excludeReason = "fault";
    else if (!s.trusted || !s.sampleSeq || now >= s.validUntilMs)
        l.excludeReason = "stale-or-untrusted";
    else if (!s.chargeAllowed || !s.dischargeAllowed || !nn(s.soc) || !nn(s.socLow) || !nn(s.socHigh) ||
             s.soc > 100 || s.socHigh > 100 || s.socHigh <= s.socLow || !nn(s.sohFraction) ||
             s.sohFraction > 1 || !nn(s.riseC) || !nn(s.derateStartC) || !nn(s.stopC) ||
             s.stopC <= s.derateStartC || !nn(s.availableChargeKw) || !nn(s.availableDischargeKw) ||
             !nn(s.availableKvar))
        l.excludeReason = "missing-safety-input";
    else {
        double k = s.sohFraction * std::clamp((s.stopC - s.riseC) / (s.stopC - s.derateStartC), 0., 1.);
        l.excluded = false;
        l.maxChargeKw = *s.chargeAllowed && s.soc < s.socHigh ? k * s.availableChargeKw : 0;
        l.maxDischargeKw = *s.dischargeAllowed && s.soc > s.socLow ? k * s.availableDischargeKw : 0;
        l.maxReactiveKvar = k * s.availableKvar;
    }
    return l;
}
StationEnvelope site(const StationAllocationFrame &f) {
    auto e = f.transformer;
    const auto &p = f.pcc;
    e.kva = std::min(radius(e), radius(p));
    e.chargeKw = std::min(e.chargeKw, p.chargeKw);
    e.dischargeKw = std::min(e.dischargeKw, p.dischargeKw);
    e.kvar = std::min(e.kvar, p.kvar);
    return e;
}
void distribute(std::vector<Group> &groups, double request, bool q, bool first) {
    double remaining = std::abs(request), sign = request < 0 ? -1 : 1;
    for (bool nonBattery : {true, false}) {
        for (size_t pass = 0; pass <= groups.size() && remaining > 0; ++pass) {
            double weights = 0;
            auto cap = [&](const Group &g) {
                double other = q ? g.ideal.p : g.ideal.q;
                return std::min(q ? g.e.kvar : (sign < 0 ? g.e.chargeKw : g.e.dischargeKw),
                                first ? radius(g.e) : spare(radius(g.e), other));
            };
            auto eligible = [&](const Group &g) {
                return g.pcs.nonBattery == nonBattery && cap(g) > std::abs(q ? g.ideal.q : g.ideal.p);
            };
            for (const auto &g : groups)
                if (eligible(g))
                    weights += q ? g.wq : g.wp;
            if (!std::isfinite(weights) || weights <= 0)
                break;
            const auto chunk = remaining;
            double used = 0;
            for (auto &g : groups)
                if (eligible(g)) {
                    double &v = q ? g.ideal.q : g.ideal.p;
                    const double next = std::min(cap(g), std::abs(v) + chunk * ((q ? g.wq : g.wp) / weights));
                    used += next - std::abs(v);
                    v = sign * next;
                }
            if (used <= 0)
                break;
            remaining = std::max(0., remaining - used);
        }
    }
}
bool coherent(const StationAllocationFrame &f, const StationAllocationTopology &t) {
    return t.mappingEpoch && f.mappingEpoch == t.mappingEpoch && f.configEpoch == t.configEpoch &&
           f.nowMs >= 0 && f.nowMs < f.validUntilMs && valid(f.transformer) && valid(f.pcc) &&
           finite(f.otherFlow) && f.groups.size() == t.pcsGroups.size();
}
} // namespace
bool StationClusterAllocator::commission(const StationAllocationTopology &t, StationCcuEgressGate &gate) {
    if (!t.mappingEpoch || !t.configEpoch || !t.consecutiveHealthyRequired || t.clusters.empty() ||
        t.pcsGroups.empty() ||
        (topology_.mappingEpoch &&
         (t.mappingEpoch < topology_.mappingEpoch || t.configEpoch <= topology_.configEpoch ||
          (t.mappingEpoch == topology_.mappingEpoch && t.pcsGroups != topology_.pcsGroups))))
        return false;
    std::set<std::string> seen;
    for (const auto &[pcs, ids] : t.pcsGroups) {
        if (pcs.empty() || ids.empty())
            return false;
        for (const auto &id : ids)
            if (id.empty() || !seen.insert(id).second)
                return false;
    }
    if (seen != t.clusters || !gate.revoke())
        return false;
    interruptRecovery();
    topology_ = t;
    return true;
}
void StationClusterAllocator::interruptRecovery() {
    for (auto &entry : recovery_)
        entry.second.healthy = 0; // preserve fault and replay high-water marks
}
StationAllocation StationClusterAllocator::allocate(const StationAllocationFrame &f) {
    StationAllocation out;
    out.mappingEpoch = f.mappingEpoch;
    out.configEpoch = f.configEpoch;
    out.request = f.request;
    out.unserved = f.request;
    out.validUntilMs = f.validUntilMs;
    auto reject = [&](const char *reason) {
        out.reason = reason;
        out.vectors.clear();
        return out;
    };
    // A bad site envelope cannot erase an independently trusted cluster fault.
    // Never advance recovery or import sequence numbers from a different generation here.
    if (f.mappingEpoch == topology_.mappingEpoch && f.configEpoch == topology_.configEpoch && f.nowMs >= 0) {
        for (const auto &[id, sample] : f.clusters) {
            if (!topology_.clusters.count(id) || !sample.trusted || !sample.fault || !sample.sampleSeq ||
                f.nowMs >= sample.validUntilMs)
                continue;
            auto &r = recovery_[id];
            r.faulted = true;
            r.healthy = 0;
            r.seq = std::max(r.seq, sample.sampleSeq);
        }
    }
    if (!coherent(f, topology_) || !finite(f.request) ||
        (f.priority != StationPqPriority::ActiveFirst && f.priority != StationPqPriority::ReactiveFirst)) {
        interruptRecovery();
        return reject("invalid-generation-or-site-frame");
    }
    auto e = site(f);
    auto target = minus(clip(e, plus(f.request, f.otherFlow), f.priority), f.otherFlow);
    // A PCC violation is not authority to invent an opposite-direction compensating command.
    target.p = std::clamp(target.p, std::min(0., f.request.p), std::max(0., f.request.p));
    target.q = std::clamp(target.q, std::min(0., f.request.q), std::max(0., f.request.q));
    std::vector<Group> groups;
    for (const auto &[pcs, ids] : topology_.pcsGroups) {
        auto it = f.groups.find(pcs);
        if (it == f.groups.end() || !valid(it->second.limits) || !finite(it->second.actual) ||
            !nn(it->second.maxChange.p) || !nn(it->second.maxChange.q)) {
            interruptRecovery();
            return reject("missing-pcs-safety-input");
        }
    }
    for (const auto &[pcs, ids] : topology_.pcsGroups) {
        auto it = f.groups.find(pcs);
        Group g;
        g.id = pcs;
        g.pcs = it->second;
        g.e = g.pcs.limits;
        double cp = 0, dp = 0, q = 0;
        for (const auto &id : ids) {
            auto found = f.clusters.find(id);
            const auto s = found == f.clusters.end() ? StationClusterSample{} : found->second;
            auto l = observe(id, pcs, s, f.nowMs);
            auto &r = recovery_[id];
            if (found == f.clusters.end())
                l.excludeReason = "missing-sample";
            if (s.sampleSeq && s.sampleSeq < r.seq) {
                l.excluded = true;
                l.excludeReason = "regressed-sample";
            }
            if (l.excluded) {
                r.faulted = true;
                r.healthy = 0;
            } else if (r.faulted) {
                if (s.sampleSeq > r.seq) {
                    if (s.sampleSeq - r.seq != 1)
                        r.healthy = 0;
                    if (r.healthy < topology_.consecutiveHealthyRequired)
                        ++r.healthy;
                }
                if (r.healthy >= topology_.consecutiveHealthyRequired && s.recoveryAck &&
                    s.recoveryAckSeq == s.sampleSeq)
                    r.faulted = false;
                else {
                    l.excluded = true;
                    l.excludeReason = "awaiting-recovery";
                }
            }
            r.seq = std::max(r.seq, s.sampleSeq);
            if (l.excluded) {
                l.maxChargeKw = l.maxDischargeKw = l.maxReactiveKvar = 0;
            } else {
                out.validUntilMs = std::min(out.validUntilMs, s.validUntilMs);
                cp += l.maxChargeKw;
                dp += l.maxDischargeKw;
                q += l.maxReactiveKvar;
                double head = std::clamp((s.soc - s.socLow) / (s.socHigh - s.socLow), 0., 1.);
                g.wp += target.p < 0 ? (1 - head) * l.maxChargeKw : head * l.maxDischargeKw;
                g.wq += l.maxReactiveKvar;
            }
            out.clusters.push_back(l);
        }
        g.e.chargeKw = std::min(cp, g.e.chargeKw);
        g.e.dischargeKw = std::min(dp, g.e.dischargeKw);
        g.e.kvar = std::min(q, g.e.kvar);
        groups.push_back(g);
    }
    const auto &ramp = f.request.ramp;
    if (ramp) {
        out.validUntilMs = std::min(out.validUntilMs, ramp->untilMs);
        StationPq total{0, 0};
        for (const auto &g : groups)
            total = plus(total, g.pcs.actual);
        auto end = minus(ramp->from, f.request);
        if (f.nowMs >= out.validUntilMs || !finite(total) || !finite(ramp->from) ||
            !nn(ramp->maxChange.p) || !nn(ramp->maxChange.q) || !towardZero(ramp->from, total) ||
            !towardZero(total, f.request) || std::abs(end.p) > ramp->maxChange.p + 1e-10 ||
            std::abs(end.q) > ramp->maxChange.q + 1e-10)
            return reject("unsafe-loss-ramp");
        // Reduce existing outputs only. Do not rebalance power into idle or opposite-sign groups.
        auto remaining = minus(total, f.request);
        auto reduce = [](double actual, double limit, double &delta) {
            double amount = 0;
            if ((delta > 0 && actual > 0) || (delta < 0 && actual < 0))
                amount = std::copysign(std::min({std::abs(delta), std::abs(actual), limit}), delta);
            delta -= amount;
            return actual - amount;
        };
        for (auto &g : groups) {
            auto a = g.pcs.actual, limit = g.pcs.maxChange;
            g.ideal = {reduce(a.p, limit.p, remaining.p), reduce(a.q, limit.q, remaining.q)};
        }
        if (std::abs(remaining.p) > 1e-10 || std::abs(remaining.q) > 1e-10)
            return reject("unsafe-loss-ramp");
    } else {
        bool qFirst = f.priority == StationPqPriority::ReactiveFirst;
        distribute(groups, qFirst ? target.q : target.p, qFirst, true);
        distribute(groups, qFirst ? target.p : target.q, !qFirst, false);
    }
    StationPq final = f.otherFlow, actual = f.otherFlow;
    for (auto &g : groups) {
        const auto a = g.pcs.actual, r = g.pcs.maxChange;
        g.target = ramp ? g.ideal : clip(
            g.e, {std::clamp(g.ideal.p, a.p - r.p, a.p + r.p), std::clamp(g.ideal.q, a.q - r.q, a.q + r.q)},
            f.priority);
        final = plus(final, g.target);
        actual = plus(actual, a);
    }
    if (!ramp && !inside(e, final)) {
        final = f.otherFlow;
        for (auto &g : groups) {
            g.target = g.ideal;
            final = plus(final, g.target);
        }
    }
    if (!inside(e, final))
        return reject("no-safe-site-vector");
    // Plan the entire move before exposing even its first component. Use actual, not desired, other groups.
    std::set<std::string> done;
    while (done.size() < groups.size()) {
        bool progress = false;
        for (const auto &g : groups) {
            if (done.count(g.id))
                continue;
            auto other = minus(actual, g.pcs.actual);
            auto safe = [&](StationPq v) {
                auto next = plus(other, v);
                return inside(g.e, v) && inside(e, next) &&
                       (!ramp || (towardZero(g.pcs.actual, v) && towardZero(actual, next) &&
                                  towardZero(minus(actual, f.otherFlow), minus(next, f.otherFlow))));
            };
            if (!safe(g.target))
                continue;
            StationComponentOrder order = StationComponentOrder::Atomic;
            if (g.pcs.nonAtomicPqWrite) {
                if (safe({g.target.p, g.pcs.actual.q}))
                    order = StationComponentOrder::PThenQ;
                else if (safe({g.pcs.actual.p, g.target.q}))
                    order = StationComponentOrder::QThenP;
                else
                    continue;
            }
            out.vectors.push_back({g.id, g.pcs.actual, g.target, order});
            done.insert(g.id);
            actual = plus(other, g.target);
            progress = true;
        }
        if (!progress)
            return reject("unsafe-intermediate-or-final");
    }
    out.feasible = true;
    out.unserved = minus(f.request, minus(final, f.otherFlow));
    if (out.unserved.p != 0 || out.unserved.q != 0)
        out.reason = "capacity-or-slew-limited";
    return out;
}
bool StationClusterAllocator::permitsComponent(const StationAllocationFrame &f, const StationAllocation &a,
                                               const StationPcsVector &v, bool reactive, double value) const {
    if (a.request.ramp != f.request.ramp || !a.feasible || f.nowMs >= a.validUntilMs || !coherent(f, topology_) ||
        a.mappingEpoch != f.mappingEpoch || a.configEpoch != f.configEpoch || !std::isfinite(value) ||
        value != (reactive ? v.target.q : v.target.p))
        return false;
    const auto frozen = std::find_if(a.vectors.begin(), a.vectors.end(), [&](const auto &s) {
        return s.pcsGroupId == v.pcsGroupId && s.target.p == v.target.p && s.target.q == v.target.q &&
               s.from.p == v.from.p && s.from.q == v.from.q && s.order == v.order;
    });
    if (frozen == a.vectors.end())
        return false;
    // Preserve the original order across groups and components (not merely some newly feasible order).
    for (auto it = a.vectors.begin(); it != frozen; ++it) {
        auto g = f.groups.find(it->pcsGroupId);
        if (g == f.groups.end() || g->second.actual.p != it->target.p || g->second.actual.q != it->target.q)
            return false;
    }
    auto g = f.groups.find(v.pcsGroupId);
    if (g == f.groups.end())
        return false;
    const auto actual = g->second.actual;
    if (f.request.ramp && !towardZero(actual, v.target))
        return false;
    if (reactive && (actual.q != v.from.q ||
                     actual.p != (v.order == StationComponentOrder::PThenQ ? v.target.p : v.from.p)))
        return false;
    if (!reactive && (actual.p != v.from.p ||
                      actual.q != (v.order == StationComponentOrder::QThenP ? v.target.q : v.from.q)))
        return false;
    auto remaining = *this; // must not advance recovery state in a preflight or on a retry
    auto checked = remaining.allocate(f);
    if (!checked.feasible)
        return false;
    for (const auto &step : checked.vectors) {
        if (step.from.p == step.target.p && step.from.q == step.target.q)
            continue;
        if (step.pcsGroupId != v.pcsGroupId || step.target.p != v.target.p || step.target.q != v.target.q ||
            step.order == StationComponentOrder::Atomic)
            return false;
        // Only the next component of the first outstanding group. Atomic writes require a separate host.
        return reactive ? step.from.q != value &&
                              (step.order == StationComponentOrder::QThenP || step.from.p == step.target.p)
                        : step.from.p != value &&
                              (step.order == StationComponentOrder::PThenQ || step.from.q == step.target.q);
    }
    return false;
}
} // namespace edge_gateway
