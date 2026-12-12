#include "edge_gateway/station_iec104_server.hpp"
#include "station_iec104_fixture.hpp"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
using namespace edge_gateway;
namespace {
using Bytes = std::vector<std::uint8_t>;
struct Temp {
    std::string path;
    Temp() {
        auto root = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        path = std::string(root ? root : "/var/tmp") + "/i104-XXXXXX";
        REQUIRE(mkdtemp(path.data()));
    }
    ~Temp() {
        std::error_code e;
        std::filesystem::remove_all(path, e);
    }
    std::string ledger(std::string name) {
        auto p = path + "/" + name;
        int f = open(p.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        REQUIRE(f >= 0);
        close(f);
        return p;
    }
};
struct Adapter : IPhysicalWriteAdapter {
    unsigned calls = 0;
    PhysicalAttempt last{};
    bool controlledCancellation() const override { return true; }
    bool hiddenQueueOrRetry() const override { return false; }
    void dispatch(const PhysicalAttempt &p) override {
        last = p;
        ++calls;
    }
    CcuDrainReport cancelUndeliveredAndJoin() override { return {true, {}, {}, {}}; }
    bool verifyTerminalAndDrain(const PhysicalAttempt &p, const ReconciliationEvidence &e) override {
        return e.txId == last.txId && p.txId == last.txId &&
               ((e.kind == EvidenceKind::MatchedTerminalReceipt && e.proof == "fixture-terminal") ||
                (e.kind == EvidenceKind::CertifiedTerminalReadback && e.proof == "fixture-certified"));
    }
    bool verifyClosedLoop(CcuId, bool, const std::string &proof) override {
        return proof == "fixture-stable";
    }
};
struct Peer { // Test harness has no target option, only this process's ephemeral INADDR_LOOPBACK listener.
    StationIec104Server &server;
    int fd;
    unsigned ns = 0, nr = 0;
    Bytes received;
    explicit Peer(StationIec104Server &s) : server(s), fd(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        REQUIRE(fd >= 0);
        int one = 1;
        REQUIRE(!setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(s.listenPort());
        REQUIRE(!connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)));
        server.pollOnce();
    }
    ~Peer() { close(fd); }
    void write(const Bytes &b) { REQUIRE(send(fd, b.data(), b.size(), MSG_NOSIGNAL) == ssize_t(b.size())); }
    void ack() { write({104, 4, 1, 0, std::uint8_t(nr << 1), std::uint8_t(nr >> 7)}); }
    void sendAsdu(const Bytes &a, bool withAck = true) {
        unsigned rx = withAck ? nr : 0;
        Bytes h = {104,
                   std::uint8_t(a.size() + 4),
                   std::uint8_t(ns << 1),
                   std::uint8_t(ns >> 7),
                   std::uint8_t(rx << 1),
                   std::uint8_t(rx >> 7)};
        ns = (ns + 1) & 32767;
        h.insert(h.end(), a.begin(), a.end());
        write(h);
    }
    Bytes next(int loops = 500) {
        while (loops--) {
            server.pollOnce(1);
            std::uint8_t buf[1024];
            auto n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0)
                received.insert(received.end(), buf, buf + n);
            if (received.size() >= 2 && received.size() >= size_t(received[1]) + 2) {
                Bytes f(received.begin(), received.begin() + received[1] + 2);
                received.erase(received.begin(), received.begin() + f.size());
                REQUIRE(f[0] == 104);
                return f;
            }
            if (n == 0)
                return {};
        }
        return {};
    }
    void u(unsigned act, unsigned con) {
        write({104, 4, std::uint8_t(act), 0, 0, 0});
        REQUIRE(next() == Bytes({104, 4, std::uint8_t(con), 0, 0, 0}));
    }
    Bytes asdu(bool doAck = true) {
        for (int i = 0; i < 8; ++i) {
            auto f = next();
            REQUIRE(f.size() >= 6);
            if (f[2] & 1) {
                REQUIRE(f[2] == 1);
                continue;
            }
            REQUIRE(((f[2] | f[3] << 8) >> 1) == int(nr));
            nr = (nr + 1) & 32767;
            if (doAck)
                ack();
            return Bytes(f.begin() + 6, f.end());
        }
        throw std::runtime_error("missing I-frame");
    }
    void quiet() {
        for (unsigned i = 0; i < 4; ++i) {
            auto f = next(12);
            if (f.empty())
                return;
            REQUIRE(f[2] == 1);
        }
        throw std::runtime_error("unexpected frames");
    }
    void reply(const Bytes &a, unsigned cot) {
        sendAsdu(a);
        auto want = a;
        want.at(2) = cot;
        REQUIRE(asdu() == want);
    }
};
Bytes request(unsigned type, unsigned ioa, Bytes body) {
    Bytes a = {std::uint8_t(type), 1, 6, 0, 1, 0, std::uint8_t(ioa), 0, 0};
    a.insert(a.end(), body.begin(), body.end());
    return a;
}
Bytes setpoint(float f, bool select) {
    std::uint32_t bits;
    std::memcpy(&bits, &f, 4);
    return request(50, 22,
                   {std::uint8_t(bits), std::uint8_t(bits >> 8), std::uint8_t(bits >> 16),
                    std::uint8_t(bits >> 24), std::uint8_t(select ? 128 : 0)});
}
constexpr std::int64_t stamp = 1704164645678;
struct Feed {
    StationSourceId id{"node", "device"};
    StationAtomicSampleRing ring;
    CcuId epoch, seq = 0;
    Feed(Temp &d, const char *name) : ring(16, id, d.ledger(name)), epoch(ring.beginSnapshot(1, 1)) {}
    std::int64_t receiptMono = 1000, transitMs = 10;
    CcuId mapping = 1, clockEpoch = 1;
    void restart(CcuId newMapping, CcuId newClock) {
        mapping = newMapping;
        clockEpoch = newClock;
        epoch = ring.beginSnapshot(mapping, clockEpoch);
        seq = 0;
    }
    void publish(const char *code, double value, unsigned bits = 7, bool hasTime = true) {
        StationAtomicSampleRecord r{};
        r.sourceId = id;
        std::strcpy(r.pointCode, code);
        r.mappingEpoch = mapping;
        r.clockEpoch = clockEpoch;
        r.authorityId = 1;
        r.sourceEpoch = epoch;
        r.sampleSeq = ++seq;
        r.value = value;
        r.deviceTsMs = hasTime ? stamp : 0;
        r.receivedWallMs = stamp + transitMs;
        r.receivedMonotonicMs = receiptMono;
        r.maxAgeMs = 800;
        r.errorBoundUs = 0;
        r.quality = 1;
        r.hasDeviceTs = hasTime;
        r.timeQuality = bits;
        REQUIRE(ring.publish(r) == StationRingResult::Ok);
    }
};
void apci() {
    std::int64_t now = 1000;
    I104Listener cfg;
    cfg.bindAddress = "127.0.0.1";
    cfg.interfaceName = "lo";
    cfg.readPeers["127.0.0.1"] = {0};
    cfg.k = 2;
    cfg.w = 2;
    cfg.t0 = 50;
    cfg.t1 = 30;
    cfg.t2 = 10;
    cfg.t3 = 80;
    cfg.queueLimit = 4;
    StationIec104Server srv(I104Mapping::compile(test104::mapping()), cfg, {}, nullptr, [&] { return now; });
    auto closed = [&](Peer &peer) {
        srv.pollOnce();
        std::uint8_t ch;
        REQUIRE(recv(peer.fd, &ch, 1, MSG_DONTWAIT) == 0);
    };
    Peer idle(srv);
    now += 50;
    closed(idle);
    Peer test(srv);
    test.u(7, 11);
    now += 80;
    REQUIRE(test.next() == Bytes({104, 4, 67, 0, 0, 0}));
    test.write({104, 4, 131, 0, 0, 0});
    srv.pollOnce(2);
    now += 80;
    REQUIRE(test.next() == Bytes({104, 4, 67, 0, 0, 0}));
    now += 30;
    closed(test);
    Peer wrong(srv);
    wrong.u(7, 11);
    wrong.write({104, 4, 1, 0, 2, 0});
    closed(wrong);
    Peer win(srv);
    win.u(7, 11);
    win.sendAsdu(request(100, 0, {20}));
    REQUIRE(win.asdu(false)[2] == 7);
    REQUIRE(win.asdu(false)[2] == 20);
    // At k=2 GI cannot emit any more I-frames. Outstanding inbound frames use delayed S at t2,
    // and the w threshold forces an immediate S even if the outgoing k window remains full.
    auto reject = request(100, 0, {21});
    win.sendAsdu(reject, false);
    srv.pollOnce();
    now += 10;
    REQUIRE(win.next() == Bytes({104, 4, 1, 0, 4, 0}));
    win.sendAsdu(reject, false);
    win.sendAsdu(reject, false);
    REQUIRE(win.next() == Bytes({104, 4, 1, 0, 8, 0}));
    now += 20;
    closed(win);
    // Both inputs are already readable on the first tick past the respective deadline.
    auto closedWithoutBytes = [&](Peer &peer) {
        srv.pollOnce(2);
        std::uint8_t ch;
        auto n = recv(peer.fd, &ch, 1, MSG_DONTWAIT);
        REQUIRE(peer.received.empty() && (n == 0 || (n < 0 && errno == ECONNRESET)));
    };
    Peer lateStart(srv);
    now += cfg.t0 + 1;
    lateStart.write({104, 4, 7, 0, 0, 0});
    closedWithoutBytes(lateStart);
    Peer lateAck(srv);
    lateAck.u(7, 11);
    lateAck.sendAsdu(request(100, 0, {20}));
    REQUIRE(lateAck.asdu(false)[2] == 7 && lateAck.asdu(false)[2] == 20);
    now += cfg.t1 + 1;
    lateAck.ack();
    closedWithoutBytes(lateAck);
    Peer corrupt(srv);
    corrupt.u(7, 11);
    corrupt.ns = 12;
    corrupt.sendAsdu(reject);
    closed(corrupt);
}
I104Listener oneFrameWindow() {
    I104Listener cfg;
    cfg.interfaceName = "lo";
    cfg.bindAddress = "127.0.0.1";
    cfg.readPeers[cfg.bindAddress] = {0};
    cfg.k = cfg.w = 1;
    return cfg;
}
void giTail(Peer &p) {
    for (int cot : {20, 20, 10})
        REQUIRE(p.asdu().at(2) == cot);
}
Bytes giPower(Peer &p) {
    p.sendAsdu(request(100, 0, {20}));
    REQUIRE(p.asdu().at(2) == 7);
    auto power = p.asdu();
    REQUIRE(power.size() == 14 && power[0] == 13 && power[2] == 20 && power[6] == 10);
    giTail(p);
    return power;
}
void qualityRecovery() {
    Temp d;
    Feed a(d, "a");
    std::int64_t now = 1000;
    StationIec104Server srv(I104Mapping::compile(test104::mapping()), oneFrameWindow(), {}, nullptr,
                            [&] { return now; });
    a.transitMs = 0;
    a.publish("S", 1);
    srv.consume(a.ring);
    Peer p(srv);
    p.u(7, 11);
    p.sendAsdu(request(100, 0, {20}));
    REQUIRE(p.asdu(false).at(2) == 7);
    auto invalid = test104::mapping(2);
    invalid.replace(invalid.find("\"ioa\":10"), 8, "\"ioa\":10.00000000000000001");
    bool refused = false;
    try {
        srv.reload(invalid);
    } catch (const std::invalid_argument &) {
        refused = true;
    }
    REQUIRE(refused); // old mapping, subscription and queued W must survive rejection
    a.receiptMono = now = 1700;
    a.publish("S", 1);
    srv.consume(a.ring);
    now = 1801;
    p.ack();
    REQUIRE(p.asdu().at(2) == 20);
    auto stale = p.asdu();
    REQUIRE(stale[6] == 11 && stale.back() == 65);
    REQUIRE(p.asdu().at(2) == 20 && p.asdu().at(2) == 10);
    auto good = p.asdu();
    REQUIRE(good[2] == 3 && good[6] == 11 && good.back() == 1);
    p.quiet();
}
void backpressure(int mode) {
    Temp d;
    Feed a(d, "a");
    std::int64_t now = 1000;
    auto cfg = oneFrameWindow();
    cfg.k = 5;
    bool blocked = false;
    cfg.sendBytes = [&](int fd, const std::uint8_t *b, size_t n) -> ssize_t {
        if (!blocked && n > 6 && b[6] == 13) {
            blocked = true;
            if (mode == 1)
                return send(fd, b, 8, MSG_NOSIGNAL);
            errno = EAGAIN;
            return -1;
        }
        return send(fd, b, n, MSG_NOSIGNAL);
    };
    StationIec104Server srv(I104Mapping::compile(test104::mapping()), cfg, {}, nullptr,
                            [&] { return now; });
    a.transitMs = 0;
    a.publish("P", 10);
    a.publish("S", 1);
    srv.consume(a.ring);
    Peer p(srv);
    p.u(7, 11);
    p.sendAsdu(request(100, 0, {20}));
    for (int n = 0; n < 30 && !blocked; ++n)
        srv.pollOnce(1);
    REQUIRE(blocked);
    if (mode == 3) {
        srv.reload(test104::mapping(2));
        REQUIRE(p.next().size() == 6); // S acknowledgement only before the original GI
        REQUIRE(p.next().at(6) == 100 && p.next().empty());
        return;
    }
    if (mode == 4)
        a.restart(1, 2);
    else
        now = mode == 2 ? 1800 : 1801;
    REQUIRE(p.asdu().at(2) == 7);
    auto power = p.asdu();
    REQUIRE(power[2] == 20 && power.back() == (mode == 1 ? 0 : 64));
    REQUIRE(p.asdu().back() == 65);
    REQUIRE(p.asdu().at(2) == 20 && p.asdu().at(2) == 10);
    if (mode == 1) {
        auto bad = p.asdu();
        REQUIRE(bad[2] == 3 && bad[6] == 10 && bad.back() == 64);
    }
}
void conflictingReplay(double replay, bool evicted, bool reload) {
    Temp d;
    Feed a(d, "a"), b(d, "b");
    StationIec104Server srv(I104Mapping::compile(test104::mapping()), oneFrameWindow(), {}, nullptr,
                            [] { return 1000; });
    for (int i = 0; i < (evicted ? 1030 : 1); ++i) {
        a.publish("P", 5);
        srv.consume(a.ring);
    }
    Peer subscriber(srv);
    subscriber.u(7, 11);
    REQUIRE(giPower(subscriber).back() == 0);
    b.publish("P", replay);
    srv.consume(b.ring);
    const auto &diag = srv.diagnostics();
    REQUIRE(diag.gaps == 1 && diag.sampleDuplicates == 0);
    REQUIRE(diag.sampleConflicts == unsigned(!evicted) && diag.unprovenReplays == unsigned(evicted));
    auto change = subscriber.asdu();
    REQUIRE(change.at(2) == 3 && (change.back() & 128)); // No new sample or GI needed to announce IV.
    REQUIRE(giPower(subscriber).back() & 128);
    a.publish("P", 5);
    srv.consume(a.ring);
    REQUIRE(giPower(subscriber).back() & 128); // Later same-epoch samples cannot heal a split brain.
    if (reload) {
        srv.reload(test104::mapping(2));
        Peer missing(srv);
        missing.u(7, 11);
        REQUIRE(giPower(missing).back() & 128); // New mapping alone supplies no good sample.
    }
    a.restart(reload ? 2 : 1, 1);
    a.publish("P", 5);
    srv.consume(a.ring);
    Peer recovered(srv);
    recovered.u(7, 11);
    REQUIRE(giPower(recovered).back() == 0);
}
enum class Held { Fresh, Age, RingRevoked, PermitRevoked, PermitExpired, Conflict };
void heldSnapshot(Held condition) {
    Temp d;
    Feed a(d, "a"), b(d, "b");
    std::int64_t now = 1000;
    auto mono = [&] { return now; };
    StationIec104Server srv(I104Mapping::compile(test104::mapping()), oneFrameWindow(), {}, nullptr, mono);
    StationPermitClient client(1, mono);
    std::optional<ClockUsagePermit> permit;
    if (condition == Held::PermitRevoked || condition == Held::PermitExpired) {
        permit = client.acquire(1, 0, [](const auto &q) { return StationPermitReply{q, 1000}; });
        REQUIRE(permit->clientUsable(1));
    }
    a.transitMs = 0; // Exactly Tpoint = 1000 + 800, not shortened by wall-clock transit.
    a.publish("P", 10);
    a.publish("S", 0);
    srv.consume(a.ring, false, permit);
    Peer p(srv);
    p.u(7, 11);
    p.sendAsdu(request(100, 0, {20}));
    REQUIRE(p.asdu(false).at(2) == 7);
    a.publish("P", 50);
    a.publish("S", 1); // Queued spontaneous discrete frame, behind GI, before invalidation.
    srv.consume(a.ring, false, permit);
    unsigned bit = 0;
    switch (condition) {
    case Held::Fresh:
        break;
    case Held::Age:
        now = 1801;
        bit = 64;
        break;
    case Held::RingRevoked:
        a.restart(1, 2);
        bit = 64;
        break;
    case Held::PermitRevoked:
        client.invalidate();
        bit = 64;
        break;
    case Held::PermitExpired:
        now = permit->deadline();
        REQUIRE(now < 1800); // Distinguish permit expiry from sample ageing.
        bit = 64;
        break;
    case Held::Conflict:
        b.publish("P", 99);
        srv.consume(b.ring);
        bit = 128;
        break;
    }
    p.ack();
    auto power = p.asdu();
    // W's P=10 => wire float 21, never P=50 => 101 at the newer W.
    REQUIRE(power == Bytes({13, 1, 20, 0, 1, 0, 10, 0, 0, 0, 0, 168, 65, std::uint8_t(bit)}));
    auto single = p.asdu();
    REQUIRE(single.at(2) == 20 && single.back() == bit); // W's S=0
    REQUIRE(p.asdu().at(2) == 20 && p.asdu().at(2) == 10);
    auto after = p.asdu();
    REQUIRE(after.at(0) == 1 && after.at(2) == 3 && after.back() == (1 | bit)); // W+ change only after TERM
    after = p.asdu();
    REQUIRE(after.at(0) == 13 && after.at(2) == 3 && after.back() == bit);
    REQUIRE(Bytes(after.begin() + 9, after.begin() + 13) == Bytes({0, 0, 202, 66})); // W+ P=50
}
void streamGap() {
    Temp d;
    Feed event(d, "event"), regular(d, "sample");
    I104Listener cfg;
    cfg.interfaceName = "lo";
    cfg.bindAddress = "127.0.0.1";
    cfg.readPeers["127.0.0.1"] = {0};
    cfg.queueLimit = 4;
    std::int64_t now = 1000;
    auto json = test104::mapping();
    const std::string dp = R"("ca":1,"ioa":14)";
    json.replace(json.find(dp), dp.size(), R"("ca":2,"ioa":14)");
    StationIec104Server srv(I104Mapping::compile(json), cfg, {}, nullptr, [&] { return now; });
    Peer subscriber(srv);
    subscriber.u(7, 11);
    auto interrogate = [&](Peer &p) {
        p.sendAsdu(request(100, 0, {20}));
        for (int cot : {7, 20, 20, 20, 10})
            REQUIRE(p.asdu()[2] == cot);
    };
    interrogate(subscriber);
    regular.publish("P", 2);
    srv.consume(regular.ring);
    REQUIRE(subscriber.asdu().back() == 0);
    now += 801;
    REQUIRE(subscriber.asdu().back() == 64);
    for (int i = 0; i < 6; ++i) {
        event.publish("S", i % 2);
    }
    srv.consume(event.ring, true);
    srv.pollOnce();
    REQUIRE(srv.diagnostics().gaps > 0);
    REQUIRE(subscriber.next(3).empty());
    Peer replacement(srv);
    replacement.u(7, 11);
    event.publish("S", 1);
    srv.consume(event.ring, true);
    replacement.quiet();
    interrogate(replacement);
    replacement.quiet();
    event.publish("S", 0);
    srv.consume(event.ring, true);
    REQUIRE(replacement.asdu()[0] == 30);
    auto secondCa = request(100, 0, {20});
    secondCa[4] = 2;
    replacement.sendAsdu(secondCa);
    REQUIRE(replacement.asdu()[2] == 7 && replacement.asdu()[2] == 10);
    event.publish("D", 2);
    event.publish("S", 1);
    srv.consume(event.ring, true);
    REQUIRE(replacement.asdu()[0] == 31 && replacement.asdu()[0] == 30); // reverse CA order, same ms
    regular.publish("P", 7);
    regular.publish("P", 11);
    srv.consume(regular.ring);
    REQUIRE(srv.diagnostics().coalesced == 1);
    REQUIRE(replacement.asdu() == Bytes({13, 1, 3, 0, 1, 0, 10, 0, 0, 0, 0, 184, 65, 64}));
    REQUIRE(replacement.next().empty()); // last coalesced value followed by disconnect for a new GI
}
void run() {
    Temp temp;
    auto m = I104Mapping::compile(test104::mapping());
    PhysicalResourceKey resource{"station", "pcs", ControlDimension::ActivePower};
    auto adapter = std::make_shared<Adapter>();
    std::int64_t now = 1000;
    auto clock = [&] { return now; };
    CcuAuthority auth{1, 1, m.generation, 1, "ccu", "fixture-lease", m.digest, 99000};
    StationPermitClient permit(1, clock);
    CcuPermit p;
    p.exclusiveLease = auth;
    p.fencingEffective = p.protectionAllows = p.safety.network.allowNewCommands =
        p.safety.ups.allowNewDispatch = true;
    p.safety.network.dataStale = false;
    p.safetyUntilMonoMs = 99000;
    p.clock = permit.acquire(1, 0, [](auto &q) { return StationPermitReply{q, 1000}; });
    ConflictGraph graph(1, m.digest);
    graph.add(resource);
    CcuChecks checks{clock, [&](const auto &) { return p; },
                     [&](const auto &, const auto &i) {
                         return i.subjectId == "dispatch" && i.command.resource.stationId == "station";
                     }};
    StationCcuEgressGate gate(temp.path, "station", graph, checks, makeMemoryCcuAnchorForTesting(), true);
    REQUIRE(gate.healthy() && gate.registerAdapter(adapter) && gate.open(auth));
    auto port = makeI104GatePort(gate, [&] { return auth; });
    I104Listener config;
    config.bindAddress = "127.0.0.1";
    config.interfaceName = "lo";
    config.readPeers["127.0.0.1"] = {0};
    config.k = 3;
    config.w = 2;
    config.queueLimit = 8;
    config.t2 = 500;
    config.t1 = 1000;
    config.t3 = 2000;
    config.t0 = 500;
    config.groups["A"] = {{"vertical-1", "vertical-2"}, "dispatch", {0}, {resource}};
    std::string attested;
    StationIec104Server srv(m, config, [&](int) { return std::exchange(attested, {}); }, port.get(), clock);
    Feed sam(temp, "samples"), lanB(temp, "duplicates"), ev(temp, "events");
    sam.publish("P", 5);
    srv.consume(sam.ring);
    lanB.receiptMono += 3;
    lanB.transitMs += 2;
    lanB.publish("P", 5);
    srv.consume(lanB.ring);
    REQUIRE(srv.diagnostics().sampleDuplicates == 1 && srv.diagnostics().gaps == 0);
    Peer ro(srv);
    ro.u(7, 11);
    auto gi = request(100, 0, {20});
    auto sc = request(45, 20, {1}), sel = request(45, 20, {129});
    ro.reply(sel, 71);
    REQUIRE(adapter->calls == 0);
    ro.sendAsdu(gi); // no receive or ACK from this master hereafter
    attested = "vertical-1";
    Peer a(srv);
    a.u(7, 11);
    a.u(67, 131);
    a.sendAsdu(gi);
    REQUIRE(a.asdu()[2] == 7);
    // Publish AFTER ACTCON and before the fast master releases the k window: GI must keep its old W.
    sam.publish("P", 9);
    srv.consume(sam.ring);
    auto me = a.asdu();
    REQUIRE(me == Bytes({13, 1, 20, 0, 1, 0, 10, 0, 0, 0, 0, 48, 65, 0}));
    REQUIRE(a.asdu()[2] == 20);
    REQUIRE(a.asdu()[2] == 20);
    REQUIRE(a.asdu()[2] == 10);
    REQUIRE(a.asdu() == Bytes({13, 1, 3, 0, 1, 0, 10, 0, 0, 0, 0, 152, 65, 0}));
    sam.publish("P", 9.2);
    srv.consume(sam.ring);
    a.quiet();
    sam.publish("P", 5.2, 0);
    srv.consume(sam.ring);
    auto bad = a.asdu();
    REQUIRE(bad[2] == 3 && bad.back() == 0xc0);
    sam.publish("P", 5.2);
    srv.consume(sam.ring);
    REQUIRE(a.asdu().back() == 0);
    for (auto kind : {"S", "D"}) {
        ev.publish(kind, 1);
        ev.publish(kind, 0, ValueValid | TimeInvalid);
        srv.consume(ev.ring, true);
        auto good = a.asdu(), invalid = a.asdu();
        REQUIRE(good.size() == 17 && good[0] == (kind[0] == 'S' ? 30 : 31) && good[9] == 1 &&
                Bytes(good.begin() + 10, good.end()) == Bytes({46, 22, 4, 3, 66, 1, 24}));
        REQUIRE(invalid[9] == 64 && invalid[12] == 132 && invalid[10] == 46);
    }
    ev.publish("S", 1, ValueValid | TimeInvalid, false);
    srv.consume(ev.ring, true);
    auto noTime = a.asdu();
    REQUIRE(Bytes(noTime.begin() + 10, noTime.end()) == Bytes({0, 0, 128, 0, 0, 0, 0}));
    auto x = gi;
    x[0] = 201;
    a.reply(x, 108);
    x = gi;
    x[2] = 5;
    a.reply(x, 109);
    x = gi;
    x[4] = 2;
    a.reply(x, 110);
    x = gi;
    x[6] = 1;
    a.reply(x, 111);
    x = gi;
    x[9] = 21;
    a.reply(x, 71);
    x = gi;
    x[3] = 9;
    a.reply(x, 71);
    a.reply(request(103, 0, {46, 22, 4, 3, 66, 1, 24}), 71);
    REQUIRE(srv.diagnostics().clockRequests == 1 && srv.diagnostics().lastClockOffsetMs);
    for (auto f : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                   -std::numeric_limits<float>::infinity(), 500.f}) {
        a.reply(setpoint(f, true), 71);
        a.reply(setpoint(f, false), 71);
    }
    for (unsigned d : {0, 3})
        a.reply(request(46, 21, {std::uint8_t(128 + d)}), 71);
    a.reply(request(46, 21, {138}), 71);
    REQUIRE(adapter->calls == 0);
    a.reply(sel, 7);
    a.reply(request(45, 20, {0}), 71);
    a.reply(request(45, 20, {5}), 71);
    now += 51;
    a.reply(sc, 71);
    REQUIRE(adapter->calls == 0);
    a.reply(sel, 7);
    a.u(19, 35);
    attested = "vertical-2";
    Peer b(srv);
    b.u(7, 11);
    b.reply(sc, 71);
    b.reply(sel, 7);
    attested = "vertical-1";
    Peer c(srv);
    c.u(7, 11);
    c.reply(sc, 71);
    REQUIRE(adapter->calls == 0);
    c.reply(sel, 7);
    try {
        srv.reload("{}");
        throw std::logic_error("accepted invalid reload");
    } catch (const std::invalid_argument &) {
    }
    c.reply(sc, 7);
    auto tx = adapter->last.txId;
    REQUIRE(tx && adapter->calls == 1 && gate.query(tx)->state == "MaybeSent");
    c.quiet();
    c.reply(request(46, 21, {130}), 71);
    REQUIRE(gate.markUnknown(tx, "fixture-timeout"));
    c.quiet();
    c.sendAsdu(sc);
    c.quiet(); // Unknown may not trigger another application confirmation or handoff.
    c.reply(sel, 71);
    c.reply(setpoint(-9, true), 71);
    REQUIRE(srv.diagnostics().unknownTransactions == 1);
    REQUIRE(adapter->calls == 1);
    ReconciliationEvidence e{
        EvidenceKind::MatchedTerminalReceipt, tx, 2, TerminalResult::Executed, {}, "fixture-terminal"};
    REQUIRE(!gate.reconcile(tx, e));
    c.quiet();
    e.attemptNo = 1;
    REQUIRE(gate.reconcile(tx, e));
    auto done = c.asdu();
    REQUIRE(done == Bytes({45, 1, 10, 0, 1, 0, 20, 0, 0, 1}));
    c.quiet();
    REQUIRE(gate.finish(tx, false, "fixture-stable"));
    c.reply(setpoint(-9, true), 7);
    c.reply(setpoint(-9, false), 7);
    REQUIRE(adapter->calls == 2 && adapter->last.command.target == 5);
    tx = adapter->last.txId;
    e.txId = tx;
    REQUIRE(gate.reconcile(tx, e));
    REQUIRE(gate.finish(tx, false, "fixture-stable")); // Closing the loop before the next poll preserves proof.
    REQUIRE(c.asdu()[2] == 10);
    c.reply(request(46, 21, {130}), 7);
    c.reply(request(46, 21, {2}), 7);
    REQUIRE(adapter->calls == 3 && adapter->last.command.target == 2);
    tx = adapter->last.txId;
    e.txId = tx;
    REQUIRE(gate.reconcile(tx, e));
    REQUIRE(c.asdu()[2] == 10);
    REQUIRE(gate.finish(tx, false, "fixture-stable"));
    // Same authenticated transaction arrives twice from the adapter's two paths. No second handoff.
    CcuIntent duplex{"dispatch", "dual-session", "IEC104", {resource, 1, 0}, {}, now + 120};
    auto selection = port->select(m, duplex, 50);
    REQUIRE(selection);
    auto dualTx = port->execute(selection, m, duplex);
    REQUIRE(dualTx && port->execute(selection, m, duplex) == dualTx && adapter->calls == 4);
    e.txId = dualTx;
    e.kind = EvidenceKind::CertifiedTerminalReadback;
    e.proof = "fixture-certified";
    REQUIRE(gate.reconcile(dualTx, e));
    REQUIRE(port->outcome(dualTx) != I104Outcome::Executed);
    REQUIRE(gate.finish(dualTx, false, "fixture-stable"));
    REQUIRE(port->outcome(dualTx) != I104Outcome::Executed); // PCC cannot replace the matched receipt.
    c.reply(sel, 7);
    srv.revokeGroup("A");
    srv.authorizeGroup("A", config.groups.at("A"));
    attested = "vertical-1";
    Peer change(srv);
    change.u(7, 11);
    change.reply(sc, 71);
    change.reply(sel, 7);
    srv.reload(test104::mapping(2));
    attested = "vertical-2";
    Peer after(srv);
    after.u(7, 11);
    after.reply(sc, 71);
    after.reply(sel, 71);
    REQUIRE(adapter->calls == 4); // mapping epoch no longer matches the gate
}
} // namespace
int main() {
    try {
        apci();
        qualityRecovery();
        for (int mode = 0; mode < 5; ++mode)
            backpressure(mode);
        streamGap();
        conflictingReplay(99, false, false);
        conflictingReplay(-999, false, true);
        conflictingReplay(5, true, false); // Even an equal-looking evicted fact is unprovable.
        conflictingReplay(-999, true, false);
        for (auto condition : {Held::Fresh, Held::Age, Held::RingRevoked, Held::PermitRevoked,
                               Held::PermitExpired, Held::Conflict})
            heldSnapshot(condition);
        run();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
