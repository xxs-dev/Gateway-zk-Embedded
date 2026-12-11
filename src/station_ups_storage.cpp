#include "edge_gateway/station_ups_storage.hpp"
#include <atomic>
#include <charconv>
#include <cstdint>
#include <filesystem>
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
StationDirectory::StationDirectory(const std::string &p, bool fixture) : fixture_(fixture) {
    const fs::path path(p);
    if (!path.is_absolute())
        return;
    const int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    Fd current{open("/", flags)};
    for (const auto &part : path.relative_path()) {
        if (!leaf(part.string()) || current.n < 0)
            return;
        int next = openat(current.n, part.c_str(), flags);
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
int StationDirectory::lock(const char *name, bool nonblock) const {
    if (!name || !leaf(name))
        return -1;
    int fd = openat(fd_, name, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_CREAT, 0600);
    if (fd < 0)
        return -1;
    struct stat st{};
    if (trusted(fd, false) && !fstat(fd, &st) && (fixture_ || st.st_uid == 0) &&
        flock(fd, LOCK_EX | (nonblock ? LOCK_NB : 0)) == 0)
        return fd;
    close(fd);
    return -1;
}
UpsLatchStore::UpsLatchStore(const std::string &p, std::function<bool(int)> sync)
    : directory_(fs::path(p).parent_path().string(),
                 p != "/opt/modbus-gateway/data/station-ups-shutdown.lock"),
      name_(fs::path(p).filename().string()),
      sync_(sync ? std::move(sync) : [](int fd) { return fsync(fd) == 0; }) {}
UpsMarker UpsLatchStore::inspect() const {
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
bool UpsLatchStore::confirmUnlatched(const std::function<bool()> &validate) const {
    Fd guard{directory_.lock("station-ups-latch.lock", false)};
    return guard.n >= 0 && inspect().state == LatchState::Absent && validate && validate();
}
bool UpsLatchStore::publish(const std::string &bytes) const {
    if (!validUpsLatch(bytes))
        return false;
    Fd guard{directory_.lock("station-ups-latch.lock", false)};
    if (guard.n < 0)
        return false;
    auto old = inspect();
    return (old.state == LatchState::Absent ? replaceAt(directory_.fd(), name_, bytes)
                                            : old.bytes == bytes) &&
           sync_(directory_.fd());
}
bool UpsLatchStore::clear(const std::string &expected, const std::function<bool()> &validate,
                          bool *ioFailure) const {
    Fd guard{directory_.lock("station-ups-latch.lock", false)};
    if (ioFailure)
        *ioFailure = guard.n < 0;
    if (guard.n < 0 || !validUpsLatch(expected) || inspect().bytes != expected)
        return false;
    int dir = directory_.fd();
    const auto name = directory_.read(name_) == expected ? name_ : name_ + ".pending";
    if (!sync_(dir)) {
        if (ioFailure)
            *ioFailure = true;
        return false;
    }
    if (!validate || !validate())
        return false;
    if (unlinkat(dir, name.c_str(), 0)) {
        if (ioFailure)
            *ioFailure = true;
        return false;
    }
    if (sync_(dir))
        return true;
    if (ioFailure)
        *ioFailure = true;
    // Revocation did not commit. Restore the visible fence before allowing another manager observation.
    if (replaceAt(dir, name, expected))
        sync_(dir);
    return false;
}
#else
StationDirectory::StationDirectory(const std::string &, bool) {}
StationDirectory::~StationDirectory() = default;
std::string StationDirectory::read(const std::string &) const { return {}; }
int StationDirectory::lock(const char *, bool) const { return -1; }
UpsLatchStore::UpsLatchStore(const std::string &, std::function<bool(int)>) : directory_("") {}
UpsMarker UpsLatchStore::inspect() const { return {LatchState::Unavailable, {}}; }
bool UpsLatchStore::confirmUnlatched(const std::function<bool()> &) const { return false; }
bool UpsLatchStore::publish(const std::string &) const { return false; }
bool UpsLatchStore::clear(const std::string &, const std::function<bool()> &, bool *ioFailure) const {
    if (ioFailure)
        *ioFailure = true;
    return false;
}
#endif
} // namespace edge_gateway
