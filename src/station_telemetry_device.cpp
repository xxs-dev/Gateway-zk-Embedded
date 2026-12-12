#include "station_telemetry_wire.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

namespace edge_gateway::telemetry {
using namespace detail;
namespace {
constexpr std::size_t overhead = headerBytes + tagBytes + 4 + 2 + 2 + tagBytes;
void validate(UdpLimits l) {
    check(l.mtu <= 65535 && l.chunkBytes > 0 && l.chunkBytes <= maxFrame);
    check(overhead + l.chunkBytes + 48 < l.mtu && (maxFrame + l.chunkBytes - 1) / l.chunkBytes <= 4096);
    check(l.slots > 0 && l.slots <= 256);
    positive(l.timeoutMs);
}
struct Slot {
    Key key;
    bool close;
    Bytes digest;
    Number began, keyId;
    std::vector<Bytes> chunks;
    std::size_t received = 0;
};
} // namespace
UnidirectionalUdpFramer::UnidirectionalUdpFramer(UdpLimits l, KeyRing &keys, Clock clock)
    : limits_(l), keys_(keys), clock_(std::move(clock)) {
    validate(l);
}
std::vector<Bytes> UnidirectionalUdpFramer::split(const Bytes &frame) const {
    auto h = header(frame);
    auto now = time(clock_);
    decode(frame, h, keys_, now);
    const auto size = limits_.chunkBytes;
    const auto count = (frame.size() + size - 1) / size;
    Bytes prefix = frame.substr(0, headerBytes) + sha(frame);
    put(prefix, frame.size(), 4);
    std::vector<Bytes> packets;
    for (std::size_t i = 0; i < count; ++i) {
        Bytes packet = prefix;
        put(packet, i, 2);
        put(packet, count, 2);
        packet += frame.substr(i * size, size);
        packet += keys_.authenticate(h.key, h.keyId, now, "chunk:" + packet);
        packets.push_back(std::move(packet));
    }
    return packets;
}
struct Reassembler::Impl {
    UdpLimits limits;
    Receiver &receiver;
    std::map<Bytes, Slot> slots;
    std::size_t expire() {
        const auto now = receiver.monotonic();
        const auto initial = slots.size();
        for (auto it = slots.begin(); it != slots.end();) {
            auto &slot = it->second;
            check(now >= slot.began);
            if (now - slot.began < limits.timeoutMs) {
                ++it;
                continue;
            }
            if (!slot.close)
                receiver.partial(slot.key, slot.digest, false);
            it = slots.erase(it);
        }
        return initial - slots.size();
    }
    Receipt ingest(const Bytes &packet) {
        expire();
        check(packet.size() > overhead && packet.size() <= overhead + limits.chunkBytes);
        auto h = header(packet);
        auto digest = packet.substr(headerBytes, tagBytes);
        std::size_t pos = headerBytes + tagBytes;
        auto total = std::size_t(get(packet, pos, 4));
        auto index = std::size_t(get(packet, pos, 2));
        auto count = std::size_t(get(packet, pos, 2));
        check(total == headerBytes + h.payloadLength + 4 + tagBytes);
        check(count == (total + limits.chunkBytes - 1) / limits.chunkBytes && index < count);
        const auto length = std::min(limits.chunkBytes, total - index * limits.chunkBytes);
        check(packet.size() == overhead + length);
        // Stable key + kind, excluding keyId/mapping/length. A second digest is not another slot.
        auto id = packet.substr(0, 4 + 4 * 8);
        if (!receiver.verifyChunk(h.key, h.keyId, packet.substr(0, pos + length), packet.substr(pos + length))) {
            // Only an inactive grant reaches here. A bad MAC throws and cannot evict a live slot.
            auto it = slots.find(id);
            if (it != slots.end() && it->second.keyId == h.keyId)
                slots.erase(it);
            return Receipt::Rejected;
        }
        auto admission = receiver.preflight(h.key, h.keyId, digest, h.close);
        if (admission != Receipt::Incomplete) {
            slots.erase(id);
            return admission;
        }
        // A close marker, revocation or file delivery can invalidate a live slot before its timeout.
        if (slots.size() == limits.slots && !slots.count(id)) {
            for (auto pos = slots.begin(); pos != slots.end();) {
                const auto &s = pos->second;
                if (receiver.preflight(s.key, s.keyId, s.digest, s.close) != Receipt::Incomplete)
                    pos = slots.erase(pos);
                else
                    ++pos;
            }
        }
        auto it = slots.find(id);
        if (it == slots.end()) {
            check(slots.size() < limits.slots);
            it =
                slots.emplace(id, Slot{h.key, h.close, digest, receiver.monotonic(), h.keyId,
                                       std::vector<Bytes>(count)})
                    .first;
        }
        auto &slot = it->second;
        if (slot.digest != digest || slot.chunks.size() != count) {
            if (!h.close)
                receiver.partial(h.key, digest, true);
            return Receipt::Conflict;
        }
        auto &part = slot.chunks[index];
        auto bytes = packet.substr(pos, length);
        if (!part.empty()) {
            check(part == bytes);
            return Receipt::Incomplete;
        }
        part = std::move(bytes);
        if (++slot.received < count)
            return Receipt::Incomplete;
        Bytes frame;
        for (const auto &piece : slot.chunks)
            frame += piece;
        slots.erase(it);
        check(frame.size() == total && frame.compare(0, headerBytes, packet, 0, headerBytes) == 0);
        check(equalTag(sha(frame), digest));
        return receiver.receive(frame);
    }
};
Reassembler::Reassembler(UdpLimits l, Receiver &receiver) : impl_(new Impl{l, receiver, {}}) {
    validate(l);
}
Reassembler::~Reassembler() = default;
Receipt Reassembler::ingest(const Bytes &packet) {
    try {
        return impl_->ingest(packet);
    } catch (const Invalid &) {
        return Receipt::Rejected;
    }
}
std::size_t Reassembler::expire() {
    return impl_->expire();
}
std::size_t Reassembler::slots() const {
    return impl_->slots.size();
}

namespace {
struct File {
    int fd;
    explicit File(int f) : fd(f) { check(fd >= 0); }
    File(const File &) = delete;
    ~File() { close(fd); }
};
Bytes readFile(int dir, const std::string &name, std::size_t cap) {
    File file(openat(dir, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct stat st{};
    check(!fstat(file.fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && std::size_t(st.st_size) <= cap);
    Bytes bytes(st.st_size, '\0');
    for (std::size_t i = 0; i < bytes.size();) {
        auto n = read(file.fd, bytes.data() + i, bytes.size() - i);
        if (n < 0 && errno == EINTR)
            continue;
        check(n > 0);
        i += n;
    }
    char tail;
    check(read(file.fd, &tail, 1) == 0);
    return bytes;
}
void publishOnce(int dir, const std::string &name, const Bytes &bytes) {
    const auto tmp = name + ".tmp." + std::to_string(getpid());
    File file(openat(dir, tmp.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_CREAT | O_EXCL, 0400));
    try {
        for (std::size_t i = 0; i < bytes.size();) {
            auto n = write(file.fd, bytes.data() + i, bytes.size() - i);
            if (n < 0 && errno == EINTR)
                continue;
            check(n > 0);
            i += n;
        }
        check(!fsync(file.fd) && readFile(dir, tmp, bytes.size()) == bytes);
        if (renameat2(dir, tmp.c_str(), dir, name.c_str(), RENAME_NOREPLACE)) {
            check(errno == EEXIST && readFile(dir, name, bytes.size()) == bytes);
            check(!unlinkat(dir, tmp.c_str(), 0));
        }
        check(!fsync(dir));
    } catch (...) {
        unlinkat(dir, tmp.c_str(), 0);
        throw;
    }
}
Bytes manifest(const std::string &name, const Bytes &frame) {
    return "P21:1:" + std::to_string(frame.size()) + ":" + name + "\n";
}
} // namespace
std::string UnidirectionalFileFerry::publish(const std::string &directory, const Bytes &frame,
                                             const KeyRing &keys, const Clock &clock) {
    auto h = header(frame);
    decode(frame, h, keys, time(clock));
    File dir(open(directory.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    const auto name = ota_query_detail::sha256Hex(frame);
    publishOnce(dir.fd, name + ".batch", frame);
    publishOnce(dir.fd, name + ".manifest", manifest(name, frame));
    return name;
}
Receipt UnidirectionalFileFerry::ingest(const std::string &directory, const std::string &name,
                                        Receiver &receiver) {
    try {
        check(name.size() == 64 && name.find_first_not_of("0123456789abcdef") == name.npos);
        File dir(open(directory.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        auto expected = readFile(dir.fd, name + ".manifest", 96);
        auto bytes = readFile(dir.fd, name + ".batch", maxFrame);
        check(expected == manifest(name, bytes) && name == ota_query_detail::sha256Hex(bytes));
        return receiver.receive(bytes);
    } catch (const Invalid &) {
        return Receipt::Rejected;
    }
}
} // namespace edge_gateway::telemetry
