#pragma once

#include "binding.hpp"
#include "edge_gateway/hal/bridge/ota.hpp"

namespace edge_gateway::hal::bridge::records {

inline constexpr char root[] = "/var/lib/edge-gateway-hal";
inline constexpr char witnesses[] = "/run/gateway-station";
inline constexpr char staging[] = "/opt/modbus-gateway/ota/staging";
std::string read(const std::string&);
bool exists(const std::string&);
void save(const std::string&, const std::string&, bool replace = false,
          const std::function<void()>& beforePublish = {});
void validateFrozen(const std::string&);
std::string validateProof(const std::string&, bool);
void finishPending(const std::string&);
void rememberUnchanged(const std::string&, const std::string&);
void discardCopies(const std::string&, const std::string&);
void freeze(const Fields&, const std::string& original, const std::string& token);
void verifyBaseline(const Fields&, Deadline);
std::string key(const std::string&, const std::string&);
std::string body(const Version&, const std::string& device, const std::string& transaction);

}
