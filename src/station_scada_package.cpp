#include "edge_gateway/station_scada_ha.hpp"
#include "maintenance_v2/v2_crypto.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace edge_gateway::scada {
namespace {
using ota_query_detail::sha256Hex;
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("station package rejected or storage unavailable");
}
struct File {
    int fd;
    explicit File(int descriptor) : fd(descriptor) { require(fd >= 0); }
    File(const File &) = delete;
    ~File() { close(fd); }
};
Bytes decode(const std::string &hex, std::size_t length) {
    require(hex.size() == length * 2 && hex.find_first_not_of("0123456789abcdef") == hex.npos);
    Bytes bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
    return bytes;
}
// Closed numeric binding projection, not a filter over arbitrary PEM, DER or archive data.
void bindings(const std::string &s) {
    require(!s.empty() && s.size() <= 65536 && s.find_first_not_of("0123456789:,") == s.npos);
    std::size_t start = 0;
    for (;;) {
        auto colon = s.find(':', start);
        auto end = std::min(s.find(',', start), s.size());
        require(colon > start && colon < end && colon - start <= 10 && end - colon > 1 && end - colon <= 11);
        require(s.find(':', colon + 1) >= end);
        if (end == s.size())
            return;
        start = end + 1;
    }
}
std::string verify(const std::string &mapping, const std::string &screen, const std::string &signature,
                   const Bytes &key) {
    bindings(mapping);
    bindings(screen);
    auto manifest = "station-scada-v1\nmapping:" + sha256Hex(mapping) + "\nscreen:" + sha256Hex(screen) + "\n";
    require(maintenance_v2::Crypto::instance().verifyEd25519(key, manifest, decode(signature, 64)));
    return sha256Hex(manifest);
}
std::string readVerified(int fd, const Bytes &key) {
    struct stat st{};
    require(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 131202);
    Bytes bytes(st.st_size, '\0');
    require(pread(fd, bytes.data(), bytes.size(), 0) == st.st_size);
    auto first = bytes.find('\n');
    require(first != bytes.npos);
    auto second = bytes.find('\n', first + 1);
    require(second != bytes.npos);
    return verify(bytes.substr(0, first), bytes.substr(first + 1, second - first - 1),
                  bytes.substr(second + 1), key);
}
} // namespace
PackageStore::PackageStore(std::string dir, std::string publicHex)
    : directory_(std::move(dir)), publicKey_(decode(publicHex, 32)) {
    require(!directory_.empty() && directory_[0] == '/' && directory_.find('\0') == directory_.npos);
}
std::string PackageStore::verifiedDigest() const {
    File file(open((directory_ + "/active").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    return readVerified(file.fd, publicKey_);
}
std::string PackageStore::install(const SignedPackage &p) const {
    require(p.files.size() == 2 && p.files.count("mapping") && p.files.count("screen"));
    const auto &mapping = p.files.at("mapping"), &screen = p.files.at("screen");
    // Reject even a signed unknown member or disguised credential before creating any staging file.
    auto digest = verify(mapping, screen, p.signatureHex, publicKey_);
    auto bytes = mapping + "\n" + screen + "\n" + p.signatureHex;
    File root(open(directory_.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    auto tmp = directory_ + "/.staging-XXXXXX";
    File staged(mkostemp(tmp.data(), O_CLOEXEC));
    try {
        require(write(staged.fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
        require(fsync(staged.fd) == 0 && readVerified(staged.fd, publicKey_) == digest);
        require(renameat(AT_FDCWD, tmp.c_str(), root.fd, "active") == 0);
    } catch (...) {
        unlink(tmp.c_str());
        throw;
    }
    require(fsync(root.fd) == 0); // error here means publication is uncertain; never roll it back
    return digest;
}
} // namespace edge_gateway::scada
