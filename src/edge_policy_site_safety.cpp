#include "edge_gateway/edge_policy_site_safety.hpp"
#include "edge_gateway/edge_policy_sensitivity.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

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
// 选档和最终复验必须用相同的开区间和整数差，不能先把均值舍入。
bool phaseAllowed(const SiteLimits& d,const SiteEnvelope& b,int i,int n,int value) noexcept {
    const double p=value/10.,shift=(3*value-n)/30.;
    const double prior=d.enabled[1] ? b.priorShift[i] : 0;
    return p>=b.lo[i] && p<=b.hi[i] && abs(p-b.previous[i])<=d.capacity.rampPhaseKw &&
        std::hypot(b.load[i]+p,b.gridQ[i])<=d.capacity.gridUseKva &&
        std::hypot(p,b.pcsQ[i])<=d.capacity.pcsUseKva &&
        (b.physicalOnly || (abs(shift)<b.shiftLimit+.1 && abs(shift-prior)<b.shiftStep+.1 &&
        shift>min(prior,b.shift[i])-.1 && shift<max(prior,b.shift[i])+.1));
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
        low[i]=max({up(b.lo[i]),up(b.previous[i]-d.capacity.rampPhaseKw),b.physicalOnly ? -1000000 : down(mean+lower-.1)});
        high[i]=min({down(b.hi[i]),down(b.previous[i]+d.capacity.rampPhaseKw),b.physicalOnly ? 1000000 : up(mean+upper+.1)});
        while (low[i]<=high[i] && !phaseAllowed(d,b,i,n,low[i])) ++low[i];
        while (low[i]<=high[i] && !phaseAllowed(d,b,i,n,high[i])) --high[i];
        if (low[i]>high[i]) return false;
        desired[i]=mean+(modelShift ? (*modelShift)[i] : b.shift[i]);
    }
    if (low[0]+low[1]+low[2]>n || high[0]+high[1]+high[2]<n) return false;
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

// 每相可用档位连续，三个区间之和覆盖净档才做分相。等距离时先试较小净档。
bool searchSteps(const SiteLimits& d,const SiteEnvelope& b,int first,int last,double target,
                 SiteSteps& steps,const SitePhases* modelShift=nullptr) noexcept {
    if (first>last) return false;
    const int n=max(first,min(last,nearest(target)));
    for (int distance=0;distance<=max(n-first,last-n);++distance) {
        SiteSteps candidate{};
        if ((n-distance>=first && balance(d,b,n-distance,candidate,modelShift)) ||
            (distance && n+distance<=last && balance(d,b,n+distance,candidate,modelShift))) {
            steps=candidate;
            return true;
        }
    }
    return false;
}

// 以站点本地时间计算从开窗起过了几分钟，跨午夜仍属于同一个窗口。
bool headroomWindow(const SiteLimits& d,const SiteObservation& o,SiteSafetyState& state,
                    SiteEnvelope& b,double low) noexcept {
    const auto& n=d.headroomRelease;
    if (!n.enabled || !d.enabled[4] || o.utcMinute<0 || o.utcMinute>=1440) {
        if (n.enabled && d.enabled[4]) b.reasons|=MissingClock;
        state.headroomLatch=false;
        return false;
    }
    const int elapsed=(o.utcMinute+2880+d.tariff.utcOffsetMin-n.startMinuteOfDay)%1440;
    const int duration=(1440+n.endMinuteOfDay-n.startMinuteOfDay)%1440;
    const bool inside=elapsed<duration && low>n.exitSocPct;
    // 同一运行期只调整运维参数时沿用锁存。重启后无法证明旧契约一致时按版本保守处理。
    const bool sameContract=state.revision && !std::memcmp(state.modelContractSha,d.modelContractSha,65);
    if (!inside || (state.headroomRevision!=d.revision && !sameContract) ||
        state.headroomSinceMs>o.sampleMs || o.sampleMs-state.headroomSinceMs>=(elapsed+1)*60000LL)
        state.headroomLatch=false;
    if (state.headroomLatch) state.headroomRevision=d.revision;
    return inside;
}

