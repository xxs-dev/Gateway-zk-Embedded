#pragma once
#include "edge_gateway/agc_avc_realtime.hpp"
#include <cmath>
#include <vector>

namespace edge_gateway {
struct AgcMeterReading {
    AgcNs when;
    double p, q;
};
// t3 is the entry instant proved retrospectively by a continuous in-band observation window;
// stableAt is the later observation which supplies that proof. ACK is not a meter reading.
struct AgcAvcLatencyTracker {
    AgcNs t0{}, t1{}, t2{}, t3{}, first{}, stableAt{}, entered{};
    double startP{}, startQ{}, targetP{}, targetQ{}, tolerance{}, overshoot{}, deviation{};
    AgcNs window{}, maxMeterGap{};
    std::vector<AgcMeterReading> meter;
    using Interval = std::pair<AgcNs, AgcNs>;
    std::array<Interval, 6> stages() const {
        return {{{t0, t1}, {t1, t2}, {t2, t3}, {t0, t3}, {t0, first}, {t0, stableAt}}};
    }
    void observe(AgcMeterReading r) {
        if (!std::isfinite(r.p) || !std::isfinite(r.q) || r.when < t0 ||
            (!meter.empty() && r.when <= meter.back().when))
            throw std::invalid_argument("bad independent meter trace");
        if (!meter.empty() && r.when - meter.back().when > maxMeterGap)
            entered = 0;
        meter.push_back(r);
        if (!first && (std::abs(r.p - startP) > tolerance || std::abs(r.q - startQ) > tolerance))
            first = r.when;
        deviation = std::max(std::abs(r.p - targetP), std::abs(r.q - targetQ));
        for (auto over :
             {(r.p - targetP) * (targetP >= startP ? 1 : -1), (r.q - targetQ) * (targetQ >= startQ ? 1 : -1)})
            overshoot = std::max(overshoot, over);
        if (deviation > tolerance) {
            entered = 0;
            return;
        }
        if (!entered)
            entered = r.when;
        if (!stableAt && r.when - entered >= window) {
            t3 = entered;
            stableAt = r.when;
        }
    }
};
} // namespace edge_gateway
