#pragma once
#include "edge_gateway/station_iec104_server.hpp"
#include <vector>
namespace edge_gateway::i104 {
using Bytes = std::vector<std::uint8_t>;
struct PointValue {
    double eng = 0;
    unsigned quality = 0xc0;
    Bytes payload;
};
PointValue encode(const I104Point &, const CommittedStationSample *, std::int64_t mono, int utcOffset);
Bytes data(const I104Point &, unsigned oa, unsigned cause, const PointValue &);
std::optional<std::int64_t> clockTimestamp(const Bytes &asdu, int utcOffset);
float readFloat(const Bytes &, size_t);
} // namespace edge_gateway::i104
