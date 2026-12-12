#include "edge_gateway/config_loader.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include <iostream>
#include <stdexcept>
using namespace edge_gateway;
namespace {
void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
AppConfig app(const std::string &text) {
    return ConfigLoader::loadAppConfigFromText(text, "/fixture/config/runtime/apps/monitor.json");
}
void denied(const std::string &s) {
    try {
        app(s);
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("invalid combination accepted");
}
std::string conf(const std::string &role, const std::string &extra = "") {
    return "{\"nodeProfile\":\"" + role + "\"," + extra +
           R"("nodeDeployment":{"stationId":"S","nodeId":"N","manifestGeneration":1,"approvedUnits":["system-monitor@monitor.service"],"allowedConfigScopes":[],"allowedV2Routes":["GET /api/v2/health"],"allowV1Listener":false,"allowMqttPublisher":false,"approvalLedger":"/var/lib/gateway-station/witness.sqlite","lifecycleState":"starting"}})";
}
} // namespace
int main() {
    for (auto mode : {"gateway", "ems", "agc_avc"}) {
        for (auto fields : {"", "\"nodeProfile\":\"all-in-one\","})
            check(!app(std::string("{") + fields + "\"runtimeMode\":\"" + mode + "\"}").nodeDeployment.station(),
                  "legacy runtimeMode compatibility");
    }
    denied(R"({"nodeProfile":"all-in-one","nodeProfile":"coord"})");
    check(!app("{}").nodeDeployment.station(), "absent profile");
    denied(R"({"nodeProfile":"unknown"})");
    for (auto value : {"\"\"", "\" \"", "false", "17", "null", "{}", "[]"})
        denied(std::string("{\"nodeProfile\":") + value + "}");
    denied(R"({"nodeProfile":"ccu"})");
    denied(R"({"nodeProfile":"all-in-one","mmsServer":{"enabled":true}})");
    for (auto role : {"ccu", "coord", "station-scada"}) {
        auto profile = conf(role, R"("mmsServer":{"enabled":true},)");
        denied(profile);
        const std::string monitor = "system-monitor@monitor.service";
        profile.replace(profile.find(monitor), monitor.size(), "mms-server.service");
        if (std::string(role) == "ccu")
            check(app(profile).nodeDeployment.station(), "approved CCU MMS");
        else
            denied(profile);
        profile.replace(profile.find("true"), 4, "false");
        denied(profile);
    }
    for (auto role : {"ccu", "coord", "station-scada"}) {
        check(app(conf(role)).nodeDeployment.station(), "station config");
        for (auto x : {R"("runtimeMode":"ems",)", R"("mqtt":{"enabled":true},)",
                       R"("systemMonitor":{"directMaintenance":{"enabled":true}},)"})
            denied(conf(role, x));
    }
    denied(conf("ccu", R"("identityConfigFile":"/other/identity.json",)"));
    denied(conf("coord", R"("systemMonitor":{"directMaintenance":{"appConfigFile":"/other/app.json"}},)"));
    denied(conf("coord", R"("deviceConfigFiles":["field.json"],)"));
    denied(conf("coord", R"("localDisplay":{"enabled":true},)"));
    denied(conf("coord", R"("runtimeMode":"agc_avc",)"));
    AppConfig c;
    c.runtimeMode = "agc_avc";
    c.agcAvc.enabled = true;
    auto text = conf("coord");
    validateStationApp(json::JsonParser(text).parse(), c);
    c.systemMonitor.enabled = true;
    bool threw = false;
    try {
        validateStationApp(json::JsonParser(text).parse(), c);
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw, "mixed monitor/controller denied");
    std::cout << "station app compatibility and cross-field validation passed\n";
}
