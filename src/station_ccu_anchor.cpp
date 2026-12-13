#include "station_ccu_ipc_internal.hpp"
#include "ota_query_sha256.hpp"
#include <mutex>

namespace edge_gateway::ccu_ipc {
std::string readBounded(int fd, std::size_t limit, bool secret) {
    struct stat st{};
    require(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_uid == geteuid() &&
            (secret ? (st.st_mode & 07777) == 0600 : !(st.st_mode & 022)) && st.st_size > 0 &&
            static_cast<std::uint64_t>(st.st_size) <= limit);
    std::string bytes(st.st_size + 1, '\0');
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        auto n = ::read(fd, bytes.data() + offset, bytes.size() - offset);
        require(n >= 0);
        if (!n)
            break;
        offset += n;
    }
    require(offset + 1 == bytes.size());
    bytes.resize(offset);
    return bytes;
}
std::string readFile(const std::string &path, bool secret) {
    auto slash = path.rfind('/');
    require(slash != path.npos && path.find('\0') == path.npos);
    Fd parent, file;
    openDirectory(parent, path.substr(0, slash), false);
    file.reset(openat(parent.n, path.c_str() + slash + 1, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    auto bytes = readBounded(file.n, secret ? 4096 : maxFrame, secret);
    require(!secret || bytes.size() >= 32);
    return bytes;
}
} // namespace edge_gateway::ccu_ipc

namespace edge_gateway {
using namespace ccu_detail;
namespace {
constexpr char headName[] = "ccu.watermark";
constexpr char staging[] = "ccu.watermark.new";
std::string encode(const CcuWatermark &w) {
    require(identifier(w.stationId) && w.term <= INT64_MAX && w.logSeq && w.logSeq <= INT64_MAX &&
            w.digest.size() == 64 && w.digest.find_first_not_of("0123456789abcdef") == w.digest.npos);
    auto body = pack({"CCU-anchor-v1", w.stationId, std::to_string(w.term), std::to_string(w.logSeq), w.digest});
    return body + ota_query_detail::sha256Hex(body);
}
} // namespace
struct FileMonotonicAnchor::Impl {
    Fd dir;
    std::mutex mutex;
    std::optional<CcuWatermark> observed;
    std::optional<CcuWatermark> load() {
        struct stat st{};
        require(fstatat(dir.n, staging, &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT);
        Fd file;
        file.n = openat(dir.n, headName, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (file.n < 0 && errno == ENOENT) {
            require(!observed);
            return {};
        }
        auto data = ccu_ipc::readBounded(file.n, 512, true);
        require(data.size() > 64);
        auto parts = unpack(data.substr(0, data.size() - 64));
        require(parts.size() == 5);
        CcuWatermark w{parts[1], number(parts[2]), number(parts[3]), parts[4]};
        require(encode(w) == data && (!observed || *observed == w));
        observed = w;
        return w;
    }
};
FileMonotonicAnchor::FileMonotonicAnchor(const std::string &path) : impl_(std::make_unique<Impl>()) {
    safeDirectory(impl_->dir, path);
    struct stat st{};
    require(fstat(impl_->dir.n, &st) == 0 && (st.st_mode & 07777) == 0700);
    impl_->load();
}
FileMonotonicAnchor::~FileMonotonicAnchor() = default;
std::optional<CcuWatermark> FileMonotonicAnchor::read() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->load();
}
bool FileMonotonicAnchor::advance(const std::optional<CcuWatermark> &prev, const CcuWatermark &next) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!(impl_->load() == prev) || next.logSeq != (prev ? prev->logSeq + 1 : 1) ||
        (prev && (prev->stationId != next.stationId || next.term < prev->term)))
        return false;
    auto data = encode(next);
    int dir = impl_->dir.n;
    Fd file;
    file.reset(openat(dir, staging, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    // Any abandoned staging file is evidence of an incomplete barrier, not cleanup work.
    require(write(file.n, data.data(), data.size()) == static_cast<ssize_t>(data.size()) &&
            fsync(file.n) == 0 && renameat(dir, staging, dir, headName) == 0 && fsync(dir) == 0);
    impl_->observed = next;
    return impl_->load().value() == next;
}
} // namespace edge_gateway
