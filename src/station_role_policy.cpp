#include "edge_gateway/station_role_policy.hpp"
#include "edge_gateway/config_loader.hpp"
#include "maintenance_v2/v2_crypto.hpp"
#include "maintenance_v2/v2_files.hpp"
#include "maintenance_v2/v2_process.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <set>
#include <stdexcept>

namespace edge_gateway {
namespace {
using json::JsonValue;
void require(bool ok, const std::string &what) {
    if (!ok)
        throw std::invalid_argument("station policy: " + what);
}
const JsonValue &field(const JsonValue &o, const char *k) {
    const auto *v = o.find(k);
    require(v != nullptr, std::string("missing ") + k);
    return *v;
}
bool id(const std::string &s) {
    return !s.empty() && s.size() <= 63 &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
               std::string::npos;
}
std::vector<std::string> array(const JsonValue &o, const char *k) {
    std::set<std::string> unique;
    std::vector<std::string> out;
    for (const auto &v : field(o, k).asArray().values) {
        const auto &s = v->asString();
        require(!s.empty() && unique.insert(s).second, k);
        out.push_back(s);
    }
    return out;
}
} // namespace
std::string stationRoute(const std::string &method, const std::string &path) {
    const std::string prefix = "/api/v2/config/transactions/";
    if (method == "GET" && path.compare(0, prefix.size(), prefix) == 0 && id(path.substr(prefix.size())))
        return "GET " + prefix + "{id}";
    if (method == "GET" && (path == "/api/v2/health" || path == "/api/v2/identity"))
        return method + " " + path;
    if (method == "POST" && (path == "/api/v2/auth/login" || path == "/api/v2/auth/logout" ||
                             path == "/api/v2/config/apply" || path == "/api/v2/config/restore"))
        return method + " " + path;
    return {};
}
AppConfig enforceProcessRoleAdmission(const char *process, const std::string &appPath,
                                      const std::string &devicePath) {
    namespace fs = std::filesystem;
    namespace v2 = maintenance_v2;
    const std::string home = "/opt/modbus-gateway";
    auto app = ConfigLoader::loadAppConfigFromFile(appPath);
    try {
        // Never rely only on the caller's --app-config: a station cannot select a legacy app.
        // Inspect the fixed image even before first enrollment; lstat includes dangling markers.
        bool claimed = app.nodeDeployment.station();
        for (const fs::path &p : std::vector<fs::path>{"/etc/gateway-station", "/var/lib/gateway-station",
                                                       home + "/config/station-manifest.json",
                                                       home + "/data/runtime-production/station-v1"})
            claimed |= fs::exists(fs::symlink_status(p));
        const fs::path apps = home + "/config/runtime/apps";
        for (auto p = apps; !p.empty() && p != p.root_path(); p = p.parent_path())
            require(!fs::is_symlink(fs::symlink_status(p)), "unsafe installed app directory");
        if (!claimed && fs::exists(fs::symlink_status(home + "/bin/station_policy.py"))) {
            // A 2.0-capable installation uses the same classifier as boot/OTA. Older
            // images without this companion retain their native, read-only legacy path.
            const auto probe =
                v2::runCommand({"/usr/bin/python3", "-I", "-B", home + "/bin/runtime-upgrade-guard.py",
                                "station-claim", home, "--require-app"},
                               60000, 2048, {}, true);
            require(probe.exitCode == 0 || probe.exitCode == 10, "unable to classify installed runtime");
            claimed = probe.exitCode == 0;
        } else if (!claimed && fs::exists(apps)) {
            for (const auto &entry : fs::directory_iterator(apps)) {
                if (entry.path().extension() != ".json")
                    continue;
                std::string bytes;
                require(!entry.is_symlink() && entry.is_regular_file() &&
                            v2::readFile(entry.path().string(), &bytes),
                        "unreadable installed app claim");
                const auto root = json::JsonParser(bytes).parse();
                require(root.isObject(), "invalid installed app claim");
                unsigned roles = 0;
                for (const auto &member : root.asObject().values)
                    roles += member.key == "nodeProfile";
                require(roles <= 1, "ambiguous installed app claim");
                const auto role = root.find("nodeProfile");
                claimed |= root.find("nodeDeployment") ||
                           (role && (!role->isString() || role->asString() != "all-in-one"));
            }
        }
        if (!claimed)
            return app;
        std::string bytes;
        require(v2::readFile(appPath, &bytes), "cannot verify app bytes");
        app = ConfigLoader::loadAppConfigFromText(bytes, appPath);
        const auto &m = app.nodeDeployment;
        require(m.station(), "legacy app on claimed station");
        const auto check = v2::runCommand({"/usr/bin/python3", "-I", "-B", home + "/bin/runtime-upgrade-guard.py",
                                           "station-process", home, process, appPath, devicePath,
                                           v2::Crypto::instance().sha256Hex(bytes), m.nodeProfile, m.nodeId,
                                           std::to_string(m.manifestGeneration)},
                                          60000, 2048, {}, true);
        require(check.exitCode == 0 && !check.timedOut,
                "process not admitted by station witness: " + check.output);
        return app;
    } catch (const std::exception &ex) {
        std::cerr << "station process admission denied (" << process << "): " << ex.what() << std::endl;
        std::exit(3); // No driver, daemon, listener or queue has been constructed.
    }
}
void validateStationApp(const JsonValue &root, AppConfig &a) {
    auto &m = a.nodeDeployment;
    if (auto role = root.find("nodeProfile")) {
        require(std::count_if(root.asObject().values.begin(), root.asObject().values.end(),
                              [](const auto &entry) { return entry.key == "nodeProfile"; }) == 1,
                "duplicate nodeProfile");
        require(role->isString() && !role->asString().empty(), "invalid explicit nodeProfile");
        m.nodeProfile = role->asString();
    }
    auto b = root.find("nodeDeployment");
    if (m.nodeProfile.empty() || m.nodeProfile == "all-in-one") {
        require(!b, "station manifest on legacy profile");
        return;
    }
    if (m.nodeProfile == "ccu")
        m.profile = NodeProfile::Ccu;
    else if (m.nodeProfile == "coord")
        m.profile = NodeProfile::Coord;
    else if (m.nodeProfile == "station-scada")
        m.profile = NodeProfile::StationScada;
    else
        require(false, "unknown nodeProfile");
    require(b && b->isObject(), "missing nodeDeployment");
    m.stationId = field(*b, "stationId").asString();
    m.nodeId = field(*b, "nodeId").asString();
    require(id(m.stationId) && id(m.nodeId), "invalid node identity");
    double g = field(*b, "manifestGeneration").asNumber();
    require(g >= 1 && g <= 9007199254740991. && std::floor(g) == g, "invalid manifestGeneration");
    m.manifestGeneration = static_cast<std::int64_t>(g);
    m.allowV1Listener = field(*b, "allowV1Listener").asBool();
    m.allowMqttPublisher = field(*b, "allowMqttPublisher").asBool();
    m.lifecycleState = field(*b, "lifecycleState").asString();
    require(m.lifecycleState == "ready" || m.lifecycleState == "starting" || m.lifecycleState == "degraded" ||
                m.lifecycleState == "recovering",
            "invalid lifecycleState");
    m.approvalLedger = field(*b, "approvalLedger").asString();
    require(m.approvalLedger == "/var/lib/gateway-station/witness.sqlite", "unexpected approval ledger path");
    m.approvedUnits = array(*b, "approvedUnits");
    require(!m.approvedUnits.empty(), "no approved units");
    m.allowedV2Routes = array(*b, "allowedV2Routes");
    m.allowedConfigScopes = array(*b, "allowedConfigScopes");
    const std::set<std::string> scopes =
        m.profile == NodeProfile::Ccu     ? std::set<std::string>{"point-label", "redundancy-group"}
        : m.profile == NodeProfile::Coord ? std::set<std::string>{"local-plan", "control-group-limit"}
                                          : std::set<std::string>{"display", "history", "egress"};
    for (const auto &s : m.allowedConfigScopes)
        require(scopes.count(s) != 0, "forbidden config scope");
    for (const auto &rule : m.allowedV2Routes) {
        auto i = rule.find(' ');
        require(i != std::string::npos && (rule == "GET /api/v2/config/transactions/{id}" ||
                                           stationRoute(rule.substr(0, i), rule.substr(i + 1)) == rule),
                "forbidden signed route");
    }
    const auto &d = a.systemMonitor.directMaintenance;
    const std::string identity = "/opt/modbus-gateway/config/runtime/device_identity.json";
    require((a.identityConfigFile.empty() || a.identityConfigFile == identity) &&
                (d.identityConfigFile.empty() || d.identityConfigFile == identity) && d.appConfigFile.empty(),
            "local identity or monitor app reference cannot be redirected");
    require(!m.allowV1Listener && !m.allowMqttPublisher && !d.enabled && d.configFile.empty() && !a.mqtt.enabled &&
                !a.mqttForward.enabled && !a.mqttDriver.enabled,
            "v1 or MQTT enabled");
    require(!a.computeEngine.enabled && !a.emsCluster.enabled && !a.ota.enabled && !a.cameraService.enabled &&
                !a.systemMonitor.recordingTransfer.enabled && !a.systemMonitor.scadaUpperComputerSafety.enabled,
            "forbidden background writer");
    require(!a.systemMonitor.enabled || (!a.systemMonitor.cellular.enabled && !a.systemMonitor.diagEnabled),
            "monitor cellular/diagnostic capabilities must be disabled");
    require(a.runtimeMode == (m.profile == NodeProfile::Coord && a.agcAvc.enabled ? "agc_avc" : "gateway"),
            "role/runtimeMode mismatch");
    require(!a.agcAvc.enabled || (m.profile == NodeProfile::Coord && !a.systemMonitor.enabled),
            "AGC must be a dedicated coord app");
    require(m.profile == NodeProfile::Ccu || a.deviceConfigFiles.empty(), "field drivers forbidden");
    require(a.eventStore.backend == "legacy" && (!a.eventEngine.enabled || m.profile == NodeProfile::StationScada),
            "experimental storage or event engine forbidden");
    require(!a.agcAvc.enabled || (a.agcAvc.shadowMode && !a.agcAvc.submitWrites),
            "P0 control app must remain in shadow mode");
    require(!a.localDisplay.enabled || m.profile == NodeProfile::StationScada, "GUI forbidden");
    if (d.v2.enabled) {
        require(d.v2.listenPort == 9444 && !d.v2.listenHosts.empty() && !d.allowedClientCidrs.empty() &&
                    !d.allowAnyClient && !d.allowLegacyFixedPassword,
                "v2 requires private maintenance binding and authentication");
        for (const auto &h : d.v2.listenHosts)
            require(!h.empty() && h != "0.0.0.0" && h != "*" && h != "::", "v2 wildcard binding forbidden");
    }
}
} // namespace edge_gateway
