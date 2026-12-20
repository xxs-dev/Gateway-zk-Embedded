#include "edge_gateway/edge_policy_shield.hpp"
#include "edge_gateway/edge_policy_model_store.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace edge_gateway;

namespace {

using Reason = PolicyFallbackReason;

void check(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "护栏测试第 %d 行失败\n", line);
        std::exit(1);
    }
}
#define CHECK(condition) check((condition), __LINE__)

bool near(double actual, double expected) {
    return std::abs(actual - expected) <= 1e-8;
}

PolicyShieldInput sample() {
    PolicyShieldInput input{};
    for (auto& phase : input.phases) {
        phase.negativeLimitKw = -100;
        phase.positiveLimitKw = 100;
        phase.lowVoltageV = 200;
        phase.highVoltageV = 240;
        phase.voltageV = 220;
        phase.emergencyKw = 15;
        phase.apparentKva = phase.pcsChargeKw = phase.pcsDischargeKw = 100;
        phase.rampKw = phase.rampKvar = 200;
    }
    input.bmsChargeKw = input.bmsDischargeKw = 300;
    input.socMin = 10;
    input.socMax = 90;
    input.soc = 50;
    input.ratedKw = 100;
    input.model.signConvention = PolicySignConvention::PositiveCharge;
    input.model.confidence = 0.9;
    input.baseline = input.model;
    return input;
}

void verifySafety(const PolicyShieldInput& input, const PolicyShieldResult& result) {
    double charge = 0;
    double discharge = 0;
    CHECK(result.action.signConvention == PolicySignConvention::PositiveCharge);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& phase = input.phases[i];
        const double p = result.action.p[i].kw;
        const double q = result.action.qKvar[i];
        CHECK(std::isfinite(p) && std::isfinite(q));
        CHECK(p * p + q * q <= phase.apparentKva * phase.apparentKva + 1e-8);
        CHECK(p <= phase.pcsChargeKw && p >= -phase.pcsDischargeKw);
        CHECK(input.soc > input.socMin || p >= 0);
        CHECK(input.soc < input.socMax || p <= 0);
        if (!result.rampOverridden) {
            CHECK(std::abs(p - phase.previousP.kw) <= phase.rampKw + 1e-8);
            CHECK(std::abs(q - phase.previousQKvar) <= phase.rampKvar + 1e-8);
        }
        if (!result.gridInfeasible) {
            CHECK(p + phase.loadKw >= phase.negativeLimitKw - 1e-8);
            CHECK(p + phase.loadKw <= phase.positiveLimitKw + 1e-8);
            if (phase.expansionDischargeKw > 0) CHECK(p <= -phase.expansionDischargeKw + 1e-8);
            if (phase.voltageV < phase.lowVoltageV - 8) CHECK(p <= -phase.emergencyKw + 1e-8);
            if (phase.voltageV > phase.highVoltageV + 8) CHECK(p >= phase.emergencyKw - 1e-8);
        }
        charge += std::max(0.0, p);
        discharge += std::max(0.0, -p);
    }
    CHECK(charge <= input.bmsChargeKw + 1e-8 && discharge <= input.bmsDischargeKw + 1e-8);
}

void phaseDemands() {
    PolicyFeatureFrame frame{};
    auto& v = frame.values;
    v[7] = 10; v[8] = 16; v[9] = 4;
    v[12] = 235; v[13] = 245; v[14] = 222;
    v[18] = 50; v[19] = v[20] = 30;
    v[30] = v[31] = 1;
    v[36] = 1; v[37] = 0.5;
    v[42] = 6; v[43] = 4;
    v[32] = 1; v[44] = -9;
    for (unsigned i = 0; i < 3; ++i) {
        v[24+i] = -10;
        v[27+i] = 10;
    }
    PolicyShieldInput input{};
    CHECK(policyLimits(frame, 30, input));
    const double expected[3][3] = {{0, 6, -3}, {0, -4, 4}, {-3, -3, -3}};
    for (unsigned s = 0; s < 3; ++s)
        for (unsigned i = 0; i < 3; ++i)
            CHECK(near(input.demands[s].target[i].kw, expected[s][i]));
    v[32] = 0;
    input.model.signConvention = PolicySignConvention::PositiveCharge;
    input.model.confidence = 1;
    for (unsigned first = 0; first < 2; ++first) {
        CHECK(policyLimits(frame, 30, input));
        auto result = EdgePolicyShield().apply(input);
        CHECK(result.reason == Reason::None && result.priorityGuardClipCount == 2);
        for (unsigned i = 0; i < 3; ++i)
            CHECK(near(result.action.p[i].kw, 0.9 * expected[first][i]));
        std::swap(v[36], v[37]);
    }
    frame.missingMask = 1ULL << 12;
    CHECK(!policyLimits(frame, 30, input));
    v[30] = 0;
    CHECK(policyLimits(frame, 30, input));
    frame.missingMask = 1ULL << 8;
    CHECK(!policyLimits(frame, 30, input));
    frame.missingMask = 0;
    v[43] = -1;
    CHECK(!policyLimits(frame, 30, input));
}

