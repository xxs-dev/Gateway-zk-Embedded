#pragma once
#include "edge_gateway/station_ccu_ipc.hpp"
#include "maintenance_v2/v2_json.hpp"
#include "station_ccu_files.hpp"
#include <map>
#include <sys/socket.h>

namespace edge_gateway::ccu_ipc {
using namespace ccu_detail;
using maintenance_v2::JsonValue;
using maintenance_v2::canonicalJson;
using maintenance_v2::parseJson;
using maintenance_v2::quote;
constexpr std::size_t maxFrame = 65536;
constexpr std::size_t challengeSize = 32;
using Peers = std::map<std::string, std::pair<uid_t, gid_t>>;
using Handler = std::function<CcuIpcReply(const std::string &, const std::string &, const JsonValue &)>;
std::string randomBytes(std::size_t size);
std::string readFile(const std::string &path, bool secret);
std::string readBounded(int fd, std::size_t limit, bool secret);
bool equalTag(const std::string &a, const std::string &b);
std::string mac(std::string key, const std::string &message);
void checkSocketPath(const std::string &path, Fd &parent);
// One exclusive directory lock protects the socket lifetime, including stale-socket cleanup.
struct UnixListener {
    Fd directory, fd;
    std::string name;
    void start(const std::string &path);
    ~UnixListener();
};
void serve(const std::string &path, const Peers &peers, const std::string &key, const Handler &handle,
           bool once, const volatile std::sig_atomic_t &stopping, const std::function<void()> &tick);
inline const JsonValue &field(const JsonValue &v, const char *name) {
    auto p = v.find(name);
    require(p);
    return *p;
}
inline void fields(const JsonValue &v, std::initializer_list<const char *> names) {
    require(v.asObject().values.size() == names.size());
    for (auto name : names)
        field(v, name);
}
inline const std::string &text(const JsonValue &v, const char *name) {
    return field(v, name).asString();
}
inline std::string id(const JsonValue &v, const char *name) {
    auto s = text(v, name);
    require(identifier(s));
    return s;
}
inline std::int64_t integer(const JsonValue &v, const char *name, std::int64_t max = 9007199254740991LL) {
    std::int64_t n = 0;
    require(field(v, name).isUnsignedIntegerToken() && maintenance_v2::integer(v, name, &n) &&
            n >= 0 && n <= max);
    return n;
}
} // namespace edge_gateway::ccu_ipc
