#pragma once
#include "edge_gateway/station_telemetry_transport.hpp"
#include <stdexcept>
#include <tuple>

namespace edge_gateway::telemetry::detail {
constexpr Number maxNumber = (Number{1} << 60) - 1;
constexpr std::size_t headerBytes = 4 + 7 * 8;
constexpr std::size_t tagBytes = 32;
constexpr std::size_t pointBytes = 25;
constexpr std::size_t frameBytes(std::size_t points) {
    return headerBytes + points * pointBytes + 4 + tagBytes;
}
constexpr std::size_t maxFrame = frameBytes(4096);
struct Invalid : std::runtime_error {
    Invalid() : std::runtime_error("inadmissible station telemetry") {}
};
inline void check(bool condition) {
    if (!condition)
        throw Invalid();
}
inline void positive(Number n) {
    check(n > 0 && n <= maxNumber);
}
inline auto identity(Source s) {
    return std::make_tuple(s.stationId, s.sourceId, s.stream);
}
inline void validate(Source s) {
    positive(s.stationId);
    positive(s.sourceId);
    check(s.stream <= Stream::Full);
}
inline void validate(Key k) {
    validate(k.source);
    positive(k.bootEpoch);
    positive(k.batchSeq);
}
inline Number time(const Clock &clock) {
    auto t = clock();
    check(t >= 0 && t <= maxNumber);
    return t;
}
struct Header {
    Key key;
    Number keyId, mappingEpoch, payloadLength;
    bool close;
};
void put(Bytes &, std::uint64_t value, int width = 8);
Number get(const Bytes &, std::size_t &offset, int width = 8);
Bytes sha(const Bytes &);
Bytes mac(const Secret &, const Bytes &);
bool equalTag(const Bytes &, const Bytes &);
Header header(const Bytes &);
Bytes encode(const Header &, const std::vector<Point> &, const KeyRing &, Number now);
Batch decode(const Bytes &, const Header &, const KeyRing &, Number now);
Batch restore(const Bytes &, const Header &);
} // namespace edge_gateway::telemetry::detail
