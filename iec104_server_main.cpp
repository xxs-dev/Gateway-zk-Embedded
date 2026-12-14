#include "edge_gateway/station_ccu_client_bridge.hpp"
#include "edge_gateway/station_iec104_server.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include "src/maintenance_v2/v2_json.hpp"
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstring>
#include <iostream>
namespace {
using namespace edge_gateway;
using J = json::JsonValue;
volatile std::sig_atomic_t stop = 0, reload = 0;
void signalHandler(int sig) {
    if (sig == SIGHUP)
        reload = 1;
    else
        stop = 1;
}
const J &get(const J &o, const char *k) {
    auto v = o.find(k);
    if (!v)
        throw std::invalid_argument(std::string("missing ") + k);
    return *v;
}
void keys(const J &o, std::set<std::string> allowed) {
    for (auto &k : o.asObject().values)
        if (!allowed.erase(k.key))
            throw std::invalid_argument("unknown or duplicate profile key");
}
int num(const J &v, int lo, int hi) {
    double d = v.asNumber();
    if (d < lo || d > hi || !std::isfinite(d) || std::floor(d) != d)
        throw std::invalid_argument("invalid profile integer");
    return int(d);
}
void id(char (&out)[32], const std::string &s) {
    if (s.empty() || s.size() >= sizeof(out) ||
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != s.npos)
        throw std::invalid_argument("invalid SAS1 identity");
    std::memcpy(out, s.data(), s.size());
}
std::string fixedProfile(const J &profile) {
    auto fixed = profile.asObject();
    auto &v = fixed.values;
    v.erase(std::remove_if(v.begin(), v.end(), [](const auto &f) { return f.key == "mappingJson"; }),
            v.end());
    return maintenance_v2::canonicalJson(J::makeObject(std::move(fixed)));
}
constexpr char appPath[] = "/opt/modbus-gateway/config/runtime/apps/iec104-server.json";
} // namespace
int main(int argc, char **argv) {
    try {
        std::string witnessed;
        const auto app = enforceProcessRoleAdmission(
            "Iec104Server", argc == 3 && std::string(argv[1]) == "--app-config" ? argv[2] : appPath, "",
            &witnessed);
        if (argc != 3 || std::string(argv[1]) != "--app-config" || std::string(argv[2]) != appPath ||
            app.nodeDeployment.profile != NodeProfile::Ccu || witnessed.empty())
            return 3;
        const auto profile = get(json::JsonParser(witnessed, 32, 250000).parse(), "iec104Server");
        keys(profile, {"bindAddress", "interface", "port", "readPeers", "mappingJson", "rings",
                       "utcOffsetMinutes", "authentication", "ccuIpc"});
        I104Listener l;
        l.bindAddress = get(profile, "bindAddress").asString();
        l.interfaceName = get(profile, "interface").asString();
        l.port = num(get(profile, "port"), 1, 65535);
        l.utcOffsetMinutes = num(get(profile, "utcOffsetMinutes"), -840, 840);
        for (auto &peer : get(profile, "readPeers").asObject().values) {
            std::set<unsigned> oas;
            for (auto &v : peer.value->asArray().values)
                if (!oas.insert(num(*v, 0, 255)).second)
                    throw std::invalid_argument("duplicate originator");
            if (!l.readPeers.emplace(peer.key, std::move(oas)).second)
                throw std::invalid_argument("duplicate peer");
        }
        auto mapping = I104Mapping::compile(get(profile, "mappingJson").asString());
        auto bridge = commissionedI104Bridge(profile, app.nodeDeployment.stationId, mapping);
        std::unique_ptr<I104IntentPort> port;
        I104PeerProof proof;
        if (bridge) {
            port = makeI104IpcPort(*bridge, mapping, l);
            proof = commissionedPeerProof(*bridge);
        }
        std::vector<std::pair<bool, std::unique_ptr<StationAtomicSampleRing>>> rings;
        std::map<std::string, std::string> sources;
        for (auto &entry : get(profile, "rings").asArray().values) {
            auto &o = *entry;
            keys(o, {"authenticatedNode", "logicalDevice", "name", "deviceEvents"});
            StationSourceId src{};
            id(src.authenticatedNode, get(o, "authenticatedNode").asString());
            id(src.logicalDevice, get(o, "logicalDevice").asString());
            auto bound = sources.emplace(src.logicalDevice, src.authenticatedNode);
            if (bound.first->second != src.authenticatedNode)
                throw std::invalid_argument("ambiguous source");
            rings.emplace_back(get(o, "deviceEvents").asBool(),
                               StationAtomicSampleRing::openReader(get(o, "name").asString(), src));
        }
        if (rings.empty())
            throw std::invalid_argument("no approved SAS1 sources");
        if (bridge)
            bridge->configureProxy(l);
        StationIec104Server server(std::move(mapping), std::move(l), std::move(proof), port.get());
        finishProcessRoleAdmission();
        std::signal(SIGTERM, signalHandler);
        std::signal(SIGINT, signalHandler);
        std::signal(SIGHUP, signalHandler);
        std::uint64_t gaps = 0;
        while (!stop) {
            if (reload) {
                reload = 0;
                std::string updated;
                auto approved = enforceProcessRoleAdmission("Iec104Server", appPath, "", &updated);
                auto next = get(json::JsonParser(updated, 32, 250000).parse(), "iec104Server");
                if (bridge || approved.nodeDeployment.nodeId != app.nodeDeployment.nodeId ||
                    approved.nodeDeployment.stationId != app.nodeDeployment.stationId ||
                    fixedProfile(next) != fixedProfile(profile)) {
                    finishProcessRoleAdmission();
                    return 75;
                }
                try {
                    server.reload(get(next, "mappingJson").asString());
                } catch (const std::exception &e) {
                    std::cerr << "signed 104 mapping not installed: " << e.what() << '\n';
                }
                finishProcessRoleAdmission();
            }
            for (auto &r : rings)
                server.consume(*r.second, r.first);
            server.pollOnce(10);
            if (server.diagnostics().gaps != gaps) {
                gaps = server.diagnostics().gaps;
                std::cerr << "104 stream gap; new interrogation required (" << gaps << ")\n";
            }
        }
        // A production profile change requires a new witness check; no unsigned hot-load path.
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "Iec104Server: " << e.what() << '\n';
        return 3;
    }
}
