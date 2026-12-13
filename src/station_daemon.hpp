#pragma once
#include "station_ccu_ipc_internal.hpp"
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <set>

namespace edge_gateway::daemon {
using namespace ccu_ipc;
using maintenance_v2::Writer;
inline volatile std::sig_atomic_t stopping = 0;
inline void stop(int) { stopping = 1; }
struct Options {
    std::string path;
    bool validate = false, once = false, dry = false;
};
template <typename Run> int launch(int argc, char **argv, Run run, bool allowOnce = false, bool ups = false) {
    umask(0077);
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string arg(argv[i]);
        if (arg == "--config" && o.path.empty() && i + 1 < argc)
            o.path = argv[++i];
        else if (arg == "--validate" && !o.validate)
            o.validate = true;
        else if (allowOnce && arg == "--once" && !o.once)
            o.once = true;
        else if (ups && arg == "--dry-run-poweroff" && !o.dry)
            o.dry = true;
        else
            return 2;
    }
    if (o.path.empty() || std::signal(SIGTERM, stop) == SIG_ERR || std::signal(SIGINT, stop) == SIG_ERR)
        return 2;
    try {
        run(o);
        return 0;
    } catch (...) {
        std::fprintf(stderr, "%s: configuration, dependency or storage failure\n", argv[0]);
        return 1;
    }
}
inline JsonValue config(const std::string &path) {
    auto v = parseJson(readFile(path, false), 8192);
    canonicalJson(v);
    return v;
}
inline std::int64_t positive(const JsonValue &v, const char *key, std::int64_t max = 9007199254740991LL) {
    auto n = integer(v, key, max);
    require(n > 0);
    return n;
}
template <std::size_t N> void copyId(char (&dst)[N], const std::string &s) {
    require(identifier(s) && s.size() < N);
    std::memcpy(dst, s.c_str(), s.size() + 1);
}
inline StationSourceId source(const JsonValue &v) {
    StationSourceId s{};
    copyId(s.authenticatedNode, id(v, "node"));
    copyId(s.logicalDevice, id(v, "device"));
    return s;
}
inline std::string fileAt(Fd &dir, const std::string &path, bool privateDir = true) {
    auto slash = path.rfind('/');
    require(slash != path.npos && identifier(path.substr(slash + 1)));
    openDirectory(dir, path.substr(0, slash), privateDir);
    return path.substr(slash + 1);
}
inline void ledgerFile(Fd &file, const std::string &path) {
    Fd dir;
    auto leaf = fileAt(dir, path);
    file.reset(openat(dir.n, leaf.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    struct stat st{};
    struct statfs fs{};
    require(!fstat(file.n, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_nlink == 1 &&
            (st.st_mode & 07777) == 0600 && !fstatfs(file.n, &fs) && fs.f_type == EXT4_SUPER_MAGIC);
}
// Replace rather than truncate: readers see a whole old or new snapshot, never half a permit.
inline void publish(const std::string &path, const std::string &body, bool durable = false) {
    Fd dir, file;
    auto name = fileAt(dir, path, false);
    auto tmp = ".pending-" + maintenance_v2::toHex(randomBytes(12));
    file.reset(openat(dir.n, tmp.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_EXCL | O_CLOEXEC, 0400));
    if (write(file.n, body.data(), body.size()) != static_cast<ssize_t>(body.size()) ||
        (durable && fsync(file.n)) || renameat(dir.n, tmp.c_str(), dir.n, name.c_str())) {
        unlinkat(dir.n, tmp.c_str(), 0);
        throw std::runtime_error("publish failed");
    }
    require(!durable || !fsync(dir.n));
}
inline Peers localPeers(std::initializer_list<std::string> names) {
    Peers peers;
    for (const auto &name : names)
        require(identifier(name) && peers.emplace(name, std::make_pair(geteuid(), getegid())).second);
    return peers;
}
} // namespace edge_gateway::daemon
