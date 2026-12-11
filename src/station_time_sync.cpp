#include "edge_gateway/station_time_sync.hpp"
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <locale>
#include <sstream>
#include <stdexcept>
#ifdef __linux__
#include <time.h>
#endif
namespace edge_gateway {
namespace {
constexpr std::int64_t maxAge = 2000, maxLease = 80;
bool stamp(std::int64_t t) {
    return t >= 0 && t < INT64_MAX - maxAge;
}
} // namespace
std::int64_t stationMonotonicMs() {
#ifdef __linux__
    timespec t{};
    if (clock_gettime(CLOCK_BOOTTIME, &t) != 0)
        throw std::runtime_error("local monotonic clock unavailable");
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
#else
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
#endif
}
std::int64_t stationWallMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
bool ClockUsagePermit::clientUsable(std::uint64_t epoch) const {
    auto fence = clientFence_.lock();
    if (!nonce_ || epoch_ != epoch || !fence || !clientMono_)
        return false;
    auto now = clientMono_();
    return now >= started_ && now < deadline_ && fence->load() == clientGeneration_;
}
StationPermitClient::StationPermitClient(std::uint64_t incarnation, std::function<std::int64_t()> mono)
    : incarnation_(incarnation), mono_(std::move(mono)) {}
ClockUsagePermit
StationPermitClient::acquire(std::uint64_t epoch, std::uint32_t uncertainty,
                             const std::function<StationPermitReply(const StationPermitRequest &)> &exchange) {
    ClockUsagePermit p;
    auto prior = nonce_.load();
    do {
        if (!incarnation_ || !epoch || prior == UINT64_MAX || uncertainty >= maxLease)
            return p;
    } while (!nonce_.compare_exchange_weak(prior, prior + 1));
    auto generation = fence_->load();
    StationPermitRequest req{incarnation_, prior + 1, epoch};
    auto sent = mono_();
    if (!stamp(sent))
        return p;
    StationPermitReply reply;
    try {
        reply = exchange(req);
    } catch (...) {
        return p;
    }
    auto now = mono_();
    if (!stamp(now) || now < sent || now - sent >= maxLease || reply.echo.nonce != req.nonce ||
        reply.echo.clientIncarnation != incarnation_ || reply.echo.clockEpoch != epoch ||
        reply.parentRemainingMs <= 0 || reply.parentRemainingMs > maxAge)
        return p;
    auto rtt = now - sent;
    auto remaining = std::min(maxLease - rtt, reply.parentRemainingMs - rtt) - uncertainty;
    if (remaining <= 0 || fence_->load() != generation)
        return p;
    p.clientFence_ = fence_;
    p.clientGeneration_ = generation;
    p.clientMono_ = mono_;
    p.started_ = sent;
    p.deadline_ = now + remaining;
    p.nonce_ = req.nonce;
    p.epoch_ = epoch;
    return p;
}
StationPermitReply StationClockGuard::answer(const StationPermitRequest &r) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = mono_();
    expire(now);
    if (state_ != StationTimeState::Normal || !r.clientIncarnation || !r.nonce || r.clockEpoch != epoch_)
        return {};
    auto remaining = std::min(last_.monoMs + maxAge, last_.eventProofUntil) - now;
    activeUntil_ = std::max(activeUntil_, now + std::min(maxLease, remaining));
    return {r, remaining};
}
StationClockGuard::StationClockGuard(std::uint64_t incarnation, Clock mono) : mono_(std::move(mono)), epoch_(0) {
    if (incarnation && incarnation <= UINT32_MAX)
        epoch_ = (incarnation << 32) | 1;
}
void StationClockGuard::fence() {
    if (epoch_)
        epoch_ = (static_cast<std::uint32_t>(epoch_) == UINT32_MAX) ? 0 : epoch_ + 1;
    activeUntil_ = 0;
    issued_ = {};
    normalCount_ = 0;
}
void StationClockGuard::expire(std::int64_t now) {
    if (!expired_ &&
        (!stamp(now) || now < last_.monoMs || now - last_.monoMs >= maxAge || now >= last_.eventProofUntil)) {
        fence();
        state_ = StationTimeState::Desync;
        recovering_ = true;
        expired_ = true;
    }
}
void StationClockGuard::observe(const StationTimeObservation &o) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = mono_();
    expire(now);
    bool discontinuity =
        observed_ && (last_.collectorEpoch != o.collectorEpoch || last_.eventSeq != o.eventSeq ||
                      last_.clockStepEpoch != o.clockStepEpoch || last_.sourceSwitchEpoch != o.sourceSwitchEpoch ||
                      last_.gmTimeBaseIndicator != o.gmTimeBaseIndicator);
    if (observed_ && stamp(o.monoMs) && stamp(last_.monoMs) && o.wallMs > 0 && last_.wallMs > 0) {
        const long double delta =
            static_cast<long double>(o.wallMs) - last_.wallMs - (static_cast<long double>(o.monoMs) - last_.monoMs);
        discontinuity |= o.monoMs < last_.monoMs || std::abs(delta) > 5.0L;
    }
    const bool duplicate = observed_ && o.monoMs == last_.monoMs;
    const bool invalid = !epoch_ || !o.collectorEpoch || !o.eventSeq || !stamp(o.monoMs) || !stamp(now) ||
                         now < o.monoMs || now - o.monoMs >= maxAge || now >= o.eventProofUntil || o.wallMs <= 0 ||
                         !std::isfinite(o.offsetMs) || std::abs(o.offsetMs) > 50.0 || !o.sourceLocked ||
                         !o.sourceAuthorized || !o.systemLocked || !o.phcChainTrusted || !o.eventChannelHealthy;
    observed_ = true;
    last_ = o;
    expired_ =
        !stamp(o.monoMs) || !stamp(now) || now < o.monoMs || now - o.monoMs >= maxAge || now >= o.eventProofUntil;
    if (invalid || discontinuity) {
        if (state_ != StationTimeState::Desync || discontinuity || normalCount_)
            fence();
        recovering_ = true;
        normalCount_ = 0;
        state_ = StationTimeState::Desync;
        return;
    }
    if (std::abs(o.offsetMs) > 5.0) {
        if (state_ == StationTimeState::Normal)
            fence();
        normalCount_ = 0;
        state_ = recovering_ ? StationTimeState::Desync : StationTimeState::Warning;
        return;
    }
    if (recovering_) {
        if (duplicate || ++normalCount_ < 10)
            return;
        recovering_ = false;
    }
    state_ = StationTimeState::Normal;
}
void StationClockGuard::collectorStopped() {
    std::lock_guard<std::mutex> lock(mutex_);
    fence();
    recovering_ = true;
    expired_ = true;
    observed_ = false;
    state_ = StationTimeState::Desync;
}
void StationClockGuard::observeEvents(const StationEventWatermark &e) {
    if (e.healthy) {
        notifyEvent(e.collector, e.seq, e.step, e.switched);
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!last_.eventChannelHealthy)
        return;
    fence();
    last_.eventChannelHealthy = false;
    state_ = StationTimeState::Desync;
    recovering_ = true;
}
void StationClockGuard::notifyEvent(std::uint64_t collector, std::uint64_t seq, std::uint64_t step,
                                    std::uint64_t switched) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (collector == last_.collectorEpoch && seq == last_.eventSeq && step == last_.clockStepEpoch &&
        switched == last_.sourceSwitchEpoch)
        return;
    fence();
    recovering_ = true;
    state_ = StationTimeState::Desync;
    last_.collectorEpoch = collector;
    last_.eventSeq = seq;
    last_.clockStepEpoch = step;
    last_.sourceSwitchEpoch = switched;
}
void StationClockGuard::poll(StationTimeCollector &collector) {
    try {
        observe(collector.sample());
    } catch (...) {
        collectorStopped();
    }
}
StationTimeSnapshot StationClockGuard::snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto now = mono_();
    expire(now);
    return {state_, epoch_, last_.offsetMs, observed_ && std::isfinite(last_.offsetMs),
            state_ == StationTimeState::Normal && now < activeUntil_};
}
StationClockChallenge StationClockGuard::challenge() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto now = mono_();
    expire(now);
    if (state_ != StationTimeState::Normal || nonce_ == UINT64_MAX)
        return {};
    issued_ = {++nonce_, epoch_, now};
    return issued_;
}
ClockUsagePermit StationClockGuard::grant(const StationClockChallenge &c, std::uint32_t uncertainty) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = mono_();
    expire(now);
    ClockUsagePermit p;
    if (state_ != StationTimeState::Normal || !c.nonce || c.nonce != issued_.nonce || c.epoch != epoch_ ||
        c.started != issued_.started || now < c.started)
        return p;
    issued_ = {}; // single use, never extend a challenge on replay
    const auto rtt = now - c.started;
    if (rtt >= maxLease || uncertainty >= maxLease)
        return p;
    const auto end =
        std::min(c.started + maxLease, std::min(last_.monoMs + maxAge, last_.eventProofUntil) - rtt) - uncertainty;
    if (now >= end)
        return p;
    p.issuer_ = identity_;
    p.nonce_ = c.nonce;
    p.epoch_ = epoch_;
    p.started_ = c.started;
    p.deadline_ = end;
    activeUntil_ = std::max(activeUntil_, end);
    return p;
}
bool StationClockGuard::usable(const ClockUsagePermit &p, std::uint64_t epoch, std::int64_t notBefore,
                               std::int64_t before) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto now = mono_();
    expire(now);
    return (p.clientGeneration_ ? p.clientUsable(epoch) : p.issuer_.lock() == identity_) &&
           state_ == StationTimeState::Normal && p.nonce_ && p.epoch_ == epoch_ && epoch == epoch_ &&
           now >= notBefore && now < before && now >= p.started_ && now < p.deadline_;
}
std::string stationTimeDiagnostic(const StationTimeSnapshot &s) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    const char *name = s.state == StationTimeState::Normal
                           ? "Normal"
                           : (s.state == StationTimeState::Warning ? "Warning" : "Desync");
    out << "{\"timeSyncState\":\"" << name << "\",\"clockEpoch\":" << s.clockEpoch << ",\"offsetMs\":";
    if (s.observed && std::isfinite(s.offsetMs))
        out << s.offsetMs;
    else
        out << "null";
    out << ",\"timeQuality\":\""
        << (s.state == StationTimeState::Normal
                ? "trusted"
                : (s.state == StationTimeState::Warning ? "warning" : "TIME_INVALID"))
        << "\",\"permitActive\":" << (s.permitActive ? "true" : "false") << "}";
    return out.str();
}
StationProtocolQuality stationProtocolQuality(std::uint8_t bits, bool hasDeviceTs, bool fresh) {
    const bool value = (bits & ValueValid) != 0,
               source = hasDeviceTs && (bits & SourceTimeTrusted) && !(bits & TimeInvalid);
    return {value && fresh,   source, source && (bits & CrossNodeComparable), !value, !fresh, !source, source,
            !value || !fresh, !source};
}
} // namespace edge_gateway
