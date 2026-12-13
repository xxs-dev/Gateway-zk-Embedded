#include "edge_gateway/station_atomic_sample_ring.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <system_error>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace edge_gateway {
namespace {
using Record = StationAtomicSampleRecord;
using Counter = std::atomic<std::uint64_t>;
static_assert(Counter::is_always_lock_free && sizeof(Counter) == 8 && std::numeric_limits<double>::is_iec559);
constexpr std::uint64_t segmentMagic = 0x31474e4952534153ULL;
struct alignas(64) Header {
    Counter ready{0};
    std::uint64_t capacity{};
    StationSourceId source{};
    alignas(64) Counter written{0};
    alignas(64) Counter returned{0};
    alignas(64) Counter generation{1}, readerCount{0}, sourceEpoch{0}, mappingEpoch{0}, clockEpoch{0};
};
struct Slot {
    std::uint64_t generation;
    Record sample;
};
static_assert(sizeof(Header) == 576 && alignof(Header) == 64);
static_assert(offsetof(Header, written) == 128 && offsetof(Header, returned) == 192 &&
              offsetof(Header, generation) == 256);
static_assert(sizeof(Slot) == 240 && alignof(Slot) == 8 && offsetof(Slot, sample) == 8);
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "SAS1 is little endian");
#elif !defined(_WIN32)
#error Cannot prove SAS1 byte order
#endif
std::size_t bytes(std::size_t n) {
    if (n == 0 || n > 65536)
        throw std::invalid_argument("invalid station ring capacity");
    return sizeof(Header) + n * sizeof(Slot);
}
template <size_t N> bool identifier(const char (&s)[N]) {
    const char *end = std::find(s, s + N, '\0');
    return end != s && end != s + N && std::all_of(end, s + N, [](char c) { return c == 0; });
}
bool identity(const StationSourceId &id) {
    return identifier(id.authenticatedNode) && identifier(id.logicalDevice);
}
std::uint32_t crc(const Record &r) {
    std::uint32_t c = ~0u;
    auto p = reinterpret_cast<const unsigned char *>(&r);
    for (std::size_t i = 0; i < offsetof(Record, payloadCrc32); ++i) {
        c ^= p[i];
        for (int b = 0; b < 8; ++b)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}
#ifndef _WIN32
void sysfail(const char *message) { throw std::system_error(errno, std::generic_category(), message); }
struct Fd {
    int n;
    ~Fd() {
        if (n >= 0)
            close(n);
    }
};
int claimLedger(const std::string &path) {
    Fd fd{open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (fd.n < 0)
        sysfail("open commissioned epoch ledger");
    struct stat st{};
    if (fstat(fd.n, &st) < 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & 0077) ||
        st.st_uid != geteuid())
        throw std::runtime_error("unsafe epoch ledger");
    if (flock(fd.n, LOCK_EX | LOCK_NB) < 0)
        sysfail("another station publisher owns epoch ledger");
    int n = fd.n;
    fd.n = -1;
    return n;
}
// One sparse byte of logical file length per reservation; a crash can skip, never reissue, a published epoch.
std::uint64_t advance(int fd, std::uint64_t requested = 0) {
    struct stat st{};
    if (fstat(fd, &st) < 0 || st.st_size < 0 || st.st_size >= INT64_MAX)
        throw std::runtime_error("unreadable epoch ledger");
    const auto previous = static_cast<std::uint64_t>(st.st_size);
    const auto next = requested ? requested : previous + 1;
    if (next <= previous || next > INT64_MAX)
        throw std::invalid_argument("reused or out-of-range source epoch");
    if (ftruncate(fd, static_cast<off_t>(next)) < 0 || fsync(fd) < 0)
        throw std::runtime_error("cannot durably reserve station epoch");
    return next;
}
void checkName(const std::string &name) {
    if (name.rfind("/gz_sas_", 0) != 0 || name.size() < 9 || name.size() > 180 ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-", 1) !=
            std::string::npos)
        throw std::invalid_argument("invalid station sample segment name");
}
#endif
} // namespace
std::uint64_t reserveStationEpoch(const std::string &ledger) {
#ifndef _WIN32
    Fd fd{claimLedger(ledger)};
    return advance(fd.n);
#else
    (void)ledger;
    throw std::runtime_error("station ledger unavailable");
#endif
}
void sealStationSample(Record &r) {
    r.magic = stationSampleMagic;
    r.schemaVersion = 1;
    r.recordLength = sizeof(r);
    r.payloadCrc32 = crc(r);
}
bool validStationFrame(const Record &r) {
    return r.magic == stationSampleMagic && r.schemaVersion == 1 && r.recordLength == sizeof(r) &&
           identity(r.sourceId) && identifier(r.pointCode) && r.mappingEpoch && r.sourceEpoch && r.sampleSeq &&
           r.clockEpoch && r.maxAgeMs && r.hasDeviceTs <= 1 && !(r.timeQuality & ~15u) && !r.reserved &&
           !r.reserved2 && r.receivedMonotonicMs >= 0 && r.payloadCrc32 == crc(r);
}
namespace {
std::int64_t sampleExpiry(const Record &r, std::uint32_t localMaxAgeMs) {
    if (r.quality != 1 || !std::isfinite(r.value) ||
        r.timeQuality != (ValueValid | SourceTimeTrusted | CrossNodeComparable) || !r.hasDeviceTs ||
        !r.authorityId || r.deviceTsMs <= 0 || r.receivedWallMs <= 0 || r.receivedMonotonicMs < 0)
        return 0;
    const auto error = (static_cast<std::int64_t>(r.errorBoundUs) + 999) / 1000;
    const auto age = r.receivedWallMs - r.deviceTsMs;
    const auto budget = static_cast<std::int64_t>(std::min(r.maxAgeMs, localMaxAgeMs)) - error;
    if (age < -error || age >= budget)
        return 0;
    const auto remaining = budget - std::max<std::int64_t>(age, 0);
    if (remaining <= 0 || r.receivedMonotonicMs > INT64_MAX - remaining)
        return 0;
    return r.receivedMonotonicMs + remaining;
}
} // namespace
std::optional<std::int64_t> stationSampleDeadline(const Record &r, std::uint32_t localMaxAgeMs) {
    const auto deadline = sampleExpiry(r, localMaxAgeMs);
    if (!deadline) return std::nullopt;
    return deadline;
}
struct StationAtomicSampleRing::Impl {
    std::shared_ptr<Header> h;
    unsigned mode = 0; // 0 both, 1 named publisher, 2 named reader
    std::string ownedName;
    int fd = -1, ledger = -1, publisherLease = -1;
    std::uint64_t active = 0, last = 0, seen = 0, readGen = 0;
    std::vector<Record> replay;
    std::size_t next = 0;
#ifndef _WIN32
    const pid_t owner = getpid();
#endif
    void checkProcess() const {
#ifndef _WIN32
        if (owner != getpid())
            throw std::logic_error("inherited station endpoint needs a fresh handshake");
#endif
    }
    void *storage(std::uint64_t i) {
        return reinterpret_cast<unsigned char *>(h.get()) + sizeof(Header) + (i % h->capacity) * sizeof(Slot);
    }
    Slot &slot(std::uint64_t i) { return *std::launder(static_cast<Slot *>(storage(i))); }
    void init(std::size_t n, const StationSourceId &source, std::size_t proofCapacity) {
        if (!identity(source))
            throw std::invalid_argument("unbound station source");
        new (h.get()) Header{};
        h->capacity = n;
        h->source = source;
        for (std::size_t i = 0; i < n; ++i)
            new (storage(i)) Slot{};
        if (!proofCapacity || proofCapacity > 1048576)
            throw std::invalid_argument("invalid station epoch key budget");
        replay.resize(proofCapacity);
        h->ready.store(segmentMagic, std::memory_order_release);
    }
    StationRingResult gap(StationRingResult reason) {
        if (active && h->generation.load() == active)
            h->generation.fetch_add(1); // revoke previously handed-out copies
        active = 0;
        return reason;
    }
    ~Impl() {
#ifndef _WIN32
        if (owner == getpid() && h && (mode == 2 || active))
            h->generation.fetch_add(1);
        if (owner == getpid() && !ownedName.empty())
            shm_unlink(ownedName.c_str());
        if (fd >= 0)
            close(fd);
        if (ledger >= 0)
            close(ledger);
        if (publisherLease >= 0)
            close(publisherLease);
#endif
    }
};
StationAtomicSampleRing::StationAtomicSampleRing(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
StationAtomicSampleRing::~StationAtomicSampleRing() = default;
StationAtomicSampleRing::StationAtomicSampleRing(std::size_t n, const StationSourceId &source,
                                                 const std::string &ledger, std::size_t proofCapacity)
    : impl_(new Impl) {
#ifndef _WIN32
    impl_->ledger = claimLedger(ledger);
#else
    (void)ledger;
    throw std::runtime_error("station ledger unavailable");
#endif
    auto p = static_cast<Header *>(::operator new(bytes(n), std::align_val_t{alignof(Header)}));
    impl_->h = {p, [](Header *h) { ::operator delete(h, std::align_val_t{alignof(Header)}); }};
    impl_->init(n, source, proofCapacity);
}
std::unique_ptr<StationAtomicSampleRing>
StationAtomicSampleRing::createPublisher(const std::string &name, std::size_t n, const StationSourceId &source,
                                         const std::string &ledger, std::size_t proofCapacity) {
#ifndef _WIN32
    checkName(name);
    auto size = bytes(n);
    auto p = std::make_unique<Impl>();
    p->ledger = claimLedger(ledger);
    // Stable per-name lease, independent of the replaceable data inode and its reader lock.
    // Bind it to the commissioned durable ledger: a different ledger must never reset sourceEpoch.
    const auto leaseName = name + ".publisher";
    p->publisherLease = shm_open(leaseName.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    struct stat owner{}, epochFile{};
    if (p->publisherLease < 0 || flock(p->publisherLease, LOCK_EX | LOCK_NB) < 0 ||
        fstat(p->publisherLease, &owner) < 0 || fstat(p->ledger, &epochFile) < 0 || owner.st_uid != geteuid() ||
        (owner.st_mode & 0077))
        throw std::runtime_error("cannot own station publisher lease");
    std::uint64_t identity[2]{epochFile.st_dev, epochFile.st_ino}, stored[2]{};
    if (!owner.st_size) {
        if (pwrite(p->publisherLease, identity, sizeof(identity), 0) != sizeof(identity))
            sysfail("bind station ledger");
    } else if (owner.st_size != sizeof(identity) ||
               pread(p->publisherLease, stored, sizeof(stored), 0) != sizeof(stored) ||
               std::memcmp(identity, stored, sizeof(stored))) {
        throw std::runtime_error("station publisher ledger changed");
    }
    Fd orphan{shm_open(name.c_str(), O_RDWR | O_CLOEXEC, 0)};
    if (orphan.n >= 0) {
        struct stat st{};
        if (fstat(orphan.n, &st) < 0 || st.st_uid != geteuid() || (st.st_mode & 0077))
            throw std::runtime_error("unsafe station orphan");
        if (st.st_size >= static_cast<off_t>(sizeof(Header))) {
            auto mem = mmap(nullptr, sizeof(Header), PROT_READ | PROT_WRITE, MAP_SHARED, orphan.n, 0);
            if (mem == MAP_FAILED)
                sysfail("map orphan header");
            auto h = static_cast<Header *>(mem);
            if (h->ready.load() == segmentMagic) {
                if (h->sourceEpoch.load() > static_cast<std::uint64_t>(epochFile.st_size) ||
                    std::memcmp(&h->source, &source, sizeof(source))) {
                    munmap(mem, sizeof(Header));
                    throw std::runtime_error("orphan identity or epoch ledger mismatch");
                }
                h->generation.fetch_add(1); // revoke before marking retired: takeover itself can be killed
                h->ready.store(0);
            }
            munmap(mem, sizeof(Header));
        }
        if (shm_unlink(name.c_str()) < 0)
            sysfail("retire orphan ring");
    } else if (errno != ENOENT)
        sysfail("inspect station orphan");
    p->fd = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (p->fd < 0)
        sysfail("exclusive station segment");
    p->ownedName = name;
    p->mode = 1;
    if (flock(p->fd, LOCK_EX | LOCK_NB) < 0 || ftruncate(p->fd, size) < 0)
        sysfail("size station segment");
    auto m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, p->fd, 0);
    if (m == MAP_FAILED)
        sysfail("map station publisher");
    p->h = {static_cast<Header *>(m), [size](Header *h) { munmap(h, size); }};
    p->init(n, source, proofCapacity);
    if (flock(p->fd, LOCK_UN) < 0)
        sysfail("unlock initialized segment");
    return std::unique_ptr<StationAtomicSampleRing>(new StationAtomicSampleRing(std::move(p)));
#else
    throw std::runtime_error("POSIX station segment unavailable");
#endif
}
std::unique_ptr<StationAtomicSampleRing> StationAtomicSampleRing::openReader(const std::string &name,
                                                                             const StationSourceId &expected) {
#ifndef _WIN32
    checkName(name);
    auto p = std::make_unique<Impl>();
    p->fd = shm_open(name.c_str(), O_RDWR | O_CLOEXEC, 0);
    if (p->fd < 0 || flock(p->fd, LOCK_EX | LOCK_NB) < 0)
        sysfail("claim station reader");
    struct stat st{};
    if (fstat(p->fd, &st) < 0 || st.st_size < static_cast<off_t>(bytes(1)) ||
        st.st_size > static_cast<off_t>(bytes(65536)) || st.st_uid != geteuid() || (st.st_mode & 0077))
        throw std::runtime_error("invalid station segment");
    auto size = static_cast<size_t>(st.st_size);
    auto m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, p->fd, 0);
    if (m == MAP_FAILED)
        sysfail("map station reader");
    p->h = {static_cast<Header *>(m), [size](Header *h) { munmap(h, size); }};
    if (p->h->ready.load(std::memory_order_acquire) != segmentMagic || bytes(p->h->capacity) != size ||
        std::memcmp(&p->h->source, &expected, sizeof(expected)))
        throw std::runtime_error("station segment identity/ABI mismatch");
    p->mode = 2;
    auto ring = std::unique_ptr<StationAtomicSampleRing>(new StationAtomicSampleRing(std::move(p)));
    if (ring->impl_->h->readerCount.fetch_add(1))
        ring->readerRestart();
    return ring;
#else
    throw std::runtime_error("POSIX station segment unavailable");
#endif
}
std::uint64_t StationAtomicSampleRing::publishedCount() const { return impl_->h->written.load(std::memory_order_acquire); }
std::uint64_t StationAtomicSampleRing::generation() const { return impl_->h->generation.load(); }
std::uint64_t StationAtomicSampleRing::beginSnapshot(std::uint64_t mapping, std::uint64_t clock) {
    return handshake(mapping, clock, 0);
}
std::uint64_t StationAtomicSampleRing::beginRemoteSnapshot(const StationSourceId &peer, std::uint64_t requested,
                                                           std::uint64_t mapping, std::uint64_t clock) {
    if (!requested || std::memcmp(&peer, &impl_->h->source, sizeof(peer)))
        throw std::invalid_argument("unbound remote epoch");
    return handshake(mapping, clock, requested);
}
std::uint64_t StationAtomicSampleRing::handshake(std::uint64_t mapping, std::uint64_t clock,
                                                 std::uint64_t requested) {
    auto &p = *impl_;
    p.checkProcess();
    if (p.mode == 2 || !mapping || !clock || mapping < p.h->mappingEpoch || clock < p.h->clockEpoch)
        throw std::invalid_argument("invalid station handshake");
#ifndef _WIN32
    auto epoch = advance(p.ledger, requested);
    p.active = p.h->generation.fetch_add(1) + 1;
    p.h->mappingEpoch = mapping;
    p.h->sourceEpoch = epoch;
    p.h->clockEpoch = clock;
    p.last = 0;
    p.next = 0;

    return epoch;
#else
    throw std::runtime_error("station ledger unavailable");
#endif
}
StationRingResult StationAtomicSampleRing::publish(Record r) {
    sealStationSample(r);
    return publishFrame(&r, sizeof(r));
}
StationRingResult StationAtomicSampleRing::publishFrame(const void *frame, std::size_t len) {
    auto &p = *impl_;
    p.checkProcess();
    if (p.mode == 2)
        throw std::logic_error("reader cannot publish");
    if (!p.active || generation() != p.active)
        return StationRingResult::Gap;
    Record r{};
    if (!frame || len != sizeof(r))
        return p.gap(StationRingResult::Invalid);
    std::memcpy(&r, frame, len);
    if (!validStationFrame(r) || std::memcmp(&r.sourceId, &p.h->source, sizeof(r.sourceId)))
        return p.gap(StationRingResult::Invalid);
    return commit(r, r);
}
StationRingResult StationAtomicSampleRing::ingestAuthenticatedFrame(const StationSourceId &peer, const void *frame,
                                                                    std::size_t length, std::int64_t mono,
                                                                    std::int64_t wall) {
    auto &p = *impl_;
    p.checkProcess();
    if (p.mode == 2)
        throw std::logic_error("reader cannot publish");
    if (!p.active || generation() != p.active)
        return StationRingResult::Gap;
    if (!frame || length != sizeof(Record) || std::memcmp(&peer, &p.h->source, sizeof(peer)))
        return p.gap(StationRingResult::Invalid);
    Record wire{};
    std::memcpy(&wire, frame, sizeof(wire));
    if (!validStationFrame(wire) || std::memcmp(&peer, &wire.sourceId, sizeof(peer)))
        return p.gap(StationRingResult::Invalid);
    Record local = wire;
    local.receivedMonotonicMs = mono;
    local.receivedWallMs = wall;
    // Old identical payloads must be ignored, never restamped into the ring even after their original TTL.
    if (wire.sampleSeq > p.last && !stationSampleDeadline(local))
        return p.gap(StationRingResult::Invalid);
    sealStationSample(local);
    return commit(local, wire);
}
StationRingResult StationAtomicSampleRing::commit(const Record &r, const Record &replayKey) {
    auto &p = *impl_;
    p.checkProcess();
    if (r.sourceEpoch != p.h->sourceEpoch || r.mappingEpoch != p.h->mappingEpoch ||
        r.clockEpoch != p.h->clockEpoch)
        return p.gap(StationRingResult::Gap);
    if (r.sampleSeq <= p.last) {
        auto end = p.replay.begin() + p.next;
        auto key = std::lower_bound(p.replay.begin(), end, r.sampleSeq,
                                    [](const Record &a, std::uint64_t seq) { return a.sampleSeq < seq; });
        if (key != end && !std::memcmp(&*key, &replayKey, sizeof(r)))
            return StationRingResult::Duplicate;
        return p.gap(StationRingResult::Conflict);
    }
    // Never evict equality evidence for a live epoch. Rotate under a new snapshot at the configured budget.
    if (p.next == p.replay.size())
        return p.gap(StationRingResult::Gap);
    auto w = p.h->written.load(std::memory_order_relaxed);
    if (w == UINT64_MAX || w - p.h->returned.load(std::memory_order_acquire) >= p.h->capacity)
        return p.gap(StationRingResult::Gap);
    p.slot(w) = {p.active, r};
    p.h->written.store(w + 1, std::memory_order_release);
    p.replay[p.next] = replayKey;
    ++p.next;
    p.last = r.sampleSeq;
    return StationRingResult::Ok;
}
#ifdef __linux__
std::size_t StationAtomicSampleRing::freeSlots() const {
    auto &p = *impl_;
    p.checkProcess();
    if (p.mode == 2)
        throw std::logic_error("publisher only");
    const auto used = publishedCount() - p.h->returned.load(std::memory_order_acquire);
    return used < p.h->capacity ? p.h->capacity - used : 0;
}
StationRingResult StationAtomicSampleRing::Observer::read(const std::string &name, const StationSourceId &source,
                                                          StationAtomicSampleRecord &out) {
    checkName(name);
    Fd fd{shm_open(name.c_str(), O_RDONLY | O_CLOEXEC, 0)};
    struct stat st{};
    if (fd.n < 0 || fstat(fd.n, &st) || st.st_size < static_cast<off_t>(bytes(2)) ||
        st.st_size > static_cast<off_t>(bytes(65536)) || st.st_uid != geteuid() || (st.st_mode & 0077))
        return StationRingResult::Invalid;
    auto m = mmap(nullptr, sizeof(Header), PROT_READ, MAP_SHARED, fd.n, 0);
    if (m == MAP_FAILED)
        return StationRingResult::Invalid;
    auto unmap = [](const Header *h) { munmap(const_cast<Header *>(h), sizeof(Header)); };
    std::unique_ptr<const Header, decltype(unmap)> h(static_cast<const Header *>(m), unmap);
    if (h->ready.load() != segmentMagic || std::memcmp(&h->source, &source, sizeof(source)) ||
        bytes(h->capacity) != static_cast<std::size_t>(st.st_size))
        return StationRingResult::Invalid;
    auto g = h->generation.load(), current = h->sourceEpoch.load(), written = h->written.load();
    if (st.st_ino != inode) {
        inode = st.st_ino;
        cursor = 0;
    }
    if (cursor == written)
        return StationRingResult::Empty;
    // The slot at written % capacity may already be changing even before the release-store.
    if (cursor > written || written - cursor >= h->capacity) {
        cursor = written >= h->capacity ? written - h->capacity + 1 : 0;
        return StationRingResult::Gap;
    }
    const auto i = cursor++;
    Slot s{};
    if (pread(fd.n, &s, sizeof(s), sizeof(Header) + i % h->capacity * sizeof(Slot)) != sizeof(s) ||
        h->written.load() - i >= h->capacity || s.generation != g || s.sample.sourceEpoch != current ||
        s.sample.mappingEpoch != h->mappingEpoch.load() || s.sample.clockEpoch != h->clockEpoch.load() ||
        std::memcmp(&source, &s.sample.sourceId, sizeof(source)) || !validStationFrame(s.sample) ||
        h->generation.load() != g || h->ready.load() != segmentMagic)
        return StationRingResult::Gap;
    out = s.sample;
    return StationRingResult::Ok;
}
#endif
void StationAtomicSampleRing::readerRestart() {
    auto &p = *impl_;
    p.checkProcess();
    if (p.mode == 1)
        throw std::logic_error("publisher cannot release slots");
    auto discardTo = p.h->written.load(std::memory_order_acquire);
    p.h->generation.fetch_add(1);
    p.h->returned.store(discardTo, std::memory_order_release);
    p.readGen = 0;
    p.seen = 0;
}
StationRingResult StationAtomicSampleRing::consume(CommittedStationSample &out) {
    auto &p = *impl_;
    p.checkProcess();
    if (p.mode == 1)
        throw std::logic_error("publisher cannot consume");
    out = {};
    auto i = p.h->returned.load(std::memory_order_relaxed);
    auto g = generation();
    if (i == p.h->written.load(std::memory_order_acquire))
        return p.readGen && p.readGen != g ? StationRingResult::Gap : StationRingResult::Empty;
    const auto slot = p.slot(i); // still owned; do not release until validation has finished
    auto result = StationRingResult::Gap;
    if (slot.generation == g) {
        const auto &r = slot.sample;
        if (!validStationFrame(r) || std::memcmp(&r.sourceId, &p.h->source, sizeof(r.sourceId)) ||
            r.sourceEpoch != p.h->sourceEpoch || r.mappingEpoch != p.h->mappingEpoch ||
            r.clockEpoch != p.h->clockEpoch || (p.readGen == g && r.sampleSeq <= p.seen)) {
            p.h->generation.compare_exchange_strong(g, g + 1);
            result = StationRingResult::Invalid;
        } else if (generation() == g) {
            p.seen = r.sampleSeq;
            p.readGen = g;
            out.record_ = r;
            out.watermark_ = g;
            out.generation_ = {p.h, &p.h->generation};
            result = StationRingResult::Ok;
        }
    }
    p.h->returned.store(i + 1, std::memory_order_release);
    return result;
}
bool StationMultiPointView::usable(std::int64_t now) const {
    for (const auto &p : points_) {
        const auto deadline = sampleExpiry(p.sample.record(), p.localMaxAgeMs);
        if (!p.sample.current() || !deadline || now < p.sample.record().receivedMonotonicMs || now >= deadline ||
            now >= p.permit.deadline() || !p.authority ||
            !p.authority->usable(p.permit, p.sample.record().clockEpoch, p.sample.record().receivedMonotonicMs,
                                 deadline))
            return false;
    }
    return !points_.empty();
}
std::optional<StationMultiPointView> StationMultiPointView::freeze(std::vector<PermittedStationPoint> points,
                                                                   std::int64_t now, std::uint32_t skew,
                                                                   std::uint32_t budget) {
    StationMultiPointView v;
    v.points_ = std::move(points);
    if (!v.usable(now))
        return {};
    for (const auto &point : v.points_)
        if (point.sample.record().errorBoundUs > budget)
            return {};
    for (size_t i = 0; i < v.points_.size(); ++i)
        for (size_t j = 0; j < i; ++j) {
            const auto &a = v.points_[i].sample.record(), &b = v.points_[j].sample.record();
            if ((!std::memcmp(&a.sourceId, &b.sourceId, sizeof(a.sourceId)) &&
                 (!std::strcmp(a.pointCode, b.pointCode) || a.sourceEpoch != b.sourceEpoch ||
                  a.clockEpoch != b.clockEpoch)) ||
                a.authorityId != b.authorityId || a.mappingEpoch != b.mappingEpoch)
                return {};
            const auto error = static_cast<std::uint64_t>(a.errorBoundUs) + b.errorBoundUs;
            const auto delta = static_cast<std::uint64_t>(std::max(a.deviceTsMs, b.deviceTsMs) -
                                                          std::min(a.deviceTsMs, b.deviceTsMs));
            if (error > budget || delta > skew || 1000 * delta + error > 1000ULL * skew)
                return {};
        }
    return v;
}
} // namespace edge_gateway
