#pragma once
#include "edge_gateway/edge_ebdt_model.hpp"
#include "edge_gateway/edge_policy_shield.hpp"

namespace edge_gateway {
constexpr char kPolicyDomainV2[] =
    "R20-250kW;duration0.5-4h;gridRatio0.4-1;socMin5-25;socMax85-99;low205-216V;high238-248V";

struct PolicyV2State {
    std::uint32_t generation, revision;
    unsigned largeClips, recovery;
};
struct PolicyV2Result {
    SitePhases decoded;
    SiteSteps steps;
    PolicyFallbackReason reason;
    double clipKw;
    std::uint32_t generation, version;
};
static_assert(std::is_pod<PolicyV2Result>::value && std::is_pod<PolicyV2State>::value,
              "站级推理状态只能使用固定大小的字段");
bool policyFrameV2(const SiteLimits&,const SiteObservation&,const SiteSafetyState&,
                   const SiteResult&,PolicyFrameV2&) noexcept;
bool decodeSignedBox(const RawScores&,const SiteEnvelope&,SitePhases&) noexcept;
PolicyV2Result inferSiteV2(const EbdtModel&,std::uint32_t,const SiteLimits&,const SiteObservation&,
                          const SiteSafetyState&,const SiteResult&,PolicyV2State&) noexcept;
} // namespace edge_gateway
