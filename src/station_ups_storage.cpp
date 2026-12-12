#include "edge_gateway/station_ups_storage.hpp"
#include <atomic>
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <sstream>
#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace edge_gateway {
namespace fs = std::filesystem;
bool validUpsBoot(const std::string &b) {
    if (b.size() != 36 || b == "00000000-0000-0000-0000-000000000000")
        return false;
    for (size_t i = 0; i < b.size(); ++i) {
        const char c = b[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-')
                return false;
        } else if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f'))
            return false;
    }
    return true;
}
bool validUpsLatch(const std::string &bytes) {
    std::string tag, b, r, t;
    std::istringstream s(bytes);
    if (!(s >> tag >> b >> r >> t) || tag != "UPS1" || !validUpsBoot(b) ||
        !(r == "Low" || r == "DualLow" || r == "EstimateExpired" || r == "RuntimeCritical"))
        return false;
    std::uint64_t tick{};
    auto v = std::from_chars(t.data(), t.data() + t.size(), tick);
    return v.ec == std::errc{} && bytes == "UPS1 " + b + " " + r + " " + std::to_string(tick) + "\n";
}
UpsLatchStore::~UpsLatchStore() { revoke(); }
#ifdef __linux__
namespace {
struct Fd {
    int n;
    ~Fd() {
        if (n >= 0)
            close(n);
    }
};
bool leaf(const std::string &s) { return !s.empty() && s != "." && s != ".." && s.find('/') == s.npos; }
bool trusted(int fd, bool directory, bool allowSticky = false) {
    struct stat s{};
    if (fd < 0 || fstat(fd, &s) || (s.st_uid != 0 && s.st_uid != geteuid()))
        return false;
    if (directory)
        return S_ISDIR(s.st_mode) &&
               (!(s.st_mode & 0022) || (allowSticky && s.st_uid == 0 && (s.st_mode & S_ISVTX)));
    return S_ISREG(s.st_mode) && s.st_nlink == 1 && !(s.st_mode & 0022);
}
// Called only with the exclusive ordering lock held. Never follow a final name, including a prior temp.
bool replaceAt(int dir, const std::string &name, const std::string &bytes) {
    static std::atomic<unsigned long> counter{0};
    const auto tmp = ".ups-tmp-" + std::to_string(getpid()) + "-" + std::to_string(++counter);
    Fd f{openat(dir, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
    if (f.n < 0)
        return false;
    bool ok = write(f.n, bytes.data(), bytes.size()) == ssize_t(bytes.size()) && fsync(f.n) == 0 &&
              renameat(dir, tmp.c_str(), dir, name.c_str()) == 0;
    if (!ok)
        unlinkat(dir, tmp.c_str(), 0);
    return ok;
}
} // namespace
StationDirectory::StationDirectory(const std::string &p, bool fixture, bool createLeaf) : fixture_(fixture) {
    const fs::path path(p);
    if (!path.is_absolute())
        return;
    const int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    Fd current{open("/", flags)};
    auto relative = path.relative_path();
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        const auto &part = *it;
        if (!leaf(part.string()) || current.n < 0)
            return;
        int next = openat(current.n, part.c_str(), flags);
        if (next < 0 && errno == ENOENT && createLeaf && std::next(it) == relative.end()) {
            if (mkdirat(current.n, part.c_str(), 0755) && errno != EEXIST)
                return;
            next = openat(current.n, part.c_str(), flags);
        }
        close(current.n);
        current.n = next;
        if (!trusted(next, true, fixture))
            return;
        struct stat st{};
        if (!fixture && (fstat(next, &st) || st.st_uid != 0))
            return;
    }
    if (trusted(current.n, true)) {
        fd_ = current.n;
        current.n = -1;
    }
}
StationDirectory::~StationDirectory() {
    if (fd_ >= 0)
        close(fd_);
}
std::string StationDirectory::read(const std::string &name) const {
    if (!leaf(name))
        return {};
    Fd f{openat(fd_, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
    struct stat st{};
    char buf[2049];
    if (!trusted(f.n, false) || fstat(f.n, &st) || (!fixture_ && st.st_uid != 0) || st.st_size <= 0 ||
        st.st_size >= ssize_t(sizeof buf))
        return {};

    auto count = ::read(f.n, buf, sizeof buf);
    return count == st.st_size ? std::string(buf, count) : std::string{};
}
int StationDirectory::lock(const char *name, bool nonblock, bool shared) const {
    if (!name || !leaf(name))
        return -1;
    int fd = openat(fd_, name, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_CREAT, 0600);
    if (fd < 0)
        return -1;
    struct stat st{};
    if (trusted(fd, false) && !fstat(fd, &st) && (fixture_ || st.st_uid == 0) &&
        flock(fd, (shared ? LOCK_SH : LOCK_EX) | (nonblock ? LOCK_NB : 0)) == 0)
        return fd;
    close(fd);
    return -1;
}
UpsLatchStore::UpsLatchStore(const std::string &p, const std::string &boot,
                             const std::string &runDirectory, std::function<bool(int)> sync)
    : directory_(fs::path(p).parent_path().string(),
                 p != "/opt/modbus-gateway/data/station-ups-shutdown.lock"),
      run_(runDirectory, runDirectory != stationUpsRunDirectory, true), boot_(boot),
      name_(fs::path(p).filename().string()),
      sync_(sync ? std::move(sync) : [](int fd) { return fsync(fd) == 0; }) {}
UpsMarker UpsLatchStore::durable() const {
    if (directory_.fd() < 0 || !leaf(name_))
        return {LatchState::Unavailable, {}};
    UpsMarker result{LatchState::Absent, {}};
    for (const auto &n : {name_, name_ + ".pending"}) {
        struct stat st{};
        if (fstatat(directory_.fd(), n.c_str(), &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT)
                continue;
            return {LatchState::Invalid, {}};
        }
        if (!S_ISREG(st.st_mode))
            return {LatchState::Invalid, {}};
        auto data = directory_.read(n);
        if (!validUpsLatch(data) || result.state != LatchState::Absent)
            return {LatchState::Invalid, {}};
        result = {LatchState::Valid, std::move(data)};
    }
    return result;
}
// UPSR1 records are local to one kernel boot. Malformed and untrusted records never expire by guess.
LatchState UpsLatchStore::runtime() const {
    if (run_.fd() < 0 || !validUpsBoot(boot_))
        return LatchState::Unavailable;
    struct stat st{};
    if (fstatat(run_.fd(), stationUpsRuntimeLatch, &st, AT_SYMLINK_NOFOLLOW))
        return errno == ENOENT ? LatchState::Absent : LatchState::Invalid;
    if (!S_ISREG(st.st_mode))
        return LatchState::Invalid;
    const auto bytes = run_.read(stationUpsRuntimeLatch);
    if (bytes.size() != 43)
        return LatchState::Invalid;
    const auto id = bytes.substr(6, 36);
    if (!validUpsBoot(id) || bytes != "UPSR1 " + id + "\n")
        return LatchState::Invalid;
    return id == boot_ ? LatchState::RuntimeOnly : LatchState::Absent;
}
bool UpsLatchStore::fenceRuntime() const {
    const auto state = runtime();
    return state == LatchState::RuntimeOnly ||
           (state == LatchState::Absent && replaceAt(run_.fd(), stationUpsRuntimeLatch, "UPSR1 " + boot_ + "\n"));
}
UpsMarker UpsLatchStore::inspectLocked() const {
    auto live = runtime();
    if (live == LatchState::Invalid || live == LatchState::Unavailable)
        return {live, {}};
    auto disk = durable();
    if (live == LatchState::RuntimeOnly && (disk.state == LatchState::Absent || disk.state == LatchState::Unavailable))
        return {live, {}};
    return disk;
}
UpsMarker UpsLatchStore::inspect() const {
    Fd guard{run_.lock("station-ups-latch.lock", false, true)};
    return guard.n >= 0 ? inspectLocked() : UpsMarker{LatchState::Unavailable, {}};
}
void UpsLatchStore::revoke() {
    if (permitFd_ < 0)
        return;
    Fd guard{run_.lock("station-ups-latch.lock", false)};
    releasePermit();
}
void UpsLatchStore::releasePermit() {
    // Closing the held inode works even when neither filesystem can accept another byte.
    if (permitFd_ >= 0)
        close(permitFd_);
    permitFd_ = -1;
}
bool UpsLatchStore::permit(std::uint64_t now, std::uint64_t until, bool ready) {
    if (permitFd_ >= 0 && ready == ready_ && permitUntil_ > now && permitUntil_ <= until &&
        (permitUntil_ == until || permitUntil_ - now > 500))
        return true;
    Fd guard{run_.lock("station-ups-latch.lock", false)};
    releasePermit();
    if (guard.n < 0 || until <= now || inspectLocked().state != LatchState::Absent)
        return false;
    permitUntil_ = std::min(now + 2000, until);
    ready_ = ready;
    const auto file = name_ + ".permit";
    const auto bytes = "ALLOW1 " + boot_ + " " + std::to_string(now) + " " + std::to_string(permitUntil_) +
                       (ready ? " 1\n" : " 0\n");
    if (!replaceAt(directory_.fd(), file, bytes) || fsync(directory_.fd()) ||
        !replaceAt(run_.fd(), file, bytes) || fsync(run_.fd()))
        return false;
    permitFd_ = run_.lock(file.c_str(), true);
    return permitFd_ >= 0;
}
unsigned UpsLatchStore::record(const std::string &suffix, const std::string &bytes) const {
    Fd guard{run_.lock("station-ups-latch.lock", false)};
    if (guard.n < 0 || !leaf(name_))
        return 0;
    unsigned copies = 0;
    for (int dir : {directory_.fd(), run_.fd()})
        if (dir >= 0 && replaceAt(dir, name_ + suffix, bytes) && fsync(dir) == 0)
            ++copies;
    return copies;
}
unsigned UpsLatchStore::rememberOutage(std::uint64_t since) const {
    return record(".outage", "OFF1 " + boot_ + " " + std::to_string(since) + "\n");
}
unsigned UpsLatchStore::checkpoint(const std::string &event, unsigned next) const {
    if (!validUpsLatch(event) || next < 1 || next > 6)
        return 0;
    return record(".phase", "STEP1 " + std::to_string(next) + " " + event);
}
UpsProgress UpsLatchStore::beginSession(const UpsMarker &marker) const {
    UpsProgress result;
    Fd guard{run_.lock("station-ups-latch.lock", false)};
    if (guard.n < 0) {
        result.uncertain = true;
        return result;
    }
    // A lost supervisor cannot prove that mains stayed up while it was absent. Mark its
    // presence before first admission, so even a later double write failure cannot erase that gap.
    bool prior = false;
    unsigned sessions = 0;
    const auto session = name_ + ".session";
    for (const auto *dir : {&directory_, &run_}) {
        struct stat st{};
        auto previous = dir->read(session);
        if (previous == boot_ || (!previous.empty() && !validUpsBoot(previous)))
            prior = true;
        if (previous == boot_ || (replaceAt(dir->fd(), session, boot_) && fsync(dir->fd()) == 0))
            ++sessions;
        if (fstatat(dir->fd(), (name_ + ".outage").c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) {
            auto raw = dir->read(name_ + ".outage");
            std::istringstream stream(raw);
            std::string tag, boot;
            std::uint64_t tick;
            if (!(stream >> tag >> boot >> tick) || !validUpsBoot(boot) ||
                raw != "OFF1 " + boot + " " + std::to_string(tick) + "\n")
                result.uncertain = true;
            else if (boot == boot_ && (!result.outage || tick < *result.outage))
                result.outage = tick;
        } else if (errno != ENOENT)
            result.uncertain = true;
    }
    readPhases(result, marker);
    if (!result.outage && (prior || sessions < 2))
        result.uncertain = true;
    return result;
}
void UpsLatchStore::readPhases(UpsProgress &result, const UpsMarker &marker) const {
    // A single media fence is enough to start local shutdown. Therefore the durable
    // latch cannot filter the other medium's event, even if it records cancellation.
    auto tick = [](const std::string &event) { return std::stoull(event.substr(event.rfind(' ') + 1)); };
    for (const auto *dir : {&directory_, &run_}) {
        const auto raw = dir->read(name_ + ".phase");
        if (raw.size() < 9 || raw.compare(0, 6, "STEP1 ") || raw[6] < '1' || raw[6] > '6' || raw[7] != ' ')
            continue;
        const auto event = raw.substr(8);
        if (!validUpsLatch(event) || event.substr(5, 36) != boot_)
            continue;
        if (!result.event.empty() && result.event != event) {
            result.conflict = true;
            if (tick(event) < tick(result.event))
                continue;
            result.next = 0;
        }
        result.event = event;
        result.next = std::max(result.next, unsigned(raw[6] - '0'));
    }
    if (!result.event.empty() && marker.state == LatchState::Valid && marker.bytes != result.event)
        result.conflict = true;
}
bool UpsLatchStore::forgetProgress() const {
    for (int dir : {directory_.fd(), run_.fd()}) {
        for (const auto *suffix : {".outage", ".phase"})
            if (unlinkat(dir, (name_ + suffix).c_str(), 0) && errno != ENOENT)
                return false;
        if (fsync(dir))
            return false;
    }
    return true;
}
bool UpsLatchStore::confirmUnlatched(const std::function<bool()> &validate) const {
    Fd guard{run_.lock("station-ups-latch.lock", false)};
    return guard.n >= 0 && inspectLocked().state == LatchState::Absent && validate && validate() && forgetProgress();
}
bool UpsLatchStore::publish(const std::string &bytes) const { return fence(bytes) == 2; }
unsigned UpsLatchStore::fence(const std::string &bytes, const std::string &cancelled) const {
    if (!validUpsLatch(bytes))
        return 0;
    Fd guard{run_.lock("station-ups-latch.lock", false)};
    if (guard.n < 0)
        return 0;
    const bool runtimeOk = fenceRuntime() && fsync(run_.fd()) == 0;
    const auto old = durable();
    const bool replace = old.state == LatchState::Absent ||
                         (!cancelled.empty() && old.bytes == cancelled && directory_.read(name_) == cancelled);
    const bool durableOk = (replace ? replaceAt(directory_.fd(), name_, bytes) : old.bytes == bytes) &&
                           sync_(directory_.fd());
    return unsigned(runtimeOk) + unsigned(durableOk);
}
bool UpsLatchStore::clear(const std::string &expected, const std::function<bool()> &validate,
                          bool *ioFailure) const {
    Fd guard{run_.lock("station-ups-latch.lock", false)};
    if (ioFailure)
        *ioFailure = guard.n < 0;
    if (guard.n < 0 || !validUpsLatch(expected) || durable().bytes != expected)
        return false;
    UpsProgress progress;
    readPhases(progress, {LatchState::Valid, expected});
    if (progress.conflict)
        return false;
    // Cold recovery may have only the prior boot's durable marker. Fence THIS boot before touching it.
    if (!fenceRuntime()) {
        if (ioFailure)
            *ioFailure = true;
        return false;
    }
    int dir = directory_.fd();
    const auto name = directory_.read(name_) == expected ? name_ : name_ + ".pending";
    if (!sync_(dir)) {
        if (ioFailure)
            *ioFailure = true;
        return false;
    }
    if (!validate || !validate())
        return false;
    if (!forgetProgress() || unlinkat(dir, name.c_str(), 0)) {
        if (ioFailure)
            *ioFailure = true;
        return false;
    }
    if (sync_(dir)) {
        if (unlinkat(run_.fd(), stationUpsRuntimeLatch, 0) == 0)
            return true;
        if (ioFailure)
            *ioFailure = true;
        return false;
    }
    if (ioFailure)
        *ioFailure = true;
    // Best effort across reboot. Even if this rename fails, the independent same-boot fence stays.
    if (replaceAt(dir, name, expected))
        sync_(dir);
    return false;
}
#else
StationDirectory::StationDirectory(const std::string &, bool, bool) {}
StationDirectory::~StationDirectory() = default;
std::string StationDirectory::read(const std::string &) const { return {}; }
int StationDirectory::lock(const char *, bool, bool) const { return -1; }
UpsLatchStore::UpsLatchStore(const std::string &, const std::string &, const std::string &, std::function<bool(int)>)
    : directory_(""), run_("") {}
UpsMarker UpsLatchStore::inspect() const { return {LatchState::Unavailable, {}}; }
UpsProgress UpsLatchStore::beginSession(const UpsMarker &) const { return {}; }
unsigned UpsLatchStore::checkpoint(const std::string &, unsigned) const { return 0; }
unsigned UpsLatchStore::rememberOutage(std::uint64_t) const { return 0; }
unsigned UpsLatchStore::fence(const std::string &, const std::string &) const { return 0; }
bool UpsLatchStore::permit(std::uint64_t, std::uint64_t, bool) { return false; }
void UpsLatchStore::revoke() {}
bool UpsLatchStore::confirmUnlatched(const std::function<bool()> &) const { return false; }
bool UpsLatchStore::publish(const std::string &) const { return false; }
bool UpsLatchStore::clear(const std::string &, const std::function<bool()> &, bool *ioFailure) const {
    if (ioFailure)
        *ioFailure = true;
    return false;
}
#endif
} // namespace edge_gateway
