#include "edge_gateway/station_agc_projection.hpp"
#include "edge_gateway/agc_avc_controller.hpp"
#include "edge_gateway/station_dispatch_arbiter.hpp"
#include "edge_gateway/station_cluster_allocator.hpp"
#include "maintenance_v2/v2_json.hpp"
#include "ota_query_sha256.hpp"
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
          "capacity-or-slew-limited", ""})
        if (s == known)
            return s;
    return "unavailable";
}
std::string alias(const std::string &kind, const std::string &id) {
    return kind + "-" + ota_query_detail::sha256Hex(kind + ":" + id).substr(0, 16);
}
} // namespace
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
        .field("sourceState", name(h.sourceState))
        .key("runtimeState");
    if (h.runtimeState)
        w.str(agcAvcRuntimeStateName(*h.runtimeState));
    else
        w.null();
    w.field("commandSource", h.sourceState == State::RemoteTracking          ? "remote"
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
        .fieldNum("effectiveTargetQkvar", h.effective.q)
        .field("hardSwitchPosition", h.position == StationHardSwitch::Remote  ? "remote"
                                     : h.position == StationHardSwitch::Local ? "local"
                                                                              : "invalid")
        .field("softMode", h.mode == StationSoftMode::Dispatch   ? "dispatch"
                           : h.mode == StationSoftMode::Schedule ? "schedule"
                           : h.mode == StationSoftMode::LossRamp ? "loss-ramp"
                                                                 : "none")
        .fieldNum("pccErrorKw", e.pccError.p)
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
    return w.endObject().endObject().text();
}
} // namespace edge_gateway
