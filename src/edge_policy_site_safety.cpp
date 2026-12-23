#include "edge_gateway/edge_policy_site_safety.hpp"
#include "edge_gateway/edge_policy_sensitivity.hpp"
#include <algorithm>
#include <cmath>

namespace edge_gateway {
namespace {
using std::min;
using std::max;
using std::abs;
double sum(const SitePhases& x) noexcept { return x[0]+x[1]+x[2]; }
double clip(double x,double lo,double hi) noexcept { return min(hi,max(lo,x)); }
double sat(double x) noexcept { return clip(x,0,1); }
double radius(double s,double q) noexcept { return std::sqrt((s-q)*(s+q)); }
SitePhases centered(SitePhases x) noexcept {
    const double mean=sum(x)/3;
    for (auto& v:x) v-=mean;
    return x;
}
SitePhases scaled(SitePhases x,double limit) noexcept {
    const double scale=min(1.,limit/max({1e-9,abs(x[0]),abs(x[1]),abs(x[2])}));
    for (auto& v:x) v*=scale;
    return x;
}

// 对边界再用工程量比较，避免乘十时向外舍入。
int up(double x) noexcept {
    int n=static_cast<int>(std::ceil(10*x));
    return n/10.<x ? n+1 : n;
}
int down(double x) noexcept { return -up(-x); }
int nearest(double x) noexcept {
    return static_cast<int>(std::copysign(std::ceil(abs(x)*10-.5),x));
}
bool balance(const SiteLimits& d,const SiteEnvelope& b,int n,SiteSteps& steps,
             const SitePhases* modelShift=nullptr) noexcept {
    const double mean=n/30.;
    SiteSteps low{},high{};
    SitePhases desired{};
    int left=n;
    for (int i=0;i<3;++i) {
        // 移相可在已确认值与目标之间收缩。只给整数分摊留不到一档的余量。
        const double prior=d.enabled[1] ? b.priorShift[i] : 0;
        const double lower=max({-b.shiftLimit,prior-b.shiftStep,min(prior,b.shift[i])});
        const double upper=min({b.shiftLimit,prior+b.shiftStep,max(prior,b.shift[i])});
        low[i]=max(up(b.lo[i]),down(mean+lower-.1)+1);
        high[i]=min(down(b.hi[i]),up(mean+upper+.1)-1);
        if (low[i]>high[i]) return false;
        desired[i]=mean+(modelShift ? (*modelShift)[i] : b.shift[i]);
    }
    double l=-400000,r=400000;
    for (int iteration=0;iteration<32;++iteration) {
        const double mid=(l+r)/2;
        double total=0;
        for (int i=0;i<3;++i) total+=clip(desired[i]+mid,low[i]/10.,high[i]/10.);
        if (total<n/10.) l=mid;
        else r=mid;
    }
    for (int i=0;i<3;++i) {
        steps[i]=static_cast<int>(std::floor(clip((desired[i]+l)*10,low[i],high[i])));
        left-=steps[i];
    }
    for (int round=0;left && round<6;++round) {
        const int change=left>0 ? 1 : -1;
        int best=-1;
        double cost=0;
        for (int i=0;i<3;++i) {
            if (steps[i]+change<low[i] || steps[i]+change>high[i]) continue;
            const double extra=change*(steps[i]-10*desired[i]);
            if (best<0 || extra<cost) { best=i; cost=extra; }
        }
        if (best<0) return false;
        steps[best]+=change;
        left-=change;
    }
    return !left && verifySiteSteps(d,b,steps);
}

void requests(const SiteLimits& d,const SiteObservation& o,SiteSafetyState& state,
              SiteEnvelope& b,double uMin,double uMax,bool low,bool high,
              const SensitivityState* adaptive) noexcept {
    const auto& x=o.points;
    const auto& v=d.voltage;
    const auto& a=d.s1;
    const auto& h=d.s4;
    const auto& s=d.s2;
    auto& req=b.request;
    const double net=sum(b.previous), charging=max(0.,net);
    const double threshold=uMax-uMin>v.spreadV ? v.uChargeSpread :
        (x[Auxiliary]>=v.auxKw ? v.uChargeAux : v.uChargeMin);
    const double increase=uMax>=v.uBoost ? a.boostStepKw : a.stepKw;
    const double ceiling=min(b.charge,low || uMin<threshold ? max(0.,charging-a.stepKw) : charging+increase);
    if (d.enabled[0]) {
        double gain=a.gain[1];
        if (adaptive) {
            for (int i=0;i<3;++i) if (x[PcsU+i]==(low ? uMin : uMax)) {
                gain=adaptive->commonGain[i];
                break;
            }
        }
        if (low) {
            const double previous=max(0.,-net);
            req[0]=-min(a.limitKw,uMin>v.uLowTrigger ? max(0.,previous-a.stepKw) :
                        min(previous+a.stepKw,gain*(v.uLowTrigger-uMin)));
        } else if (high) {
            req[0]=min({a.limitKw,ceiling,uMax>=v.uHighEnter ?
                       a.startKw+gain*(uMax-v.uHighEnter) : charging});
        }
    }
    const bool alarm=low || high;
    if (d.enabled[1]) {
        b.priorShift=centered(b.previous);
        b.shiftLimit=s.limitKw[alarm];
        b.shiftStep=s.stepKw[alarm];
        const bool fresh=o.slowMs>state.slowMs && o.slowSequence>state.slowSequence;
        if (alarm || fresh) {
            const int base=alarm ? PcsU : BranchU;
            auto offset=centered({{x[base],x[base+1],x[base+2]}});
            const double gain=uMin<=v.uDeepLow ? s.gainDeep : (alarm ? s.gainAlert : s.gain[1]);
            for (int i=0;i<3;++i) {
                const int mode=uMin<=v.uDeepLow ? 2 : (alarm ? 1 : 0);
                const double phaseGain=adaptive ? adaptive->shiftGain[mode][i] : gain;
                auto& y=offset[i];
                y=std::copysign(phaseGain*max(0.,abs(y)-s.deadV),y);
            }
            const auto delta=scaled(centered(offset),b.shiftStep);
            auto shift=scaled(b.priorShift,b.shiftLimit);
            for (int i=0;i<3;++i) shift[i]=s.retain*shift[i]+delta[i];
            b.shift=scaled(shift,b.shiftLimit);
        } else b.shift=b.priorShift;
    }
    state.slowMs=max(state.slowMs,o.slowMs);
    state.slowSequence=max(state.slowSequence,o.slowSequence);
    if (d.enabled[2]) req[2]=min(0.,d.s3.demandKw-(x[DemandMean]+x[DemandSlope]));
    const double grid=x[GridP]+x[GridP+1]+x[GridP+2],load=sum(b.load);
    if (d.enabled[3] && !low && uMin>=threshold && grid < -h.marginKw && load < -h.marginKw) {
        req[3]=min({h.limitKw,charging+h.stepKw,ceiling,
                    h.gain[1]*max(0.,min(-load-h.marginKw,charging-grid-h.marginKw))});
        if (!h.trueExport && uMax<v.uHighEnter) req[3]=min(req[3],max(0.,charging-h.stepKw));
    }
    if (d.enabled[4]) {
        if (!d.s5.tou) req[4]=d.s5.reserveKw*sat((d.s5.reserveSoc-min(x[BatterySoc],x[BatterySoc+1]))/
                                               (d.s5.reserveSoc-d.soc.socMin));
        else if (o.utcMinute>=0 && o.utcMinute<1440) {
            const int minute=(o.utcMinute+1440+d.tariff.utcOffsetMin)%1440;
            for (unsigned j=0;j<d.tariff.count;++j) {
                const auto& segment=d.tariff.segments[j];
                if (minute>=segment[0] && minute<segment[1]) req[4]=d.s5.planKw[segment[2]];
            }
        } else b.reasons|=MissingClock;
    }
    if (d.enabled[5] && o.maintenance) req[5]=d.s6.maintenanceKw;
    int winner=-1;
    for (int i=0;i<6;++i) {
        req[i]=min(req[i],ceiling);
        if (req[i]==0) continue;
        if ((low && req[i]>0) || (!low && high && req[i]<0)) {
            b.reasons|=PolicyConflict;
            req[i]=0;
        } else if (winner<0 || (winner!=0 && d.weight[i]>d.weight[winner])) winner=i;
    }
    double request=0;
    if (winner>=0) for (double value:req) {
        if (value*req[winner]<0) b.reasons|=PolicyConflict;
        else if (abs(value)>abs(request)) request=value;
    }
    if (b.netMin>max(0.,request) || b.netMax<min(0.,request)) {
        // 只有电网约束本身要求纠偏才允许改变净值，不能为满足爬坡而凭空产生请求。
        bool gridRequiresCharge=load < -d.capacity.exportKw;
        bool gridRequiresDischarge=load > d.capacity.importKw;
        for (int i=0;i<3;++i) {
            const double limit=radius(d.capacity.gridUseKva,b.gridQ[i]);
            gridRequiresCharge=gridRequiresCharge || b.load[i]<-limit;
            gridRequiresDischarge=gridRequiresDischarge || b.load[i]>limit;
        }
        if ((b.netMin>0 && !gridRequiresCharge) || (b.netMax<0 && !gridRequiresDischarge) ||
            (d.enabled[1] && std::count(d.enabled.begin(),d.enabled.end(),true)==1)) {
            b.netMin=1;
            b.netMax=0;
            return;
        }
        b.reasons|=GridCorrection;
        b.target=clip(0,b.netMin,b.netMax);
        b.target=b.target>0 ? up(b.target)/10. : down(b.target)/10.;
        b.netMin=max(b.netMin,b.target);
        b.netMax=min(b.netMax,b.target);
    } else {
        b.target=clip(request,b.netMin,b.netMax);
        b.netMin=max(b.netMin,min(b.target,.9*b.target));
        b.netMax=min(b.netMax,max(b.target,.9*b.target));
    }
}
} // namespace

bool projectSiteModel(const SiteLimits& d,const SiteResult& rule,const SitePhases& decoded,
                      SiteSteps& steps) noexcept {
    if (rule.status!=SiteStatus::RULE_ONLY || !verifySiteSteps(d,rule.box,rule.steps)) return false;
    const auto& b=rule.box;
    for (int i=0;i<3;++i)
        if (!std::isfinite(decoded[i]) || !(abs(decoded[i])<=1e7)) return false;
    const auto shift=centered(decoded);
    // 规则净档已通过复验。在九成保底区间内再收紧到整档损失不超过规则净档的 2%。
    const int fallback=rule.steps[0]+rule.steps[1]+rule.steps[2];
    const int allowance=std::abs(fallback)/50;
    const int first=max(up(b.netMin),fallback-allowance);
    const int last=min(down(b.netMax),fallback+allowance);
    const int n=max(first,min(last,nearest(clip(sum(decoded),b.netMin,b.netMax))));
    for (int candidate:{n,n-1,n+1,fallback}) {
        SiteSteps checked{};
        if (candidate>=first && candidate<=last && balance(d,b,candidate,checked,&shift)) {
            steps=checked;
            return true;
        }
    }
    return false;
}

bool verifySiteSteps(const SiteLimits& d,const SiteEnvelope& b,const SiteSteps& steps) noexcept {
    const auto& c=d.capacity;
    int charge=0,discharge=0;
    for (int n:steps) {
        if (n>1000000 || n< -1000000) return false;
        charge+=max(n,0);
        discharge+=max(-n,0);
    }
    const double net=(charge-discharge)/10., grid=sum(b.load)+net;
    if (!(net>=b.netMin && net<=b.netMax && net>=-b.discharge && net<=b.charge &&
          charge/10.<=b.grossCharge && discharge/10.<=b.grossDischarge &&
          grid>=-c.exportKw && grid<=c.importKw)) return false;
    double totalGrid=0,totalPcs=0;
    for (int i=0;i<3;++i) {
        const double p=steps[i]/10.;
        const double gridS=std::hypot(b.load[i]+p,b.gridQ[i]),pcsS=std::hypot(p,b.pcsQ[i]);
        if (!(p>=b.lo[i] && p<=b.hi[i] && abs(p-b.previous[i])<=c.rampPhaseKw &&
              gridS<=c.gridUseKva && pcsS<=c.pcsUseKva)) return false;
        totalGrid+=gridS;
        totalPcs+=pcsS;
        const double shift=(3*steps[i]-(charge-discharge))/30.;
        const double prior=d.enabled[1] ? b.priorShift[i] : 0;
        if (!(abs(shift)<b.shiftLimit+.1 && abs(shift-prior)<b.shiftStep+.1 &&
              shift>min(prior,b.shift[i])-.1 && shift<max(prior,b.shift[i])+.1)) return false;
    }
    return totalGrid<=c.gridKva && totalPcs<=c.pcsKva;
}

static SiteResult evaluate(const SiteLimits& d,const SiteObservation& o,SiteSafetyState& state,
                           const SensitivityState* adaptive,bool manualReset=false) noexcept {
    SiteResult result{};
    result.status=SiteStatus::STOP_REQUIRED;
    auto& b=result.box;
    const auto& x=o.points;
    const auto& c=d.capacity;
    const auto& v=d.voltage;
    const auto& s=d.soc;
    // 先记下已见过的时间。硬停或拒绝后，不能拿同一拍的新值补算恢复。
    const bool newer=o.sampleMs>state.lastSample;
    const bool gap=o.gap || state.gap || !state.revision ||
        (newer && o.sampleMs-state.lastSample>2*d.periodMs);
    if (newer) state.lastSample=o.sampleMs;
    state.gap=true;
    if (gap) state.healthy=0;
    // 保护信号与写结果独立锁存，失去授权也不能漏掉保护。
    if (x[DeviceProtection]!=0) state.hardwareLockout=true;
    const auto reject=[&](unsigned reason) noexcept {
        if (state.gap) state.healthy=0;
        if (state.hardwareLockout) b.reasons|=HardwareLockout;
        b.reasons|=reason;
        return result;
    };
    if (state.frozen || (o.valid && x[WriteKnown]!=1)) {
        state.frozen=true;
        result.status=SiteStatus::UNKNOWN_WRITE;
        return reject(WriteUncertain);
    }
    if (!o.authorized) {
        result.status=SiteStatus::NO_AUTH;
        return reject(MissingAuthority);
    }
    if (!newer) return reject(MissingInput|SampleNotNew);
    if (!o.valid || o.slowMs<=0 || o.slowSequence<=0 ||
        (x[DeviceEnabled]!=0 && x[DeviceEnabled]!=1)) return reject(MissingInput);
    for (double value:x) if (!(abs(value)<=1e7)) return reject(MissingInput);
    for (unsigned j=GridTotal;j<=AvailableDischarge;++j) if (x[j]<0) return reject(MissingInput);
    if (x[BatteryV]<=0 || x[BatteryV+1]<=0 || x[BatteryV]>3000 || x[BatteryV+1]>3000)
        return reject(MissingInput);
    const double l=min(x[BatterySoc],x[BatterySoc+1]),h=max(x[BatterySoc],x[BatterySoc+1]);
    if (h>100 || h-l>s.maxSpread) return reject(SocSpread);
    double uMin=1e7,uMax=0,gridS=0,pcsS=0;
    bool low=false,high=false;
    const bool stopped=x[DeviceEnabled]==0;
    if (stopped && !state.waitingForStart) {
        state.waitingForStart=true;
        state.healthy=0;
    }
    bool zeroConfirmed=true;
    bool protection=x[GridTotal]>d.hardTransformer || x[PcsTotal]>d.hardPcs;
    for (int i=0;i<3;++i) {
        const double u=x[PcsU+i];
        uMin=min(uMin,u);
        uMax=max(uMax,u);
        gridS+=x[GridS+i];
        pcsS+=x[PcsS+i];
        b.previous[i]=x[BranchP+i]-(i==0 ? x[Auxiliary] : 0);
        b.load[i]=x[GridP+i]-b.previous[i];
        if (x[ConfirmedP+i]!=0) zeroConfirmed=false;
        if (x[GridS+i]<0 || x[PcsS+i]<0 || x[PcsS+i]>d.hardPcsPhase ||
            x[BranchU+i]<=0 || x[BranchU+i]>400 ||
            abs(b.previous[i]-x[PcsP+i])>.05 || abs(b.previous[i]-x[ConfirmedP+i])>.05 ||
            abs(x[HeldQ+i]-x[PcsQ+i])>c.qMarginKvar) protection=true;
        state.low[i]=u<=v.uLowTrigger || ((gap || state.low[i]) && u<v.uLowExit);
        state.high[i]=u>=v.uHighEnter || ((gap || state.high[i]) && u>v.uHighExit);
        low=low || state.low[i];
        high=high || state.high[i];
    }
    if (state.revision && state.revision!=d.revision) {
        state.healthy=0;
        state.slowMs=o.slowMs;
        state.slowSequence=o.slowSequence;
        state.required=max(state.required,v.recoverCycles);
        b.reasons|=ChangingLimits;
    }
    if (!state.revision) {
        state.releaseLow=s.socLowRelease;
        state.releaseHigh=s.socHighRelease;
        state.recoverLow=v.uDerateLow;
        state.recoverHigh=v.uDerateHigh;
    }
    state.revision=d.revision;
    state.releaseLow=max(state.releaseLow,s.socLowRelease);
    state.releaseHigh=min(state.releaseHigh,s.socHighRelease);
    state.recoverLow=max(state.recoverLow,v.uDerateLow);
    state.recoverHigh=min(state.recoverHigh,v.uDerateHigh);
    const bool hardLow=uMin<=v.uHardMin, hardHigh=uMax>=v.uHardMax;
    const bool outsideLow=uMin<state.recoverLow, outsideHigh=uMax>state.recoverHigh;
    const bool watching=state.waitingForStart || state.required || state.hardwareLockout;
    if (hardLow || (watching && outsideLow)) b.reasons|=VoltageLow;
    if (hardHigh || (watching && outsideHigh)) b.reasons|=VoltageHigh;
    if (hardLow || hardHigh || (state.waitingForStart && (outsideLow || outsideHigh)))
        state.voltageStop=true;
    // 原有容量和回读硬保护也不能靠电压正常自行解除。
    if (protection || gridS>d.hardTransformer || pcsS>d.hardPcs) {
        state.hardwareLockout=true;
        b.reasons|=Protection;
    }
    if (state.waitingForStart || state.voltageStop || state.hardwareLockout)
        state.required=max(state.required,v.recoverCycles);
    if (state.hardwareLockout) {
        if (manualReset && stopped && zeroConfirmed && x[DeviceProtection]==0 &&
            !(b.reasons&Protection) && !outsideLow && !outsideHigh) {
            state.hardwareLockout=false;
            return reject(WaitingForStart);
        }
        return reject(Protection);
    }
    if (hardLow || hardHigh) {
        if (state.waitingForStart) b.reasons|=WaitingForStart;
        return reject(VoltageStop);
    }
    if (state.waitingForStart && !zeroConfirmed) return reject(WaitingForStart|Protection);
    state.gap=false;
    state.lockCharge=h>=s.socMax || ((gap || state.lockCharge) && h>state.releaseHigh);
    state.lockDischarge=l<=s.socMin || ((gap || state.lockDischarge) && l<state.releaseLow);
    if (state.required) {
        if (outsideLow || outsideHigh) state.healthy=0;
        else if (state.healthy<state.required) ++state.healthy;
        if (state.healthy<state.required) {
            if (state.voltageStop) b.reasons|=VoltageStop;
            return reject(state.waitingForStart ? WaitingForStart :
                          (state.voltageStop ? VoltageStop : ChangingLimits));
        }
        // 达标后仍要逐拍复核。只有确认使能并且设定为零才进入功率计算。
        state.voltageStop=false;
        if (stopped) {
            result.startEligible=true;
            return reject(StartEligible);
        }
        state.waitingForStart=false;
        state.required=0;
        state.recoverLow=v.uDerateLow;
        state.recoverHigh=v.uDerateHigh;
    }
    // 放宽回差后，已锁方向仍要实际越过旧解锁值才解除。
    if (!state.lockDischarge) state.releaseLow=s.socLowRelease;
    if (!state.lockCharge) state.releaseHigh=s.socHighRelease;
    const double volts=c.dcFactor*min(x[BatteryV],x[BatteryV+1]);
    b.grossCharge=state.lockCharge || !c.chargeKw ? 0 :
        min({c.ratedKw,x[AvailableCharge],volts*min(x[ChargeA],x[ChargeA+1])/1000});
    b.grossDischarge=state.lockDischarge || !c.dischargeKw ? 0 :
        min({c.ratedKw,x[AvailableDischarge],volts*min(x[DischargeA],x[DischargeA+1])/1000});
    b.charge=min(b.grossCharge,c.chargeKw*sat((s.socMax-h)/(s.socMax-s.socChargeRampStart)));
    b.discharge=min(b.grossDischarge,c.dischargeKw*sat((l-s.socMin)/(s.socDischargeRampEnd-s.socMin)));
    for (int i=0;i<3;++i) {
        b.gridQ[i]=max(abs(x[GridQ+i]),abs(x[GridQ+i]-x[BranchQ+i]))+c.qMarginKvar;
        b.pcsQ[i]=max(abs(x[PcsQ+i]),abs(x[HeldQ+i]))+c.qMarginKvar;
        if (b.gridQ[i]>c.gridUseKva || b.pcsQ[i]>c.pcsUseKva) return reject(EmptyBox);
        const double g=radius(c.gridUseKva,b.gridQ[i]),p=radius(c.pcsUseKva,b.pcsQ[i]);
        const double u=x[PcsU+i];
        b.lo[i]=max({-min(p,b.grossDischarge/3)*sat((v.uHardMax-u)/(v.uHardMax-v.uDerateHigh)),
                     -g-b.load[i],x[ConfirmedP+i]-c.rampPhaseKw});
        b.hi[i]=min({min(p,b.grossCharge/3)*sat((u-v.uHardMin)/(v.uDerateLow-v.uHardMin)),
                     g-b.load[i],x[ConfirmedP+i]+c.rampPhaseKw});
        if (b.lo[i]>b.hi[i]) return reject(EmptyBox);
    }
    b.netMin=max({-b.discharge,-c.exportKw-sum(b.load),sum(b.lo)});
    b.netMax=min({b.charge,c.importKw-sum(b.load),sum(b.hi)});
    if (b.netMin>b.netMax) return reject(EmptyBox);
    requests(d,o,state,b,uMin,uMax,low,high,gap ? nullptr : adaptive);
    const int first=up(b.netMin),last=down(b.netMax);
    const int n=max(first,min(last,nearest(b.target)));
    for (int candidate:{n,n-1,n+1}) {
        if (candidate<first || candidate>last) continue;
        SiteSteps steps{};
        if (balance(d,b,candidate,steps)) {
            result.steps=steps;
            result.status=SiteStatus::RULE_ONLY;
            return result;
        }
    }
    return reject(NoIntegerAction);
}
bool resetHardwareLockout(const SiteLimits& d,const SiteObservation& o,SiteSafetyState& state) noexcept {
    if (!state.hardwareLockout) return false;
    evaluate(d,o,state,nullptr,true);
    return !state.hardwareLockout;
}

SiteResult evaluateSite(const SiteLimits& d,const SiteObservation& o,SiteSafetyState& state) noexcept {
    return evaluate(d,o,state,nullptr);
}

SiteResult evaluateSiteShadow(const SiteLimits& d,const SiteObservation& o,SiteSafetyState& state,
                              const SensitivityState& s) noexcept {
    const auto status=sensitivityStatus(d,s,o.sampleMs);
    const bool use=(status==SensitivityStatus::Ready || status==SensitivityStatus::Frozen) &&
        o.sampleMs-s.lastMs<=2*d.periodMs && d.revision==state.revision;
    return evaluate(d,o,state,use ? &s : nullptr);
}
} // namespace edge_gateway