struct HeadroomPlan {
    bool active;
    double target;
    SitePhases lo;
};

// 189、162 取三相有功，不能用总视在功率，也不能把 A 相辅电算成可放电负荷。
HeadroomPlan headroomPlan(const SiteLimits& d,const SiteObservation& o,const SiteSafetyState& state,
                          const SiteEnvelope& b,double uMax,bool active,bool stale) noexcept {
    HeadroomPlan plan{active,0.,b.lo};
    if (!active) return plan;
    const auto& n=d.headroomRelease;
    const auto& x=o.points;
    const double grid=x[GridP]+x[GridP+1]+x[GridP+2];
    const double branch=x[BranchP]+x[BranchP+1]+x[BranchP+2];
    const double current=max(0.,-sum(state.confirmed));
    const double ramp=n.rampPhaseKw;
    const bool retreat=grid<0 || uMax>=n.uMaxRetreatV;
    const bool increase=!stale && grid>=n.reverseRetreatKw && uMax<n.uMaxHoldV;
    double cap=clip(grid-branch-n.exportGuardKw,0.,n.maxDischargeKw);
    // 负荷突降时请求立即收回超额放电，实际退载速度由物理爬坡和回读决定。
    if (retreat) cap=min(cap,max(0.,current-3*ramp));
    else if (!increase) cap=min(cap,current);
    // 没有净放电时保留 S2 的零和移相。缺测时任何相都不得增放。
    if (stale || current>0 || cap>0) {
        for (int i=0;i<3;++i) {
            const double floor=state.confirmed[i]-(increase ? ramp : 0.);
            plan.lo[i]=clip(min(0.,floor)-1e-10,b.lo[i],b.hi[i]);
        }
    }
    const double discharge=min(cap,current+3*ramp);
    // 只计算软目标，不改动原物理边界。
    plan.target=-std::floor(discharge*10+1e-9)/10.;
    return plan;
}

double requests(const SiteLimits& d,const SiteObservation& o,SiteSafetyState& state,
                SiteEnvelope& b,double uMin,double uMax,bool low,bool high,
                const SensitivityState* adaptive,const HeadroomPlan& plan,bool& s5Guard) noexcept {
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
    const bool hardLow=uMin<=v.uHardMin, hardHigh=uMax>=v.uHardMax;
    const bool preferLow=hardLow || (low && !hardHigh);
    if (d.enabled[0] && (hardLow || hardHigh))
        req[0]=hardLow ? -min(a.limitKw,b.discharge) : min(a.limitKw,b.charge);
    const bool alarm=low || high;
    SitePhases delta{};
    if (d.enabled[1]) {
        b.shiftLimit=s.limitKw[alarm];
        // 只收缩上拍超限的移相参考，真实回读和确认值仍分别限制物理爬坡。
        b.priorShift=scaled(centered(b.previous),b.shiftLimit);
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
            delta=scaled(centered(offset),b.shiftStep);
            auto shift=b.priorShift;
            for (int i=0;i<3;++i) shift[i]=s.retain*shift[i]+delta[i];
            b.shift=scaled(shift,b.shiftLimit);
        } else b.shift=b.priorShift;
    }
    if (req[0]!=0) {
        SitePhases depth{};
        for (int i=0;i<3;++i)
            depth[i]=max(0.,req[0]<0 ? v.uLowTrigger-x[PcsU+i] : x[PcsU+i]-v.uHighEnter);
        const double weight=sum(depth);
        if (weight>0) {
            // S1 按深度分配净功率，S2 只叠加本拍增量，避免延续上拍反向偏置。
            if (!d.enabled[1]) b.shiftLimit=d.capacity.rampPhaseKw;
            b.shiftStep=b.shiftLimit;
            b.priorShift={};
            for (double& value:depth) value=req[0]*value/weight;
            auto directed=centered(depth);
            for (int i=0;i<3;++i) directed[i]+=delta[i];
            b.shift=scaled(directed,b.shiftLimit);
        }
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
    if (plan.active && req[3]==0) {
        req[4]=plan.target;
        if (d.enabled[1] && plan.target<sum(state.confirmed)) {
            // 先满足三相平衡，本拍不能同时完成的增放留到下一拍。
            for (int i=0;i<3;++i)
                req[4]=min(0.,max(req[4],3*(plan.lo[i]-b.shift[i])));
        }
    } else if (d.enabled[4] && !(d.headroomRelease.enabled && (alarm || req[3]!=0))) {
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
        if (i || !(hardLow || hardHigh)) req[i]=min(req[i],ceiling);
        if (req[i]==0) continue;
        if ((preferLow && req[i]>0) || (!preferLow && high && req[i]<0)) {
            b.reasons|=PolicyConflict;
            req[i]=0;
        } else if (winner<0 || (winner!=0 && d.weight[i]>d.weight[winner])) winner=i;
    }
    s5Guard=plan.active && (winner<0 || (winner==4 && req[2]==0 && req[5]==0));
    double request=0;
    if (winner>=0) for (double value:req) {
        if (value*req[winner]<0) b.reasons|=PolicyConflict;
        else if (abs(value)>abs(request)) request=value;
    }
    return request;
}

