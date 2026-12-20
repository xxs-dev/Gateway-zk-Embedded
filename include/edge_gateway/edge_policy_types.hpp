#pragma once

#include "edge_gateway/edge_policy_sign.hpp"

#include <array>
#include <cstddef>

namespace edge_gateway {

// 按下列顺序将字段名用英文逗号连接，末尾无逗号，取 CRC32。两项 PCS 汇总分别取充放功率幅值之和。
// 第 30 项起每组按策略编号 1 至 6 排列，优先级权重越大越优先。
// 42、43 是 S1、S2 的每相幅值上限（非负 kW），方向分别由相电压 V、净负荷 kW 决定。
// 44 至 47 是 S3 至 S6 的全站有功目标（kW，正充负放），只有这四项均分到三相。
enum class PolicyFeature : std::size_t {
    hourSin, hourCos, minuteOfDayNorm, tariffTier,
    tqPa, tqPb, tqPc, loadPa, loadPb, loadPc, demand15mAvgKw, loadSlope1mKwPerMin,
    cnUa, cnUb, cnUc, tqQa, tqQb, tqQc,
    bmsSoc, availChargeKw, availDischargeKw, bmsTempMaxC, pcsChargeKw, pcsDischargeKw,
    boxMinPa, boxMinPb, boxMinPc, boxMaxPa, boxMaxPb, boxMaxPc,
    enable1, enable2, enable3, enable4, enable5, enable6,
    priorityWeight1, priorityWeight2, priorityWeight3, priorityWeight4, priorityWeight5, priorityWeight6,
    refDemandKw1, refDemandKw2, refDemandKw3, refDemandKw4, refDemandKw5, refDemandKw6,
    count
};

constexpr std::size_t kPolicyFeatureCount = static_cast<std::size_t>(PolicyFeature::count);
static_assert(kPolicyFeatureCount == 48, "特征数量变化时必须更新模型契约");
constexpr std::uint32_t kPolicySchemaHash = 0xc172b13bu;
constexpr std::size_t kPolicyOutputCount = 7;

struct PolicyFeatureFrame {
    std::array<float, kPolicyFeatureCount> values;
    // 缺测使用位图标记，数值槽仍须填有限值，防止计算异常被当成正常缺测。
    std::uint64_t missingMask;
    PolicySignConvention signConvention;
};

struct PolicyActionProposal {
    std::array<ActivePowerChargePositiveKw, 3> p;
    std::array<double, 3> qKvar;
    double confidence;
    PolicySignConvention signConvention;
};

static_assert(std::is_trivially_copyable<PolicyFeatureFrame>::value &&
              std::is_pod<PolicyFeatureFrame>::value, "特征帧必须可直接复制");
static_assert(std::is_trivially_copyable<PolicyActionProposal>::value &&
              std::is_pod<PolicyActionProposal>::value, "策略建议必须可直接复制");

class IPolicyModel {
public:
    virtual ~IPolicyModel() = default;
    // 失败时清空输出，符号标志无效，护栏会切回规则。
    virtual bool infer(const PolicyFeatureFrame& frame, PolicyActionProposal& output) const noexcept = 0;
};

} // namespace edge_gateway
