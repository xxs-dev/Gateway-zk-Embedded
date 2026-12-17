#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include "../linux/file.hpp"
#include "../linux/digest.hpp"

namespace edge_gateway::hal::bridge {

inline constexpr char installation[] = "/etc/edge-gateway-hal";
using linux_detail::File;

File trustedFile(const std::string& directory, const std::string& name);
std::string contents(int fd, size_t limit = 1024 * 1024);
struct Fields {
    std::map<std::string, std::string> entries;
    explicit Fields(const std::string&);
    const std::string& at(const std::string&) const;
    Generation number(const std::string&) const;
    Keys list(const std::string&) const;
    BoardId board() const;
};

struct Inspection {
    BoardEvidence evidence;
    ProfileRecord record;
    Binding binding;
    std::shared_ptr<const LiveState> state;
    Detection detectBoard() const;
};
Inspection inspectInstallation();

}
