#include "edge_gateway/station_agc_projection.hpp"
#include "edge_gateway/agc_avc_controller.hpp"
#include "edge_gateway/station_dispatch_arbiter.hpp"
#include "edge_gateway/station_cluster_allocator.hpp"
#include "maintenance_v2/v2_json.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
namespace edge_gateway {
namespace {
using State = StationDispatchSourceState;
const char *name(State s) {
    switch (s) {
    case State::RemoteTracking:
        return "RemoteTracking";
    case State::StandbyNoWrite:
        return "StandbyNoWrite";
    case State::RampToZero:
        return "RampToZero";
    case State::LocalScheduleTracking:
        return "LocalScheduleTracking";
    default:
        return "Failsafe";
    }
}
std::string reason(const std::string &s) {
    for (const char *known :
         {"offline", "fault", "stale-or-untrusted", "missing-safety-input", "missing-sample",
          "regressed-sample", "awaiting-recovery", "invalid-generation-or-site-frame",
          "missing-pcs-safety-input", "no-safe-site-vector", "unsafe-intermediate-or-final",
          "capacity-or-slew-limited", "unsafe-loss-ramp", ""})
        if (s == known)
            return s;
    return "unavailable";
}
std::string alias(const std::string &kind, const std::string &id) {
    return kind + "-" + ota_query_detail::sha256Hex(kind + ":" + id).substr(0, 16);
}
void summarize(StationAgcAvcSnapshot &s, const std::deque<StationLoopEvidence> &window) {
    std::vector<std::uint64_t> values;
    values.reserve(window.size());
    for (size_t j = 0; j < s.latency.size(); ++j) {
        values.clear();
        auto &stage = s.latency[j];
        stage = {};
        stage.lastUs = s.evidence.latencyUs[j];
        for (const auto &cycle : window) {
            auto elapsed = cycle.latencyUs[j], limit = cycle.latencyLimitUs[j];
            if (!elapsed) {
                ++stage.missingCount;
                continue;
            }
            values.push_back(*elapsed);
            if (limit && *elapsed > *limit)
                ++stage.exceededCount;
        }
        if (values.empty())
            continue;
        std::sort(values.begin(), values.end());
        stage.count = values.size();
        auto rank = [&](size_t permille) { return values[(values.size() * permille - 1) / 1000]; };
        stage.p50Us = rank(500);
        stage.p95Us = rank(950);
        stage.p999Us = rank(999);
        stage.maxUs = values.back();
    }
}
} // namespace
void StationAgcReadModel::publish(StationAgcAvcSnapshot s) {
    if (s.sampledMs >= 0 && s.sampledMs < s.validUntilMs) {
        if (window_.size() == windowSize)
            window_.pop_front();
        window_.push_back(s.evidence);
        summarize(s, window_);
    }
    std::atomic_store(&latest_, std::make_shared<const StationAgcAvcSnapshot>(std::move(s)));
}
std::string StationAgcReadModel::diagnostic(std::int64_t now) const {
    return stationAgcDiagnostic(std::atomic_load(&latest_).get(), now);
}
StationAgcAvcSnapshot stationAgcProjection(const StationDispatchInputs &i, const StationDispatchDecision &d,
                                           AgcAvcRuntimeState state, const StationAllocation &a,
                                           StationLoopEvidence ev, std::int64_t until) {
    StationAgcAvcSnapshot h;
    h.sampledMs = i.nowMs;
    h.validUntilMs = until;
    h.sourceState = d.state;
    h.runtimeState = state;
    h.position = i.position;
    h.mode = i.grant.mode;
    h.sessionEpoch = i.grant.sessionEpoch;
    h.mappingEpoch = a.mappingEpoch;
    h.raw = d.target;
    h.effective = d.effective;
    h.unserved = a.unserved;
    h.unservedReason = a.reason;
    h.evidence = std::move(ev);
    summarize(h, {h.evidence});
    for (const auto &c : a.clusters)
        h.clusters.push_back({c.clusterId, c.pcsGroupId, c.maxChargeKw, c.maxDischargeKw, c.maxReactiveKvar,
                              c.excluded, c.excludeReason});
    return h;
}
std::string stationAgcDiagnostic(const StationAgcAvcSnapshot *s, std::int64_t now) {
    const bool current = s && s->sampledMs >= 0 && s->sampledMs <= now && now < s->validUntilMs;
    const StationAgcAvcSnapshot empty;
    auto &h = current ? *s : empty;
    auto &e = h.evidence;
    maintenance_v2::Writer w;
    w.beginObject()
        .fieldBool("available", current)
        .field("availabilityReason", current ? "ok" : !s || s->sampledMs < 0 ? "missing" : "expired");
    auto status = [&](const char *key, const char *value) {
        w.key(key);
        if (current)
            w.str(value);
        else
            w.null();
    };
    status("sourceState", name(h.sourceState));
    w.key("runtimeState");
    if (h.runtimeState)
        w.str(agcAvcRuntimeStateName(*h.runtimeState));
    else
        w.null();
    status("commandSource", h.sourceState == State::RemoteTracking          ? "remote"
                             : h.sourceState == State::RampToZero            ? "loss-ramp"
                             : h.sourceState == State::LocalScheduleTracking ? "local-schedule"
                                                                             : "none");
    auto count = [&](const char *k, std::optional<std::uint64_t> n) {
        w.key(k);
        if (n && *n <= INT64_MAX)
            w.integer(static_cast<std::int64_t>(*n));
        else
            w.null();
    };
    count("sessionEpoch", current ? std::optional<std::uint64_t>(h.sessionEpoch) : std::nullopt);
    count("mappingEpoch", current ? std::optional<std::uint64_t>(h.mappingEpoch) : std::nullopt);
    w.fieldNum("rawTargetPkw", h.raw.p)
        .fieldNum("rawTargetQkvar", h.raw.q)
        .fieldNum("effectiveTargetPkw", h.effective.p)
        .fieldNum("effectiveTargetQkvar", h.effective.q);
    status("hardSwitchPosition", h.position == StationHardSwitch::Remote  ? "remote"
                                     : h.position == StationHardSwitch::Local ? "local"
                                                                              : "invalid");
    status("softMode", h.mode == StationSoftMode::Dispatch   ? "dispatch"
                           : h.mode == StationSoftMode::Schedule ? "schedule"
                           : h.mode == StationSoftMode::LossRamp ? "loss-ramp"
                                                                 : "none");
    w.fieldNum("pccErrorKw", e.pccError.p)
        .fieldNum("pccErrorKvar", e.pccError.q)
        .key("pccStableWindowMs");
    if (e.stableWindowMs && *e.stableWindowMs >= 0)
        w.integer(*e.stableWindowMs);
    else
        w.null();
    w.key("pccStable");
    if (e.stable)
        w.boolean(*e.stable);
    else
        w.null();
    w.key("clusters").beginArray();
    for (const auto &c : h.clusters)
        w.beginObject()
            .field("clusterId", alias("cluster", c.clusterId))
            .field("pcsGroupId", alias("pcs", c.pcsGroupId))
            .fieldNum("maxChargeKw", c.chargeKw)
            .fieldNum("maxDischargeKw", c.dischargeKw)
            .fieldNum("maxReactiveKvar", c.reactiveKvar)
            .fieldBool("excluded", c.excluded)
            .field("excludeReason", reason(c.reason))
            .endObject();
    w.endArray()
        .fieldNum("unservedPkw", h.unserved.p)
        .fieldNum("unservedQkvar", h.unserved.q)
        .field("unservedReason", current ? reason(h.unservedReason) : "unavailable");
    count("unknownTransactionCount", e.unknownCount);
    w.key("recentConfirmation");
    if (e.recent) {
        auto &r = *e.recent;
        w.beginObject()
            .field("correlationId", alias("tx", std::to_string(r.correlationId)))
            .field("status", r.status == StationConfirmationStatus::Executed   ? "executed"
                             : r.status == StationConfirmationStatus::Rejected ? "rejected"
                                                                               : "unknown")
            .fieldInt("timestampMs", r.timestampMs)
            .endObject();
    } else
        w.null();
    w.key("latencySummary").beginObject();
    const char *keys[] = {"sampleUs", "computeUs", "submitUs", "confirmUs"};
    for (size_t j = 0; j < 4; ++j)
        count(keys[j], e.latencyUs[j]);
    w.endObject().key("latencyDistribution");
    if (!current)
        return w.null().endObject().text();
    w.beginObject().fieldInt("windowCycles", StationAgcReadModel::windowSize);
    const char *stages[] = {"sample", "compute", "submit", "confirm"};
    for (size_t j = 0; j < h.latency.size(); ++j) {
        const auto &v = h.latency[j];
        w.key(stages[j]).beginObject();
        count("count", v.count);
        count("lastUs", v.lastUs);
        count("p50Us", v.p50Us);
        count("p95Us", v.p95Us);
        count("p999Us", v.p999Us);
        count("maxUs", v.maxUs);
        count("exceededCount", v.exceededCount);
        count("missingCount", v.missingCount);
        w.endObject();
    }
    return w.endObject().endObject().text();
}
} // namespace edge_gateway
