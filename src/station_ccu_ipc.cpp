#include "station_ccu_ipc_internal.hpp"
#include "edge_gateway/station_time_sync.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <atomic>
#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <list>
#include <poll.h>
#include <sys/random.h>
#include <sys/un.h>

namespace edge_gateway::ccu_ipc {
namespace {
std::string rawHash(const std::string &bytes) {
    auto hex = ota_query_detail::sha256Hex(bytes);
    auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    std::string raw;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        raw += static_cast<char>(digit(hex[i]) * 16 + digit(hex[i + 1]));
    return raw;
}
} // namespace
bool equalTag(const std::string &a, const std::string &b) {
    if (a.size() != 64 || b.size() != 64)
        return false;
    volatile unsigned difference = 0;
    for (std::size_t i = 0; i < 64; ++i)
        difference |= a[i] ^ b[i];
    return difference == 0;
}
std::string mac(std::string key, const std::string &message) {
    if (key.size() > 64)
        key = rawHash(key);
    key.resize(64, '\0');
    auto outer = key;
    for (std::size_t i = 0; i < 64; ++i) {
        key[i] ^= 0x36;
        outer[i] ^= 0x5c;
    }
    return ota_query_detail::sha256Hex(outer + rawHash(key + message));
}
std::string randomBytes(std::size_t size) {
    std::string bytes(size, '\0');
    require(getrandom(bytes.data(), size, GRND_NONBLOCK) == static_cast<ssize_t>(size));
    return bytes;
}
void checkSocketPath(const std::string &path, Fd &parent) {
    auto slash = path.rfind('/');
    require(path.size() < sizeof(sockaddr_un::sun_path) && slash != path.npos &&
            identifier(path.substr(slash + 1)));
    openDirectory(parent, path.substr(0, slash), true);
    struct stat st{};
    require(fstat(parent.n, &st) == 0 && (st.st_mode & 07777) == 0700);
}
namespace {
sockaddr_un address(const std::string &path) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    return a;
}
ucred credentials(int fd) {
    ucred peer{};
    socklen_t n = sizeof(peer);
    require(getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) == 0 && n == sizeof(peer) && peer.pid > 0);
    return peer;
}
std::string framed(const std::string &body) {
    require(!body.empty() && body.size() <= maxFrame);
    auto len = htonl(static_cast<std::uint32_t>(body.size()));
    return std::string(reinterpret_cast<const char *>(&len), 4) + body;
}
std::size_t length(const std::string &header) {
    std::uint32_t n;
    std::memcpy(&n, header.data(), 4);
    n = ntohl(n);
    require(n && n <= maxFrame);
    return n;
}
struct Message {
    std::string peer, operation;
    CcuId nonce;
    JsonValue payload;
};
std::string tagInput(const std::string &direction, const std::string &challenge, const std::string &body) {
    return pack({"StationCcuGate-v1", direction, challenge, body});
}
std::string sign(const Message &m, const std::string &key, const std::string &challenge,
                 const std::string &direction) {
    auto body = maintenance_v2::Writer().beginObject().field("nonce", std::to_string(m.nonce))
        .field("operation", m.operation).key("payload").raw(canonicalJson(m.payload))
        .field("peerId", m.peer).fieldInt("timestampMs", stationWallMs()).endObject().text();
    auto tag = mac(key, tagInput(direction, challenge, body));
    return framed("{\"body\":" + body + ",\"tag\":" + quote(tag) + "}");
}
Message verify(const std::string &wire, const std::string &key, const std::string &challenge,
               const std::string &direction) {
    auto envelope = parseJson(wire, 4096);
    fields(envelope, {"body", "tag"});
    const auto &body = field(envelope, "body");
    require(canonicalJson(envelope) == wire &&
            equalTag(mac(key, tagInput(direction, challenge, canonicalJson(body))), text(envelope, "tag")));
    fields(body, {"nonce", "operation", "payload", "peerId", "timestampMs"});
    auto timestamp = integer(body, "timestampMs");
    auto now = stationWallMs();
    require(now > 0 && timestamp >= now - 5000 && timestamp <= now + 5000 && field(body, "payload").isObject());
    return {id(body, "peerId"), id(body, "operation"), number(text(body, "nonce")), field(body, "payload")};
}

