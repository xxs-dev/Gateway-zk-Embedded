#pragma once
#include "edge_gateway/edge_policy_site_safety.hpp"

#include "edge_gateway/edge_policy_types.hpp"

namespace edge_gateway {

struct PolicyPhaseLimits {
    double loadKw;
    double negativeLimitKw;
    double positiveLimitKw;
    double expansionDischargeKw; // 动态增容的最低放电幅值，零表示关闭
    double voltageV;
    double lowVoltageV;
    double highVoltageV;
    double emergencyKw; // 严重越压时必须提供的功率幅值
    double apparentKva;
    double pcsChargeKw;
    double pcsDischargeKw;
    double rampKw; // 本周期允许的变化量，已按采样间隔折算
    double rampKvar;
    ActivePowerChargePositiveKw previousP;
    double previousQKvar;
};

struct PolicyDemand {
    bool enabled;
    unsigned rank; // 1 至 6，数字越小越优先，同秩按策略数组顺序
    std::array<ActivePowerChargePositiveKw, 3> target;
};

struct PolicyShieldInput {
    std::array<PolicyPhaseLimits, 3> phases;
    std::array<PolicyDemand, 6> demands;
    double bmsChargeKw;
    double bmsDischargeKw;
    double soc;
    double socMin;
    double socMax;
    double ratedKw;
    double elapsedMs;
    PolicyActionProposal model;
    PolicyActionProposal baseline;
};

struct PolicyShieldSettings {
    double minimumSatisfaction = 0.90;
    double minimumConfidence = 0.60;
    double timeoutMs = 20;
    double largeClipFraction = 0.15;
    unsigned driftCycles = 10;
    unsigned recoveryCycles = 5;
};

enum class PolicyFallbackReason {
    None, InvalidLimits, InvalidModel, Timeout, LowConfidence, Drift, InvalidBaseline,
    BlockedCurrent, NoUsablePrevious, ModelStateError, SevereViolation, Interrupted, ConfigChanged
};

struct PolicyShieldResult {
    PolicyActionProposal action;
    PolicyFallbackReason reason;
    unsigned priorityGuardClipCount;
    double clipDeltaKw; // 本周期优先级投影改动的各相绝对值之和
    double maxModelClip; // 各相有功、无功相对原始建议的最大改动
    unsigned largeClipCycles;
    unsigned healthyCycles;
    bool gridInfeasible; // 设备约束或冲突的电网要求使 T2 无解
    bool rampOverridden; // 突发禁充禁放或设备降额，物理安全优先于斜坡
};

static_assert(std::is_trivially_copyable<PolicyShieldInput>::value &&
              std::is_trivially_copyable<PolicyShieldResult>::value, "护栏输入输出必须可直接复制");

class EdgePolicyShield {
public:
    explicit EdgePolicyShield(PolicyShieldSettings settings = {}) noexcept : settings_(settings) {}
    // 每个控制回路独占一个实例。切换模型和规则时都从同一份上次实际下发值爬坡。
    SiteResult applySite(const SiteLimits&, const SiteObservation&, SiteSafetyState&) noexcept;
    PolicyShieldResult apply(const PolicyShieldInput& input) noexcept;

private:
    PolicyShieldSettings settings_;
    PolicyFallbackReason reason_ = PolicyFallbackReason::None;
    unsigned largeClipCycles_ = 0;
    unsigned healthyCycles_ = 0;
};

} // namespace edge_gateway
