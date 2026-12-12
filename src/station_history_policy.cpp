#include "edge_gateway/station_history_policy.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace edge_gateway::history {
namespace {
void require(bool ok) {
    if (!ok)
        throw std::invalid_argument("history budget or evidence");
}
constexpr Bytes maximum = std::numeric_limits<Bytes>::max();
Bytes add(Bytes a, Bytes b) {
    if (a > maximum - b)
        throw std::overflow_error("history byte sum");
    return a + b;
}
Bytes mul(Bytes a, Bytes b) {
    if (a && b > maximum / a)
        throw std::overflow_error("history byte product");
    return a * b;
}
Bytes ceilRatio(Bytes a, Bytes denominator) {
    return a / denominator + (a % denominator != 0);
}
Bytes scaled(Bytes a, Bytes numerator, Bytes denominator) {
    return add(mul(a / denominator, numerator), ceilRatio(mul(a % denominator, numerator), denominator));
}
Bytes rate(const Density &d) {
    require(d.points && d.samplesPerPointSecond && d.rawBytes && d.minuteBytes);
    return mul(d.points, d.samplesPerPointSecond);
}
bool digest(const std::string &s) {
    return s.size() == 64 && s.find_first_not_of("0123456789abcdef") == s.npos;
}
bool restoredDays(const Partition &p, const Restore &r) {
    if (p.days.empty() || p.days.size() != r.days.size() || p.startMs % dayMs || p.endMs % dayMs ||
        (p.endMs - p.startMs) / dayMs != p.days.size())
        return false;
    Bytes rows = 0;
    for (std::size_t i = 0; i < p.days.size(); ++i) {
        const auto &a = p.days[i];
        const auto &b = r.days[i];
        if (a.startMs != p.startMs + dayMs * i || a.startMs != b.startMs || a.rows != b.rows ||
            a.rows > p.rows - rows || a.badValues > a.rows || a.badTimes > a.rows ||
            a.badValues != b.badValues || a.badTimes != b.badTimes || a.missing != b.missing ||
            !digest(a.qualityDigest) || a.qualityDigest != b.qualityDigest ||
            !digest(a.gapDigest) || a.gapDigest != b.gapDigest ||
            !digest(a.minuteDigest) || a.minuteDigest != b.minuteDigest)
            return false;
        rows += a.rows;
    }
    return rows == p.rows;
}
} // namespace
Online onlineBudget(Density d, unsigned days) {
    require(days >= 365 && d.freePercent < 100);
    auto samples = mul(mul(rate(d), 86400), days);
    auto windows = mul(mul(d.points, 1440), days);
    auto raw = mul(samples, d.rawBytes);
    auto minutes = mul(windows, d.minuteBytes);
    auto disk = scaled(add(raw, minutes), 100ULL + d.extraPercent, 100 - d.freePercent);
    return {samples, windows, raw, minutes, disk, mul(disk, 2)};
}
Recovery recoveryBudget(Density d, RecoveryInput x) {
    require(x.outageSeconds && x.replicaOfflineSeconds && x.walBytesPerSecond && x.walQuota &&
            x.replayQuota && x.writeAmplificationPercent >= 100 && x.ratedWriteBytes);
    auto bytesPerSecond = mul(rate(d), d.rawBytes);
    auto payload = mul(bytesPerSecond, x.outageSeconds);
    auto spool = scaled(payload, 100ULL + x.envelopePercent, 100);
    auto wal = mul(x.replicaOfflineSeconds, x.walBytesPerSecond);
    auto peak = add(add(wal, x.checkpointBytes), add(x.catchupBytes, x.rebuildBytes));
    auto daily = add(mul(add(bytesPerSecond, x.walBytesPerSecond), 86400),
                     add(mul(mul(d.points, 1440), d.minuteBytes), x.dailyOtherWrites));
    auto writes = scaled(daily, x.writeAmplificationPercent, 100);
    return {payload, spool, wal, peak, writes, x.ratedWriteBytes / writes, peak > x.walQuota, spool > x.replayQuota};
}
Backup backupBudget(Bytes daily, Bytes days, Bytes copies, Bytes wal, Bytes bandwidth) {
    require(daily && days && copies && bandwidth);
    auto image = add(mul(daily, days), wal);
    return {mul(image, copies), ceilRatio(image, bandwidth)};
}
Pressure pressure(Bytes used, Bytes quota, Bytes audit, unsigned days, unsigned high) {
    require(quota > audit && days >= 366 && high && high <= 100);
    bool alarm = used >= scaled(quota - audit, high, 100);
    return {alarm, alarm, alarm, days};
}
Daily summarize(Bytes start, Bytes rows, Bytes badValues, Bytes badTimes, Bytes missing,
                Bytes latest, Bytes durable, Bytes inventory, std::string quality,
                std::string gaps, std::string minutes) {
    require(start % dayMs == 0 && badValues <= rows && badTimes <= rows && latest >= durable &&
            digest(quality) && digest(gaps) && digest(minutes));
    return {start, rows, badValues, badTimes, missing, latest-durable, inventory,
            std::move(quality), std::move(gaps), std::move(minutes)};
}
bool compressCold(const Partition &p, Bytes now, unsigned days) {
    return days && p.startMs < p.endMs && now >= p.endMs && (now - p.endMs) / dayMs >= days;
}
bool mayDeleteRaw(const Partition &p, const Manifest &m, const Restore &r, const AggregateProof &a,
                  Bytes now, unsigned days) {
    return days >= 366 && compressCold(p, now, days) && m.offline && m.startMs == p.startMs &&
           m.endMs == p.endMs && m.rows == p.rows && digest(m.sha256) && m.sha256 == m.verifiedSha256 &&
           r.isolated && r.succeeded && r.archiveSha256 == m.sha256 && r.measuredRtoMs &&
           r.targetWatermark && r.restoredWatermark == r.targetWatermark && restoredDays(p, r) &&
           a.startMs == p.startMs && a.endMs == p.endMs && a.finalized && a.refreshExcludesRange;
}

Migration::Migration(Bytes watermark) : original_(watermark), deltaEnd_(watermark) {}
bool Migration::appendDelta(Bytes next) {
    if (phase_ == Phase::Frozen || phase_ == Phase::Merged || deltaEnd_ == maximum || next != deltaEnd_ + 1)
        return false;
    deltaEnd_ = next;
    if (phase_ == Phase::Reconciled)
        phase_ = Phase::Imported;
    return true;
}
bool Migration::importReplica(Bytes watermark) {
    if (phase_ != Phase::ReadOnly)
        return false;
    phase_ = watermark == original_ ? Phase::Imported : Phase::Failed;
    return phase_ == Phase::Imported;
}
bool Migration::reconcile(Bytes through, bool matches) {
    if (phase_ != Phase::Imported)
        return false;
    if (!matches || through != deltaEnd_) {
        fail();
        return false;
    }
    verified_ = through;
    phase_ = Phase::Reconciled;
    return true;
}
bool Migration::freeze(Bytes at) {
    if (phase_ != Phase::Reconciled || verified_ != at || at != deltaEnd_)
        return false;
    phase_ = Phase::Frozen;
    return true;
}
bool Migration::switchWriter() {
    if (phase_ != Phase::Frozen)
        return false;
    phase_ = Phase::Switched;
    return true;
}
void Migration::fail() {
    phase_ = Phase::Failed;
}
bool Migration::mergeBack(Bytes through, bool lossless) {
    if (phase_ != Phase::Failed || !lossless || through != deltaEnd_)
        return false;
    phase_ = Phase::Merged;
    return true;
}
} // namespace edge_gateway::history
