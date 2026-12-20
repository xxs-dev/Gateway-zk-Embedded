#include "edge_gateway/edge_policy_types.hpp"

#include <cstdio>

using namespace edge_gateway;

namespace {

using Charge = ActivePowerChargePositiveKw;
using Discharge = ActivePowerDischargePositiveKw;
static_assert(!std::is_constructible<Charge, Discharge>::value &&
              !std::is_constructible<Discharge, Charge>::value &&
              !std::is_convertible<double, Charge>::value &&
              !std::is_convertible<double, Discharge>::value &&
              !std::is_convertible<Charge, double>::value &&
              !std::is_convertible<Discharge, double>::value, "禁止隐式跨域和裸数混用");
static_assert(toChargePositive(Discharge{7}).kw == -7 &&
              toDischargePositive(Charge{7}).kw == -7, "双向转换必须取反");

template<class Boundary>
bool checkBoundary(double modelKw, double expectedKw) {
    const auto command = Boundary::fromPolicy(Charge{modelKw});
    const Charge feedback = Boundary::toPolicy(typename Boundary::Power{expectedKw});
    return command.kw == expectedKw && feedback.kw == modelKw;
}

} // namespace

int main() {
    for (double kw : {-13.25, 0.0, 27.5}) {
        if (!checkBoundary<GraphEmsPower>(kw, kw) || !checkBoundary<AgcAvcPower>(kw, -kw) ||
            !checkBoundary<EmsClusterPower>(kw, -kw) || !checkBoundary<FlexiblePhaseBalancePower>(kw, -kw) ||
            !checkBoundary<GridFriendlyDispatchPower>(kw, -kw) ||
            !checkBoundary<StationClusterAllocatorPower>(kw, -kw)) return 1;
    }
    // 图中 paOutput 已乘 commandSign，两个诊断点未乘。转到同一域后两者之和应等于指令。
    const auto pcsTransfer = FlexiblePhaseBalancePower::toPolicy(Discharge{12});
    const auto batteryAssist = FlexiblePhaseBalancePower::toPolicy(Discharge{-3});
    const auto command = GraphEmsPower::toPolicy(Charge{-9});
    if (pcsTransfer.kw != -12 || batteryAssist.kw != 3 || pcsTransfer.kw + batteryAssist.kw != command.kw)
        return 1;
    const auto otherFlow = StationClusterAllocatorPower::fromPolicy(Charge{6});
    const auto target = StationClusterAllocatorPower::fromPolicy(Charge{14});
    if (target.kw != -14 || otherFlow.kw != -6 || StationClusterAllocatorPower::toPolicy(target).kw != 14)
        return 1;
    std::puts("6 个模块双向符号、诊断点和场站净流转换通过");
}