bool narrowRequest(const SiteLimits& d,SiteEnvelope& b,double request) noexcept {
    const double load=sum(b.load);
    if (b.netMin>max(0.,request) || b.netMax<min(0.,request)) {
        // 区分电网强制纠偏与单相爬坡导致的暂时无法归零。
        bool gridRequiresCharge=load < -d.capacity.exportKw;
        bool gridRequiresDischarge=load > d.capacity.importKw;
        for (int i=0;i<3;++i) {
            const double limit=radius(d.capacity.gridUseKva,b.gridQ[i]);
            gridRequiresCharge=gridRequiresCharge || b.load[i]<-limit;
            gridRequiresDischarge=gridRequiresDischarge || b.load[i]>limit;
        }
        const bool gridRequired=b.netMin>0 ? gridRequiresCharge : gridRequiresDischarge;
        // 上一拍回不到零时只能沿原方向减载，禁止借爬坡凭空增加净功率。
        if (gridRequired) b.reasons|=GridCorrection;
        b.target=b.netMin>0 ? up(b.netMin)/10. : down(b.netMax)/10.;
        // 残余净功率优先向零收缩，不能为了迁就移相而反向扩载。
        b.netMin=b.netMax=b.target;
        return true;
    } else {
        b.target=clip(request,b.netMin,b.netMax);
        b.netMin=max(b.netMin,min(b.target,.9*b.target));
        b.netMax=min(b.netMax,max(b.target,.9*b.target));
    }
    return false;
}
} // namespace