void gridAndPriority() {
    auto input = sample();
    input.phases[0].loadKw = -120;
    input.phases[1].loadKw = 115;
    input.phases[2].expansionDischargeKw = 20;
    input.model.p = {{{-40}, {40}, {40}}};
    auto& plan = input.demands[4];
    plan = {true, 6, input.model.p};
    auto result = EdgePolicyShield().apply(input);
    CHECK(!result.gridInfeasible);
    verifySafety(input, result);
    CHECK(result.action.p[0].kw == 20 && result.action.p[1].kw == -15 && result.action.p[2].kw == -20);

    input.phases[0].loadKw = input.phases[1].loadKw = 0;
    input.phases[2].expansionDischargeKw = 0;
    input.phases[0].voltageV = 249;
    input.phases[1].voltageV = 191;
    input.phases[2].voltageV = 192;
    result = EdgePolicyShield().apply(input);
    CHECK(!result.gridInfeasible);
    CHECK(result.action.p[0].kw == 15 && result.action.p[1].kw == -15 && result.action.p[2].kw == 40);
    input.phases[0].voltageV = 248;
    input.phases[1].voltageV = 220;
    auto& high = input.demands[5];
    high = {true, 1, {{{15}, {-20}, {0}}}};
    result = EdgePolicyShield().apply(input);
    CHECK(near(result.action.p[0].kw, 13.5) && near(result.action.p[1].kw, -18));
    CHECK(result.priorityGuardClipCount == 2 && near(result.clipDeltaKw, 111.5));
    CHECK(result.action.p[2].kw == 40);
    input.model.p[0].kw = 25;
    CHECK(EdgePolicyShield().apply(input).action.p[0].kw == 25);
    std::swap(plan.rank, high.rank);
    result = EdgePolicyShield().apply(input);
    CHECK(result.action.p[0].kw == -36 && result.action.p[1].kw == 40);
    plan.enabled = false;
    high.enabled = false;
    CHECK(EdgePolicyShield().apply(input).action.p[0].kw == 25);

    // 低优策略先出现在数组里，不能抢走高优目标的电池额度。
    high = {true, 1, {{{20}, {0}, {0}}}};
    plan = {true, 2, {{{-40}, {40}, {0}}}};
    input.bmsChargeKw = 20;
    result = EdgePolicyShield().apply(input);
    CHECK(near(result.action.p[0].kw, 18) && near(result.action.p[1].kw, 2));
    verifySafety(input, result);
    input.phases[2].loadKw = -112;
    result = EdgePolicyShield().apply(input);
    CHECK(!result.gridInfeasible && near(result.action.p[2].kw, 12) && near(result.action.p[0].kw, 8));
    verifySafety(input, result);
}

void physicalLimits() {
    auto input = sample();
    input.model.p = {{{60}, {30}, {-80}}};
    input.model.qKvar = {{-95, 30, 80}};
    auto result = EdgePolicyShield().apply(input);
    CHECK(near(result.action.qKvar[0], -80) && near(result.action.qKvar[2], 60));
    verifySafety(input, result);
    input.bmsChargeKw = 45;
    input.bmsDischargeKw = 20;
    result = EdgePolicyShield().apply(input);
    CHECK(near(result.action.p[0].kw, 30) && near(result.action.p[1].kw, 15) && near(result.action.p[2].kw, -20));
    verifySafety(input, result);
    input.soc = input.socMax;
    input.phases[0].previousP.kw = 30;
    input.phases[0].rampKw = 1;
    input.phases[0].loadKw = -110;
    result = EdgePolicyShield().apply(input);
    CHECK(result.rampOverridden && result.gridInfeasible && result.action.p[0].kw == 0);
    verifySafety(input, result);
    input.soc = input.socMin;
    result = EdgePolicyShield().apply(input);
    CHECK(!result.rampOverridden && result.action.p[2].kw == 0);
    verifySafety(input, result);
    input.soc = 50;
    input.phases[0].previousQKvar = 90;
    input.phases[0].rampKvar = 2;
    input.phases[0].rampKw = 100;
    input.bmsChargeKw = 300;
    result = EdgePolicyShield().apply(input);
    CHECK(near(result.action.qKvar[0], 88) && near(result.action.p[0].kw, std::sqrt(10000 - 88 * 88)));
    verifySafety(input, result);
    input.phases[0].previousP.kw = 60;
    input.phases[0].rampKw = 1;
    input.bmsChargeKw = 5;
    result = EdgePolicyShield().apply(input);
    CHECK(result.rampOverridden && result.gridInfeasible && near(result.action.p[0].kw, 5));
    verifySafety(input, result);
}

