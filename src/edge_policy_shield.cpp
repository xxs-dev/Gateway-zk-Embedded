#include "edge_gateway/edge_policy_shield.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace edge_gateway {
SiteResult EdgePolicyShield::applySite(const SiteLimits& limits, const SiteObservation& observation,
                                       SiteSafetyState& state) noexcept {
    // 站级规则已经按双路盒和回读复验，不能再套用旧模型的单路判据。
    return evaluateSite(limits, observation, state);
}

namespace {

using Reason = PolicyFallbackReason;

struct Interval {
    double low;
    double high;

    double project(double value) const noexcept {
        return std::max(low, std::min(high, value));
    }

    // 新要求无解时，取已锁定区间内最接近要求的端点，绝不放宽上一层。
    bool tighten(double minimum, double maximum) noexcept {
        const bool feasible = minimum <= high && maximum >= low;
        *this = {project(minimum), project(maximum)};
        return feasible;
    }
};

using Box = std::array<Interval, 3>;

bool validNumber(double value) noexcept {
    // 输入与模型工程量使用相同范围，后续求差、平方和求和均用双精度，避免溢出。
    return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max();
}

bool magnitude(double value) noexcept {
    return validNumber(value) && value >= 0;
}

bool validAction(const PolicyActionProposal& action) noexcept {
    if (action.signConvention != PolicySignConvention::PositiveCharge ||
        !magnitude(action.confidence) || action.confidence > 1) return false;
    for (std::size_t i = 0; i < 3; ++i) {
        if (!validNumber(action.p[i].kw) || !validNumber(action.qKvar[i])) return false;
    }
    return true;
}

bool validLimits(const PolicyShieldInput& input, const PolicyShieldSettings& settings) noexcept {
    if (!magnitude(settings.minimumSatisfaction) || settings.minimumSatisfaction > 1 ||
        !magnitude(settings.minimumConfidence) || settings.minimumConfidence > 1 ||
        !magnitude(settings.timeoutMs) || !magnitude(settings.largeClipFraction) ||
        !settings.driftCycles || !settings.recoveryCycles ||
        !magnitude(input.bmsChargeKw) || !magnitude(input.bmsDischargeKw) ||
        !validNumber(input.soc) || !validNumber(input.socMin) || !validNumber(input.socMax) ||
        input.socMin >= input.socMax || !magnitude(input.ratedKw) || input.ratedKw == 0) return false;
    for (const auto& phase : input.phases) {
        if (!validNumber(phase.loadKw) || !validNumber(phase.negativeLimitKw) ||
            !validNumber(phase.positiveLimitKw) || phase.negativeLimitKw > phase.positiveLimitKw ||
            !magnitude(phase.expansionDischargeKw) || !magnitude(phase.emergencyKw) ||
            !magnitude(phase.voltageV) || !magnitude(phase.lowVoltageV) ||
            !magnitude(phase.highVoltageV) || phase.lowVoltageV >= phase.highVoltageV ||
            !magnitude(phase.apparentKva) || !magnitude(phase.pcsChargeKw) ||
            !magnitude(phase.pcsDischargeKw) || !magnitude(phase.rampKw) ||
            !magnitude(phase.rampKvar) || !validNumber(phase.previousP.kw) ||
            !validNumber(phase.previousQKvar)) return false;
    }
    for (const auto& demand : input.demands) {
        if (!demand.enabled) continue;
        if (demand.rank < 1 || demand.rank > input.demands.size()) return false;
        for (auto power : demand.target) {
            if (!validNumber(power.kw)) return false;
        }
    }
    return true;
}

double remainingRadius(double apparent, double used) noexcept {
    return std::sqrt(std::max(0.0, (apparent - std::abs(used)) * (apparent + std::abs(used))));
}

// 充放两侧分别计总量，不允许用一相放电抵消另一相充电。只等比缩减本层新增的需求，
// 先前已经锁定的电网底线和高优保底量继续保留。无保底量时就是普通的等比缩放。
bool reserveWithinBms(const Box& locked, Box& requested, const PolicyShieldInput& input) noexcept {
    bool feasible = true;
    for (int direction : {1, -1}) {
        const double limit = direction > 0 ? input.bmsChargeKw : input.bmsDischargeKw;
        double reserved = 0;
        double extra = 0;
        std::array<double, 3> increments{};
        for (std::size_t i = 0; i < 3; ++i) {
            const double before = std::max(0.0, direction * locked[i].project(0));
            const double after = std::max(0.0, direction * requested[i].project(0));
            reserved += before;
            increments[i] = after - before;
            extra += increments[i];
        }
        const double available = std::max(0.0, limit - reserved);
        if (extra <= available) continue;
        feasible = false;
        const double ratio = available / extra;
        for (std::size_t i = 0; i < 3; ++i) {
            if (increments[i] <= 0) continue;
            const double allowed = locked[i].project(0) + direction * ratio * increments[i];
            if (direction > 0) requested[i].low = allowed;
            else requested[i].high = allowed;
        }
    }
    return feasible;
}

Box physicalLimits(const PolicyShieldInput& input, Box& reactive, PolicyShieldResult& result) noexcept {
    Box hardware{}, ramp{};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& phase = input.phases[i];
        const double apparent = phase.apparentKva;
        reactive[i] = {-apparent, apparent};
        if (!reactive[i].tighten(phase.previousQKvar - phase.rampKvar,
                                phase.previousQKvar + phase.rampKvar)) result.rampOverridden = true;
        // 先为本周期无法卸掉的无功预留容量，再计算有功上限，避免限速后越出视在功率圆。
        const double radius = remainingRadius(apparent, reactive[i].project(0));
        hardware[i] = {input.soc <= input.socMin ? 0 : -std::min(radius, phase.pcsDischargeKw),
                       input.soc >= input.socMax ? 0 : std::min(radius, phase.pcsChargeKw)};
        ramp[i] = hardware[i];
        if (!ramp[i].tighten(phase.previousP.kw - phase.rampKw,
                             phase.previousP.kw + phase.rampKw)) result.rampOverridden = true;
    }
    if (!reserveWithinBms(hardware, ramp, input)) result.rampOverridden = true;
    return ramp;
}

