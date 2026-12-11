#pragma once
#include "edge_gateway/json_value.hpp"
#include "edge_gateway/models.hpp"
namespace edge_gateway {
// Production entry point: returns the app parsed from the bytes admitted by the station witness.
AppConfig enforceProcessRoleAdmission(const char* process, const std::string& appPath,
                                      const std::string& devicePath = {});
// Release after all admitted process initialization (no-op for legacy).
void finishProcessRoleAdmission();
void validateStationApp(const json::JsonValue &root, AppConfig &app);
std::string stationRoute(const std::string &method, const std::string &path);
} // namespace edge_gateway
