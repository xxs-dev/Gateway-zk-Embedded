#include "edge_gateway/edge_policy_v2.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>

namespace edge_gateway {
namespace {
double sat(double y) noexcept { return std::max(0.,std::min(1.,y)); }
double z(double y) noexcept { return std::max(-2.,std::min(2.,y)); }

double voltage(const SiteLimits& d,double u) noexcept {
    const auto& v=d.voltage;
    const double x[]={v.uHardMin,v.uLowTrigger,v.uLowExit,v.uHighExit,v.uHighEnter,v.uHardMax};
    const double y[]={-2,-1,-.5,.5,1,2};
    if (u<=x[0]) return -2;
    for (int i=0;i<5;++i)
        if (u<=x[i+1]) return y[i]+(u-x[i])*(y[i+1]-y[i])/(x[i+1]-x[i]);
    return 2;
}
} // namespace

bool policyFrameV2(const SiteLimits& d,const SiteObservation& o,const SiteSafetyState& state,
                   const SiteResult& rule,PolicyFrameV2& frame) noexcept {
    frame={};
    const auto& c=d.capacity;
    const auto& s=d.soc;
    const auto& t=d.tariff;
    const auto& b=rule.box;
    const auto& x=o.points;
    const double r=c.ratedKw,f=r/3,a=c.gridUseKva,h=c.pcsUseKva;
    // 先验证原始站级参数，再归一化，防止裁剪把域外输入变成正常样本。
    if (rule.status!=SiteStatus::RULE_ONLY || !o.valid || !o.authorized || state.revision!=d.revision ||
        o.utcMinute<0 || o.utcMinute>=1440 || t.count>t.segments.size() ||
        !(r>=20 && r<=250 && c.energyKwh/r>=.5 && c.energyKwh/r<=4 &&
          c.transformerKva>0 && c.gridKva/c.transformerKva>=.4 && c.gridKva<=c.transformerKva &&
          s.socMin>=5 && s.socMin<=25 && s.socMax>=85 && s.socMax<=99 &&
          d.voltage.uLowTrigger>=205 && d.voltage.uLowTrigger<=216 &&
          d.voltage.uHighEnter>=238 && d.voltage.uHighEnter<=248 &&
          a>0 && h>0 && d.s3.demandKw>0 && s.socDischargeRampEnd>s.socMin &&
          s.socMax>s.socChargeRampStart && (!d.enabled[1] || b.shiftLimit>0))) return false;
    for (double value:x) if (!std::isfinite(value)) return false;
    const int minute=(o.utcMinute+1440+t.utcOffsetMin)%1440;
    int tier=-1;
    for (unsigned i=0;i<t.count;++i)
        if (minute>=t.segments[i][0] && minute<t.segments[i][1]) tier=t.segments[i][2];
    if (tier<0 || tier>=4) return false;
    const double day=minute/1440.,span=t.price[3]-t.price[0];
    auto& v=frame.values;
    v[0]=std::sin(6.283185307179586*day);
    v[1]=std::cos(6.283185307179586*day);
    v[2]=day;
    v[3]=tier/3.;
    v[4]=span ? (t.price[tier]-t.price[0])/span : 0.;
    v[5]=span/10;
    v[12]=z((x[DemandMean]-d.s3.demandKw)/d.s3.demandKw);
    v[13]=z(x[DemandSlope]/r);
    for (int i=0;i<3;++i) {
        v[6+i]=z(x[GridP+i]/a);
        v[9+i]=z(b.load[i]/a);
        v[14+i]=voltage(d,x[PcsU+i]);
        v[17+i]=voltage(d,x[BranchU+i]);
        v[20+i]=z(x[GridQ+i]/a);
        v[23+i]=z(x[PcsQ+i]/h);
        v[34+i]=z(b.previous[i]/f);
        v[37+i]=z(b.lo[i]/f);
        v[40+i]=z(b.hi[i]/f);
        v[56+i]=d.enabled[1] ? z(b.shift[i]/b.shiftLimit) : 0.;
    }
    const double low=std::min(x[BatterySoc],x[BatterySoc+1]);
    const double high=std::max(x[BatterySoc],x[BatterySoc+1]);
    v[26]=sat((low-s.socMin)/(s.socMax-s.socMin));
    v[27]=sat((high-s.socMin)/(s.socMax-s.socMin));
    v[28]=state.lockDischarge ? 0. : sat((low-s.socMin)/(s.socDischargeRampEnd-s.socMin));
    v[29]=state.lockCharge ? 0. : sat((s.socMax-high)/(s.socMax-s.socChargeRampStart));
    v[30]=state.lockDischarge;
    v[31]=state.lockCharge;
    v[32]=b.grossCharge/r;
    v[33]=b.grossDischarge/r;
    for (int i=0;i<6;++i) {
        v[43+i]=d.enabled[i];
        v[49+i]=d.enabled[i] ? d.weight[i] : 0.;
        if (i!=1) v[i ? 57+i : 55]=d.enabled[i] ? z(b.request[i]/r) : 0.;
    }
    frame.signConvention=PolicySignConvention::PositiveCharge;
    return true;
}

bool decodeSignedBox(const RawScores& raw,const SiteEnvelope& b,SitePhases& decoded) noexcept {
    if (!validScores(raw)) return false;
    for (int i=0;i<3;++i) {
        if (!(std::isfinite(b.lo[i]) && std::isfinite(b.hi[i]) && b.lo[i]<=b.hi[i])) return false;
        const double y=raw.values[i],c=std::max(b.lo[i],std::min(0.,b.hi[i]));
        decoded[i]=c+sat(y)*(b.hi[i]-c)-sat(-y)*(c-b.lo[i]);
    }
    return true;
}

PolicyV2Result inferSiteV2(const EbdtModel& model,std::uint32_t generation,const SiteLimits& d,
                          const SiteObservation& o,const SiteSafetyState& safety,const SiteResult& rule,
                          PolicyV2State& state) noexcept {
    PolicyV2Result out{};
    out.steps=rule.steps;
    // 保底档没有采用模型，版本和代次保持为零，也不更新漂移计数。
    if (rule.box.physicalOnly) return out;
    out.reason=PolicyFallbackReason::InvalidLimits;
    if (model.schema()!=kPolicySchemaV2) return out;
    out.generation=generation;
    out.version=model.modelVersion();
    if (state.generation!=generation || state.revision!=d.revision)
        state={generation,d.revision,0,0};
    const auto start=std::chrono::steady_clock::now();
    PolicyFrameV2 frame{};
    if (!policyFrameV2(d,o,safety,rule,frame)) return out;
    RawScores raw{};
    SiteSteps steps{};
    out.reason=PolicyFallbackReason::InvalidModel;
    if (!model.infer(frame,raw) || !decodeSignedBox(raw,rule.box,out.decoded)) return out;
    if (raw.values[6]<.60) {
        out.reason=PolicyFallbackReason::LowConfidence;
        return out;
    }
    if (!projectSiteModel(d,rule,out.decoded,steps)) return out;
    if (std::chrono::steady_clock::now()-start>std::chrono::milliseconds(20)) {
        out.reason=PolicyFallbackReason::Timeout;
        return out;
    }
    for (int i=0;i<3;++i) out.clipKw=std::max(out.clipKw,std::abs(out.decoded[i]-steps[i]/10.));
    state.largeClips=out.clipKw>.15*d.capacity.ratedKw ? state.largeClips+1 : 0;
    if (state.largeClips>=10) state.recovery=5;
    if (state.recovery) {
        if (!state.largeClips) --state.recovery;
        out.reason=PolicyFallbackReason::Drift;
        return out;
    }
    out.reason=PolicyFallbackReason::None;
    out.steps=steps;
    return out;
}
} // namespace edge_gateway
