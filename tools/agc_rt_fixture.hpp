#pragma once
#include "edge_gateway/agc_avc_realtime.hpp"
namespace agc_fixture {
using namespace edge_gateway;
constexpr AgcNs ms = 1000000;
inline AgcAvcConfig config() {
    AgcAvcConfig c;
    c.enabled = true;
    c.shadowMode = false;
    c.submitWrites = true;
    c.cycleMs = 20;
    c.stationLimits.ratedApparentPowerKva = 120;
    c.stationLimits.ratedActivePowerKw = 100;
    c.agc.riseKwPerSec = c.agc.fallKwPerSec = c.avc.riseKvarPerSec = c.avc.fallKvarPerSec = 1e6;
    for (int i = 0; i < 2; ++i) {
        AgcAvcPcsConfig p;
        p.meterCode = "commissioned-simulator-pcs-" + std::to_string(i);
        p.ratedActivePowerKw.commissionedLimit = 50;
        p.ratedApparentPowerKva.commissionedLimit = 60;
        p.riseKwPerSec = p.fallKwPerSec = p.riseKvarPerSec = p.fallKvarPerSec = 1e6;
        c.pcs.push_back(p);
    }
    return c;
}
struct Bus : AgcRtBus {
    AgcRealtimeSnapshot s{};
    bool lease = true, interlock = true, sync = true;
    void command(AgcNs now, std::uint64_t trace, double p, double q = 0) {
        ++s.observationVersion;
        s.epoch = s.permit = 1;
        s.quality = true;
        s.count = 2;
        s.command = {trace, 1, now, now + 1000 * ms, now + 1000 * ms, p, q};
        s.sampled = now;
        s.sampleUntil = s.permitUntil = now + 1000 * ms;
        for (std::size_t i = 0; i < s.count; ++i)
            s.pcs[i] = {50, 0, 0, 50, 50, 60, true};
    }
    AgcRealtimeSnapshot read() override { return s; }
    bool current(const AgcRealtimeSnapshot &old, AgcNs) const noexcept override {
        return sync && old.observationVersion == s.observationVersion;
    }
    bool outletPermitted(const AgcRealtimeSnapshot &old, AgcNs now) override {
        return current(old, now) && lease && interlock;
    }
};
} // namespace agc_fixture
