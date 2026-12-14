#include "edge_gateway/station_iec104_server.hpp"
#include "edge_gateway/iec_codec.hpp"
#include "station_iec104_dedup.hpp"
#include "station_iec104_session.hpp"
#include "station_ccu_ipc_internal.hpp"
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <system_error>

namespace edge_gateway {
namespace {
using i104::Bytes;
using i104::Fd;
using i104::Key;
using i104::Session;
unsigned distance(unsigned a, unsigned b) { return (b - a) & 32767; }
void need(bool ok, const char *why) {
    if (!ok)
        throw std::invalid_argument(why);
}
sockaddr_in address(const std::string &ip, unsigned port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    need(inet_pton(AF_INET, ip.c_str(), &a.sin_addr) == 1 && a.sin_addr.s_addr != INADDR_ANY &&
             !IN_MULTICAST(ntohl(a.sin_addr.s_addr)),
         "explicit unicast address required");
    return a;
}
bool validOas(const std::set<unsigned> &o) { return !o.empty() && *o.rbegin() <= 255; }
void bindings(const std::map<std::string, I104Group> &groups) {
    std::set<std::string> ids, writers;
    for (auto &it : groups) {
        auto &g = it.second;
        need(!it.first.empty() && validOas(g.originators), "invalid redundancy group");
        need(g.writer.empty() ||
                 (!g.peerIdentities.empty() && !g.resources.empty() && writers.insert(g.writer).second),
             "ambiguous writer");
        for (auto &id : g.peerIdentities)
            need(!id.empty() && ids.insert(id).second, "ambiguous peer binding");
    }
}
Bytes echo(Bytes b, unsigned cause, bool negative = false) {
    b[2] = std::uint8_t(cause | (negative ? 64 : 0));
    return b;
}
} // namespace
struct StationIec104Server::Impl {
    I104Mapping mapping;
    I104Listener cfg;
    I104PeerProof proof;
    I104IntentPort *port;
    std::function<std::int64_t()> mono;
    Fd listener;
    ccu_ipc::UnixListener proxy;
    unsigned boundPort = 0;
    std::uint64_t incarnation = 0, serial = 0, water = 0;
    I104Diagnostics diag;
    i104::DedupBatch dedup;
    std::map<int, std::unique_ptr<Session>> clients;
    struct Event {
        CcuId cursor;
        Key point;
        i104::Sample observation;
    };
    CcuId eventSequence = 0;
    std::deque<Event> history;
    using Source = std::pair<std::string, std::string>;
    std::map<Key, i104::Sample> latest;
    // Shared across the two stream kinds; a poisoned source epoch never becomes good again.
    std::map<Source, std::shared_ptr<CcuId>> quarantines;
    std::map<std::tuple<bool, std::string, std::string>, std::vector<const I104Point *>> routes;
    std::map<std::pair<bool, Source>, i104::SampleWindow> windows;
    std::map<StationAtomicSampleRing *, CcuId> badRings;
    Impl(I104Mapping m, I104Listener c, I104PeerProof p, I104IntentPort *egress,
         std::function<std::int64_t()> n)
        : mapping(std::move(m)), cfg(std::move(c)), proof(std::move(p)), port(egress), mono(std::move(n)) {
        need(cfg.k && cfg.k <= 32767 && cfg.w && cfg.w <= cfg.k && cfg.t2 > 0 && cfg.t2 < cfg.t1 &&
                 cfg.t0 > 0 && cfg.t3 > 0 && cfg.queueLimit >= 4 && cfg.queueLimit <= 65536 &&
                 cfg.utcOffsetMinutes >= -840 && cfg.utcOffsetMinutes <= 840,
             "invalid APCI profile");
        need(!cfg.readPeers.empty() && cfg.port <= 65535 && !cfg.interfaceName.empty() &&
                 cfg.interfaceName.size() < IFNAMSIZ && if_nametoindex(cfg.interfaceName.c_str()),
             "explicit listener interface and peer ACL required");
        for (auto &r : cfg.readPeers) {
            address(r.first, 0);
            need(validOas(r.second), "invalid peer OA");
        }
        bindings(cfg.groups);
        reindex();
        need(getrandom(&incarnation, sizeof(incarnation), 0) == sizeof(incarnation),
             "session incarnation unavailable");
        auto a = address(cfg.bindAddress, cfg.port);
        listener.fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (listener.fd < 0 ||
            setsockopt(listener.fd, SOL_SOCKET, SO_BINDTODEVICE, cfg.interfaceName.c_str(),
                       cfg.interfaceName.size() + 1) < 0 ||
            bind(listener.fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0 || listen(listener.fd, 32) < 0)
            throw std::system_error(errno, std::generic_category(), "104 listen");
        socklen_t len = sizeof(a);
        need(getsockname(listener.fd, reinterpret_cast<sockaddr *>(&a), &len) == 0, "listener name");
        boundPort = ntohs(a.sin_port);
        if (!cfg.proxySocketPath.empty()) {
            need(proof && port && !cfg.groups.empty(), "missing proxy authority");
            proxy.start(cfg.proxySocketPath);
        }
    }
    ~Impl() {
        for (auto &kv : clients)
            reset(*kv.second);
    }
    void reindex() {
        routes.clear();
        for (auto &kv : mapping.points) {
            auto &p = kv.second;
            if (!p.command())
                routes[{p.event(), p.device, p.pointCode}].push_back(&p);
        }
    }
    void reset(Session &s) {
        if (port && (!s.selections.empty() || (port->deferred() && !s.pending.empty())))
            port->disconnect(s.id);
        s.selections.clear();
        s.pending.clear();
        s.subscribed.clear();
        s.sent.clear();
        s.staged.clear();
        if (s.sending)
            s.close = true; // STOPDT cannot resume an old partial frame
        s.ordered.clear();
        s.giRemaining = 0;
        s.urgent.clear();
        s.analog.clear();
        s.active = false;
        s.resyncNeeded = false;
    }
    void acceptOne(std::int64_t now, bool local = false) {
        sockaddr_in a{};
        socklen_t len = sizeof(a);
        int fd = accept4(local ? proxy.fd.n : listener.fd, local ? nullptr : reinterpret_cast<sockaddr *>(&a),
                         local ? nullptr : &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0)
            return;
        auto ptr = std::make_unique<Session>(fd);
        auto &s = *ptr;
        if (clients.size() >= 64) return;
        if (!local) {
            char ip[INET_ADDRSTRLEN]{};
            if (!inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip)) || !cfg.readPeers.count(ip)) return;
            s.oas = cfg.readPeers.at(ip);
        }
        s.opened = s.activity = now;
        s.id = "iec104-" + std::to_string(incarnation) + "-" + std::to_string(++serial);
        std::string id;
        try {
            if (proof)
                id = proof(fd);
        } catch (...) {
            return;
        }
        for (auto &kv : cfg.groups)
            if (!id.empty() && kv.second.peerIdentities.count(id)) {
                s.group = kv.first;
                s.subject = kv.second.writer;
                if (local) {
                    s.oas = kv.second.originators;
                    break;
                }
                std::set<unsigned> o;
                std::set_intersection(s.oas.begin(), s.oas.end(), kv.second.originators.begin(),
                                      kv.second.originators.end(), std::inserter(o, o.end()));
                s.oas = std::move(o);
                break;
            }
        if (local && (s.subject.empty() || s.oas.empty())) return;
        clients.emplace(fd, std::move(ptr));
    }
    void queue(Session &s, i104::Outbound b, bool urgent = false) {
        auto &q = urgent ? s.urgent : s.ordered;
        if (q.size() >= (urgent ? 0 : s.giRemaining) + cfg.queueLimit) {
            s.close = true;
            ++diag.gaps;
            return;
        }
        q.emplace_back(std::move(b));
    }
    void raw(Session &s, const Bytes &b) {
        if (s.out.size() + b.size() > 65536) {
            s.close = true;
            ++diag.gaps;
            return;
        }
        s.out.insert(s.out.end(), b.begin(), b.end());
    }
    void sAck(Session &s) {
        raw(s, IecCodec::buildIec104SFrame(s.vr));
        s.received = 0;
    }
    bool ack(Session &s, unsigned nr) {
        auto delta = distance(s.ack, nr);
        if (delta > s.unacked.size())
            return false;
        while (delta--)
            s.unacked.pop_front();
        s.ack = nr;
        return true;
    }
    void value(Session &s, const I104Point &p, const i104::Sample &sample, std::int64_t now,
               bool periodic = false) {
        if (!s.active || !s.subscribed.count(p.ca) || s.subscribed.at(p.ca).generation != mapping.generation)
            return;
        auto key = Key{p.ca, p.ioa};
        if (periodic && s.staged.count(key))
            return; // pending frames revalidate on send; recheck latest once the tail commits
        auto v = i104::encode(p, sample, now, cfg.utcOffsetMinutes);
        const auto &baseline = s.staged.count(key) ? s.staged : s.sent;
        auto prev = baseline.find(key);
        bool quality = prev == baseline.end() || prev->second.value.quality != v.quality;
        if (!p.event() && !quality &&
            (periodic || v.payload == prev->second.value.payload ||
             (p.type == I104Type::Me && std::fabs(v.eng - prev->second.value.eng) < p.deadband)) &&
            (!p.periodMs || now - prev->second.time < p.periodMs))
            return;
        i104::QueuedData b{&p, s.subscribed.at(p.ca).oa, 3, sample, ++s.serial};
        if (p.event() || quality || p.type != I104Type::Me) {
            s.analog.erase(key);
            queue(s, std::move(b), true);
        } else {
            if (s.analog.count(key)) {
                ++diag.gaps;
                ++diag.coalesced;
                s.resyncNeeded = true;
            } else if (s.analog.size() >= cfg.queueLimit) {
                s.close = true;
                ++diag.gaps;
                return;
            }
            s.analog[key] = std::move(b);
        }
        if (!p.event())
            s.staged[key] = {std::move(v), now, s.serial};
    }
    void gi(Session &s, const Bytes &a, unsigned ca, std::int64_t now) {
        // The single event-loop owner freezes mapping and W here: no ring consumption until ACTTERM is
        // queued. A slow client must not accumulate unbounded GI snapshots: disconnect and require another
        // GI.
        pumpEvents(s);
        if (s.close)
            return;
        if (s.giRemaining) {
            queue(s, echo(a, 7, true));
            return;
        }
        // Flush all previously admitted changes in order before the GI barrier. The snapshot is bounded
        // by the approved mapping, independently from the small live queue; only one GI can be pending.
        while (!s.urgent.empty()) {
            s.ordered.push_back(std::move(s.urgent.front()));
            s.urgent.pop_front();
        }
        for (auto &it : s.analog) {
            s.ordered.push_back(std::move(it.second));
        }
        s.analog.clear();
        s.ordered.push_back(echo(a, 7));
        const auto W = water;
        for (auto &e : mapping.points) {
            auto &p = e.second;
            if (p.ca != ca || p.command() || p.event())
                continue;
            Key k{ca, p.ioa};
            auto it = latest.find(k);
            auto sample = it == latest.end() ? nullptr : it->second;
            auto v = i104::encode(p, sample, now, cfg.utcOffsetMinutes);
            s.ordered.emplace_back(i104::QueuedData{&p, a[3], 20, sample, ++s.serial});
            s.staged[k] = {std::move(v), now, s.serial};
        }
        s.ordered.push_back(echo(a, 10));
        s.giRemaining = s.ordered.size();
        s.subscribed[ca] = {a[3], mapping.generation, W, eventSequence};
    }
    void command(Session &s, const Bytes &a, const I104Point &p, std::int64_t now) {
        auto reject = [&]() {
            ++diag.rejected;
            queue(s, echo(a, 7, true));
        };
        const auto &c = mapping.catalog.at(p.commandRef);
        if (!port || s.subject.empty() || !cfg.groups.count(s.group) ||
            !cfg.groups.at(s.group).resources.count(c.resource)) {
            reject();
            return;
        }
        auto code = a.back();
        bool select = code & 128;
        unsigned qualifier = p.type == I104Type::Se ? code & 127 : (code >> 2) & 31;
        if (!c.qualifiers.count(qualifier) || (p.type == I104Type::Sc && (code & 2))) {
            reject();
            return;
        }
        auto eng = p.fromWire(p.type == I104Type::Se ? double(i104::readFloat(a, 9)) : double(code & 3));
        if (!eng) {
            reject();
            return;
        }
        unsigned dir = p.type == I104Type::Se ? (*eng < 0 ? 0 : (*eng == 0 ? 1 : 2)) : code & 3;
        if ((p.type == I104Type::Dc && dir != 1 && dir != 2) || !c.directions.count(dir)) {
            reject();
            return;
        }
        auto canonical = a;
        canonical.back() &= 127;
        auto key = Key{p.ca, p.ioa};
        if (select) {
            if ((port->deferred() && s.selections.count(key)) || now < 0 || now > INT64_MAX - c.commandDeadlineMs) {
                reject();
                return;
            }
            CcuIntent i{
                s.subject, s.id, "IEC104", {c.resource, *eng, qualifier}, {}, now + c.commandDeadlineMs};
            auto id = port->select(mapping, i, c.selectTtlMs);
            if (!id) {
                reject();
                return;
            }
            s.selections[key] = {id, std::move(i), std::move(canonical), port->deferred()};
            if (!port->deferred()) queue(s, echo(a, 7));
            return;
        }
        auto it = s.selections.find(key);
        if (it == s.selections.end()) {
            for (const auto &out : s.pending)
                if (out.second.act == a) {
                    // Only repeat admission for this pending transaction, never redispatch a value.
                    if (!port->deferred() && port->outcome(out.first) == I104Outcome::Pending)
                        queue(s, echo(a, 7));
                    return;
                }
            reject();
            return;
        }
        if (it->second.awaiting || it->second.canonical != canonical || s.pending.size() >= cfg.queueLimit) {
            reject();
            return;
        }
        auto tx = port->execute(it->second.id, mapping, it->second.intent);
        if (!tx) {
            if (port->deferred()) { port->cancel(it->second.id); s.selections.erase(it); }
            reject();
            return;
        }
        // Deferred ports correlate by local ticket; only the worker receives the durable ledger ID.
        s.selections.erase(it);
        if (!port->deferred()) {
            queue(s, echo(a, 7));
            ++diag.acceptedTransactions;
        }
        s.pending.emplace(tx, Session::Pending{a, false});
    }
    void asdu(Session &s, const Bytes &a, std::int64_t now) {
        if (a.size() < 6) {
            s.close = true;
            return;
        }
        auto t = I104Type(a[0]);
        auto ca = unsigned(a[4] | a[5] << 8);
        auto fail = [&](unsigned cot) {
            ++diag.rejected;
            queue(s, echo(a, cot, true));
        };
        if (t != I104Type::Gi && t != I104Type::Clock && t != I104Type::Sc && t != I104Type::Dc &&
            t != I104Type::Se) {
            fail(44);
            return;
        }
        if (a[2] != 6) {
            fail(45);
            return;
        }
        if (!mapping.commonAddresses.count(ca)) {
            fail(46);
            return;
        }
        if (a[1] != 1 ||
            a.size() != (t == I104Type::Clock ? 16U
                         : t == I104Type::Se  ? 14U
                                              : 10U) ||
            !s.oas.count(a[3])) {
            fail(7);
            return;
        }
        auto ioa = unsigned(a[6] | a[7] << 8 | a[8] << 16);
        if (t == I104Type::Clock || t == I104Type::Gi) {
            if (ioa) {
                fail(47);
                return;
            }
            if (t == I104Type::Clock) {
                ++diag.clockRequests;
                auto ts = i104::clockTimestamp(a, cfg.utcOffsetMinutes);
                diag.lastClockOffsetMs =
                    ts ? std::optional<std::int64_t>(*ts - stationWallMs()) : std::nullopt;
                fail(7);
                return;
            }
            if (a[9] != 20) {
                fail(7);
                return;
            }
            gi(s, a, ca, now);
            return;
        }
        auto it = mapping.points.find({true, ca, ioa});
        if (it == mapping.points.end()) {
            fail(47);
            return;
        }
        if (it->second.type != t) {
            fail(7);
            return;
        }
        command(s, a, it->second, now);
    }
    void frame(Session &s, const Bytes &f, std::int64_t now) {
        if (!IecCodec::isIec104Frame(f)) {
            s.close = true;
            return;
        }
        s.activity = now;
        if ((f[2] & 3) == 3) {
            if (f.size() != 6 || f[3] || f[4] || f[5]) {
                s.close = true;
                return;
            }
            unsigned con = 0;
            switch (f[2]) {
            case 7:
                if (!s.active) {
                    for (auto &it : clients) {
                        auto &old = *it.second;
                        if (!s.group.empty() && &old != &s && old.active && old.group == s.group) {
                            reset(old);
                            old.close = true;
                        }
                    }
                    s.active = s.everStarted = true;
                }
                con = 11;
                break;
            case 19:
                reset(s);
                con = 35;
                break;
            case 67:
                con = 131;
                break;
            case 131:
                if (!s.testAt) {
                    s.close = true;
                    return;
                }
                s.testAt.reset();
                return;
            default:
                s.close = true;
                return;
            }
            raw(s, {104, 4, std::uint8_t(con), 0, 0, 0});
            return;
        }
        if ((f[4] & 1) || !ack(s, IecCodec::iec104ReceiveSequence(f))) {
            s.close = true;
            return;
        }
        if (f[2] & 1) {
            if (f.size() != 6 || f[2] != 1 || f[3])
                s.close = true;
            return;
        }
        if (!s.active || IecCodec::iec104SendSequence(f) != s.vr || f.size() < 12) {
            s.close = true;
            return;
        }
        s.vr = (s.vr + 1) & 32767;
        if (!s.received++)
            s.t2Since = now;
        asdu(s, Bytes(f.begin() + 6, f.end()), now);
        if (s.received >= cfg.w)
            sAck(s);
    }
    void drain(Session &s, std::int64_t now) {
        // Never assemble a second I-frame behind a stalled one. The remaining queue retains W.
        for (unsigned count = 0; !s.close && count <= cfg.k; ++count) {
            if (!s.out.empty() && !s.flush(cfg, mapping.generation, mono()))
                return;
            if (!s.active || s.unacked.size() >= cfg.k || count == cfg.k)
                return;
            i104::Outbound item;
            if (!s.ordered.empty()) {
                item = std::move(s.ordered.front());
                s.ordered.pop_front();
                if (s.giRemaining)
                    --s.giRemaining;
            } else if (!s.urgent.empty()) {
                item = std::move(s.urgent.front());
                s.urgent.pop_front();
            } else if (!s.analog.empty()) {
                auto it = s.analog.begin();
                item = std::move(it->second);
                s.analog.erase(it);
            } else
                break;
            auto data = std::get_if<i104::QueuedData>(&item);
            Bytes b;
            if (data) {
                s.sending = std::move(*data);
                s.generation = mapping.generation;
                // flush() appends the exact ASDU immediately before the first send.
            } else
                b = std::move(std::get<Bytes>(item));
            Bytes h = {104,
                       std::uint8_t(b.size() + 4),
                       std::uint8_t(s.vs << 1),
                       std::uint8_t(s.vs >> 7),
                       std::uint8_t(s.vr << 1),
                       std::uint8_t(s.vr >> 7)};
            h.insert(h.end(), b.begin(), b.end());
            raw(s, h);
            s.received = 0;
            s.vs = (s.vs + 1) & 32767;
            s.unacked.push_back(now);
        }
    }
    void pumpEvents(Session &s) {
        if (history.empty() || s.subscribed.empty())
            return;
        CcuId cursor = eventSequence;
        for (const auto &it : s.subscribed)
            cursor = std::min(cursor, it.second.eventCursor);
        if (cursor == eventSequence)
            return;
        if (cursor + 1 < history.front().cursor) {
            ++diag.gaps;
            s.close = true;
            return;
        }
        // Walk the event cursor, not the CA map: different subscribed CAs can interleave in one millisecond.
        for (size_t i = size_t(cursor + 1 - history.front().cursor); i < history.size(); ++i) {
            const auto &ev = history[i];
            auto sub = s.subscribed.find(ev.point.first);
            if (sub != s.subscribed.end() && ev.cursor > sub->second.eventCursor) {
                auto &p = mapping.points.at({false, ev.point.first, ev.point.second});
                queue(s, i104::QueuedData{&p, sub->second.oa, 3, ev.observation}, true);
                if (s.close)
                    return;
            }
        }
        for (auto &it : s.subscribed)
            it.second.eventCursor = eventSequence;
    }
    void service(Session &s, short events, std::int64_t now) {
        // A ready STARTDT, ACK or TESTFR confirmation cannot revive an expired session.
        if ((!s.everStarted && now - s.opened >= cfg.t0) ||
            (!s.unacked.empty() && now - s.unacked.front() >= cfg.t1) ||
            (s.testAt && now - *s.testAt >= cfg.t1)) {
            s.close = true;
            return;
        }
        if (events & (POLLHUP | POLLERR | POLLNVAL)) {
            s.close = true;
            return;
        }
        if (events & POLLIN) {
            std::uint8_t buf[2048];
            auto n = recv(s.socket.fd, buf, sizeof(buf), 0);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                s.close = true;
                return;
            }
            if (n > 0)
                s.input.insert(s.input.end(), buf, buf + n);
            while (!s.close && s.input.size() >= 2) {
                size_t len = s.input[1] + 2;
                if (s.input.front() != 104 || len < 6 || len > 255) {
                    s.close = true;
                    return;
                }
                if (s.input.size() < len)
                    break;
                Bytes f(s.input.begin(), s.input.begin() + len);
                s.input.erase(s.input.begin(), s.input.begin() + len);
                frame(s, f, now);
            }
        }
        if (s.close)
            return;
        if (s.received && now - s.t2Since >= cfg.t2)
            sAck(s);
        if (!s.testAt && now - s.activity >= cfg.t3) {
            raw(s, IecCodec::buildIec104TestFrAct());
            s.testAt = now;
        }
        if (port)
            s.complete(*port, diag, now, [&](const Bytes &a, unsigned cause, bool negative) {
                queue(s, echo(a, cause, negative));
            });
        if (s.resyncNeeded && s.out.empty() && s.unacked.empty() && s.analog.empty() && s.urgent.empty() &&
            s.ordered.empty()) {
            s.close = true;
            return;
        }
        pumpEvents(s);
        drain(s, now);
        // Recompare after transmission (including ACTTERM and partial-frame completion). A W
        // snapshot may have become NT while the identical W+ sample is already good again.
        if (!s.close) {
            auto at = mono();
            for (auto &it : latest) {
                auto &p = mapping.points.at({false, it.first.first, it.first.second});
                value(s, p, it.second, at, true);
            }
            if (s.out.empty() && (!s.urgent.empty() || !s.analog.empty()))
                drain(s, at);
        }
    }
    void tick(int wait) {
        std::vector<pollfd> f{{listener.fd, POLLIN, 0}, {proxy.fd.n, POLLIN, 0}};
        for (auto &it : clients) {
            auto &s = *it.second;
            f.push_back({it.first, short(POLLIN | (s.outPos < s.out.size() ? POLLOUT : 0)), 0});
        }
        int rc = poll(f.data(), f.size(), std::clamp(wait, 0, 10));
        if (rc < 0 && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "104 poll");
        auto now = mono();
        if (f[0].revents & POLLIN)
            acceptOne(now);
        if (f[1].revents & POLLIN)
            acceptOne(now, true);
        for (size_t i = 2; i < f.size(); ++i) {
            auto &s = *clients.at(f[i].fd);
            if (!s.close)
                service(s, f[i].revents, mono());
        }
        for (auto it = clients.begin(); it != clients.end();) {
            if (it->second->close) {
                reset(*it->second);
                it = clients.erase(it);
            } else
                ++it;
        }
    }
    void gap() {
        ++diag.gaps;
        latest.clear();
        history.clear();
        for (auto &c : clients)
            c.second->close = true;
    }
    void quarantine(const std::shared_ptr<CcuId> &fence, CcuId epoch) {
        if (*fence >= epoch)
            return;
        *fence = epoch; // All queued observations see the cut, even an older W no longer in latest.
        auto now = mono();
        for (const auto &it : latest) {
            if (it.second->quarantinedThrough != fence || it.second->sample.record().sourceEpoch > epoch)
                continue;
            const auto &p = mapping.points.at({false, it.first.first, it.first.second});
            for (auto &c : clients)
                value(*c.second, p, it.second, now, true); // Quality transitions bypass deadband.
        }
    }
    void consume(StationAtomicSampleRing &ring, bool events, const std::optional<ClockUsagePermit> &permit) {
        for (unsigned n = 0; n < 256; ++n) {
            CommittedStationSample sample;
            auto rc = ring.consume(sample);
            if (rc == StationRingResult::Empty)
                return;
            if (rc != StationRingResult::Ok) {
                auto g = ring.generation();
                if (!badRings.count(&ring) || badRings[&ring] != g) {
                    badRings[&ring] = g;
                    gap();
                }
                return;
            }
            badRings.erase(&ring);
            auto &r = sample.record();
            if (r.mappingEpoch != mapping.generation || !sample.current()) {
                gap();
                return;
            }
            Source source = {r.sourceId.authenticatedNode, r.sourceId.logicalDevice};
            auto &fence = quarantines[source];
            if (!fence)
                fence = std::make_shared<CcuId>(0);
            std::string key = (events ? "E:" : "S:") + std::to_string(source.first.size()) + ":" +
                              source.first + source.second;
            bool first = dedup.next(mapping.generation).commitSample(mapping.generation, key, r.sourceEpoch,
                                                                     r.sampleSeq);
            using i104::Admission;
            auto verdict = windows[{events, source}].observe(r, events, first);
            if (verdict == Admission::Duplicate) {
                ++diag.sampleDuplicates;
                continue;
            }
            if (verdict == Admission::Conflict || verdict == Admission::Unproven) {
                ++diag.gaps;
                if (verdict == Admission::Conflict)
                    ++diag.sampleConflicts;
                else
                    ++diag.unprovenReplays;
                quarantine(fence, r.sourceEpoch);
                continue;
            }
            if (verdict == Admission::Discontinuity)
                gap();
            ++water;
            auto it = routes.find({events, source.second, r.pointCode});
            if (it == routes.end())
                continue;
            auto observation = std::make_shared<const i104::Observation>(i104::Observation{sample, permit, fence});
            auto now = mono();
            for (auto *p : it->second) {
                if (events) {
                    if (history.size() == cfg.queueLimit)
                        history.pop_front();
                    history.push_back({++eventSequence, {p->ca, p->ioa}, observation});
                } else {
                    latest[{p->ca, p->ioa}] = observation;
                    for (auto &c : clients) {
                        auto &s = *c.second;
                        auto sub = s.subscribed.find(p->ca);
                        if (sub != s.subscribed.end() && water > sub->second.water)
                            value(s, *p, observation, now);
                    }
                }
            }
        }
    }
};
StationIec104Server::StationIec104Server(I104Mapping m, I104Listener c, I104PeerProof p, I104IntentPort *port,
                                         std::function<std::int64_t()> mono)
    : impl_(std::make_unique<Impl>(std::move(m), std::move(c), std::move(p), port, std::move(mono))) {}
