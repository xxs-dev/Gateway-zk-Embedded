#include "edge_gateway/agc_avc_realtime.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace edge_gateway {
namespace {
AgcNs ns(std::int64_t ms) { return ms < 0 || ms > INT64_MAX / 1000000 ? 0 : ms * 1000000; }
} // namespace
AgcRingAdapter::AgcRingAdapter(StationAtomicSampleRing &ring, std::shared_ptr<StationClockGuard> guard,
                               AgcDispatchIngress &ingress, const AgcAvcConfig &c, const AgcRtClock &clk,
                               std::uint32_t skew, std::uint32_t budget)
    : ring_(ring), guard_(std::move(guard)), ingress_(ingress), clock_(clk), skew_(skew), budget_(budget) {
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
        if (b.temperature.required || !b.temperature.pointCode.empty() || !b.acCurrent.empty() ||
            !b.acVoltage.empty() || p.ratedActivePowerKw.hasSourcePoint || p.ratedApparentPowerKva.hasSourcePoint)
            throw std::invalid_argument("unsupported aggregate SAS1 capability dependency");
    }
    return codes;
}
AgcRealtimeSnapshot AgcRingAdapter::read() {
    AgcRealtimeSnapshot s{};
    s.sequence = ++sequence_;
    s.command = ingress_.command();
    // One finite drain per poll. If the producer outruns it, do not certify an intermediate view.
    s.ringTail = ring_.publishedCount();
    bool drained = false;
    for (unsigned n = 0; n < 1024; ++n) {
        CommittedStationSample sample;
        auto r = ring_.consume(sample);
        if (r == StationRingResult::Empty) {
            drained = true;
            break;
        }
        if (r != StationRingResult::Ok) {
            revision_.store(0);
            return s;
        }
        const auto i = std::find(codes_.begin(), codes_.end(), sample.record().pointCode);
        if (i != codes_.end()) {
            revision_.store(0);
            samples_[i - codes_.begin()] = std::move(sample);
        }
    }
    const auto permit = ingress_.permit();
    s.epoch = permit.epoch();
    s.permit = permit.serial();
    s.permitUntil = ns(permit.deadline());
    if (!drained || !guard_->issuedHere(permit)) {
        revision_.store(0);
        return s;
    }
    std::vector<PermittedStationPoint> points;
    points.reserve(samples_.size());
    for (auto &sample : samples_)
        points.push_back({sample, guard_, permit});
    auto now = clock_.now();
    auto view = StationMultiPointView::freeze(std::move(points), now / 1000000, skew_, budget_);
    if (!view) {
        revision_.store(0);
        return s;
    }
    s.sampled = now;
    s.sampleUntil = INT64_MAX;
    s.generation = samples_.front().watermark();
    for (auto &p : samples_)
        s.sampleUntil = std::min(s.sampleUntil, ns(*stationSampleDeadline(p.record())));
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
    {
        std::lock_guard<std::mutex> l(gate_);
        latestPermit_ = permit;
        revision_.store(s.sequence);
    }
    return s;
}
bool AgcRingAdapter::current(const AgcRealtimeSnapshot &s, AgcNs now) const noexcept {
    return s.ringTail == ring_.publishedCount() && s.sequence == revision_.load() &&
           s.generation == ring_.generation() && guard_->localFenceOpen(s.epoch, now / 1000000);
}
bool AgcRingAdapter::outletPermitted(const AgcRealtimeSnapshot &s, AgcNs now) {
    std::lock_guard<std::mutex> l(gate_);
    return current(s, now) && latestPermit_.serial() == s.permit && guard_->usable(latestPermit_, s.epoch) &&
           !s.interlocked && ingress_.authorized(s.command);
}
} // namespace edge_gateway