Box gridLimits(const PolicyShieldInput& input, const Box& physical, PolicyShieldResult& result) noexcept {
    Box grid = physical;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& phase = input.phases[i];
        auto& range = grid[i];
        bool feasible = range.tighten(phase.negativeLimitKw - phase.loadKw,
                                      phase.positiveLimitKw - phase.loadKw);
        if (phase.expansionDischargeKw > 0)
            feasible &= range.tighten(range.low, -phase.expansionDischargeKw);
        if (phase.voltageV < phase.lowVoltageV - 8)
            feasible &= range.tighten(range.low, -phase.emergencyKw);
        if (phase.voltageV > phase.highVoltageV + 8)
            feasible &= range.tighten(phase.emergencyKw, range.high);
        if (!feasible) result.gridInfeasible = true;
    }
    if (!reserveWithinBms(physical, grid, input)) result.gridInfeasible = true;
    return grid;
}

Box priorityLimits(const PolicyShieldInput& input, Box locked, double satisfaction) noexcept {
    for (unsigned rank = 1; rank <= input.demands.size(); ++rank) {
        for (const auto& demand : input.demands) {
            if (!demand.enabled || demand.rank != rank) continue;
            Box next = locked;
            for (std::size_t i = 0; i < 3; ++i) {
                auto& range = next[i];
                // 这里已经是该相的有功目标（kW），直接按本相方向和保底率锁定。
                const double target = demand.target[i].kw;
                // 反向要求不能把高优策略从当前建议压回保底线。即使保底率为零，也锁定方向。
                if (target > 0 && range.high > 0)
                    range.low = range.project(target * satisfaction);
                if (target < 0 && range.low < 0)
                    range.high = range.project(target * satisfaction);
            }
            reserveWithinBms(locked, next, input);
            locked = next;
        }
    }
    return locked;
}

