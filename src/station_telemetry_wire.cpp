#include "station_telemetry_wire.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <limits>

namespace edge_gateway::telemetry {
namespace detail {
void put(Bytes &out, std::uint64_t value, int width) {
    for (int n = width - 1; n >= 0; --n)
        out.push_back(static_cast<char>(value >> (8 * n)));
}
Number get(const Bytes &in, std::size_t &offset, int width) {
    check(offset + width <= in.size());
    std::uint64_t value = 0;
    while (width--)
        value = value * 256 + static_cast<unsigned char>(in[offset++]);
    if (value <= std::uint64_t(std::numeric_limits<Number>::max()))
        return Number(value);
    return -1 - Number(~value);
}
Bytes sha(const Bytes &data) {
    const auto hex = ota_query_detail::sha256Hex(data);
    check(hex.size() == 64);
    auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    Bytes digest;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        digest.push_back(static_cast<char>(digit(hex[i]) * 16 + digit(hex[i + 1])));
    return digest;
}
Bytes mac(const Secret &key, const Bytes &data) {
    Bytes inner(64, 0x36), outer(64, 0x5c);
    for (std::size_t i = 0; i < key.size(); ++i) {
        inner[i] ^= key[i];
        outer[i] ^= key[i];
    }
    return sha(outer + sha(inner + data));
}
bool equalTag(const Bytes &a, const Bytes &b) {
    if (a.size() != tagBytes || b.size() != tagBytes)
        return false;
    volatile unsigned char diff = 0;
    for (std::size_t i = 0; i < tagBytes; ++i)
        diff |= a[i] ^ b[i];
    return !diff;
}
static std::uint32_t crc32(const Bytes &data) {
    std::uint32_t crc = 0xffffffffu;
    for (unsigned char c : data) {
        crc ^= c;
        for (int i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return ~crc;
}
Header header(const Bytes &in) {
    std::size_t pos = 0;
    check(get(in, pos, 1) == 1 && get(in, pos, 1) == 0x23); // schema, direction
    const auto stream = static_cast<Stream>(get(in, pos, 1));
    const auto kind = get(in, pos, 1);
    Header h{{{get(in, pos), get(in, pos), stream}, get(in, pos), get(in, pos)},
             get(in, pos),
             get(in, pos),
             get(in, pos),
             kind == 1};
    validate(h.key);
    positive(h.keyId);
    check(kind <= 1);
    if (h.close)
        check(!h.mappingEpoch && !h.payloadLength);
    else {
        positive(h.mappingEpoch);
        check(h.payloadLength > 0 && h.payloadLength <= 4096 * Number(pointBytes) &&
              h.payloadLength % Number(pointBytes) == 0);
    }
    return h;
}
static void validatePoint(Point p) {
    positive(p.pointCode);
    check(p.sourceTimeMs >= 0 && p.sourceTimeMs <= maxNumber);
}
Bytes encode(const Header &h, const std::vector<Point> &points, const KeyRing &keys, Number now) {
    check(points.size() <= 4096);
    Bytes out;
    put(out, 1, 1);
    put(out, 0x23, 1);
    put(out, static_cast<unsigned char>(h.key.source.stream), 1);
    put(out, h.close, 1);
    put(out, h.key.source.stationId);
    put(out, h.key.source.sourceId);
    put(out, h.key.bootEpoch);
    put(out, h.key.batchSeq);
    put(out, h.keyId);
    put(out, h.mappingEpoch);
    put(out, points.size() * pointBytes);
    header(out);
    for (auto p : points) {
        validatePoint(p);
        put(out, p.pointCode);
        put(out, p.scaledValue);
        put(out, p.sourceTimeMs);
        put(out, p.quality, 1);
    }
    put(out, crc32(out), 4);
    out += keys.authenticate(h.key, h.keyId, now, "batch:" + out);
    return out;
}
Batch decode(const Bytes &in, const Header &h, const KeyRing &keys, Number now) {
    check(in.size() == headerBytes + h.payloadLength + 4 + tagBytes);
    std::size_t crcPos = headerBytes + h.payloadLength;
    const auto crc = crc32(in.substr(0, crcPos));
    check(get(in, crcPos, 4) == crc);
    check(equalTag(in.substr(crcPos), keys.authenticate(h.key, h.keyId, now, "batch:" + in.substr(0, crcPos))));
    return restore(in, h);
}
Batch restore(const Bytes &in, const Header &h) {
    check(in.size() == headerBytes + h.payloadLength + 4 + tagBytes);
    Batch batch{h.key.source, h.mappingEpoch, {}};
    std::size_t pos = headerBytes;
    while (pos < headerBytes + h.payloadLength) {
        Point point{get(in, pos), get(in, pos), get(in, pos), static_cast<unsigned char>(get(in, pos, 1))};
        validatePoint(point);
        batch.points.push_back(point);
    }
    return batch;
}
} // namespace detail
using namespace detail;
IntegratedAdapter::IntegratedAdapter(std::function<Result(const Batch &)> local) : local_(std::move(local)) {
}
Result IntegratedAdapter::submit(const Batch &batch) {
    try {
        return local_(batch);
    } catch (...) {
        return Result::Failed;
    }
}
void Windows::validate() const {
    positive(replayMs);
    check(delayMs >= 0 && delayMs <= maxNumber);
    positive(dedupMs);
    positive(retryMs);
    check(dedupMs >= replayMs + delayMs && dedupMs >= retryMs);
}
KeyRing::KeyRing(Windows windows, Vault vault) : windows_(windows), vault_(std::move(vault)) {
    windows_.validate();
    check(bool(vault_));
}
void KeyRing::provision(Grant g) {
    validate(Key{g.source, g.bootEpoch, g.firstSeq});
    positive(g.lastSeq);
    positive(g.keyId);
    check(g.direction == Direction::ZoneIIToIII && g.lastSeq >= g.firstSeq);
    check(g.activeMs >= 0 && g.activeMs <= maxNumber);
    if (g.retireMs)
        check(*g.retireMs >= g.activeMs + windows_.replayMs + windows_.delayMs);
    for (const auto &old : grants_)
        check(g.keyId != old.keyId);
    grants_.push_back(g);
}
void KeyRing::rotate(Number oldId, Grant next, Number retire) {
    for (std::size_t i = 0; i < grants_.size(); ++i) {
        const auto &old = grants_[i];
        if (old.keyId != oldId)
            continue;
        check(!old.compromised && !old.retireMs && !next.compromised && !next.retireMs);
        check(identity(old.source) == identity(next.source) && next.bootEpoch >= old.bootEpoch);
        check(next.activeMs >= old.activeMs && next.activeMs <= maxNumber);
        check(retire >= next.activeMs + windows_.replayMs + windows_.delayMs);
        provision(next);
        grants_[i].retireMs = retire;
        return;
    }
    throw Invalid();
}
Grant KeyRing::revoke(Number id) {
    for (auto &g : grants_) {
        if (g.keyId != id)
            continue;
        g.compromised = true;
        return g;
    }
    throw Invalid();
}
const Grant *KeyRing::lookup(const Key &k, Number id) const {
    for (const auto &g : grants_)
        if (g.keyId == id && identity(g.source) == identity(k.source) && g.bootEpoch == k.bootEpoch &&
            g.firstSeq <= k.batchSeq && k.batchSeq <= g.lastSeq)
            return &g;
    return nullptr;
}
Bytes KeyRing::authenticate(const Key &k, Number id, Number now, const Bytes &data) const {
    const auto *g = lookup(k, id);
    check(g && !g->compromised && now >= g->activeMs && (!g->retireMs || now < *g->retireMs));
    return mac(vault_(id), data);
}
} // namespace edge_gateway::telemetry
