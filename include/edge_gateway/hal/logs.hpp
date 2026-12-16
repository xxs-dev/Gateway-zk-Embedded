#pragma once

#include "edge_gateway/hal/services.hpp"

namespace edge_gateway::hal {

struct AllowedLogQuery {
    ServiceId unit;
    std::string cursor;
    unsigned limit = 0;
};
struct LogEntry {
    std::int64_t ts = 0;
    ServiceId unit;
    int priority = 0;
    std::string message;
};
struct LogPage {
    std::vector<LogEntry> entries;
    std::string nextCursor;
    bool truncated = false;
};
struct Logs : Backend {
    virtual Result<LogPage> read(const AllowedLogQuery&) const = 0;
};

}
