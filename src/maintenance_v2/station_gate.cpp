#include "v2_service.hpp"
#include "v2_json.hpp"
#include "v2_crypto.hpp"
#include "v2_process.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include <algorithm>
#include <stdexcept>
namespace edge_gateway {
namespace maintenance_v2 {
namespace {
CommandResult journal(const Options &options, const std::string &op, const std::vector<std::string> &args) {
    auto cmd = options.stationGuardCommand;
    const auto &m = options.stationPolicy;
    cmd.insert(cmd.end(), {"station-" + op, "/opt/modbus-gateway", m.nodeProfile, m.nodeId,
                           std::to_string(m.manifestGeneration)});
    cmd.insert(cmd.end(), args.begin(), args.end());
    return runCommand(cmd, 60000, 4096);
}
} // namespace
bool Service::stationDenied(const Request &r, Response *deny) {
    const auto &m = options_.stationPolicy;
    if (!m.station())
        return false;
    const auto route = stationRoute(r.method, r.path);
    std::string reason;
    if (route.empty())
        reason = "route outside station upper bound";
    else if (std::find(m.allowedV2Routes.begin(), m.allowedV2Routes.end(), route) == m.allowedV2Routes.end())
        reason = "route not in signed station manifest";
    else if (route == "POST /api/v2/config/restore")
        reason = "no side-effect-free restore preview; standalone restore forbidden";
    if (reason.empty()) {
        const auto live = journal(options_, "route", {route});
        if (live.exitCode == 0)
            return false;
        reason = live.output.empty() ? "station witness unavailable" : live.output;
    }
    record("station.deny", Ticket(), r.method + " " + r.path, reason, "", r.clientIp);
    *deny = errorResponse(403, "station_route_denied", reason);
    return true;
}
Response Service::stationApply(const Request &r, const Auth &auth) {
    auto refuse = [&](const std::string &reason) {
        record("station.apply", Ticket(), "config/apply", reason, "", r.clientIp);
        return errorResponse(403, "station_apply_denied", reason);
    };
    try {
        const auto b = parseJson(r.body, 64);
        const auto *phase = b.find("dryRun");
        if (!phase || !phase->isBool())
            return refuse("explicit dryRun required");
        for (const auto &pair : b.asObject().values)
            if (pair.key != "dryRun" && pair.key != "transitionId" && pair.key != "scope" &&
                pair.key != "objectId" && pair.key != "permit" && pair.key != "reason")
                return refuse("only signed local transitions accepted");
        const bool dry = phase->asBool();
        const auto obj = str(b, "transitionId"), scope = str(b, "scope"), id = str(b, "objectId"),
                   permit = str(b, "permit"), reason = str(b, "reason");
        const auto &m = options_.stationPolicy;
        if (std::find(m.allowedConfigScopes.begin(), m.allowedConfigScopes.end(), scope) ==
            m.allowedConfigScopes.end())
            return refuse("config scope forbidden");
        const auto target = "/opt/modbus-gateway/config/runtime/station/" + scope + "/" + id + ".json";
        const auto v = checkTicket(r, "config.apply", 3, {target}, {}, "", false);
        if (!v.ok || !v.ticket.oneTime || v.ticket.machineCode != m.nodeId ||
            v.ticket.configPaths != std::vector<std::string>{target})
            return refuse("one-time L3 ticket for exact resource required");
        const auto res =
            journal(options_, dry ? "preview" : "commit",
                    {scope, id, obj, Crypto::instance().sha256Hex(auth.token), v.ticket.ticketId, permit, reason});
        if (res.exitCode != 0 || res.timedOut)
            return refuse(res.output.empty() ? "station journal unavailable" : res.output);
        const auto reply = parseJson(res.output, 32);
        record("station.apply", v.ticket, target, dry ? "preview" : "health-confirmed",
               str(reply, "transactionId"), r.clientIp);
        return jsonResponse(200, res.output);
    } catch (const std::exception &) {
        return refuse("malformed station request or failed journal response");
    }
}
Response Service::stationStatus(const std::string &id, const Auth &auth) {
    auto r = journal(options_, "status", {Crypto::instance().sha256Hex(auth.token), id});
    return r.exitCode == 0 ? jsonResponse(200, r.output) : errorResponse(403, "station_transaction_unavailable");
}
} // namespace maintenance_v2
} // namespace edge_gateway
