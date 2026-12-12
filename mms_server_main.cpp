#include "edge_gateway/station_mms_server.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include <iec61850_server.h>
#include <iostream>

// No generic endpoint, certificate policy or actuator is safe to infer from the SCL model.
// A separately approved site binding supplies the authenticated manifest and stack integration.
#ifdef GATEWAY_MMS_SITE_ADAPTER
namespace edge_gateway::mms {
Model loadSiteModel(const std::string &witnessedApp);
int serveSite(Server &, const std::string &witnessedApp, decltype(&IedServer_create));
} // namespace edge_gateway::mms
#endif
int main(int argc, char **argv) {
    if (argc != 3 || std::string(argv[1]) != "--app-config")
        return 2;
    std::string admitted;
    edge_gateway::enforceProcessRoleAdmission("MmsServer", argv[2], {}, &admitted);
    auto *volatile createServer = &IedServer_create; // force a real link to the approved local stack
#ifdef GATEWAY_MMS_SITE_ADAPTER
    try {
        edge_gateway::mms::Server engine(edge_gateway::mms::loadSiteModel(admitted));
        edge_gateway::finishProcessRoleAdmission();
        return edge_gateway::mms::serveSite(engine, admitted, createServer);
    } catch (...) {
        std::cerr << "MMS site initialization or service failed\n";
        return 4;
    }
#else
    (void)createServer;
    edge_gateway::finishProcessRoleAdmission();
    std::cerr << "No approved MMS site adapter; listener disabled\n";
    return 4;
#endif
}
