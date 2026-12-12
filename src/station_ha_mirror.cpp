#include "edge_gateway/station_coord_ha.hpp"
#include "ota_query_sha256.hpp"
#include "station_ccu_codec.hpp"
#include <cmath>
#include <cstring>

namespace edge_gateway {
namespace {
bool digest(const std::string &s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == s.npos;
}
std::string rawDigest(const std::string &message) {
    const auto hex = ota_query_detail::sha256Hex(message);
    if (!digest(hex))
        throw std::runtime_error("invalid digest encoding");
    auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    std::string raw;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        raw.push_back(static_cast<char>(nibble(hex[i]) * 16 + nibble(hex[i + 1])));
    return raw;
}
std::string hmac(std::string key, const std::string &message) {
    if (key.size() > 64)
        key = rawDigest(key);
    key.resize(64, '\0');
    auto inner = key, outer = key;
    for (std::size_t i = 0; i < key.size(); ++i) {
        inner[i] ^= 0x36;
        outer[i] ^= 0x5c;
    }
    return ota_query_detail::sha256Hex(outer + rawDigest(inner + message));
}
} // namespace
std::string stationMirrorMac(const StationCoordMirrorFrame &f, const std::string &key) {
    using namespace ccu_detail;
    if (key.size() < 32 || !identifier(f.stationId) || (f.sourceId != "nodeA" && f.sourceId != "nodeB") ||
        !f.generation || !f.sequence || !digest(f.configDigest) || !digest(f.mappingDigest) ||
        !identifier(f.targetSource) || !identifier(f.pqPriority) || !digest(f.leaseDigest) ||
        !digest(f.allocationDigest) || !digest(f.pendingDigest) || !identifier(f.recentReceipt))
        return {};
    std::vector<std::string> fields{"station-ha-mirror-v1", f.stationId, f.sourceId,
        std::to_string(f.generation), std::to_string(f.term), std::to_string(f.sequence),
        f.full ? "1" : "0", f.configDigest, f.mappingDigest, f.targetSource, f.pqPriority,
        f.leaseDigest, f.allocationDigest, f.pendingDigest, f.recentReceipt};
    for (double value : {f.targetP, f.targetQ, f.rampP, f.rampQ, f.piP, f.piQ, f.pccP, f.pccQ}) {
        if (!std::isfinite(value))
            return {};
        std::uint64_t bits;
        static_assert(sizeof(bits) == sizeof(value));
        std::memcpy(&bits, &value, sizeof(bits));
        fields.push_back(std::to_string(bits));
    }
    return hmac(key, pack(fields));
}
bool verifyStationMirror(const StationCoordMirrorFrame &f, const std::string &key) {
    if (f.mac.size() != 64)
        return false;
    const auto expected = stationMirrorMac(f, key);
    if (!digest(expected))
        return false;
    volatile unsigned difference = 0;
    for (std::size_t i = 0; i < expected.size(); ++i)
        difference |= expected[i] ^ f.mac[i];
    return difference == 0;
}
} // namespace edge_gateway
