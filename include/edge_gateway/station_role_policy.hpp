#pragma once
#include <functional>
#include "edge_gateway/json_value.hpp"
#include "edge_gateway/models.hpp"
namespace edge_gateway {
// Production entry point: returns the app parsed from the bytes admitted by the station witness.
AppConfig enforceProcessRoleAdmission(const char* process, const std::string& appPath,
                                      const std::string& devicePath = {});
// For consumers of a signed protocol profile: use exactly the bytes admitted by the witness.
AppConfig enforceProcessRoleAdmission(const char* process, const std::string& appPath,
                                      const std::string& devicePath, std::string* witnessedBytes);
// Station drivers open the actual, reusable endpoint before any collecting/writeback worker can run.
// Legacy drivers stay lazy. Reconnects of an already activated driver never enter this startup path.
void openStationFieldTransport(const AppConfig& app, const std::function<void()>& open);
// Release after all admitted process initialization, including first field transport open (no-op for legacy).
void finishProcessRoleAdmission();
void requireLegacyNorthboundAllowed(NodeProfile, const DeviceConfig &);
void validateStationApp(const json::JsonValue &root, AppConfig &app);
std::string stationRoute(const std::string &method, const std::string &path);
} // namespace edge_gateway
