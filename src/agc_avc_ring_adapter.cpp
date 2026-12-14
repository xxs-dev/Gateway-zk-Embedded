#include "edge_gateway/agc_avc_realtime.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace edge_gateway {
namespace {
AgcNs ns(std::int64_t ms) { return ms < 0 || ms > INT64_MAX / 1000000 ? 0 : ms * 1000000; }
bool configured(const AgcAvcPointRefConfig &r) { return r.required || !r.pointCode.empty() || r.index > 0; }
bool unsafe(std::size_t index, double value) {
    if (index == 2) return value != 1; // remote enable
    if (index == 3 || index == 4) return value != 0; // emergency stop / fire
    if (index < 5) return false;
    switch ((index - 5) % 10) {
    case 0: case 1: return value != 1; // online, ready
    case 2: return value < 0 || value > 100;
    case 5: case 6: return value != 0 && value != 1;
    case 7: case 8: case 9: return value < 0;
    default: return false;
    }
}
} // namespace
AgcRingAdapter::AgcRingAdapter(StationAtomicSampleRing &ring, std::shared_ptr<StationClockGuard> guard,
                               AgcDispatchIngress &ingress, const AgcAvcConfig &c, const AgcRtClock &clk,
                               std::uint32_t skew, std::uint32_t budget)
    : ring_(ring), guard_(std::move(guard)), ingress_(ingress), clock_(clk), skew_(skew), budget_(budget),
      maxAge_(c.inputMaxAgeMs) {
    if (c.inputMaxAgeMs <= 0) throw std::invalid_argument("missing SAS1 point age limit");
    if (!guard_)
        throw std::invalid_argument("missing local SAS1 clock authority");
    codes_ = bindings(c);
    samples_.resize(codes_.size());
}
std::vector<std::string> AgcRingAdapter::bindings(const AgcAvcConfig &c) {
    std::vector<std::string> codes;
    if (c.pcs.empty() || c.pcs.size() > agcMaxPcs)
        throw std::invalid_argument("invalid SAS1 station profile");
    auto bind = [&](const AgcAvcPointRefConfig &ref) {
        if (ref.pointCode.empty() || ref.pointCode.size() >= sizeof(StationAtomicSampleRecord::pointCode) ||
            std::find(codes.begin(), codes.end(), ref.pointCode) != codes.end())
            throw std::invalid_argument("missing/ambiguous SAS1 aggregate pointCode: " + ref.pointCode);
        codes.push_back(ref.pointCode);
    };
    // Only authenticated direct P/Q dispatch and the fixed set of aggregate feedbacks are supported.
    for (auto *ref : {&c.agc.frequency, &c.avc.mode, &c.avc.targetVoltage, &c.avc.targetPowerFactor,
                      &c.avc.pccVoltage, &c.avc.pccPowerFactor})
        if (configured(*ref))
            throw std::invalid_argument("unsupported SAS1 frequency/AVC dependency");
    bind(c.agc.pccActivePower);
    bind(c.avc.pccReactivePower);
    bind(c.interlocks.remoteEnable);
    bind(c.interlocks.emergencyStop);
    bind(c.interlocks.fireAlarm);
    for (auto &p : c.pcs) {
        auto &b = p.points;
        bind(b.online);
        bind(b.ready);
        bind(b.soc);
        bind(b.actualP);
        bind(b.actualQ);
        bind(b.chargeAllowed);
        bind(b.dischargeAllowed);
        bind(b.availableChargeKw);
        bind(b.availableDischargeKw);
        bind(b.dynamicReactiveLimitKvar);
        // Do not silently omit site-specific thermal/current/capability dependencies from a frozen view.
        if (configured(b.temperature) || !b.acCurrent.empty() ||
            p.temperatureDerateStartC != 0 || p.temperatureStopC != 0 ||
            p.currentDerateStartPercent != 0 || p.currentStopPercent != 0 ||
            configured(p.ratedActivePowerKw.sourcePoint) || configured(p.ratedApparentPowerKva.sourcePoint) ||
            !b.acVoltage.empty() || p.ratedActivePowerKw.hasSourcePoint || p.ratedApparentPowerKva.hasSourcePoint)
            throw std::invalid_argument("unsupported aggregate SAS1 capability dependency");
    }
    return codes;
}
AgcRealtimeSnapshot AgcRingAdapter::read() {
    AgcRealtimeSnapshot s{};
    s.command = ingress_.command();
    // One finite drain per poll. If the producer outruns it, do not certify an intermediate view.
    s.ringTail = ring_.publishedCount();
    const auto permit = ingress_.permit();
    const auto now = clock_.now();
    s.epoch = guard_->snapshot().clockEpoch;
    s.permit = permit.serial();
    s.permitUntil = ns(permit.deadline());
    s.generation = ring_.generation();
    const bool usable = guard_->issuedHere(permit) && guard_->usable(permit, s.epoch);
    bool authorized = false;
    try {
        authorized = ingress_.authorized(s.command) && now >= s.command.received &&
                     now < s.command.deadline && now < s.command.leaseUntil;
    } catch (...) { /* unreadable authority is denial */ }
    auto fault = [&] {
        revision_.store(0);
        boundLease_ = std::max(boundLease_, s.command.lease);
        boundPermit_ = std::max(boundPermit_, s.permit);
        signalFault(s);
    };
    // command(), authorized() and even the point-by-point freeze can straddle permit expiry.
    auto sendPermitExpired = [&] {
        if (!settling() || clock_.now() < previous_.permitUntil ||
            !ingress_.settlementCurrent(previous_.command)) return false;
        s.command = {};
        authorized = false;
        return true;
    };
    if (wasAuthorized_ && !authorized && !sendPermitExpired())
        fault(); // RT may never observe the intervening denied frame
    // Empty polls between renewals must not advance either half of the window.
    if (authorized && usable && s.command.lease > boundLease_ && s.permit > boundPermit_) {
        boundLease_ = s.command.lease;
        boundPermit_ = s.permit;
        authorityId_ = 0;
    }
    const bool changed = !previous_.pollSeq || s.ringTail != previous_.ringTail || s.epoch != previous_.epoch ||
                         s.generation != previous_.generation || s.permit != previous_.permit ||
                         s.permitUntil != previous_.permitUntil || usable != wasUsable_ ||
                         authorized != wasAuthorized_ || !s.command.matches(previous_.command);
    if (changed) revision_.store(0); // fence the previous observation before rebuilding its replacement
    bool drained = false;
    auto finish = [&] {
        s.pollSeq = previous_.pollSeq + 1;
        s.observationVersion = previous_.observationVersion +
            (changed || s.quality != previous_.quality || s.interlocked != previous_.interlocked);
        previous_ = s;
        wasUsable_ = usable;
        wasAuthorized_ = authorized;
        std::lock_guard<std::mutex> l(gate_);
        latestPermit_ = permit;
        revision_.store(s.quality && authorized && usable ? s.observationVersion : 0);
        if (drained) drainedTail_.store(s.ringTail);
        return s;
    };
    bool faulted = false;
    auto invalidate = [&](std::int64_t receipt) {
        faulted = true;
        fault(); // before consuming another record, even when the next value clears the fault
        faultReceiptMs_ = std::max(faultReceiptMs_, receipt);
        std::fill(samples_.begin(), samples_.end(), CommittedStationSample{});
    };
    for (unsigned n = 0; n < 1024; ++n) {
        CommittedStationSample sample;
        auto r = ring_.consume(sample);
        if (r == StationRingResult::Empty) {
            drained = true;
            break;
        }
        if (r != StationRingResult::Ok) {
            invalidate(now / 1000000);
            return finish();
        }
        const auto i = std::find(codes_.begin(), codes_.end(), sample.record().pointCode);
        if (i != codes_.end()) {
            revision_.store(0);
            const auto index = static_cast<std::size_t>(i - codes_.begin());
            const auto &rec = sample.record();
            if (!mapping_) mapping_ = rec.mappingEpoch;
            if (!authorityId_) authorityId_ = rec.authorityId;
            const auto deadline = stationSampleDeadline(rec, maxAge_);
            if (rec.errorBoundUs > budget_ || rec.authorityId != authorityId_ ||
                rec.mappingEpoch != mapping_ || !deadline || now >= ns(*deadline) ||
                rec.receivedMonotonicMs > now / 1000000 ||
                unsafe(index, rec.value)) {
                invalidate(now / 1000000);
                continue;
            }
            // A later sequence alone does not prove a later capture. Subtract transport and error
            // from the local receipt; equal or overlapping millisecond intervals cannot recover.
            if (faultReceiptMs_ >= 0 && *deadline - std::min(rec.maxAgeMs, maxAge_) <= faultReceiptMs_)
                continue;
            samples_[index] = std::move(sample);
        }
    }
    if (!drained || !usable || !authorized) return finish();
    std::vector<PermittedStationPoint> points;
    points.reserve(samples_.size());
    for (auto &sample : samples_)
        points.push_back({sample, guard_, permit, maxAge_});
    auto view = StationMultiPointView::freeze(std::move(points), now / 1000000, skew_, budget_);
    if (!view) {
        if (!faulted && previous_.quality && !sendPermitExpired()) invalidate(now / 1000000);
        return finish();
    }
    // A frozen view can come entirely from cache, without consuming a record in this window.
    authorityId_ = samples_.front().record().authorityId;
    s.sampleUntil = INT64_MAX;
    s.generation = samples_.front().watermark();
    for (auto &p : samples_) {
        s.sampled = std::max(s.sampled, ns(p.record().receivedMonotonicMs));
        s.sampleUntil = std::min(s.sampleUntil, ns(*stationSampleDeadline(p.record(), maxAge_)));
    }
    const auto v = [&](std::size_t i) { return samples_[i].record().value; };
    s.pccP = v(0);
    s.pccQ = v(1);
    s.interlocked = v(2) != 1 || v(3) != 0 || v(4) != 0;
    for (std::size_t i = 5; i < samples_.size(); i += 10) {
        auto &p = s.pcs[s.count++];
        p.ready = v(i) == 1 && v(i + 1) == 1;
        p.soc = v(i + 2);
        p.actualP = v(i + 3);
        p.actualQ = v(i + 4);
        p.charge = v(i + 5) == 1 ? v(i + 7) : 0;
        p.discharge = v(i + 6) == 1 ? v(i + 8) : 0;
        p.kvar = v(i + 9);
        if ((v(i + 5) != 0 && v(i + 5) != 1) || (v(i + 6) != 0 && v(i + 6) != 1))
            s.interlocked = true;
    }
    s.quality = true;
    return finish();
}
bool AgcRingAdapter::current(const AgcRealtimeSnapshot &s, AgcNs now) const noexcept {
    return now < s.sampleUntil && s.ringTail == ring_.publishedCount() && s.observationVersion == revision_.load() &&
           s.generation == ring_.generation() && guard_->localFenceOpen(s.epoch, now / 1000000);
}
bool AgcRingAdapter::settlementCurrent(const AgcRealtimeSnapshot &s, AgcNs now) {
    return ingress_.settlementCurrent(s.command) && guard_->localFenceOpen(s.epoch, now / 1000000) &&
           s.generation == ring_.generation();
}
std::uint64_t AgcRingAdapter::settlementDrainedThrough() const noexcept { return drainedTail_.load(); }
std::uint64_t AgcRingAdapter::settlementPublished() const noexcept { return ring_.publishedCount(); }
bool AgcRingAdapter::outletPermitted(const AgcRealtimeSnapshot &s, AgcNs now) {
    return checkOutlet(s, now) == AgcLiveCheck::Permitted;
}
AgcLiveCheck AgcRingAdapter::checkOutlet(const AgcRealtimeSnapshot &s, AgcNs now) {
    std::lock_guard<std::mutex> l(gate_);
    if (s.observationVersion != revision_.load() || s.ringTail != ring_.publishedCount())
        return AgcLiveCheck::Superseded;
    const auto livePermit = ingress_.permit();
    if (!s.command.matches(ingress_.command()) || livePermit.serial() != s.permit ||
        !guard_->issuedHere(livePermit) || !guard_->usable(livePermit, s.epoch) ||
        latestPermit_.serial() != s.permit || !guard_->usable(latestPermit_, s.epoch) ||
        s.interlocked || !ingress_.authorized(s.command))
        return AgcLiveCheck::Denied;
    if (s.observationVersion != revision_.load() || s.ringTail != ring_.publishedCount())
        return AgcLiveCheck::Superseded;
    return current(s, now) ? AgcLiveCheck::Permitted : AgcLiveCheck::Denied;
}
} // namespace edge_gateway