bool projectSiteModel(const SiteLimits& d,const SiteResult& rule,const SitePhases& decoded,
                      SiteSteps& steps) noexcept {
    if (rule.status!=SiteStatus::RULE_ONLY || !verifySiteSteps(d,rule.box,rule.steps)) return false;
    const auto& b=rule.box;
    for (int i=0;i<3;++i)
        if (!std::isfinite(decoded[i]) || !(abs(decoded[i])<=1e7)) return false;
    if (b.physicalOnly) {
        steps=rule.steps;
        return true;
    }
    const auto shift=centered(decoded);
    // 规则净档已通过复验。在九成保底区间内再收紧到整档损失不超过规则净档的 2%。
    const int fallback=rule.steps[0]+rule.steps[1]+rule.steps[2];
    const int allowance=std::abs(fallback)/50;
    const int first=max(up(b.netMin),fallback-allowance);
    const int last=min(down(b.netMax),fallback+allowance);
    // 调压时保留教师给出的方向，模型只在已核准的净档区间内微调。
    if (!searchSteps(d,b,first,last,clip(sum(decoded),b.netMin,b.netMax),steps,
                     b.request[0]!=0 ? nullptr : &shift)) steps=rule.steps;
    return true;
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
        if (!phaseAllowed(d,b,i,charge-discharge,steps[i])) return false;
        totalGrid+=gridS;
        totalPcs+=pcsS;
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
    // 冷启动仍按首拍限制爬坡，但写态确认只看相邻两次采样是否连续。
    const bool interrupted=o.gap || state.gap ||
        (newer && state.lastSample>0 && o.sampleMs-state.lastSample>2*d.periodMs);
    const bool gap=interrupted || !state.revision;
    if (newer && o.sampleMs-state.lastVoltageMs>30000) state.low=state.high={};
    if (newer) state.lastSample=o.sampleMs;
    const unsigned priorFailures=gap ? 0 : state.readbackFailures;
    const unsigned priorConfirmations=!newer || interrupted ? 0 : state.writeConfirmations;
    state.writeConfirmations=state.readbackFailures=0;
    const bool wasFrozen=state.frozen;
    state.gap=true;
    if (gap) state.healthy=0;
    // 保护信号与写结果独立锁存，失去授权也不能漏掉保护。
    const bool gridTrip=x[DeviceProtection]==RecoverableGridTrip;
    if (std::isfinite(x[DeviceProtection]) && x[DeviceProtection]!=0 && !gridTrip)
        state.hardwareLockout=true;
    // 先锁存暂停意图，即使同拍缺测或断电，下一拍仍须先完成退载。
    if (o.operatorPause && !state.operatorPaused) {
        state.operatorPausing=true;
        state.operatorRecovering=false;
        state.healthy=0;
    }
    if (state.operatorRecovering && (state.hardwareLockout || state.frozen || !o.authorized || gridTrip ||
                                     (o.valid && x[WriteKnown]!=1))) {
        state.operatorRecovering=false;
        state.operatorPaused=true;
    }
    const bool manual=state.operatorPausing || state.operatorPaused || state.operatorRecovering;
    if (state.hardwareLockout || manual) state.headroomLatch=false;
    if (state.operatorPausing) b.reasons|=OperatorPausing;
    if (state.operatorPaused) b.reasons|=OperatorPaused;
    if (state.operatorRecovering) b.reasons|=OperatorRecovering;
    if (gridTrip) {
        state.waitingForStart=state.voltageStop=true;
        b.reasons|=GridTrip|VoltageStop;
    }
    // 写态未知也要检查总量和逐相过载，不能让提前返回遮住停机请求。
    bool physicalProtection=x[GridTotal]>d.hardTransformer || x[PcsTotal]>d.hardPcs;
    double gridS=0,pcsS=0;
    for (int i=0;i<3;++i) {
        gridS+=x[GridS+i];
        pcsS+=x[PcsS+i];
        if (x[GridS+i]<0 || x[PcsS+i]<0 || x[PcsS+i]>d.hardPcsPhase ||
            x[BranchU+i]<=0 || x[BranchU+i]>400 ||
            x[PcsU+i]<=0 || x[PcsU+i]>400) physicalProtection=true;
    }
    physicalProtection=physicalProtection || gridS>d.hardTransformer || pcsS>d.hardPcs;
    const auto cancelRecovery=[&]() noexcept {
        state.operatorRecovering=false;
        state.operatorPaused=true;
        state.healthy=0;
        b.reasons=(b.reasons & ~OperatorRecovering) | OperatorPaused;
    };
    // 交权期间也要保留真实过载和异常电压，不能让缺授权等提前返回遮住停机请求。
    if (manual && o.valid && physicalProtection) {
        if (state.operatorRecovering) cancelRecovery();
        b.reasons|=Protection;
    }
    const auto reject=[&](unsigned reason) noexcept {
        if (state.frozen) {
            result.status=SiteStatus::UNKNOWN_WRITE;
            b.reasons|=WriteUncertain;
            if (o.valid && physicalProtection) b.reasons|=Protection;
        }
        if (state.gap) state.healthy=0;
        if (state.hardwareLockout) b.reasons|=HardwareLockout;
        b.reasons|=reason;
        return result;
    };
    if ((o.valid && x[WriteKnown]!=1) || (state.frozen && (!o.valid || !newer || !o.authorized))) {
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
        (x[DeviceEnabled]!=0 && x[DeviceEnabled]!=1 && x[DeviceEnabled]!=2)) return reject(MissingInput);
    if (x[DeviceProtection]!=0 && x[DeviceProtection]!=HardProtection && !gridTrip) return reject(MissingInput);
    for (double value:x) if (!(abs(value)<=1e7)) return reject(MissingInput);
    for (unsigned j=GridTotal;j<=AvailableDischarge;++j) if (x[j]<0) return reject(MissingInput);
    if (x[BatteryV]<=0 || x[BatteryV+1]<=0 || x[BatteryV]>3000 || x[BatteryV+1]>3000)
        return reject(MissingInput);
    const double l=min(x[BatterySoc],x[BatterySoc+1]),h=max(x[BatterySoc],x[BatterySoc+1]);
    if (h>100 || h-l>s.maxSpread) return reject(SocSpread);
    double uMin=1e7,uMax=0;
    bool low=false,high=false;
    const bool stopped=x[DeviceEnabled]==0;
    const bool starting=x[DeviceEnabled]==2;
    if ((stopped || starting) && !state.waitingForStart) {
        state.waitingForStart=true;
        state.healthy=0;
    }
    bool zeroConfirmed=true, mismatch=false;
    for (int i=0;i<3;++i) {
        const double u=x[PcsU+i];
        uMin=min(uMin,u);
        uMax=max(uMax,u);
        b.previous[i]=x[BranchP+i]-(i==0 ? x[Auxiliary] : 0);
        b.load[i]=x[GridP+i]-b.previous[i];
        if (x[ConfirmedP+i]!=0) zeroConfirmed=false;
        const double ramp=state.hasConfirmed && !gap && !state.frozen ?
            d.readbackRampAllowance*abs(x[ConfirmedP+i]-state.confirmed[i]) : 0;
        if (abs(x[PcsP+i]-x[ConfirmedP+i])>d.readbackToleranceKw ||
            abs(b.previous[i]-x[PcsP+i])>d.branchReadbackToleranceKw+ramp ||
            abs(x[HeldQ+i]-x[PcsQ+i])>d.heldQToleranceKvar) mismatch=true;
        state.confirmed[i]=x[ConfirmedP+i];
        state.low[i]=u<=v.uLowTrigger || (state.low[i] && u<v.uLowExit);
        state.high[i]=u>=v.uHighEnter || (state.high[i] && u>v.uHighExit);
        low=low || state.low[i];
        high=high || state.high[i];
    }
    state.lastVoltageMs=o.sampleMs;
    state.hasConfirmed=true;
    const bool measuredZero=abs(x[PcsP])<=.05 && abs(x[PcsP+1])<=.05 && abs(x[PcsP+2])<=.05;
    const bool stoppedAtZero=stopped && zeroConfirmed && measuredZero;
    if (state.frozen) {
        if (!mismatch && !physicalProtection && !starting && !gridTrip && !o.held && (!stopped || stoppedAtZero))
            state.writeConfirmations=priorConfirmations+1;
        if (!state.writeConfirmations || (!stopped && state.writeConfirmations<2)) {
            result.status=SiteStatus::UNKNOWN_WRITE;
            // 第一拍已自洽，下一拍仍须独立校验。中断后重新开始。
            if (state.writeConfirmations) state.gap=false;
            state.healthy=0;
            return reject(WriteUncertain);
        }
        state.frozen=false;
        state.writeConfirmations=0;
        b.reasons|=WriteRecovered;
    }
    if (mismatch) {
        b.reasons|=ReadbackWarning;
        state.readbackFailures=min(priorFailures+1,d.readbackDebounceCycles);
    }
    // 交权后人工操作可与自动设定不同。只报警并拒绝恢复，不用回读偏差停机。
    const bool readbackTrip=!state.operatorPaused && mismatch && state.readbackFailures>=d.readbackDebounceCycles;
    const bool protection=physicalProtection || readbackTrip;
    if (o.held) b.reasons|=SlowHeld;
    const bool hold=mismatch || o.held;
    // 有功表的时标在保持拍也要消耗，不能影响 S2 独立的电压去重。
    const bool stalePower=hold || o.powerHeld || o.slowMs<=state.lastPowerMs ||
        o.slowSequence<=state.lastPowerSequence;
    state.lastPowerMs=max(state.lastPowerMs,o.slowMs);
    state.lastPowerSequence=max(state.lastPowerSequence,o.slowSequence);
    const bool inside=headroomWindow(d,o,state,b,l);
    const bool canEnter=inside && !hold && !state.waitingForStart && !state.required &&
        !state.voltageStop && !wasFrozen && !stopped && !starting;
    // 外部开机后可带着已有设定运行。先核对回读、容量和硬件锁存，再退出守候。
    // 放在版本检查之前，避免清掉同拍切换限值要求的恢复计数。
    if (!manual && !stopped && !starting && !gridTrip && !hold && state.waitingForStart && !protection && !state.hardwareLockout) {
        state.waitingForStart=state.voltageStop=false;
        state.healthy=state.required=0;
    }
    if (state.revision && state.revision!=d.revision && std::memcmp(state.modelContractSha,d.modelContractSha,65)) {
        state.healthy=0;
        state.slowMs=o.slowMs;
        state.slowSequence=o.slowSequence;
        state.required=max(state.required,v.recoverCycles);
        b.reasons|=ChangingLimits;
    }
    if (!state.revision) {
        state.releaseLow=max(10.5,s.socLowRelease);
        state.releaseHigh=min(97.5,s.socHighRelease);
        state.recoverLow=v.uDerateLow;
        state.recoverHigh=v.uDerateHigh;
    }
    state.revision=d.revision;
    std::memcpy(state.modelContractSha,d.modelContractSha,65);
    state.releaseLow=max(state.releaseLow,max(10.5,s.socLowRelease));
    state.releaseHigh=min(state.releaseHigh,min(97.5,s.socHighRelease));
    state.recoverLow=max(state.recoverLow,v.uDerateLow);
    state.recoverHigh=min(state.recoverHigh,v.uDerateHigh);
    const bool hardLow=uMin<=v.uHardMin, hardHigh=uMax>=v.uHardMax;
    const bool outsideLow=uMin<state.recoverLow, outsideHigh=uMax>state.recoverHigh;
    const bool watching=state.waitingForStart || state.required || state.hardwareLockout;
    if (hardLow || (watching && outsideLow)) b.reasons|=VoltageLow;
    if (hardHigh || (watching && outsideHigh)) b.reasons|=VoltageHigh;
    if (stopped && (outsideLow || outsideHigh)) state.voltageStop=true;
    // 回读和容量异常只否决本拍。永久锁存只由设备保护输入触发。
    if (protection) {
        if (state.operatorRecovering) cancelRecovery();
        if (readbackTrip && !state.hardwareLockout) {
            state.healthy=0;
            state.gap=false;
        }
        return reject(Protection);
    }
    if (state.waitingForStart || state.voltageStop || state.hardwareLockout)
        state.required=max(state.required,v.recoverCycles);
    if (state.hardwareLockout) {
        if (manualReset && !wasFrozen && !hold && stoppedAtZero && x[DeviceProtection]==0 &&
            !outsideLow && !outsideHigh) {
            state.hardwareLockout=false;
            return reject(WaitingForStart);
        }
        return reject(Protection);
    }
    const bool atZero=zeroConfirmed && !hold && measuredZero;
    const bool reachedZero=state.operatorPausing && atZero && !starting && !gridTrip;
    if (reachedZero) {
        state.operatorPausing=false;
        state.operatorPaused=true;
        b.reasons=(b.reasons & ~OperatorPausing) | OperatorPaused;
    }
    if (state.operatorPaused) {
        state.healthy=0;
        state.gap=false;
        // 交权期间即使人工带载，也不发零设定去覆盖人工命令。
        if (reachedZero || !o.operatorResume || o.operatorPause || wasFrozen || !atZero || starting || gridTrip ||
            outsideLow || outsideHigh) {
            result.status=SiteStatus::PAUSED;
            return result;
        }
        state.operatorPaused=false;
        state.operatorRecovering=true;
        b.reasons=(b.reasons & ~OperatorPaused) | OperatorRecovering;
    }
    if (state.operatorRecovering) {
        state.required=max(state.required,v.recoverCycles);
        if (!atZero || starting || outsideLow || outsideHigh) {
            // 人工已重新带载或启动，须再次申请恢复。短时保持和离窗只重计健康拍。
            if (!zeroConfirmed || (!hold && !measuredZero) || starting) cancelRecovery();
            state.healthy=0;
            state.gap=false;
            result.status=SiteStatus::PAUSED;
            return reject(WaitingForStart);
        }
    }
    if (gridTrip || starting || (hold && (stopped || (state.waitingForStart && !state.operatorPausing)))) {
        state.healthy=0;
        state.gap=false;
        return reject(WaitingForStart);
    }
    if (stopped && (hardLow || hardHigh)) {
        return reject(WaitingForStart|VoltageStop);
    }
    if (stopped && !zeroConfirmed) return reject(WaitingForStart|Protection);
    state.gap=false;
    // 人工接管期间可能越过 SOC 禁向线，恢复时按冷启动复核回差。
    const bool recheck=gap || state.operatorRecovering;
    state.lockCharge=h>=min(98.,s.socMax) || ((recheck || state.lockCharge) && h>state.releaseHigh);
    state.lockDischarge=l<=max(10.,s.socMin) || ((recheck || state.lockDischarge) && l<state.releaseLow);
    if (state.required && !state.operatorPausing) {
        if (stopped && (outsideLow || outsideHigh)) state.healthy=0;
        else if (state.healthy<state.required) ++state.healthy;
        if (state.healthy<state.required) {
            if (state.operatorRecovering) {
                result.status=SiteStatus::PAUSED;
                return reject(WaitingForStart);
            }
            if (state.voltageStop) b.reasons|=VoltageStop;
            return reject(state.waitingForStart ? WaitingForStart :
                          (state.voltageStop ? VoltageStop : ChangingLimits));
        }
        state.operatorRecovering=false;
        b.reasons&=~OperatorRecovering;
        // 停机时只给开机许可，运行中的版本切换仍需等足健康拍。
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
    if (!state.lockDischarge) state.releaseLow=max(10.5,s.socLowRelease);
    if (!state.lockCharge) state.releaseHigh=min(97.5,s.socHighRelease);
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
        if (hold || state.operatorPausing) {
            // 缺测或单拍超差只允许保持或向零回撤，禁止任何一相扩载或反向。
            b.lo[i]=max(b.lo[i],min(0.,x[ConfirmedP+i]));
            b.hi[i]=min(b.hi[i],max(0.,x[ConfirmedP+i]));
        }
        if (b.lo[i]>b.hi[i]) return reject(EmptyBox);
    }
    b.netMin=max({-b.discharge,-c.exportKw-sum(b.load),sum(b.lo)});
    b.netMax=min({b.charge,c.importKw-sum(b.load),sum(b.hi)});
    if (b.netMin>b.netMax) return reject(EmptyBox);
    const auto physLo=b.lo;
    const double physicalMin=b.netMin,physicalMax=b.netMax;
    if (state.operatorPausing) {
        // 每相独立取靠零的可达档，避免正负移相抵消后只收净功率。
        b.physicalOnly=true;
        SitePhases retreat{};
        for (int i=0;i<3;++i) {
            const double lower=max(b.lo[i],b.previous[i]-c.rampPhaseKw);
            const double upper=min(b.hi[i],b.previous[i]+c.rampPhaseKw);
            retreat[i]=lower>0 ? up(lower)/10. : (upper<0 ? down(upper)/10. : 0.);
        }
        b.shift=centered(retreat);
        b.target=clip(sum(retreat),b.netMin,b.netMax);
        if (!searchSteps(d,b,up(b.netMin),down(b.netMax),b.target,result.steps))
            return reject(NoIntegerAction);
        b.netMin=b.netMax=b.target=(result.steps[0]+result.steps[1]+result.steps[2])/10.;
        result.status=SiteStatus::RULE_ONLY;
        return result;
    }
    if (!manual && canEnter && !state.headroomLatch && h>=d.headroomRelease.enterSocPct) {
        state.headroomLatch=true;
        state.headroomSinceMs=o.sampleMs;
        state.headroomRevision=d.revision;
    }
    const auto plan=headroomPlan(d,o,state,b,uMax,state.headroomLatch && !low && (hold || !high),stalePower);
    const auto solve=[&]() noexcept {
        return searchSteps(d,b,up(b.netMin),down(b.netMax),b.target,result.steps);
    };
    const auto finish=[&](bool lockNet) noexcept {
        if (lockNet) b.netMin=b.netMax=b.target=(result.steps[0]+result.steps[1]+result.steps[2])/10.;
        result.status=SiteStatus::RULE_ONLY;
        return result;
    };
    if (hold) {
        b.physicalOnly=true;
        b.shift=centered(state.confirmed);
        if (plan.active) b.netMin=clip(plan.target,physicalMin,physicalMax);
        b.target=clip(sum(state.confirmed),b.netMin,physicalMax);
        if (solve()) return finish(plan.active);
        if (plan.active) {
            b.netMin=physicalMin;
            if (solve()) return finish(true);
        }
        return reject(NoIntegerAction);
    }
    bool s5Guard=false;
    const double request=requests(d,o,state,b,uMin,uMax,low,high,gap ? nullptr : adaptive,plan,s5Guard);
    // 仲裁完成后才收紧腾库软限，负荷突降时最多撤到物理爬坡可达点。
    if (s5Guard) {
        b.lo=plan.lo;
        b.netMin=clip(max(plan.target,sum(plan.lo)),physicalMin,physicalMax);
    }
    const double activeMin=b.netMin;
    const bool correction=narrowRequest(d,b,request);
    const auto desired=b.shift,prior=b.priorShift;
    const double shiftStep=b.shiftStep;
    const double target=b.target;
    if (solve()) return finish(correction);
    if (b.netMin<=b.netMax) {
        // 九成目标无解才向零收缩，先保留移相，再尝试撤回移相。物理净限始终有效。
        if (!correction) {
            b.netMin=max(activeMin,min(0.,b.target));
            b.netMax=min(physicalMax,max(0.,b.target));
        }
        bool found=!correction && solve();
        if (!found) {
            b.shift={};
            found=solve();
        }
        if (!found && b.netMin<=0 && b.netMax>=0) {
            b.priorShift={};
            b.shiftStep=0;
            b.netMin=b.netMax=b.target=0;
            found=solve();
        }
        if (found) return finish(true);
    }
    // 移相无解时先保留腾库限制，再依次释放单相、净功率软限。每次仍复验全部物理条件。
    b.physicalOnly=true;
    b.shift=desired;
    b.priorShift=prior;
    b.shiftStep=shiftStep;
    b.target=target;
    b.netMin=activeMin;
    b.netMax=physicalMax;
    if (solve()) return finish(true);
    if (s5Guard) {
        b.lo=physLo;
        if (solve()) return finish(true);
        b.netMin=physicalMin;
        if (solve()) return finish(true);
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