StationIec104Server::~StationIec104Server() = default;
unsigned StationIec104Server::listenPort() const { return impl_->boundPort; }
void StationIec104Server::pollOnce(int ms) { impl_->tick(ms); }
void StationIec104Server::consume(StationAtomicSampleRing &r, bool e,
                                  const std::optional<ClockUsagePermit> &permit) {
    impl_->consume(r, e, permit);
}
void StationIec104Server::reload(const std::string &json) {
    auto next = I104Mapping::compile(json);
    auto &s = *impl_;
    need(next.generation > s.mapping.generation, "mapping generation must advance");
    for (auto &it : s.clients)
        s.reset(*it.second);
    s.clients.clear();
    s.latest.clear();
    s.history.clear();
    s.windows.clear();
    s.quarantines.clear();
    s.mapping = std::move(next);
    s.reindex();
}
void StationIec104Server::revokeGroup(const std::string &g) {
    auto &s = *impl_;
    for (auto &it : s.clients)
        if (it.second->group == g) {
            s.reset(*it.second);
            it.second->close = true;
        }
    s.cfg.groups.erase(g);
}
void StationIec104Server::authorizeGroup(const std::string &g, I104Group approved) {
    auto &s = *impl_;
    auto next = s.cfg.groups;
    need(next.emplace(g, std::move(approved)).second, "revoke writer first");
    bindings(next);
    s.cfg.groups.swap(next);
}
const I104Diagnostics &StationIec104Server::diagnostics() const { return impl_->diag; }
} // namespace edge_gateway
