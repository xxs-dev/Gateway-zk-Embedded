#include "edge_gateway/station_v11_projector.hpp"
#include <stdexcept>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace edge_gateway {
struct alignas(64) StationSupplyPage {
    std::atomic<std::uint64_t> magic{0}, revision{0}, clockEpoch{0}, guardAlive{0};
    std::atomic<std::int64_t> start{0}, permitDeadlineMonotonicMs{0};
};
static_assert(sizeof(StationSupplyPage) == 64 && std::atomic<std::int64_t>::is_always_lock_free);
namespace {
constexpr std::uint64_t magic = 0x315047535a47;
std::shared_ptr<StationSupplyPage> mapPage(const std::string &segment, std::uint32_t index, bool writer) {
#ifndef _WIN32
    if (segment.size() < 2 || segment.front() != '/' || segment.find('/', 1) != segment.npos)
        throw std::invalid_argument("invalid station store name");
    auto name = "/gz_gate1_" + std::to_string(index) + "_" + segment.substr(1);
    // Dedicated, commissioned namespace. Never truncate or replace a live/unknown object.
    int fd = -1;
    bool fresh = false;
    if (writer) {
        fd = shm_open(name.c_str(), O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
        fresh = fd >= 0;
        if (!fresh && errno != EEXIST)
            throw std::runtime_error("cannot create supply page");
    }
    if (fd < 0)
        fd = shm_open(name.c_str(), (writer ? O_RDWR : O_RDONLY) | O_CLOEXEC, 0);
    if (fd < 0)
        return {};
    struct stat st{};
    if ((writer && flock(fd, LOCK_EX | LOCK_NB) < 0) || (fresh && ftruncate(fd, sizeof(StationSupplyPage)) < 0) ||
        fstat(fd, &st) < 0 || st.st_size != sizeof(StationSupplyPage) || st.st_uid != geteuid() ||
        (st.st_mode & 0077)) {
        close(fd);
        return {};
    }
    auto mem =
        mmap(nullptr, sizeof(StationSupplyPage), writer ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        close(fd);
        return {};
    }
    auto p = static_cast<StationSupplyPage *>(mem);
    if (fresh) {
        new (p) StationSupplyPage{};
        p->magic.store(magic);
    }
    if (p->magic.load() != magic) {
        munmap(mem, sizeof(*p));
        close(fd);
        return {};
    }
    if (writer) {
        p->guardAlive.store(0);
        p->revision.fetch_add(1);
    }
    return {p, [fd, writer, name](StationSupplyPage *q) {
                if (writer) {
                    q->guardAlive.store(0);
                    shm_unlink(name.c_str());
                }
                munmap(q, sizeof(*q));
                close(fd);
            }};
#else
    (void)segment;
    (void)index;
    (void)writer;
    return {};
#endif
}
} // namespace
StationV11SupplyGate StationV11SupplyGate::publisher(const MemoryPointStore &store, std::uint32_t index) {
    StationV11SupplyGate g;
    g.storeName_ = store.segmentName();
    g.index_ = index;
    g.page_ = mapPage(g.storeName_, index, true);
    if (!g.page_)
        throw std::runtime_error("cannot own station outlet page");
    return g;
}
StationV11SupplyGate StationV11SupplyGate::openOutlet(const MemoryPointStore &store, std::uint32_t index) {
    StationV11SupplyGate g;
    g.storeName_ = store.segmentName();
    g.index_ = index;
    g.page_ = mapPage(g.storeName_, index, false);
    return g;
}
void StationV11SupplyGate::closePage() const {
    if (page_) {
        page_->guardAlive.store(0);
        page_->revision.fetch_add(1);
    }
}
void StationV11SupplyGate::commitPage(std::uint64_t epoch, std::int64_t start, std::int64_t deadline) const {
    page_->clockEpoch.store(epoch);
    page_->start.store(start);
    page_->permitDeadlineMonotonicMs.store(deadline);
    page_->guardAlive.store(1);
}
std::uint64_t StationV11SupplyGate::ticket(std::uint64_t epoch) const {
    if (!page_ || !epoch)
        return 0;
    auto version = page_->revision.load();
    if (!page_->guardAlive.load() || page_->clockEpoch.load() != epoch)
        return 0;
    const auto start = page_->start.load(), end = page_->permitDeadlineMonotonicMs.load(),
               now = stationMonotonicMs();
    return start >= 0 && now >= start && now < end && end - start <= 80 && page_->guardAlive.load() &&
                   page_->revision.load() == version
               ? version
               : 0;
}
bool StationV11SupplyGate::usableForSupply(std::uint64_t epoch) const { return ticket(epoch) != 0; }
Optional<StoredPointValue> StationV11SupplyGate::read(const MemoryPointStore &store, std::uint64_t epoch,
                                                      std::int64_t wall) const {
    auto key = ticket(epoch);
    if (!key || storeName_ != store.segmentName())
        return {};
    auto value = store.getLatestByIndex(index_, wall);
    if (!value || value->quality != 1 || value->stale || ticket(epoch) != key)
        return {};
    return value;
}
} // namespace edge_gateway
