#include "edge_gateway/station_telemetry_transport.hpp"
#include "src/station_p2_daemon.hpp"
#include "src/station_telemetry_db.hpp"
#include <arpa/inet.h>
#include <algorithm>
#include <vector>

namespace {
using namespace edge_gateway;
using namespace daemon;
namespace t = telemetry;
struct Output {
    Fd file;
    sockaddr_in dst{};
    std::string ferry;
    t::FerryLimits limits;
    int backoffMs = 0;
    std::int64_t nextWarning = 0;
    t::KeyRing &keys;
    t::UnidirectionalUdpFramer framer;
    Output(const JsonValue &v, t::KeyRing &k) : keys(k), framer({1400, 1024, 16, 500}, k, stationMonotonicMs) {
        if (text(v, "mode") == "B") {
            if (v.find("maxBytes"))
                limits.maxBytes = positive(v, "maxBytes", 512 << 20);
            if (v.find("maxFiles"))
                limits.maxFiles = positive(v, "maxFiles", 100000);
            if (v.find("minFreeBytes"))
                limits.minFreeBytes = positive(v, "minFreeBytes");
            if (limits.maxBytes < t::UnidirectionalFileFerry::pairBytes(1)) {
                std::fputs("output.maxBytes cannot fit one point and manifest\n", stderr);
                throw std::invalid_argument("Mode B quota");
            }
            require(limits.maxBytes >= 1024 && limits.maxFiles >= 2);
            for (const auto &member : v.asObject().values)
                require(member.key == "mode" || member.key == "directory" || member.key == "maxBytes" ||
                        member.key == "maxFiles" || member.key == "minFreeBytes");
            ferry = text(v, "directory");
            openDirectory(file, ferry, true);
        } else {
            fields(v, {"mode", "address", "port"});
            auto &addr = text(v, "address");
            require(text(v, "mode") == "A" && addr.find('\0') == addr.npos &&
                    inet_pton(AF_INET, addr.c_str(), &dst.sin_addr) == 1);
            dst.sin_family = AF_INET;
            dst.sin_port = htons(positive(v, "port", 65535));
            file.reset(socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        }
    }
    bool send(const t::Bytes &bytes, bool &delivered) {
        if (!ferry.empty()) {
            try {
                if (t::UnidirectionalFileFerry::publishNew(ferry, bytes, keys, stationMonotonicMs, limits))
                    delivered = true;
                return true;
            } catch (...) {
                return false;
            }
        }
        for (auto &pkt : framer.split(bytes))
            if (sendto(file.n, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr *>(&dst), sizeof(dst)) !=
                static_cast<ssize_t>(pkt.size()))
                return false;
        delivered = true;
        return true;
    }
};
void run(const Options &o) {
    auto v = config(o.path);
    batchFields(v, {"feed", "stationId", "epochLedger", "hmacKeyFile", "scale", "replayMs", "output"},
                "maxBatchPoints");
    const auto interval = v.find("flushIntervalMs") ? integer(v, "flushIntervalMs", 10000) : 0;
    std::size_t capacity = v.find("maxBatchPoints") ? positive(v, "maxBatchPoints", 512) : 64;
    Feed feed(field(v, "feed"));
    auto ledger = text(v, "epochLedger");
    Fd counter;
    ledgerFile(counter, ledger);
    auto bytes = readFile(text(v, "hmacKeyFile"), true);
    t::Secret secret{};
    require(bytes.size() == secret.size());
    std::memcpy(secret.data(), bytes.data(), secret.size());
    auto scale = positive(v, "scale", 1000000000), window = positive(v, "replayMs", 60000);
    require(window >= 100);
    t::KeyRing keys({window, 1000, window + 2000, window + 1000}, [=](t::Number) { return secret; });
    Output out(field(v, "output"), keys);
    if (!out.ferry.empty()) {
        while (t::UnidirectionalFileFerry::pairBytes(capacity) > out.limits.maxBytes) {
            if (v.find("maxBatchPoints")) {
                std::fputs("maxBatchPoints frame and manifest exceed output.maxBytes\n", stderr);
                throw std::invalid_argument("Mode B batch quota");
            }
            --capacity; // Output checked the one-point minimum.
        }
    }
    t::Source src{positive(v, "stationId"), feed.sourceId, t::Stream::Telemetry};
    if (o.validate)
        return;
    auto db = feed.directory + "/telemetry.db";
    t::RingLimit limits{32 << 20, 1 << 20, 256 << 10, 150, 65536, 16384, 100};
    limits.reserveTickOnSubmit = interval > 0;
    auto reserve = [&](auto, auto, t::Number previous, t::Number next) {
        struct stat st{};
        return !flock(counter.n, LOCK_EX | LOCK_NB) && !fstat(counter.n, &st) && st.st_size == previous &&
               !ftruncate(counter.n, next) && !fsync(counter.n);
    };
    t::StationSender sender(db, src.stationId, src.sourceId, limits, keys, stationMonotonicMs, reserve);
    // Each boot epoch is a distinct wire grant. Restore still-buffered grants for bounded replay.
    std::set<t::Number> epochs{sender.epoch()};
    for (auto &row : t::detail::Database(db).run("SELECT DISTINCT epoch FROM ring"))
        epochs.insert(row.n());
    for (auto epoch : epochs)
        keys.provision({src, t::Direction::ZoneIIToIII, epoch, epoch, 1, t::detail::maxNumber, 0, {}, false});
    sender.selectKey(src.stream, sender.epoch());
    std::vector<t::Point> batch;
    batch.reserve(capacity);
    bool pending = false;
    std::int64_t started = 0, nextAdmissionWarning = 0;
    // Retry old epochs promptly on restart. With batching, avoid an idle SQLite tick every 20 ms.
    const auto replayPeriod = std::max(limits.tickMs, std::min(window / 2, 2 * interval));
    bool hasFrames = epochs.size() > 1;
    std::int64_t nextReplay = 0;
    bool blocked = false;
    auto submit = [&] {
        const auto result = sender.submit({src, feed.mapping, batch});
        if (result == t::Result::PersistedLocally) {
            batch.clear();
            pending = hasFrames = true;
            blocked = false;
            return true;
        }
        const auto now = stationMonotonicMs();
        if (now >= nextAdmissionWarning) {
            std::fputs("telemetry admission failed; retaining batch\n", stderr);
            nextAdmissionWarning = now + 5000;
        }
        require(result == t::Result::RateLimited);
        blocked = true;
        return false;
    };
    auto accept = [&](std::int64_t code, const StationAtomicSampleRecord &r) {
        long double scaled = static_cast<long double>(r.value) * scale;
        require(scaled >= INT64_MIN && scaled <= INT64_MAX);
        auto quality = static_cast<unsigned char>(r.quality >= 0 && r.quality < 255 ? r.quality : 255);
        if (batch.empty()) started = stationMonotonicMs();
        batch.push_back({code, std::llround(scaled), r.hasDeviceTs && r.deviceTsMs > 0 ? r.deviceTsMs : 0, quality});
        return batch.size() < capacity || submit();
    };
    auto flush = [&](bool force) {
        const auto now = stationMonotonicMs();
        if (!batch.empty() && (force || blocked || now - started >= interval)) submit();
        if (force && blocked) return false;
        if (interval && (!hasFrames || (!pending && !out.backoffMs && now < nextReplay))) return !blocked;
        bool delivered = false;
        auto schedule = [&] {
            // schedule may present an entire replay batch. Stop hitting storage after its first refusal.
            bool refused = false;
            return sender.schedule([&](const auto &frame) {
                if (refused || !out.send(frame, delivered)) {
                    refused = true;
                    return false;
                }
                return true;
            });
        };
        auto result = schedule();
        if (force && pending && result == t::Result::RateLimited) {
            poll(nullptr, 0, limits.tickMs);
            result = schedule();
        }
        if (o.once && pending)
            require(result == t::Result::HandedToDevice);
        if (result != t::Result::RateLimited) pending = false;
        nextReplay = now + replayPeriod;
        if (delivered && (!out.ferry.empty() || result == t::Result::HandedToDevice)) {
            if (out.backoffMs)
                std::fputs("telemetry handoff recovered\n", stderr);
            out.backoffMs = 0;
        } else if (result == t::Result::Failed) {
            const auto now = stationMonotonicMs();
            if (now >= out.nextWarning) {
                std::fputs(out.ferry.empty() ? "telemetry handoff failed; replay pending\n" :
                           "Mode B ferry refused: check quota, free space and storage; replay pending\n", stderr);
                out.nextWarning = now + 5000;
            }
            require(!o.once);
            out.backoffMs = out.backoffMs ? std::min(1000, 2 * out.backoffMs) : 50;
            const auto until = now + out.backoffMs;
            while (!stopping) {
                const auto left = until - stationMonotonicMs();
                if (left <= 0)
                    break;
                poll(nullptr, 0, std::min<std::int64_t>(left, 25));
            }
        }
        return !blocked;
    };
    feed.consume(accept, flush, o.once);
}
} // namespace
int main(int argc, char **argv) { return edge_gateway::daemon::launch(argc, argv, run, true); }
