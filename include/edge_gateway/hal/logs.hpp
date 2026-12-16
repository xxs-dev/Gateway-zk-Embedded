#pragma once

#include "edge_gateway/hal/services.hpp"

namespace edge_gateway::hal {

struct AllowedLogQuery {
    ServiceId unit;
    std::string cursor;
    unsigned limit;
};
struct LogEntry {
    std::int64_t ts;
    ServiceId unit;
    int priority;
    std::string message;
};
struct LogPage {
    std::vector<LogEntry> entries;
    std::string nextCursor;
    bool truncated;
};
struct Logs : Backend {
    virtual Result<LogPage> read(const AllowedLogQuery&) const = 0;
};

}
