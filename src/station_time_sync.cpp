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
bool stamp(std::int64_t t) { return t >= 0 && t < INT64_MAX - maxAge; }
} // namespace
std::int64_t stationMonotonicMs() {
#ifdef __linux__
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0)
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
    auto remaining = parentUntil() - now;
    activeUntil_ = std::max(activeUntil_, now + std::min(maxLease, remaining));
    return {r, remaining};
}
StationClockGuard::StationClockGuard(std::uint64_t incarnation, Clock mono) : mono_(std::move(mono)), epoch_(0) {
    if (incarnation && incarnation <= UINT32_MAX)
        epoch_ = (incarnation << 32) | 1;
}
void StationClockGuard::publishRtFence() {
    rtParentUntil_.store(parentUntil());
    rtEpoch_.store(state_ == StationTimeState::Normal ? epoch_ : 0);
}
void StationClockGuard::fence() {
    rtEpoch_.store(0);
    if (epoch_)
        epoch_ = (static_cast<std::uint32_t>(epoch_) == UINT32_MAX) ? 0 : epoch_ + 1;
    activeUntil_ = 0;
    issued_ = {};
    normalCount_ = 0;
}
std::int64_t StationClockGuard::parentUntil() const {
    return std::min(measurementUntil_, high_.proofUntil);
}
void StationClockGuard::interrupt(StationTimeReason why) {
    fence();
    reason_ = why;
    expired_ = true; // no old deadline may overwrite this more specific fencing reason
    state_ = StationTimeState::Desync;
    recovering_ = true;
}
void StationClockGuard::expire(std::int64_t now) {
    if (!expired_ && (!stamp(now) || now < last_.monoMs || now >= parentUntil())) {
        interrupt(StationTimeReason::Expired);
        expired_ = true;
    }
}
// high_ is independent of measurement history. Never repair a gap with repeated snapshots.
bool StationClockGuard::advanceWatermark(const StationEventWatermark &m) {
    if (!m.healthy || !m.collector || !m.seq || mono_() >= m.proofUntil) {
        // A parseable but unhealthy/recently expired witness can retract authority, never grant it.
        // Latch its high-water marks too: an earlier healthy message cannot repair the loss.
        const bool newlyReported =
            m.seq && (m.collector > high_.collector ||
                      (m.collector == high_.collector &&
                       (m.seq > high_.seq || m.step > high_.step || m.switched > high_.switched)));
        if (m.seq && m.collector > high_.collector)
            high_ = m;
        else if (m.seq && m.collector && m.collector == high_.collector) {
            high_.seq = std::max(high_.seq, m.seq);
            high_.step = std::max(high_.step, m.step);
            high_.switched = std::max(high_.switched, m.switched);
        }
        if (!continuityLost_ || newlyReported)
            interrupt(StationTimeReason::ChannelLost);
        continuityLost_ = true;
        return false;
    }
    if (!high_.collector) {
        high_ = m;
        continuityLost_ = false;
        return true;
    }
    if (m.collector < high_.collector ||
        (m.collector == high_.collector &&
         (m.seq < high_.seq || m.step < high_.step || m.switched < high_.switched))) {
        if (m.collector == high_.collector) {
            high_.seq = std::max(high_.seq, m.seq);
            high_.step = std::max(high_.step, m.step);
            high_.switched = std::max(high_.switched, m.switched);
        }
        if (!continuityLost_)
            interrupt(StationTimeReason::Continuity);
        continuityLost_ = true;
        return false;
    }
    if (m.collector == high_.collector && m.seq == high_.seq && m.step == high_.step &&
        m.switched == high_.switched) {
        if (mono_() >= high_.proofUntil && !continuityLost_) {
            interrupt(StationTimeReason::ChannelLost);
            continuityLost_ = true;
        }
        // A fresh heartbeat proves only channel liveness; it cannot renew the source measurement.
        high_.proofUntil = m.proofUntil;
        rtParentUntil_.store(parentUntil()); // honor a newly shortened parent proof immediately
        return !continuityLost_;
    }
    // A higher, durably allocated witness incarnation is a new authenticated handshake.
    // Within it, a missed event requires one subsequent consecutive event to re-establish continuity.
    bool contiguous = m.collector > high_.collector || (m.seq > high_.seq && m.seq - high_.seq == 1);
    high_ = m;
    continuityLost_ = !contiguous;
    eventAt_ = mono_();
    interrupt(StationTimeReason::Continuity);
    return false; // never count the observation which discovered the event
}
void StationClockGuard::observe(const StationTimeObservation &o) {
    std::lock_guard<std::mutex> lock(mutex_);
    observeLocked(o);
    publishRtFence();
}
void StationClockGuard::observeLocked(const StationTimeObservation &o) {
    const auto now = mono_();
    expire(now);
    const auto priorMeasurementUntil = measurementUntil_;
    const auto priorProofUntil = high_.proofUntil;
    if (!advanceWatermark({o.eventChannelHealthy, o.collectorEpoch, o.eventSeq, o.clockStepEpoch,
                           o.sourceSwitchEpoch, o.eventProofUntil}) ||
        o.monoMs <= eventAt_)
        return;
    bool step = observed_ && last_.collectorEpoch == o.collectorEpoch && last_.eventSeq == o.eventSeq &&
                (last_.gmTimeBaseIndicator != o.gmTimeBaseIndicator || o.monoMs < last_.monoMs ||
                 std::abs(static_cast<long double>(o.wallMs) - last_.wallMs -
                          (static_cast<long double>(o.monoMs) - last_.monoMs)) > 5);
    using R = StationTimeReason;
    const bool sameGeneration = observed_ && last_.collectorEpoch == o.collectorEpoch &&
        last_.eventSeq == o.eventSeq && last_.clockStepEpoch == o.clockStepEpoch &&
        last_.sourceSwitchEpoch == o.sourceSwitchEpoch;
    const bool sameStamp = sameGeneration && o.monoMs == last_.monoMs;
    const bool identified = o.referenceUtcSec > 0 && o.ingressTaiNs > 0;
    if ((sameStamp && o.measurementAgeMs != last_.measurementAgeMs) ||
        (!identified && (o.referenceUtcSec || o.ingressTaiNs)) ||
        (sameGeneration && (o.referenceUtcSec < last_.referenceUtcSec || o.ingressTaiNs < last_.ingressTaiNs))) {
        interrupt(R::Measurement);
        return;
    }
    // Age is an upper bound: only the earliest possible capture may prove it followed the event.
    const bool bounded = stamp(o.monoMs) && o.measurementAgeMs >= 0 && o.measurementAgeMs < maxAge;
    const auto earliest = bounded ? o.monoMs - o.measurementAgeMs : 0;
    if (eventAt_ >= 0 && bounded && earliest <= eventAt_) {
        interrupt(R::Measurement);
        return;
    }
    const bool repeatedSource = identified && observed_ &&
        (o.referenceUtcSec == last_.referenceUtcSec || o.ingressTaiNs == last_.ingressTaiNs);
    if (repeatedSource && !sameGeneration) {
        interrupt(R::Measurement); // relabelling a pre-event measurement cannot make it new
        return;
    }
    const bool duplicate = sameStamp || repeatedSource ||
        (sameGeneration && !identified && earliest + maxAge == measurementUntil_);
    measurementUntil_ = bounded ? earliest + maxAge : 0;
    if (duplicate) {
        // Clamp the two parents independently. Only a separate heartbeat may refresh channel proof.
        measurementUntil_ = std::min(measurementUntil_, priorMeasurementUntil);
        high_.proofUntil = std::min(high_.proofUntil, priorProofUntil);
    }
    observed_ = true;
    last_ = o;
    R why = R::Ok;
    if (step) {
        eventAt_ = now;
        why = R::ClockStep;
    } else if (!epoch_ || !stamp(o.monoMs) || !stamp(now) || now < o.monoMs || now - o.monoMs >= maxAge ||
             o.wallMs <= 0)
        why = R::Expired;
    else if (!o.sourceLocked)
        why = R::SourceUnlocked;
    else if (!o.sourceAuthorized)
        why = R::Unauthorized;
    else if (!o.systemLocked)
        why = R::SystemUnlocked;
    else if (!o.phcChainTrusted)
        why = R::ChainUntrusted;
    else if (!std::isfinite(o.offsetMs) || std::abs(o.offsetMs) > 50)
        why = R::OffsetInvalid;
    else if ((std::abs(o.offsetMs) <= 5 && o.errorBoundUs > 5000) || now >= parentUntil())
        why = R::Measurement;
    expired_ = why != R::Ok;
    if (why != R::Ok) {
        interrupt(why);
        return;
    }
    if (std::abs(o.offsetMs) > 5) {
        if (state_ == StationTimeState::Normal)
            fence();
        normalCount_ = 0;
        state_ = recovering_ ? StationTimeState::Desync : StationTimeState::Warning;
        reason_ = R::OffsetWarning;
        return;
    }
    if (recovering_) {
        reason_ = R::Recovering;
        if (duplicate || ++normalCount_ < 10)
            return;
        recovering_ = false;
    }
    state_ = StationTimeState::Normal;
    reason_ = R::Ok;
}
void StationClockGuard::collectorStopped() {
    std::lock_guard<std::mutex> lock(mutex_);
    interrupt(StationTimeReason::Stopped);
    continuityLost_ = expired_ = true;
}
void StationClockGuard::observeEvents(const StationEventWatermark &e) {
    std::lock_guard<std::mutex> lock(mutex_);
    advanceWatermark(e);
    publishRtFence();
}
void StationClockGuard::notifyEvent(std::uint64_t collector, std::uint64_t seq, std::uint64_t step,
                                    std::uint64_t switched) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A notification is not a heartbeat. It cannot extend the existing proof lease.
    advanceWatermark({true, collector, seq, step, switched, high_.collector ? high_.proofUntil : mono_()});
}
void StationClockGuard::poll(StationTimeCollector &collector) {
    try {
        const auto before = collector.events();
        observeEvents(before);
        const auto start = snapshot().clockEpoch;
        auto o = collector.sample();
        const auto after = collector.events();
        std::lock_guard<std::mutex> lock(mutex_);
        if (!advanceWatermark(after) || epoch_ != start || !sameStationEvents(before, after) ||
            o.collectorEpoch != after.collector || o.eventSeq != after.seq || o.clockStepEpoch != after.step ||
            o.sourceSwitchEpoch != after.switched)
            return;
        observeLocked(o);
        publishRtFence();
    } catch (...) {
        collectorStopped();
    }
}
StationTimeSnapshot StationClockGuard::snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto now = mono_();
    expire(now);
    return {state_,
            epoch_,
            last_.offsetMs,
            observed_ && std::isfinite(last_.offsetMs),
            state_ == StationTimeState::Normal && now < activeUntil_,
            reason_,
            observed_ && stamp(last_.monoMs) && now >= last_.monoMs ? now - last_.monoMs : -1,
            observed_ && state_ == StationTimeState::Desync,
            state_ == StationTimeState::Normal};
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
    const auto end = std::min(c.started + maxLease, parentUntil() - rtt) - uncertainty;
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
    static constexpr const char *reasons[] = {"startup",
                                              "recovering",
                                              "ok",
                                              "offset_warning",
                                              "offset_invalid",
                                              "source_unlocked",
                                              "unauthorized_source",
                                              "system_unlocked",
                                              "chain_untrusted",
                                              "channel_lost",
                                              "continuity",
                                              "clock_step",
                                              "expired",
                                              "measurement",
                                              "stopped"};
    out << ",\"reason\":\"" << reasons[static_cast<unsigned>(s.reason)] << "\",\"observationAgeMs\":";
    if (s.observationAgeMs < 0)
        out << "null";
    else
        out << s.observationAgeMs;
    out << ",\"historical\":" << (s.historical ? "true" : "false")
        << ",\"crossNodeComparable\":" << (s.crossNodeComparable ? "true" : "false");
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