// A fixed deadline covers connect + challenge + request + response, including partial I/O and EINTR.
void waitFor(int fd, short events, std::int64_t until) {
    for (;;) {
        auto remaining = until - stationMonotonicMs();
        if (remaining <= 0)
            throw std::runtime_error("timeout");
        pollfd p{fd, events, 0};
        auto n = poll(&p, 1, static_cast<int>(remaining));
        if (n < 0 && errno == EINTR)
            continue;
        if (!n)
            throw std::runtime_error("timeout");
        if (n < 0 || !(p.revents & events))
            throw std::runtime_error("disconnected");
        return;
    }
}
bool transfer(int fd, std::string &bytes, bool writing, std::int64_t until,
              const std::function<bool()> &beforeSend = {}) {
    for (std::size_t pos = 0; pos < bytes.size();) {
        waitFor(fd, writing ? POLLOUT : POLLIN, until);
        auto ptr = bytes.data() + pos;
        auto rest = bytes.size() - pos;
        // Recheck after POLLOUT, including retries which have not written a byte yet.
        if (!pos && writing && beforeSend) {
            if (!beforeSend()) return false;
            if (stationMonotonicMs() >= until) throw std::runtime_error("timeout");
        }
        auto n = writing ? send(fd, ptr, rest, MSG_NOSIGNAL) : recv(fd, ptr, rest, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            throw std::runtime_error("disconnected-or-denied");
        pos += n;
    }
    return true;
}
std::string receive(int fd, std::int64_t until) {
    std::string bytes(4, '\0');
    transfer(fd, bytes, false, until);
    bytes.resize(length(bytes));
    transfer(fd, bytes, false, until);
    return bytes;
}
CcuId nextNonce() {
    static std::atomic<CcuId> last{0};
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    CcuId value = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    auto old = last.load();
    while (!last.compare_exchange_weak(old, std::max(value, old + 1))) {}
    return std::max(value, old + 1);
}

// No worker ever waits on a socket while holding the gate. One bounded state machine per connection.
struct Session {
    Fd fd;
    ucred cred;
    std::string challenge, bytes;
    std::size_t pos = 0;
    std::int64_t until;
    enum Phase { Challenge, Header, Body, Response } phase = Challenge;
    Session(int socket, ucred peer) : cred(peer) {
        fd.reset(socket);
        challenge = randomBytes(challengeSize);
        bytes = framed(challenge);
        until = stationMonotonicMs() + 1500;
    }
    short events() const { return phase == Challenge || phase == Response ? POLLOUT : POLLIN; }
    bool step(const Peers &peers, const std::string &key, std::map<std::string, CcuId> &high,
              const Handler &handle) {
        auto p = bytes.data() + pos;
        auto size = bytes.size() - pos;
        auto n = events() == POLLOUT ? send(fd.n, p, size, MSG_NOSIGNAL) : recv(fd.n, p, size, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            return true;
        if (n <= 0)
            return false;
        pos += n;
        if (pos != bytes.size())
            return true;
        pos = 0;
        if (phase == Response)
            return false;
        if (phase == Challenge) {
            phase = Header;
            bytes.resize(4);
        } else if (phase == Header) {
            phase = Body;
            bytes.resize(length(bytes));
        } else {
            auto m = verify(bytes, key, challenge, "request");
            auto entry = peers.find(m.peer);
            require(entry != peers.end() && entry->second == std::make_pair(cred.uid, cred.gid) &&
                    m.nonce > high[m.peer] && stationMonotonicMs() < until);
            high[m.peer] = m.nonce;
            CcuIpcReply r;
            try {
                r = handle(m.peer, m.operation, m.payload);
            } catch (...) {
                r = {false, "invalid-request", "{}"};
            }
            if (m.operation != "mirror" && !(m.operation == "query" && m.payload.find("stationId")) &&
                m.operation != "renew")
                std::fprintf(stderr, "CCU peer=%s pid=%ld op=%s ok=%d\n", m.peer.c_str(),
                             static_cast<long>(cred.pid), m.operation.c_str(), int(r.ok));
            m.payload = parseJson(maintenance_v2::Writer().beginObject().field("error", r.error)
                .fieldBool("ok", r.ok).key("result").raw(r.payload).endObject().text());
            bytes = sign(m, key, challenge, "response");
            phase = Response;
            until = stationMonotonicMs() + 1500;
        }
        return true;
    }
};
} // namespace
void UnixListener::start(const std::string &path) {
    checkSocketPath(path, directory);
    require(flock(directory.n, LOCK_EX | LOCK_NB) == 0);
    auto leaf = path.substr(path.rfind('/') + 1);
    struct stat st{};
    if (fstatat(directory.n, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
        // Only replace our own stale socket after taking the dedicated directory lock.
        require(S_ISSOCK(st.st_mode) && st.st_uid == geteuid() && st.st_nlink == 1 &&
                (st.st_mode & 07777) == 0600 && unlinkat(directory.n, leaf.c_str(), 0) == 0);
    } else
        require(errno == ENOENT);
    fd.reset(socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    auto addr = address(path);
    require(bind(fd.n, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    name = leaf;
    require(fchmodat(directory.n, name.c_str(), 0600, 0) == 0 && listen(fd.n, 64) == 0);
}
UnixListener::~UnixListener() {
    if (!name.empty())
        unlinkat(directory.n, name.c_str(), 0);
}
void serve(const std::string &path, const Peers &peers, const std::string &key, const Handler &handle,
           bool once, const volatile std::sig_atomic_t &stopping, const std::function<void()> &tick) {
    UnixListener listener;
    listener.start(path);
    std::map<std::string, CcuId> high;
    std::list<Session> sessions;
    Session *last = nullptr;
    while (!stopping) {
        tick();
        std::vector<pollfd> sockets{{listener.fd.n, POLLIN, 0}};
        for (auto &s : sessions)
            sockets.push_back({s.fd.n, s.events(), 0});
        if (poll(sockets.data(), sockets.size(), 25) < 0) {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("poll failed");
        }
        std::size_t index = 1;
        for (auto it = sessions.begin(); it != sessions.end() && !stopping;) {
            auto events = sockets[index++].revents;
            bool keep = stationMonotonicMs() < it->until;
            if (keep && events && (!last || last == &*it)) {
                try {
                    keep = it->step(peers, key, high, handle);
                    if (once && it->phase == Session::Response)
                        last = &*it;
                } catch (...) {
                    keep = false; // malformed or unauthenticated: no response oracle
                }
            }
            if (!keep && last == &*it)
                return;
            it = keep ? std::next(it) : sessions.erase(it);
        }
        if (!last && (sockets[0].revents & POLLIN)) {
            Fd accepted;
            accepted.n = accept4(listener.fd.n, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (accepted.n < 0) {
                require(errno == EINTR || errno == EAGAIN || errno == ECONNABORTED);
                continue;
            }
            ucred peer{};
            try {
                peer = credentials(accepted.n);
            } catch (...) {
                continue;
            }
            bool allowed = std::any_of(peers.begin(), peers.end(), [&](const auto &p) {
                return p.second == std::make_pair(peer.uid, peer.gid);
            });
            if (allowed && sessions.size() < 64) {
                auto fd = accepted.n;
                accepted.n = -1;
                sessions.emplace_back(fd, peer);
            }
        }
    }
}
} // namespace edge_gateway::ccu_ipc

namespace edge_gateway {
StationCcuIpcClient::StationCcuIpcClient(std::string path, std::string peer, std::string file, int timeout)
    : socket_(std::move(path)), peer_(std::move(peer)), keyFile_(std::move(file)), timeoutMs_(timeout) {}
CcuIpcReply StationCcuIpcClient::call(const std::string &op, const std::string &payload,
                                     const std::function<bool()> &beforeSend, std::int64_t deadlineMonoMs) const {
    using namespace ccu_ipc;
    const char *error = "invalid-client-config";
    try {
        require(identifier(peer_) && identifier(op) && timeoutMs_ > 0 && timeoutMs_ <= 10000);
        auto until = std::min(deadlineMonoMs, stationMonotonicMs() + timeoutMs_);
        auto key = readFile(keyFile_, true);
        Fd parent, fd;
        checkSocketPath(socket_, parent);
        error = "socket-unavailable";
        struct stat st{};
        require(lstat(socket_.c_str(), &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == geteuid() &&
                (st.st_mode & 07777) == 0600);
        fd.reset(socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        auto addr = address(socket_);
        if (connect(fd.n, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
            require(errno == EINPROGRESS);
            waitFor(fd.n, POLLOUT, until);
            int status = -1;
            socklen_t n = sizeof(status);
            require(getsockopt(fd.n, SOL_SOCKET, SO_ERROR, &status, &n) == 0 && !status);
        }
        require(credentials(fd.n).uid == geteuid());
        auto challenge = receive(fd.n, until);
        require(challenge.size() == challengeSize && payload.size() <= maxFrame);
        error = "invalid-payload";
        Message m{peer_, op, nextNonce(), parseJson(payload, 4000)};
        require(m.payload.isObject());
        auto request = sign(m, key, challenge, "request");
        error = "unauthenticated-response";
        if (!transfer(fd.n, request, true, until, beforeSend))
            return {false, "revoked-before-send", {}};
        auto response = verify(receive(fd.n, until), key, challenge, "response");
        require(response.peer == peer_ && response.operation == op && response.nonce == m.nonce &&
                stationMonotonicMs() < until);
        auto &r = response.payload;
        fields(r, {"ok", "error", "result"});
        require(field(r, "result").isObject());
        return {field(r, "ok").asBool(), text(r, "error"), canonicalJson(field(r, "result"))};
    } catch (const std::runtime_error &e) {
        if (!std::strcmp(e.what(), "timeout") || !std::strcmp(e.what(), "disconnected-or-denied") ||
            !std::strcmp(e.what(), "disconnected"))
            error = e.what();
        return {false, error, {}};
    } catch (...) {
        return {false, error, {}};
    }
}
} // namespace edge_gateway
