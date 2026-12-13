#include "edge_gateway/station_telemetry_transport.hpp"
#include "../src/station_telemetry_db.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

using namespace edge_gateway::telemetry;
namespace fs = std::filesystem;
namespace {
#define EXPECT(x)                                                                                              \
    do {                                                                                                       \
        if (!(x))                                                                                              \
            throw std::runtime_error(std::to_string(__LINE__) + ": " #x);                                      \
    } while (false)
void rejected(const std::function<void()> &f) {
    try {
        f();
    } catch (const detail::Invalid &) {
        return;
    }
    throw std::runtime_error("unexpected admission");
}
constexpr Windows windows{100, 20, 150, 140};
constexpr Source source{11, 22, Stream::Telemetry};
constexpr Source alarm{11, 22, Stream::Alarm};
constexpr Source soe{11, 22, Stream::Soe};
constexpr Source full{11, 22, Stream::Full};
Grant grant(Number id, Source s = source, Number epoch = 1) {
    return {s, Direction::ZoneIIToIII, id, epoch, 1, 100, 0, std::nullopt, false};
}
Secret fixture(Number id) {
    Secret secret{};
    for (unsigned i = 0; i < secret.size(); ++i)
        secret[i] = static_cast<unsigned char>(id * 17 + i);
    return secret;
}
Batch sample(Source s = source, Number value = -7) {
    return {s, 8, {{42, value, 300, 3}}};
}
struct Environment {
    Number ms = 0;
    Clock clock = [this] { return ms; };
    KeyRing keys{windows, fixture};
    std::string path, db;
    Environment() {
        path = (fs::temp_directory_path() / "station-p21-XXXXXX").string();
        EXPECT(mkdtemp(path.data()));
        db = path + "/receiver.db";
        keys.provision(grant(1));
        keys.provision(grant(2, alarm));
        keys.provision(grant(3, soe));
        keys.provision(grant(4, full));
        keys.provision(grant(5, source, 2));
    }
    ~Environment() { fs::remove_all(path); }
    Bytes frame(Number seq, Batch b = sample(), Number id = 1, Number epoch = 1, bool close = false) const {
        return detail::encode({{b.source, epoch, seq}, id, close ? 0 : b.mappingEpoch, 0, close},
                              close ? std::vector<Point>{} : b.points, keys, ms);
    }
};
void wire() {
    Environment e;
    // RFC 4231 case 1, zero-padded to the vault's 32-byte slot.
    Secret test{};
    std::fill_n(test.begin(), 20, 0x0b);
    EXPECT(detail::mac(test, "Hi There") ==
           Bytes("\xb0\x34\x4c\x61\xd8\xdb\x38\x53\x5c\xa8\xaf\xce\xaf\x0b\xf1\x2b"
                 "\x88\x1d\xc2\x00\xc9\x83\x3d\xa7\x26\xe9\x37\x6c\x2e\x32\xcf\xf7",
                 32));
    struct Raw : Batch {
        std::string credential, privateMaterial, network, package;
    };
    Raw raw{sample(), "excluded-A", "excluded-B", "excluded-C", "excluded-D"};
    auto bytes = e.frame(1, raw);
    EXPECT(bytes == e.frame(1) && bytes.find("excluded-") == bytes.npos);
    auto secret = fixture(1);
    EXPECT(bytes.find(Bytes(secret.begin(), secret.end())) == bytes.npos);
    auto h = detail::header(bytes);
    EXPECT(h.payloadLength == 25 && h.mappingEpoch == 8 && h.keyId == 1);
    auto p = detail::decode(bytes, h, e.keys, e.ms).points.at(0);
    EXPECT(p.scaledValue == -7 && p.pointCode == 42 && p.quality == 3 && p.sourceTimeMs == 300);
    Receiver receiver(e.db, e.keys, e.clock);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        auto bad = bytes;
        bad[i] ^= 1;
        EXPECT(receiver.receive(bad) == Receipt::Rejected);
    }
    EXPECT(receiver.receive(bytes + "X") == Receipt::Rejected && !receiver.pending());
    for (auto result :
         {Result::Failed, Result::PersistedLocally, Result::HandedToDevice, Result::RateLimited}) {
        IntegratedAdapter legacy([result](const Batch &) { return result; });
        EXPECT(legacy.submit(raw) == result);
    }
    rejected([] { Windows{100, 20, 119, 110}.validate(); });
    rejected([] { Windows{100, 20, 120, 121}.validate(); });
}
void udp() {
    Environment e;
    Receiver receiver(e.db, e.keys, e.clock);
    UdpLimits limits{256, 40, 1, 10};
    UnidirectionalUdpFramer framer(limits, e.keys, e.clock);
    Reassembler r(limits, receiver);
    rejected([&] { UnidirectionalUdpFramer bad({180, 40, 1, 1}, e.keys, e.clock); });
    auto a = framer.split(e.frame(1)), b = framer.split(e.frame(2));
    EXPECT(a.size() > 2);
    for (const auto &packet : a)
        EXPECT(packet.size() + 48 < limits.mtu);
    for (std::size_t i = 0; i < a[0].size(); ++i) {
        auto bad = a[0];
        bad[i] ^= 1;
        EXPECT(r.ingest(bad) == Receipt::Rejected);
    }
    EXPECT(!r.slots());
    EXPECT(r.ingest(a[0]) == Receipt::Incomplete);
    EXPECT(r.ingest(a[0]) == Receipt::Incomplete);
    EXPECT(r.ingest(b[0]) == Receipt::Rejected && r.slots() == 1);
    e.ms = 10;
    EXPECT(r.expire() == 1 && !r.slots());
    EXPECT(receiver.status(source, 1).gaps.at(0).state == GapState::Pending);
    EXPECT(!receiver.pending());
    for (int pass = 0; pass != 2; ++pass) {
        std::reverse(a.begin(), a.end());
        for (std::size_t i = 0; i < a.size() - 1; ++i)
            EXPECT(r.ingest(a[i]) == (pass ? Receipt::Duplicate : Receipt::Incomplete));
        EXPECT(r.ingest(a.back()) == (pass ? Receipt::Duplicate : Receipt::Accepted));
    }
    EXPECT(receiver.status(source, 1).gaps.empty() && receiver.pending() == 1);
    // Valid per-fragment MACs do not excuse a false whole-batch digest.
    for (auto &packet : b) {
        packet[detail::headerBytes] ^= 1;
        packet.resize(packet.size() - detail::tagBytes);
        packet += e.keys.authenticate({source, 1, 2}, 1, e.ms, "chunk:" + packet);
    }
    for (auto &packet : b)
        EXPECT(r.ingest(packet) == (&packet == &b.back() ? Receipt::Rejected : Receipt::Incomplete));
    EXPECT(!r.slots() && receiver.pending() == 1);
    EXPECT(r.ingest(framer.split(e.frame(3))[1]) == Receipt::Incomplete);
    e.ms += 10;
    EXPECT(r.expire() == 1);
    e.ms += 121;
    receiver.advance();
    EXPECT(receiver.status(source, 1).gaps.back().state == GapState::Unknown);
}
void slotRecovery(bool stale) {
    for (int mode = 0; mode < (stale ? 2 : 3); ++mode) {
        Environment e;
        UdpLimits limits{300, 37, 1, 10};
        UnidirectionalUdpFramer framer(limits, e.keys, e.clock);
        Receiver r(e.db, e.keys, e.clock);
        Reassembler q(limits, r);
        auto send = [](Reassembler &queue, const std::vector<Bytes> &parts, Receipt last) {
            EXPECT(parts.size() > 1);
            for (const auto &part : parts)
                EXPECT(queue.ingest(part) == (&part == &parts.back() ? last : Receipt::Incomplete));
        };
        auto finish = [&](Number n) { return framer.split(e.frame(n, sample(), 1, 1, true)); };
        if (stale) {
            auto old = grant(7);
            old.retireMs = 150;
            e.keys.provision(old);
            e.ms = 149;
            auto first = framer.split(e.frame(1, sample(), 7)).front();
            EXPECT(q.ingest(first) == Receipt::Incomplete && q.slots() == 1);
            auto corrupt = first;
            corrupt.back() ^= 1;
            EXPECT(q.ingest(corrupt) == Receipt::Rejected && q.slots() == 1);
            auto other = first;
            other[detail::headerBytes - 17] = 99; // unknown keyId, same source, generation and sequence
            EXPECT(q.ingest(other) == Receipt::Rejected && q.slots() == 1);
            if (mode == 0)
                e.ms = 150;
            else
                r.revoke(7);
            EXPECT(q.ingest(first) == Receipt::Rejected && !q.slots());
        } else if (mode == 0) {
            auto marker = finish(1);
            send(q, marker, Receipt::Progress);
            e.ms = 20;
            r.advance();
            EXPECT(r.status(source, 1).rejectedThrough == 1);
            EXPECT(q.ingest(marker.front()) == Receipt::Closed && !q.slots());
        } else if (mode == 1) {
            Reassembler parallel(limits, r);
            EXPECT(q.ingest(finish(1).front()) == Receipt::Incomplete && q.slots() == 1);
            send(parallel, finish(2), Receipt::Progress);
            EXPECT(parallel.ingest(finish(1).front()) == Receipt::Duplicate && !parallel.slots());
            EXPECT(parallel.ingest(finish(2).front()) == Receipt::Duplicate && !parallel.slots());
            // The full queue must reclaim its now-redundant marker on the next allocation.
        } else {
            send(q, framer.split(e.frame(1)), Receipt::Accepted);
            // A data receipt has a later deadline; close can still advance it without a digest conflict.
            send(q, finish(1), Receipt::Progress);
            e.ms = 20;
            r.advance();
            EXPECT(r.status(source, 1).rejectedThrough == 1 && !r.conflicts());
            continue;
        }
        send(q, framer.split(e.frame(1, sample(), 5, 2)), Receipt::Accepted);
        EXPECT(!q.slots() && r.pending() == 1);
    }
}
void boundaries(const std::string &test) {
    Environment e;
    UdpLimits limits{256, 40, 1, 10};
    UnidirectionalUdpFramer framer(limits, e.keys, e.clock);
    auto left = e.frame(1), right = e.frame(1, sample(source, 222));
    auto a = framer.split(left), b = framer.split(right);
    auto finish = [&](Number seq) { return e.frame(seq, sample(), 1, 1, true); };
    if (test == "conflict") {
        {
            Receiver r(e.db, e.keys, e.clock);
            Reassembler q(limits, r);
            EXPECT(q.ingest(a.front()) == Receipt::Incomplete);
            EXPECT(q.ingest(b.front()) == Receipt::Conflict && r.conflicts() == 1);
            e.ms = 10;
            EXPECT(q.expire() == 1);
        }
        Receiver r(e.db, e.keys, e.clock);
        Reassembler q(limits, r);
        for (const auto &packet : b)
            EXPECT(q.ingest(packet) == Receipt::Conflict);
        EXPECT(!q.slots() && r.receive(left) == Receipt::Conflict && r.receive(right) == Receipt::Conflict);
        EXPECT(!r.pending() && r.publishOne({false, {}}) == Delivery::Idle);
    } else if (test == "inbox") {
        Receiver r(e.db, e.keys, e.clock);
        Reassembler q(limits, r);
        EXPECT(r.receive(left) == Receipt::Accepted);
        EXPECT(q.ingest(b.front()) == Receipt::Conflict && !q.slots() && r.conflicts() == 1);
        EXPECT(q.ingest(a.front()) == Receipt::Conflict && !r.pending());
        EXPECT(r.publishOne({false, {}}) == Delivery::Idle);
        EXPECT(r.receive(finish(1)) == Receipt::Progress);
        e.ms = 200;
        r.advance();
        EXPECT(r.receive(left) == Receipt::Conflict && q.ingest(b.back()) == Receipt::Conflict);
    } else if (test == "late") {
        Receiver r(e.db, e.keys, e.clock);
        Reassembler q(limits, r);
        EXPECT(q.ingest(a.front()) == Receipt::Incomplete);
        EXPECT(r.receive(finish(1)) == Receipt::Progress);
        e.ms = 20;
        EXPECT(q.ingest(a.back()) == Receipt::Closed && !q.slots());
        e.ms = 200;
        EXPECT(q.ingest(a.front()) == Receipt::Closed && !q.slots());
        auto lost = framer.split(e.frame(2));
        auto unknown = grant(9, source, 3);
        KeyRing foreign(windows, fixture);
        foreign.provision(unknown);
        auto frame = detail::encode({{source, 3, 1}, 9, 8, 0, false}, sample().points, foreign, e.ms);
        auto invalid = UnidirectionalUdpFramer(limits, foreign, e.clock).split(frame);
        EXPECT(q.ingest(invalid.front()) == Receipt::Rejected && !q.slots());
        auto retired = grant(7, alarm);
        retired.retireMs = 400;
        e.keys.provision(retired);
        auto old = framer.split(e.frame(2, sample(alarm), 7));
        e.ms = 400;
        EXPECT(q.ingest(old.front()) == Receipt::Rejected && !q.slots());
        r.revoke(1);
        EXPECT(q.ingest(lost.front()) == Receipt::Rejected && !q.slots());
        auto next = framer.split(e.frame(1, sample(), 5, 2));
        for (const auto &packet : next)
            EXPECT(q.ingest(packet) == (&packet == &next.back() ? Receipt::Accepted : Receipt::Incomplete));
        EXPECT(r.pending() == 1);
    } else if (test == "split") {
        Receiver r(e.db, e.keys, e.clock);
        Reassembler q(limits, r);
        EXPECT(q.ingest(framer.split(e.frame(10)).front()) == Receipt::Incomplete);
        e.ms = 10;
        EXPECT(q.expire() == 1 && r.receive(finish(5)) == Receipt::Progress);
        for (e.ms = 29; e.ms <= 30; ++e.ms) {
            r.advance();
            auto gaps = r.status(source, 1).gaps;
            EXPECT(gaps.size() == 3 && gaps[0].first == 1 && gaps[0].last == 5);
            EXPECT(gaps[0].state == (e.ms == 29 ? GapState::Pending : GapState::Terminal));
            EXPECT(gaps[1].first == 6 && gaps[1].last == 9 && gaps[1].state == GapState::Unknown);
        }
    } else {
        Receiver r(e.db, e.keys, e.clock);
        auto snapshot = [&](Number n) { return e.frame(n, sample(full, n), 4); };
        EXPECT(r.receive(snapshot(3)) == Receipt::Accepted && r.receive(snapshot(2)) == Receipt::Accepted);
        EXPECT(r.pending() == 1);
        EXPECT(r.publishOne({false, [](const Key &k, const Batch &) { return k.batchSeq == 3; }}) ==
               Delivery::DeliveredMayRepeat);
        EXPECT(r.receive(snapshot(1)) == Receipt::Accepted && r.receive(snapshot(1)) == Receipt::Duplicate);
        EXPECT(r.status(full, 1).continuous == 3 && r.publishOne({false, {}}) == Delivery::Idle);
        EXPECT(r.receive(snapshot(4)) == Receipt::Accepted);
        EXPECT(r.publishOne({false, [](const Key &, const Batch &) { return false; }}) == Delivery::Retry);
        EXPECT(r.receive(snapshot(5)) == Receipt::Accepted && r.pending() == 1);
        EXPECT(r.publishOne({true, [](const Key &k, const Batch &) { return k.batchSeq == 5; }}) ==
               Delivery::DeliveredByKey);
        EXPECT(!r.pending());
    }
}
void ferry() {
    Environment e;
    Receiver receiver(e.db, e.keys, e.clock);
    using Ferry = UnidirectionalFileFerry;
    auto frame = e.frame(1);
    rejected([&] { Ferry::publish(e.path, frame + 'x', e.keys, e.clock); });
    auto name = Ferry::publish(e.path, frame, e.keys, e.clock);
    auto data = e.path + "/" + name + ".batch", manifest = e.path + "/" + name + ".manifest";
    EXPECT(Ferry::publish(e.path, frame, e.keys, e.clock) == name);
    EXPECT(fs::file_size(data) == frame.size());
    // A complete replay requires no staging, even when neither quota nor free space permits a write.
    EXPECT(Ferry::publish(e.path, frame, e.keys, e.clock, {1024, 2, INT64_MAX}) == name);
    auto limited = e.path + "/limited";
    EXPECT(fs::create_directory(limited));
    const auto pairBytes = Number(frame.size() + fs::file_size(manifest));
    std::ofstream(limited + "/pending.tmp") << Bytes(1025 - pairBytes, 'x');
    rejected([&] { Ferry::publish(limited, frame, e.keys, e.clock, {1024, 3, 1}); });
    EXPECT(std::distance(fs::directory_iterator(limited), fs::directory_iterator{}) == 1);
    EXPECT(Ferry::publish(limited, frame, e.keys, e.clock, {1025, 3, 1}) == name);
    rejected([&] { Ferry::publish(limited, e.frame(2), e.keys, e.clock, {4096, 4, 1}); });
    EXPECT(std::distance(fs::directory_iterator(limited), fs::directory_iterator{}) == 3);
    fs::rename(manifest, manifest + ".tmp");
    EXPECT(Ferry::ingest(e.path, name, receiver) == Receipt::Rejected);
    fs::rename(manifest + ".tmp", manifest);
    fs::rename(data, data + ".tmp");
    std::ofstream(data) << frame.substr(0, frame.size() / 2);
    EXPECT(Ferry::ingest(e.path, name, receiver) == Receipt::Rejected);
    rejected([&] { Ferry::publish(e.path, frame, e.keys, e.clock); });
    std::ofstream(data) << Bytes(frame.size(), '!');
    EXPECT(Ferry::ingest(e.path, name, receiver) == Receipt::Rejected);
    fs::rename(data + ".tmp", data);
    fs::rename(manifest, manifest + ".tmp");
    std::ofstream(manifest) << "P21:1:" << frame.size() << ":" << Bytes(64, 'a') << "\n";
    EXPECT(Ferry::ingest(e.path, name, receiver) == Receipt::Rejected && !receiver.pending());
    fs::rename(manifest + ".tmp", manifest);
    EXPECT(Ferry::ingest(e.path, name, receiver) == Receipt::Accepted);
    EXPECT(Ferry::ingest(e.path, name, receiver) == Receipt::Duplicate);
}
void replay() {
    Environment e;
    Number anchor = 0;
    auto allocate = [&](Number station, Number id, Number prev, Number next) {
        if (station != 11 || id != 22 || prev != anchor || next != prev + 1)
            return false;
        anchor = next;
        return true;
    };
    const auto db = e.path + "/ring.db";
    auto size = Number(e.frame(1).size());
    RingLimit limit{size * 4, size * 2, 4000, 120, size * 2, size, 10};
    auto tooSmall = limit;
    tooSmall.capacityBytes = 479;
    rejected([&] { StationSender bad(db, 11, 22, tooSmall, e.keys, e.clock, allocate); });
    EXPECT(!anchor);
    std::vector<Bytes> sent;
    auto device = [&](const Bytes &frame) {
        sent.push_back(frame);
        return true;
    };
    {
        StationSender sender(db, 11, 22, limit, e.keys, e.clock, allocate);
        EXPECT(sender.epoch() == 1 && sender.submit(sample()) == Result::Failed);
        sender.selectKey(Stream::Telemetry, 1);
        sender.selectKey(Stream::Alarm, 2);
        sender.selectKey(Stream::Soe, 3);
        EXPECT(sender.submit(sample()) == Result::PersistedLocally);
        EXPECT(sender.schedule(device) == Result::HandedToDevice && sent.size() == 1);
        EXPECT(sender.schedule(device) == Result::RateLimited);
        e.ms = 10;
        EXPECT(sender.submit(sample()) == Result::PersistedLocally);
        EXPECT(sender.schedule(device) == Result::HandedToDevice && sent.size() == 3);
        EXPECT(sent[1] == e.frame(2) && sent[2] == e.frame(1));
        EXPECT(sender.submit(sample()) == Result::RateLimited);
        EXPECT(sender.submit(sample(alarm)) == Result::PersistedLocally);
        EXPECT(sender.submit(sample(soe)) == Result::PersistedLocally);
        EXPECT(sender.submit(sample(soe)) == Result::RateLimited);
        e.ms = 20;
        EXPECT(sender.schedule(device) == Result::HandedToDevice && sent.size() == 5);
        EXPECT(sent[3] == e.frame(1, sample(alarm), 2) && sent[4] == e.frame(1, sample(soe), 3));
        e.ms = 30;
        EXPECT(sender.schedule(device) == Result::HandedToDevice && sent.size() == 6);
    }
    fs::copy_file(db, db + ".old");
    {
        StationSender sender(db, 11, 22, limit, e.keys, e.clock, allocate);
        EXPECT(sender.epoch() == 2);
        sender.selectKey(Stream::Telemetry, 5);
        e.ms = 40;
        EXPECT(sender.schedule(device) == Result::HandedToDevice && sent.size() == 7);
        EXPECT(std::find(sent.begin(), sent.end() - 1, sent.back()) != sent.end() - 1);
        e.ms = 100;
        EXPECT(sender.schedule(device) == Result::HandedToDevice && sender.discards().empty());
        e.ms = 101;
        EXPECT(sender.submit(sample()) == Result::PersistedLocally);
        EXPECT(sender.discards().at(0).count == 1);
        e.ms = 111;
        EXPECT(sender.schedule(device) == Result::HandedToDevice && sent.back() == e.frame(1, sample(), 5, 2));
        auto losses = sender.discards();
        EXPECT(losses.size() == 3 && losses[0].epoch == 1 && losses[0].first == 1 && losses[0].last == 2);
        EXPECT(losses[0].count == 2 && losses[1].count == 1 && losses[2].count == 1);
        EXPECT(sender.closeFrame(Stream::Telemetry, 1, 1) == e.frame(2, sample(), 1, 1, true));
        e.ms = 90;
        EXPECT(sender.schedule(device) == Result::Failed);
        e.ms = 121;
        EXPECT(sender.schedule([](const Bytes &) { return false; }) == Result::Failed);
    }
    rejected([&] { StationSender stale(db + ".old", 11, 22, limit, e.keys, e.clock, allocate); });
    rejected([&] { StationSender noProof(db, 11, 22, limit, e.keys, e.clock, {}); });
}
void receiver() {
    Environment e;
    auto one = e.frame(1), two = e.frame(2), three = e.frame(3);
    {
        Receiver r(e.db, e.keys, e.clock);
        EXPECT(r.receive(three) == Receipt::Accepted);
        auto state = r.status(source, 1);
        EXPECT(!state.continuous && state.highest == 3 && state.gaps.size() == 1);
        EXPECT(state.gaps[0].first == 1 && state.gaps[0].last == 2);
        EXPECT(r.receive(three) == Receipt::Duplicate);
        EXPECT(r.receive(e.frame(3, sample(source, 77))) == Receipt::Conflict);
        EXPECT(r.conflicts() == 1 && !r.pending());
        EXPECT(r.receive(one) == Receipt::Accepted && r.status(source, 1).continuous == 1);
        EXPECT(r.receive(e.frame(1, sample(), 5, 2)) == Receipt::Accepted);
        EXPECT(r.status(source, 2).continuous == 1 && r.status(source, 1).continuous == 1);
        EXPECT(r.receive(e.frame(1, sample(alarm), 2)) == Receipt::Accepted);
        EXPECT(r.receive(e.frame(1, sample(full), 4)) == Receipt::Accepted);
        EXPECT(r.history(Stream::Alarm) == 1 && !r.history(Stream::Full));
        auto close = e.frame(3, sample(), 1, 1, true);
        close.back() ^= 1;
        EXPECT(r.receive(close) == Receipt::Rejected);
    }
    e.ms = 99;
    {
        Receiver r(e.db, e.keys, e.clock);
        EXPECT(r.receive(three) == Receipt::Conflict && r.conflicts() == 1);
        EXPECT(r.receive(two) == Receipt::Accepted && r.status(source, 1).continuous == 3);
        EXPECT(r.receive(e.frame(6)) == Receipt::Accepted);
        EXPECT(r.receive(e.frame(5, sample(), 1, 1, true)) == Receipt::Progress);
        e.ms = 118;
        EXPECT(r.receive(e.frame(4)) == Receipt::Accepted);
        EXPECT(r.receive(e.frame(5, sample(), 1, 1, true)) == Receipt::Progress);
        EXPECT(r.status(source, 1).continuous == 4);
    }
    e.ms = 119;
    {
        Receiver r(e.db, e.keys, e.clock);
        EXPECT(r.receive(e.frame(5)) == Receipt::Closed);
        EXPECT(r.status(source, 1).gaps.at(0).state == GapState::Terminal);
        EXPECT(r.status(source, 1).rejectedThrough == 5);
        EXPECT(r.receive(e.frame(8)) == Receipt::Accepted);
        e.ms = 240;
        r.advance();
        auto state = r.status(source, 1);
        EXPECT(state.rejectedThrough == 8 && state.continuous == 4);
        EXPECT(state.gaps.back().first == 7 && state.gaps.back().state == GapState::Terminal);
        EXPECT(r.receive(e.frame(7)) == Receipt::Closed);
    }
    e.ms = 500;
    Receiver r(e.db, e.keys, e.clock);
    EXPECT(r.receive(one) == Receipt::Closed && r.receive(e.frame(5)) == Receipt::Closed);
    EXPECT(r.history(Stream::Alarm) == 1 && r.publishOne({false, {}}) == Delivery::Quarantined);
    e.ms = 400;
    EXPECT(r.receive(e.frame(9)) == Receipt::Rejected);
}
void crashAt(const std::function<void()> &action) {
    auto child = fork();
    EXPECT(child >= 0);
    if (!child) {
        try {
            action();
        } catch (...) {
            _exit(90);
        }
        _exit(91);
    }
    int status = 0;
    EXPECT(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77);
}
// Child-only SQLite auto-extension: interrupt the real transaction after inbox/gaps but before outbox.
struct Context;
struct Argument;
struct ExtensionApi;
void interrupt(Context *, int, Argument **) {
    _exit(77);
}
int onOpen(detail::sqlite3 *db, char **, const ExtensionApi *) {
    detail::Sql sql;
    using Fn = void (*)(Context *, int, Argument **);
    auto create =
        sql.load<int (*)(detail::sqlite3 *, const char *, int, int, void *, Fn, Fn, void (*)(Context *))>(
            "sqlite3_create_function");
    return create(db, "test_interrupt", 0, 1, nullptr, interrupt, nullptr, nullptr);
}
void concurrentReceipt() {
    Environment e;
    {
        Receiver init(e.db, e.keys, e.clock);
    }
    auto frame = e.frame(1);
    std::array<pid_t, 2> children{};
    for (auto &child : children) {
        child = fork();
        EXPECT(child >= 0);
        if (!child) {
            try {
                Receiver r(e.db, e.keys, e.clock);
                auto state = r.receive(frame);
                _exit(state == Receipt::Accepted ? 1 : state == Receipt::Duplicate ? 2 : 90);
            } catch (...) {
                _exit(91);
            }
        }
    }
    int sum = 0;
    for (auto child : children) {
        int status = 0;
        EXPECT(waitpid(child, &status, 0) == child && WIFEXITED(status));
        sum += WEXITSTATUS(status);
    }
    Receiver read(e.db, e.keys, e.clock);
    EXPECT(sum == 3 && read.pending() == 1 && read.status(source, 1).continuous == 1);
}
void crash() {
    concurrentReceipt();
    Environment e;
    auto frame = e.frame(2);
    {
        Receiver init(e.db, e.keys, e.clock);
    }
    {
        detail::Database db(e.db);
        db.run("CREATE TRIGGER interrupt BEFORE INSERT ON outbox BEGIN SELECT test_interrupt(); END");
    }
    crashAt([&] {
        detail::Sql sql;
        auto install = sql.load<int (*)(void (*)())>("sqlite3_auto_extension");
        EXPECT(install(reinterpret_cast<void (*)()>(onOpen)) == 0);
        Receiver r(e.db, e.keys, e.clock);
        r.receive(frame);
    });
    {
        Receiver r(e.db, e.keys, e.clock);
        EXPECT(!r.pending() && !r.status(source, 1).highest && r.status(source, 1).gaps.empty());
        detail::Database db(e.db);
        EXPECT(!db.run("SELECT count(*) FROM inbox").at(0).n());
        db.run("DROP TRIGGER interrupt");
    }
    crashAt([&] {
        Receiver r(e.db, e.keys, e.clock);
        EXPECT(r.receive(frame) == Receipt::Accepted);
        _exit(77);
    });
    const auto log = e.path + "/published";
    auto cloud = [&](const Key &key, const Batch &batch) {
        EXPECT(batch.points.at(0).scaledValue == -7 && batch.mappingEpoch == 8);
        EXPECT(detail::identity(key.source) == detail::identity(source));
        EXPECT(key.bootEpoch == 1 && key.batchSeq == 2);
        std::ofstream(log, std::ios::app) << key.bootEpoch << ':' << key.batchSeq << '\n';
        return true;
    };
    crashAt([&] {
        Receiver r(e.db, e.keys, e.clock);
        EXPECT(r.pending() == 1 && r.receive(frame) == Receipt::Duplicate);
        r.publishOne({false, [&](const Key &k, const Batch &b) {
                          cloud(k, b);
                          _exit(77);
                          return true;
                      }});
    });
    Receiver r(e.db, e.keys, e.clock);
    EXPECT(r.pending() == 1);
    EXPECT(r.publishOne({false, cloud}) == Delivery::DeliveredMayRepeat);
    EXPECT(!r.pending() && r.publishOne({false, cloud}) == Delivery::Idle);
    std::ifstream input(log);
    std::string first, second;
    EXPECT(input >> first >> second && first == second && first == "1:2");
    EXPECT(r.receive(e.frame(1)) == Receipt::Accepted);
    EXPECT(r.publishOne({true, [](const Key &, const Batch &) { return false; }}) == Delivery::Retry);
    EXPECT(r.publishOne({true, [](const Key &, const Batch &) { return true; }}) == Delivery::DeliveredByKey);
}
void keys() {
    Environment e;
    auto old = e.frame(1), late = e.frame(2);
    auto next = grant(6);
    next.activeMs = 10;
    rejected([&] { e.keys.rotate(1, next, 129); });
    e.keys.rotate(1, next, 130);
    rejected([&] { e.frame(1, sample(), 6); });
    rejected([&] { e.frame(1, sample(alarm), 1); });
    rejected([&] { e.frame(1, sample(), 1, 2); });
    rejected([&] { e.frame(101); });
    auto bad = grant(7);
    bad.direction = Direction::Unauthorized;
    rejected([&] { e.keys.provision(bad); });
    e.ms = 10;
    StationSender sender(e.path + "/rotate.db", 11, 22, {1000, 250, 100, 120, 500, 200, 10}, e.keys, e.clock,
                         [](Number, Number, Number prev, Number next) { return !prev && next == 1; });
    sender.selectKey(Stream::Telemetry, 1);
    EXPECT(sender.submit(sample()) == Result::Failed);
    sender.selectKey(Stream::Telemetry, 6);
    EXPECT(sender.submit(sample()) == Result::PersistedLocally);
    Receiver r(e.db, e.keys, e.clock);
    EXPECT(r.receive(old) == Receipt::Accepted);
    EXPECT(r.receive(e.frame(3, sample(), 6)) == Receipt::Accepted);
    e.ms = 129;
    EXPECT(r.receive(old) == Receipt::Duplicate);
    e.ms = 130;
    EXPECT(r.receive(late) == Receipt::Rejected);
    EXPECT(r.receive(e.frame(2, sample(), 6)) == Receipt::Accepted);
    auto compromised = grant(8, alarm);
    compromised.firstSeq = 2;
    compromised.lastSeq = 4;
    e.keys.provision(compromised);
    auto lost = e.frame(3, sample(alarm), 8);
    EXPECT(r.receive(e.frame(2, sample(alarm), 8)) == Receipt::Accepted);
    r.revoke(8);
    EXPECT(r.receive(lost) == Receipt::Rejected);
    auto state = r.status(alarm, 1);
    EXPECT(state.gaps.back().state == GapState::Compromised);
    EXPECT(state.gaps.back().first == 3 && state.gaps.back().last == 4);
    EXPECT(!state.continuous && r.history(Stream::Alarm) == 1);
    KeyRing stale(windows, fixture);
    stale.provision(compromised);
    Receiver again(e.db, stale, e.clock);
    EXPECT(again.receive(lost) == Receipt::Rejected);
    EXPECT(again.status(alarm, 1).gaps.back().state == GapState::Compromised);
}
} // namespace
int main(int argc, char **argv) {
    try {
        EXPECT(argc == 2);
        const std::string test = argv[1];
        if (test == "wire")
            wire();
        else if (test == "udp")
            udp();
        else if (test == "conflict" || test == "inbox" || test == "late" || test == "split" || test == "full")
            boundaries(test);
        else if (test == "close_slots" || test == "stale_slots")
            slotRecovery(test == "stale_slots");
        else if (test == "ferry")
            ferry();
        else if (test == "replay")
            replay();
        else if (test == "receiver")
            receiver();
        else if (test == "crash")
            crash();
        else if (test == "keys")
            keys();
        else
            throw std::runtime_error("unknown scenario");
        std::cout << "PASS " << test << '\n';
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
