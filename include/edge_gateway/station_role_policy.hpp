#pragma once
#include "edge_gateway/json_value.hpp"
#include "edge_gateway/models.hpp"
namespace edge_gateway {
void validateStationApp(const json::JsonValue &root, AppConfig &app);
std::string stationRoute(const std::string &method, const std::string &path);
} // namespace edge_gateway
