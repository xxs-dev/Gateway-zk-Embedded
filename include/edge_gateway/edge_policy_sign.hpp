#pragma once

#include <cstdint>
#include <type_traits>

namespace edge_gateway {

enum class PolicySignConvention : std::uint32_t {
    PositiveCharge = 1,
    PositiveDischarge = 2
};

struct ActivePowerChargePositiveKw { double kw; };
struct ActivePowerDischargePositiveKw { double kw; };

static_assert(!std::is_convertible<ActivePowerChargePositiveKw, ActivePowerDischargePositiveKw>::value &&
              !std::is_convertible<ActivePowerDischargePositiveKw, ActivePowerChargePositiveKw>::value,
              "有功功率跨符号域必须显式转换");

constexpr ActivePowerChargePositiveKw toChargePositive(ActivePowerDischargePositiveKw power) noexcept {
    return {-power.kw};
}

constexpr ActivePowerDischargePositiveKw toDischargePositive(ActivePowerChargePositiveKw power) noexcept {
    return {-power.kw};
}

template<PolicySignConvention> struct PolicyPowerBoundary;

template<> struct PolicyPowerBoundary<PolicySignConvention::PositiveCharge> {
    using Power = ActivePowerChargePositiveKw;
    static constexpr Power toPolicy(Power power) noexcept { return power; }
    static constexpr Power fromPolicy(Power power) noexcept { return power; }
};

template<> struct PolicyPowerBoundary<PolicySignConvention::PositiveDischarge> {
    using Power = ActivePowerDischargePositiveKw;
    static constexpr ActivePowerChargePositiveKw toPolicy(Power power) noexcept {
        return toChargePositive(power);
    }
    static constexpr Power fromPolicy(ActivePowerChargePositiveKw power) noexcept {
        return toDischargePositive(power);
    }
};

using GraphEmsPower = PolicyPowerBoundary<PolicySignConvention::PositiveCharge>;
using AgcAvcPower = PolicyPowerBoundary<PolicySignConvention::PositiveDischarge>;
using EmsClusterPower = PolicyPowerBoundary<PolicySignConvention::PositiveDischarge>;
using GridFriendlyDispatchPower = PolicyPowerBoundary<PolicySignConvention::PositiveDischarge>;
// 场站目标和未受控净流 otherFlow 必须一起转换。
using StationClusterAllocatorPower = PolicyPowerBoundary<PolicySignConvention::PositiveDischarge>;
// 原始求解值和 pcsTransfer、batteryAssist 诊断点均为放电正。
// commandSign 为 -1 时 paOutput 至 pcOutput 已转换，应走 GraphEmsPower，避免再次取反。
using FlexiblePhaseBalancePower = PolicyPowerBoundary<PolicySignConvention::PositiveDischarge>;

} // namespace edge_gateway
