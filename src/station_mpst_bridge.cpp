#include "edge_gateway/station_mpst_bridge.hpp"
#include "memory_point_store_layout.hpp"
#include "station_daemon.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <sys/mman.h>

namespace edge_gateway {
namespace {
using namespace daemon;
using namespace memory_layout;
using Quality = StationMpstQuality;
using Record = StationAtomicSampleRecord;
using Layout = SharedStoreLayout;
struct Binding {
    std::uint32_t index, maxAge;
    std::string point;
    std::size_t slot = kMaxLatestSlots;
    std::optional<SharedLatestSlot> value;
};
// MemoryPointStore::OpenExisting is O_RDWR and even its getters mutate a process-shared mutex.
// Use only the canonical native ABI and bounded pread. Never map, repair, take that mutex or claim
// a lease. Sample twice between idle headers; a concurrent putLatest advances pointUpdateSequence.
bool idle(const SharedStoreHeader &h) {
#ifdef __GLIBC__
    return h.magic == kSharedStoreMagic && h.version == kSharedStoreVersion && hasValidRingCursors(h) &&
           !h.mutex.__data.__lock && !h.mutex.__data.__owner;
#else
    (void)h;
    return false; // no validated native mutex snapshot ABI
#endif
}
bool header(int fd, SharedStoreHeader &h) {
    return pread(fd, &h, sizeof(h), 0) == sizeof(h) && idle(h);
}
bool readSlot(int fd, std::size_t pos, SharedLatestSlot &s) {
    return pos < kMaxLatestSlots && pread(fd, &s, sizeof(s), offsetof(Layout, latest) + pos * sizeof(s)) == sizeof(s);
}
struct Input {
    std::string name;
    std::vector<Binding> points;
    bool sample() {
        Fd fd;
        fd.n = shm_open(name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0);
        struct stat st{};
        SharedStoreHeader before{}, after{};
        if (fd.n < 0 || fstat(fd.n, &st) || st.st_uid != geteuid() || !S_ISREG(st.st_mode) ||
            st.st_nlink != 1 || (st.st_mode & 022) || st.st_size != sizeof(Layout) || !header(fd.n, before))
            return false;
        std::map<std::uint32_t, Binding *> missing;
        for (auto &p : points) {
            SharedLatestSlot slot{};
            p.value.reset();
            if (readSlot(fd.n, p.slot, slot) && slot.occupied == 1 && slot.index == p.index)
                p.value = slot;
            else
                missing.emplace(p.index, &p);
        }
        SharedLatestSlot block[256];
        for (std::size_t i = 0; !missing.empty() && i < kMaxLatestSlots; i += std::size(block)) {
            auto count = std::min(std::size(block), kMaxLatestSlots - i);
            auto bytes = count * sizeof(block[0]);
            if (pread(fd.n, block, bytes, offsetof(Layout, latest) + i * sizeof(block[0])) != static_cast<ssize_t>(bytes))
                return false;
            for (std::size_t j = 0; j < count; ++j) {
                if (block[j].occupied != 1)
                    continue;
                auto found = missing.find(block[j].index);
                if (found != missing.end()) {
                    found->second->value = block[j];
                    found->second->slot = i + j;
                    missing.erase(found);
                }
            }
        }
        for (const auto &p : points) {
            SharedLatestSlot check{};
            if (!p.value)
                continue;
            const auto &s = *p.value;
            if (!readSlot(fd.n, p.slot, check) || check.occupied != 1 || check.index != s.index ||
                std::memcmp(&check.value, &s.value, sizeof(s.value)) || check.quality != s.quality ||
                check.ts != s.ts || check.expireAt != s.expireAt || check.stale != s.stale)
                return false;
        }
        return header(fd.n, after) && before.pointUpdateSequence == after.pointUpdateSequence &&
               before.latestCount == after.latestCount && !fstat(fd.n, &st) && st.st_nlink == 1;
    }
};
Quality project(Record &r, const Binding &p, bool available) {
    r.value = std::numeric_limits<double>::quiet_NaN();
    r.maxAgeMs = p.maxAge;
    r.timeQuality = TimeInvalid;
    if (!available)
        return Quality::Unavailable;
    if (!p.value)
        return Quality::Missing;
    auto &s = *p.value;
    r.value = s.value;
    r.hasDeviceTs = s.ts > 0;
    r.deviceTsMs = s.ts;
    if (!std::isfinite(s.value))
        return Quality::NonFinite;
    if (s.stale)
        return Quality::SourceStale;
    if (s.quality != 1)
        return Quality::SourceBad;
    if (s.ts <= 0 || s.ts > r.receivedWallMs || s.expireAt < 0)
        return Quality::InvalidTime;
    if (s.expireAt && r.receivedWallMs >= s.expireAt)
        return Quality::Expired;
    if (r.receivedWallMs - s.ts >= p.maxAge)
        return Quality::AgeExceeded;
    if (s.expireAt)
        r.maxAgeMs = std::min<std::int64_t>(p.maxAge, s.expireAt - s.ts);
    r.timeQuality = ValueValid; // local observation only; no invented clock attestation
    return Quality::Good;
}
struct Channel {
    StationSourceId identity;
    std::vector<Input> inputs;
    std::unique_ptr<StationAtomicSampleRing> ring;
    std::uint64_t mapping, clock, epoch = 0, seq = 0;
    std::size_t count = 0, capacity = 0;
    explicit Channel(const JsonValue &v, bool validate) : identity(source(v)), mapping(positive(v, "mappingEpoch")),
                                                         clock(positive(v, "clockEpoch")) {
        fields(v, {"node", "device", "mappingEpoch", "clockEpoch", "inputs", "ring", "capacity", "epochLedger"});
        capacity = positive(v, "capacity", 65536);
        std::set<std::string> codes;
        for (auto &value : field(v, "inputs").asArray().values) {
            fields(*value, {"segment", "points"});
            auto segment = text(*value, "segment");
            if (!segment.empty() && segment.front() == '/')
                segment.erase(0, 1);
            require(identifier(segment));
            Input input{"/" + segment, {}};
            require(input.name.rfind("/gz_sas_", 0) != 0);
            std::set<std::uint32_t> indices;
            for (auto &point : field(*value, "points").asArray().values) {
                fields(*point, {"index", "code", "maxAgeMs"});
                std::uint32_t i = integer(*point, "index", UINT32_MAX);
                std::uint32_t age = positive(*point, "maxAgeMs", UINT32_MAX);
                auto code = id(*point, "code");
                require(code.size() < 64 && indices.insert(i).second && codes.insert(code).second);
                input.points.push_back({i, age, code, kMaxLatestSlots, {}});
            }
            require(!input.points.empty());
            inputs.push_back(std::move(input));
        }
        count = codes.size();
        auto name = text(v, "ring"), ledger = text(v, "epochLedger");
        require(count && count <= capacity && name.rfind("/gz_sas_", 0) == 0 &&
                name.size() >= 9 && name.size() <= 180 && name.find_first_not_of(
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-", 1) == name.npos);
        Fd file;
        ledgerFile(file, ledger);
        if (!validate)
            ring = StationAtomicSampleRing::createPublisher(name, capacity, identity, ledger, 65536);
    }
    void pump() {
        if (ring->freeSlots() < count)
            return;
        if (!epoch || seq + count > 65536) {
            epoch = ring->beginSnapshot(mapping, clock);
            seq = 0;
        }
        for (auto &input : inputs) {
            bool available = input.sample();
            for (auto &p : input.points) {
                Record r{};
                r.sourceId = identity;
                copyId(r.pointCode, p.point);
                r.receivedMonotonicMs = stationMonotonicMs();
                r.receivedWallMs = stationWallMs();
                r.sampleSeq = ++seq;
                r.sourceEpoch = epoch;
                r.mappingEpoch = mapping;
                r.clockEpoch = clock;
                r.quality = static_cast<int>(project(r, p, available));
                if (ring->publish(r) != StationRingResult::Ok) {
                    epoch = 0;
                    return;
                }
            }
        }
    }
};
} // namespace
void runStationMpstBridge(const std::string &path, bool validate, bool once) {
    auto v = config(path);
    fields(v, {"intervalMs", "channels"});
    int interval = positive(v, "intervalMs", 60000);
    std::vector<Channel> channels;
    std::set<std::string> names, ledgers;
    for (auto &c : field(v, "channels").asArray().values) {
        require(names.insert(text(*c, "ring")).second && ledgers.insert(text(*c, "epochLedger")).second);
        channels.emplace_back(*c, validate);
    }
    require(!channels.empty() && channels.size() <= 64);
    if (!validate) {
        do {
            for (auto &c : channels)
                c.pump();
            if (once) {
                // The publisher owns the shm name. Allow a concurrent reader to attach and drain
                // this single snapshot before destruction retires the generation and unlinks it.
                auto until = stationMonotonicMs() + 2000;
                while (!stopping && stationMonotonicMs() < until &&
                       std::any_of(channels.begin(), channels.end(), [](const auto &c) {
                           return c.ring->freeSlots() != c.capacity;
                       }))
                    poll(nullptr, 0, 10);
                break;
            }
            poll(nullptr, 0, interval);
        } while (!stopping);
    }
}
} // namespace edge_gateway
