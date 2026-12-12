#include "station_iec104_session.hpp"
#include <sys/socket.h>
#include <cerrno>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
namespace edge_gateway::i104 {
namespace {
Bytes cp56(std::int64_t ts, bool valid, int zone) {
    Bytes b(7);
    b[2] = 0x80;
    // CP56 in this signed profile represents 2000..2099. Never substitute the receipt timestamp.
    if (ts < 946598400000LL || ts > 4102531200000LL)
        return b;
    auto local = ts + zone * 60000LL;
    time_t sec = local / 1000;
    std::tm t{};
    if (!gmtime_r(&sec, &t) || t.tm_year < 100 || t.tm_year > 199)
        return b;
    unsigned ms = (local % 1000) + t.tm_sec * 1000;
    return {std::uint8_t(ms),
            std::uint8_t(ms >> 8),
            std::uint8_t(t.tm_min | (valid ? 0 : 128)),
            std::uint8_t(t.tm_hour),
            std::uint8_t(t.tm_mday | ((t.tm_wday ? t.tm_wday : 7) << 5)),
            std::uint8_t(t.tm_mon + 1),
            std::uint8_t(t.tm_year - 100)};
}
} // namespace
std::optional<std::int64_t> clockTimestamp(const Bytes &a, int zone) {
    if (a.size() != 16)
        return {};
    unsigned ms = a[9] | a[10] << 8;
    if (ms >= 60000 || a[11] >= 60 || a[12] >= 24 || a[14] == 0 || a[14] > 12 || a[15] > 99)
        return {};
    std::tm t{};
    t.tm_sec = ms / 1000;
    t.tm_min = a[11];
    t.tm_hour = a[12];
    t.tm_mday = a[13] & 31;
    t.tm_mon = a[14] - 1;
    t.tm_year = 100 + a[15];
    auto signedMs = (std::int64_t(timegm(&t)) - 60LL * zone) * 1000 + ms % 1000;
    auto encoded = cp56(signedMs, true, zone);
    if (encoded[2] & 128 || (encoded[4] & 31) != (a[13] & 31) || encoded[5] != a[14])
        return {};
    return signedMs;
}
float readFloat(const Bytes &b, size_t n) {
    std::uint32_t bits = 0;
    for (unsigned j = 0; j < 4; ++j)
        bits |= std::uint32_t(b.at(n + j)) << (8 * j);
    float f;
    static_assert(sizeof(f) == 4 && std::numeric_limits<float>::is_iec559);
    std::memcpy(&f, &bits, 4);
    return f;
}
PointValue encode(const I104Point &p, const Sample &s, std::int64_t now, int zone) {
    PointValue v;
    StationAtomicSampleRecord empty{};
    auto &r = s ? s->sample.record() : empty;
    auto until = stationSampleDeadline(r);
    bool clockUsable = s && s->sample.current() && (!s->permit || s->permit->clientUsable(r.clockEpoch));
    bool fresh = clockUsable && until && now >= r.receivedMonotonicMs && now < *until;
    auto bits = r.timeQuality;
    if (!clockUsable)
        bits |= TimeInvalid;
    if (r.quality != 1 || !std::isfinite(r.value) || (s && r.sourceEpoch <= *s->quarantinedThrough))
        bits &= ~ValueValid;
    auto q = stationProtocolQuality(bits, r.hasDeviceTs, fresh);
    v.eng = r.value;
    v.quality = (q.iec104IV ? 128 : 0) | (q.iec104NT ? 64 : 0);
    if (p.type == I104Type::Me) {
        auto w = p.toWire(r.value);
        if (!w)
            v.quality |= 128;
        float f = w.value_or(0);
        std::uint32_t u;
        std::memcpy(&u, &f, 4);
        for (unsigned i = 0; i < 4; ++i)
            v.payload.push_back(std::uint8_t(u >> (8 * i)));
        v.payload.push_back(v.quality);
    } else {
        bool single = p.type == I104Type::Sp || p.type == I104Type::SpTime;
        bool in = std::isfinite(r.value) && r.value >= 0 && r.value <= (single ? 1 : 3) &&
                  std::floor(r.value) == r.value && r.value >= p.min && r.value <= p.max;
        if (!in)
            v.quality |= 128;
        v.payload.push_back((in ? unsigned(r.value) : 0) | v.quality);
        if (p.event()) {
            auto stamp = cp56(r.hasDeviceTs ? r.deviceTsMs : 0, !q.cp56IV, zone);
            v.payload.insert(v.payload.end(), stamp.begin(), stamp.end());
        }
    }
    return v;
}
Bytes data(const I104Point &p, unsigned oa, unsigned cause, const PointValue &v) {
    Bytes b = {std::uint8_t(p.type),     1,
               std::uint8_t(cause),      std::uint8_t(oa),
               std::uint8_t(p.ca),       std::uint8_t(p.ca >> 8),
               std::uint8_t(p.ioa),      std::uint8_t(p.ioa >> 8),
               std::uint8_t(p.ioa >> 16)};
    b.insert(b.end(), v.payload.begin(), v.payload.end());
    return b;
}
bool Session::flush(const I104Listener &cfg, CcuId mappingGeneration, std::int64_t now) {
    if (sending && (!active || generation != mappingGeneration)) {
        close = true;
        return false;
    }
    // Keep the frozen sample, not frozen quality. No byte of a partially sent APDU can change.
    if (sending && outPos == 0) {
        const auto &q = *sending;
        encoded = encode(*q.point, q.observation, now, cfg.utcOffsetMinutes);
        auto asdu = data(*q.point, q.oa, q.cause, encoded);
        if (out.size() == 6) {
            out[1] = std::uint8_t(4 + asdu.size());
            out.insert(out.end(), asdu.begin(), asdu.end());
        } else {
            // Same fixed-width ASDU; preserve any U/S frames appended while blocked.
            if (asdu.size() + 4 != out[1]) {
                close = true;
                return false;
            }
            std::copy(asdu.begin(), asdu.end(), out.begin() + 6);
        }
    }
    const auto size = out.size() - outPos;
    const auto *bytes = out.data() + outPos;
    auto n = cfg.sendBytes ? cfg.sendBytes(socket.fd, bytes, size)
                           : send(socket.fd, bytes, size, MSG_NOSIGNAL);
    if (n <= 0) {
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            close = true;
        return false;
    }
    activity = now;
    outPos += n;
    if (sending && outPos >= size_t(out[1]) + 2) {
        const auto &p = *sending->point;
        if (!p.event()) {
            const Key key{p.ca, p.ioa};
            sent[key] = {std::move(encoded), now};
            auto it = staged.find(key);
            if (it != staged.end() && it->second.serial == sending->serial)
                staged.erase(it);
        }
        sending.reset();
    }
    if (outPos != out.size())
        return false;
    out.clear();
    outPos = 0;
    return true;
}
} // namespace edge_gateway::i104