PolicyActionProposal project(const PolicyShieldInput& input, const PolicyActionProposal& proposal,
                             const Box& grid, const Box& priority, const Box& reactive,
                             PolicyShieldResult* modelStats) noexcept {
    PolicyActionProposal action = proposal;
    Box requested{};
    for (std::size_t i = 0; i < 3; ++i) {
        const double before = grid[i].project(proposal.p[i].kw);
        const double after = priority[i].project(before);
        if (modelStats && after != before) {
            ++modelStats->priorityGuardClipCount;
            modelStats->clipDeltaKw += std::abs(after - before);
        }
        requested[i] = {after, after};
    }
    reserveWithinBms(priority, requested, input);
    for (std::size_t i = 0; i < 3; ++i) {
        action.p[i].kw = requested[i].project(0);
        const double radius = remainingRadius(input.phases[i].apparentKva, action.p[i].kw);
        Interval allowed = reactive[i];
        allowed.tighten(-radius, radius);
        action.qKvar[i] = allowed.project(proposal.qKvar[i]);
    }
    return action;
}

} // namespace

PolicyShieldResult EdgePolicyShield::apply(const PolicyShieldInput& input) noexcept {
    PolicyShieldResult result{};
    if (!validLimits(input, settings_)) {
        reason_ = result.reason = Reason::InvalidLimits;
        healthyCycles_ = largeClipCycles_ = 0;
        return result;
    }
    Box reactive{};
    const auto physical = physicalLimits(input, reactive, result);
    const auto grid = gridLimits(input, physical, result);
    const auto priority = priorityLimits(input, grid, settings_.minimumSatisfaction);
    Reason fault = Reason::None;
    if (!magnitude(input.elapsedMs) || input.elapsedMs > settings_.timeoutMs) fault = Reason::Timeout;
    else if (!validAction(input.model)) fault = Reason::InvalidModel;
    else if (input.model.confidence < settings_.minimumConfidence) fault = Reason::LowConfidence;

    bool large = false;
    if (fault == Reason::None) {
        result.action = project(input, input.model, grid, priority, reactive, &result);
        for (std::size_t i = 0; i < 3; ++i) {
            result.maxModelClip = std::max(result.maxModelClip, std::abs(result.action.p[i].kw - input.model.p[i].kw));
            result.maxModelClip = std::max(result.maxModelClip, std::abs(result.action.qKvar[i] - input.model.qKvar[i]));
        }
        large = result.maxModelClip > settings_.largeClipFraction * input.ratedKw;
    }
    if (!large) largeClipCycles_ = 0;
    else if (largeClipCycles_ < settings_.driftCycles) ++largeClipCycles_;
    if (largeClipCycles_ >= settings_.driftCycles) fault = Reason::Drift;

    // 规则接管后继续检查模型，只有连续健康且无大幅裁切才恢复，避免在阈值附近来回切换。
    if (fault != Reason::None) reason_ = fault;
    if (reason_ == Reason::None || fault != Reason::None || large) {
        healthyCycles_ = 0;
    } else if (++healthyCycles_ >= settings_.recoveryCycles) {
        reason_ = Reason::None;
        healthyCycles_ = 0;
    }
    if (reason_ != Reason::None) {
        auto baseline = input.baseline;
        if (!validAction(baseline)) {
            baseline = {};
            baseline.signConvention = PolicySignConvention::PositiveCharge;
            reason_ = Reason::InvalidBaseline;
        }
        // 规则接管也要经过相同护栏，但不能覆盖刚触发熔断的模型裁切统计。
        result.action = project(input, baseline, grid, priority, reactive, nullptr);
    }
    result.reason = reason_;
    result.largeClipCycles = largeClipCycles_;
    result.healthyCycles = healthyCycles_;
    return result;
}

} // namespace edge_gateway