void fallbackAndRecovery() {
    auto input = sample();
    auto& phase = input.phases[0];
    phase.previousP.kw = 10;
    phase.previousQKvar = 6;
    phase.rampKw = 2;
    phase.rampKvar = 1;
    input.model.p[0].kw = 12;
    input.model.qKvar[0] = 7;
    input.baseline.p[0].kw = -30;
    input.baseline.qKvar[0] = -8;
    input.elapsedMs = 20;
    CHECK(EdgePolicyShield().apply(input).reason == Reason::None);
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    for (unsigned fault = 0; fault < 6; ++fault) {
        auto bad = input;
        Reason expected = Reason::InvalidModel;
        switch (fault) {
        case 0: bad.elapsedMs = 20.01; expected = Reason::Timeout; break;
        case 1: bad.model.p[0].kw = nan; break;
        case 2: bad.model.qKvar[2] = std::numeric_limits<double>::infinity(); break;
        case 3: bad.model.confidence = 0.59; expected = Reason::LowConfidence; break;
        case 4: bad.model.confidence = nan; break;
        case 5: bad.model.signConvention = PolicySignConvention::PositiveDischarge; break;
        }
        EdgePolicyShield shield;
        auto result = shield.apply(bad);
        CHECK(result.reason == expected && result.action.p[0].kw == 8 && result.action.qKvar[0] == 5);
        verifySafety(bad, result);
        auto healthy = input;
        healthy.model.p[0].kw = 5;
        healthy.model.qKvar[0] = 1;
        for (unsigned cycle = 1; cycle <= 5; ++cycle) {
            auto& current = healthy.phases[0];
            current.previousP = result.action.p[0];
            current.previousQKvar = result.action.qKvar[0];
            result = shield.apply(healthy);
            verifySafety(healthy, result);
            CHECK(result.reason == (cycle == 5 ? Reason::None : expected));
            CHECK(result.action.p[0].kw == current.previousP.kw + (cycle == 5 ? 2 : -2));
        }
    }
    EdgePolicyShield shield;
    input.model.p[0].kw = 28;
    for (unsigned i = 1; i <= 9; ++i) CHECK(shield.apply(input).largeClipCycles == i);
    input.model.p[0].kw = 27;
    CHECK(shield.apply(input).largeClipCycles == 0);
    input.model.p[0].kw = 28;
    for (unsigned i = 1; i <= 9; ++i) CHECK(shield.apply(input).reason == Reason::None);
    auto result = shield.apply(input);
    CHECK(result.reason == Reason::Drift && result.largeClipCycles == 10 && result.action.p[0].kw == 8);
    input.model.p[0].kw = 12;
    CHECK(shield.apply(input).healthyCycles == 1);
    input.model.p[0].kw = nan;
    CHECK(shield.apply(input).healthyCycles == 0);
    input.baseline.p[0].kw = nan;
    result = shield.apply(input);
    CHECK(result.reason == Reason::InvalidBaseline && result.action.p[0].kw == 8);
    input.bmsChargeKw = nan;
    result = shield.apply(input);
    CHECK(result.reason == Reason::InvalidLimits && result.action.p[0].kw == 0);

    input = sample();
    input.demands[0] = {true, 1, {{{20}, {0}, {0}}}};
    input.model.p[0].kw = -20;
    input.baseline.p[0].kw = 25;
    EdgePolicyShield drift;
    for (unsigned i = 0; i < 10; ++i) result = drift.apply(input);
    CHECK(result.reason == Reason::Drift && result.action.p[0].kw == 25);
    CHECK(result.priorityGuardClipCount == 1 && near(result.clipDeltaKw, 38));
    input.model.p[0].kw = 22;
    for (unsigned i = 0; i < 4; ++i) CHECK(drift.apply(input).action.p[0].kw == 25);
    CHECK(drift.apply(input).action.p[0].kw == 22);
}

void sweep() {
    // 穷举六个策略的所有次序及方向，原始建议始终与最高优策略反向。
    std::array<unsigned, 6> ranks{{1, 2, 3, 4, 5, 6}};
    unsigned cases = 0;
    do {
        for (unsigned mask = 0; mask < 64; ++mask) {
            auto input = sample();
            double first = 0;
            for (unsigned i = 0; i < ranks.size(); ++i) {
                const double sign = (mask & (1u << i)) ? 1 : -1;
                const double target = sign * (10 + i);
                input.demands[i] = {true, ranks[i], {{{target}, {-target}, {0}}}};
                if (ranks[i] == 1) first = target;
            }
            input.model.p = {{{-first}, {first}, {99}}};
            input.model.qKvar = {{120, -120, 75}};
            input.bmsChargeKw = input.bmsDischargeKw = 20;
            const auto result = EdgePolicyShield().apply(input);
            CHECK(!result.gridInfeasible && !result.rampOverridden);
            CHECK(result.action.p[0].kw / first >= 0.9 - 1e-10);
            CHECK(result.action.p[1].kw / -first >= 0.9 - 1e-10);
            verifySafety(input, result);
            ++cases;
        }
    } while (std::next_permutation(ranks.begin(), ranks.end()));
    CHECK(cases == 46080);
    std::printf("%u 组优先级及方向组合，未出现倒挂和安全越界\n", cases);
}

} // namespace

int main() {
    phaseDemands();
    gridAndPriority();
    physicalLimits();
    fallbackAndRecovery();
    sweep();
    std::puts("台区限值、增容、调压、物理限幅、熔断和恢复测试通过");
}
