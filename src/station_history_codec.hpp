#pragma once
#include "edge_gateway/station_history_sink.hpp"
#include "station_telemetry_db.hpp"
#include <cmath>
#include <cstring>
#include <limits>
#include <tuple>

namespace edge_gateway::history::detail {
using telemetry::detail::Database;
using telemetry::detail::Transaction;
using telemetry::detail::get;
using telemetry::detail::put;
using telemetry::detail::sha;
inline bool valid(const Sample &s) {
    return s.sourceId > 0 && s.pointCode > 0 && s.mappingEpoch > 0 && s.sourceEpoch > 0 &&
           s.sampleSeq > 0 && std::isfinite(s.engineeringValue) && s.receivedMs >= 0 &&
           (!s.deviceTsMs || *s.deviceTsMs >= 0) && s.stream <= Stream::Soe;
}
inline bool valid(const Batch &b) {
    if (b.key.queueId <= 0 || b.key.sequence <= 0 || b.samples.empty() || b.samples.size() > 5000)
        return false;
    for (const auto &s : b.samples)
        if (!valid(s) || s.stream != b.key.stream)
            return false;
    return true;
}
inline auto identity(const Sample &s) {
    return std::make_tuple(s.sourceId, s.pointCode, s.mappingEpoch, s.sourceEpoch, s.sampleSeq, s.stream);
}
constexpr std::size_t keyBytes = 41, sampleBytes = keyBytes + 32;
inline std::string encode(const Sample &s) {
    static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
    std::uint64_t value;
    std::memcpy(&value, &s.engineeringValue, sizeof(value));
    std::string out;
    out.reserve(sampleBytes);
    for (Number n : {s.sourceId, s.pointCode, s.mappingEpoch, s.sourceEpoch, s.sampleSeq})
        put(out, n);
    put(out, Number(s.stream), 1);
    put(out, value);
    put(out, s.deviceTsMs.value_or(-1));
    put(out, s.receivedMs);
    put(out, s.valueQuality, 4);
    put(out, s.timeQuality, 4);
    return out;
}
inline std::string encode(const std::vector<Sample> &samples) {
    std::string out;
    out.reserve(samples.size() * sampleBytes);
    for (const auto &s : samples)
        out += encode(s);
    return out;
}
inline std::vector<Sample> decode(const std::string &in) {
    if (in.empty() || in.size() % sampleBytes || in.size() > 5000 * sampleBytes)
        throw std::runtime_error("history batch size");
    std::vector<Sample> samples;
    for (std::size_t i = 0; i < in.size();) {
        Sample s{};
        s.sourceId = get(in, i);
        s.pointCode = get(in, i);
        s.mappingEpoch = get(in, i);
        s.sourceEpoch = get(in, i);
        s.sampleSeq = get(in, i);
        s.stream = Stream(get(in, i, 1));
        auto bits = static_cast<std::uint64_t>(get(in, i));
        std::memcpy(&s.engineeringValue, &bits, sizeof(bits));
        auto ts = get(in, i);
        if (ts != -1)
            s.deviceTsMs = ts;
        s.receivedMs = get(in, i);
        s.valueQuality = get(in, i, 4);
        s.timeQuality = get(in, i, 4);
        samples.push_back(s);
    }
    return samples;
}
} // namespace edge_gateway::history::detail
