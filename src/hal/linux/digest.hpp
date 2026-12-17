#pragma once

#include <string>

namespace edge_gateway::hal::linux_detail {
std::string sha256Hex(const std::string& bytes);
}
