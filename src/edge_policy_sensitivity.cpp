#include "edge_gateway/edge_policy_sensitivity.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <climits>
#include <fcntl.h>
#include <cstddef>
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

namespace edge_gateway {
namespace {
using std::abs;
using std::max;
using std::min;
constexpr std::int64_t cooldown = 1800000;
double clip(double x,double lo,double hi) noexcept { return min(hi,max(lo,x)); }
double peak(const PhaseVector& x) noexcept { return max({abs(x[0]),abs(x[1]),abs(x[2])}); }
double dot(const PhaseVector& a,const PhaseVector& b) noexcept {
    return a[0]*b[0]+a[1]*b[1]+a[2]*b[2];
}

// 无平方根的 Cholesky 分解（LDLᵀ），依次检查三个主元。
bool positive(const PhaseMatrix& a,double scale,double offset) noexcept {
    const double first=scale*a[0][0]+offset;
    if (!(first>0) || !std::isfinite(first)) return false;
    const double x=scale*a[1][0], y=scale*a[2][0];
    const double second=scale*a[1][1]+offset-x*x/first;
    if (!(second>0) || !std::isfinite(second)) return false;
    const double z=scale*a[2][1]-y*x/first;
    const double third=scale*a[2][2]+offset-y*y/first-z*z/second;
    return third>0 && std::isfinite(third);
}
bool bounded(const PhaseMatrix& p) noexcept {
    for (int i=0;i<3;++i) for (int j=0;j<i;++j)
        if (p[i][j]!=p[j][i]) return false;
    return positive(p,1,0) && positive(p,1,-1e-6) && positive(p,-1,1e3);
}
bool matches(const SiteLimits& d,const SensitivityState& s) noexcept {
    return d.adaptive.enabled && s.installation && d.revision==s.revision &&
        d.periodMs==s.period && d.bindingVersion==s.binding && !std::memcmp(d.sha,s.sha,65);
}
void fixed(const SiteLimits& d,SensitivityState& s) noexcept {
    s.ready=false;
    s.commonGain.fill(d.s1.gain[1]);
    s.shiftGain[0].fill(d.s2.gain[1]);
    s.shiftGain[1].fill(d.s2.gainAlert);
    s.shiftGain[2].fill(d.s2.gainDeep);
}
void reset(const SiteLimits& d,SensitivityState& s,std::uint64_t installation) noexcept {
    // 大结构直接在原位清空，避免编译器把整份临时副本压栈。
    std::memset(&s,0,sizeof s);
    s.installation=installation;
    s.period=d.periodMs;
    s.binding=d.bindingVersion;
    s.revision=d.revision;
    std::memcpy(s.sha,d.sha,65);
    for (int i=0;i<3;++i) {
        s.slope[i][i]=-d.adaptive.nominalSlope;
        s.covariance[i][i]=10;
    }
    fixed(d,s);
}
void restart(const SiteLimits& d,SensitivityState& s) noexcept {
    const auto command=s.lastCommand, ms=s.lastMs, sequence=s.sourceSequence;
    reset(d,s,s.installation);
    s.lastMs=ms;
    s.lastCommand=command;
    s.sourceSequence=sequence;
}

bool tune(double& gain,double base,const PhaseVector& bounds,double hard,
          double reference,double response) noexcept {
    const double lower=max(bounds[0],.5*base), upper=min({bounds[2],1.5*base,hard});
    if (!(base>=lower && base<=upper && response>.005)) return false;
    const double target=clip(base*clip(reference/response,.5,1.5),lower,upper);
    gain=clip(gain+clip(.1*(target-gain),-.02*base,.02*base),lower,upper);
    return true;
}
bool gains(const SiteLimits& d,SensitivityState& s) noexcept {
    if (s.accepted<60 || s.clipped) return false;
    const auto& g=s.excitation;
    const double scale=min(1.,300/max(1.,g[0][0]+g[1][1]+g[2][2]));
    if (!positive(g,scale,-2)) return false;
    PhaseVector row{},column{},shift{};
    double total=0,commonNorm=0,shiftNorm=0;
    for (int i=0;i<3;++i) {
        if (s.positive[i]<5 || s.negative[i]<5 || !(s.squared[i]<=7.5)) return false;
        const auto& a=s.slope[i];
        double other=0;
        for (int j=0;j<3;++j) {
            if (i!=j) other+=abs(a[j]);
            row[i]+=a[j]/3;
            column[j]+=a[j]/3;
        }
        if (!(-a[i]>other+.01)) return false;
        commonNorm=max(commonNorm,(other-a[i])/3);
        total+=row[i]/3;
    }
    for (int i=0;i<3;++i) {
        double norm=0;
        for (int j=0;j<3;++j) {
            const double centered=s.slope[i][j]-row[i]-column[j]+total;
            if (i==j) shift[i]=-1.5*centered;
            norm+=abs(centered);
        }
        shiftNorm=max(shiftNorm,norm);
    }
    // 三种模式分别平滑，切换告警时不会沿用常态的基准。
    const double modes[]={d.s2.gain[1],d.s2.gainAlert,d.s2.gainDeep};
    const double ref=d.adaptive.nominalSlope;
    for (int i=0;i<3;++i) {
        if (!tune(s.commonGain[i],d.s1.gain[1],d.s1.gain,min(5.,.5/commonNorm),ref/3,-row[i]))
            return false;
        for (int m=0;m<3;++m)
            if (!tune(s.shiftGain[m][i],modes[m],d.s2.gain,min(.5,.3/shiftNorm),ref,shift[i]))
                return false;
    }
    return true;
}

bool update(const SiteLimits& d,SensitivityState& s,const PhaseVector& x,const PhaseVector& y) noexcept {
    const auto& f=d.adaptive;
    PhaseVector v{},error{};
    for (int i=0;i<3;++i) {
        v[i]=dot(s.covariance[i],x);
        error[i]=y[i]-dot(s.slope[i],x);
        if (!std::isfinite(error[i])) { restart(d,s); return false; }
    }
    const double denominator=f.lambda+dot(x,v);
    if (!(denominator>=f.lambda/2) || !std::isfinite(denominator) || !bounded(s.covariance)) {
        restart(d,s);
        return false;
    }
    if (peak(error)>max(1.5,.5*peak(y))) {
        ++s.rejected;
        fixed(d,s);
        if (++s.outliers>=5) {
            const auto rejected=s.rejected;
            restart(d,s);
            s.rejected=rejected;
            s.recalibrate=true;
        }
        return false;
    }
    s.outliers=0;
    // 先算完旧矩阵的乘积，再原位更新；任一校验失败整组复位。
    const double norm=max(1.,dot(x,x));
    bool hit=false;
    for (int i=0;i<3;++i) {
        const double k=v[i]/denominator;
        for (int j=0;j<3;++j) {
            const double trial=s.slope[j][i]+error[j]*k;
            if (!std::isfinite(trial)) { restart(d,s); return false; }
            const double lo=i==j ? -f.maxSlope : -f.crossMax;
            const double hi=i==j ? -f.minSlope : f.crossMax;
            if (trial<lo || trial>hi || (lo<hi && (trial==lo || trial==hi))) hit=true;
            s.slope[j][i]=clip(trial,lo,hi);
            s.covariance[i][j]=(s.covariance[i][j]-k*v[j])/f.lambda;
            s.excitation[i][j]=f.lambda*s.excitation[i][j]+x[i]*x[j]/norm;
        }
    }
    for (int i=0;i<3;++i) for (int j=0;j<i;++j) {
        auto& p=s.covariance;
        p[i][j]=p[j][i]=.5*(p[i][j]+p[j][i]);
    }
    s.clipped=hit ? s.clipped+1 : 0;
    if (!bounded(s.covariance) || s.clipped>=3 || s.accepted==UINT_MAX) {
        restart(d,s);
        return false;
    }
    auto& old=s.errors[s.accepted%30];
    for (int i=0;i<3;++i) {
        s.squared[i]=max(0.,s.squared[i]-old[i])+error[i]*error[i];
        old[i]=error[i]*error[i];
        s.positive[i]+=x[i]>=f.minDeltaKw;
        s.negative[i]+=x[i]<=-f.minDeltaKw;
    }
    ++s.accepted;
    s.lastAccepted=s.lastMs;
    if (gains(d,s)) s.ready=true;
    else fixed(d,s);
    return true;
}

bool stable(const SensitivityReading& a,const SensitivityReading& b) noexcept {
    for (int i=0;i<3;++i)
        if (abs(a.voltage[i]-b.voltage[i])>.3 || abs(a.power[i]-b.power[i])>.1 ||
            abs(a.load[i]-b.load[i])>.3 || abs(a.reactive[i]-b.reactive[i])>.2) return false;
    return true;
}
bool valid(const SensitivityTick& t) noexcept {
    if (!t.fresh || !t.observable || !t.undisturbed || t.ms<=0 || t.ms>INT64_MAX-cooldown ||
        t.command<0 || t.receipt<0 || t.sourceSequence<=0) return false;
    const auto& a=t.measured;
    for (int i=0;i<3;++i)
        if (!(a.voltage[i]>0 && a.voltage[i]<=400 && abs(a.power[i])<=1e7 &&
              abs(a.reactive[i])<=1e7 && abs(a.load[i])<=1e7)) return false;
    return true;
}
bool finish(const SiteLimits& d,SensitivityState& s,const SensitivityReading& a) noexcept {
    PhaseVector x{},y{};
    double load=0;
    for (int i=0;i<3;++i) {
        const auto& b=s.before;
        const auto& p=s.previous;
        x[i]=.5*(a.power[i]+p.power[i])-b.power[i];
        y[i]=.5*(a.voltage[i]+p.voltage[i])-b.voltage[i];
        load=max(load,abs(.5*(a.load[i]+p.load[i])-b.load[i]));
        if (abs(.5*(a.reactive[i]+p.reactive[i])-b.reactive[i])>.2 ||
            abs(x[i])>d.capacity.rampPhaseKw || abs(x[i]-s.requested[i])>.1 ||
            x[i]*s.requested[i]<0) return false;
    }
    if (peak(x)<d.adaptive.minDeltaKw || load>min(.3,.2*peak(x))) return false;
    // 每个有效动作都推进一次，连续四次反向必然落在最近十次内。
    for (int i=0;i<3;++i) {
        const double e=abs(.5*(a.voltage[i]+s.previous.voltage[i])-220.);
        s.reversals[i]=abs(x[i])>=.5 && abs(s.lastAction[i])>=.5 &&
            x[i]*s.lastAction[i]<0 && e>=s.lastError[i] ? s.reversals[i]+1 : 0;
        s.lastError[i]=e;
        s.lastAction[i]=x[i];
        if (s.reversals[i]>=4) {
            restart(d,s);
            s.coolUntil=s.lastMs+cooldown;
            return false;
        }
    }
    return update(d,s,x,y);
}
void discard(SensitivityState& s) noexcept {
    s.started=s.confirmed=0;
    s.havePrevious=s.stablePair=s.havePost=false;
}
} // namespace

bool observeSensitivity(const SiteLimits& d,SensitivityState& s,const SensitivityTick& t) noexcept {
    if (!matches(d,s) || s.installation!=t.installation) {
        const auto until=s.coolUntil;
        const auto command=s.installation==t.installation ? s.lastCommand : 0;
        reset(d,s,t.installation);
        s.coolUntil=until;
        s.lastCommand=command;
        if (!d.adaptive.enabled || !t.installation) {
            s.lastCommand=max(command,t.command);
            return false;
        }
    }
    const bool good=valid(t);
    const bool gap=good && s.lastMs && (t.ms<=s.lastMs || t.ms-s.lastMs>2*d.periodMs ||
        t.sourceSequence<=s.sourceSequence || t.sourceSequence-s.sourceSequence!=1);
    const bool interrupted=s.started && t.command;
    const bool replay=t.command && t.command<=s.lastCommand;
    s.lastCommand=max(s.lastCommand,t.command);
    if (!good || gap || replay || interrupted || s.recalibrate || t.ms<s.coolUntil) {
        discard(s);
        if (!good || gap || replay || interrupted) fixed(d,s);
        if (good) {
            if (t.ms<s.lastMs) {
                const bool cooling=s.coolUntil>s.lastMs, disabled=s.recalibrate;
                restart(d,s);
                if (cooling) s.coolUntil=t.ms+cooldown;
                s.recalibrate=disabled;
            }
            s.lastMs=t.ms;
            s.sourceSequence=t.sourceSequence;
        }
        return false;
    }
    s.lastMs=t.ms;
    s.sourceSequence=t.sourceSequence;
    if (s.lastAccepted && t.ms-s.lastAccepted>=cooldown) restart(d,s);
    const auto& a=t.measured;
    if (t.command) {
        if (!s.stablePair) { discard(s); return false; }
        s.started=t.ms;
        s.requested=t.commandDelta;
    }
    if (s.started && t.ms-s.started>d.adaptive.settleMs+3*d.periodMs) {
        discard(s);
        return false;
    }
    if (t.receipt) {
        if (!s.started || s.confirmed || t.receipt!=s.lastCommand) { discard(s); return false; }
        for (int i=0;i<3;++i) {
            const double r=t.confirmedDelta[i];
            if (!(abs(r)<=d.capacity.rampPhaseKw && abs(s.requested[i])<=d.capacity.rampPhaseKw &&
                  abs(r-s.requested[i])<=.1 && r*s.requested[i]>=0 &&
                  (r==0)==(s.requested[i]==0))) { discard(s); return false; }
        }
        s.confirmed=t.ms;
    }
    if (s.started) {
        for (int i=0;i<3;++i) {
            // 等待回执、稳定期间也看实测，避免把中途反向或越过目标的两次变化合成一次。
            const double delta=a.power[i]-s.before.power[i];
            if (delta<min(0.,s.requested[i])-.1 || delta>max(0.,s.requested[i])+.1 ||
                abs(a.load[i]-s.before.load[i])>min(.3,.2*peak(s.requested)) ||
                abs(a.reactive[i]-s.before.reactive[i])>.2) {
                discard(s);
                return false;
            }
        }
        if (s.confirmed && t.ms-s.confirmed>=d.adaptive.settleMs) {
            if (s.havePost) {
                discard(s);
                return stable(s.previous,a) && finish(d,s,a);
            }
            s.havePost=true;
            s.previous=a;
        }
        return false;
    }
    s.stablePair=s.havePrevious && stable(s.previous,a);
    if (s.stablePair) for (int i=0;i<3;++i) {
        s.before.power[i]=.5*(a.power[i]+s.previous.power[i]);
        s.before.voltage[i]=.5*(a.voltage[i]+s.previous.voltage[i]);
        s.before.load[i]=.5*(a.load[i]+s.previous.load[i]);
        s.before.reactive[i]=.5*(a.reactive[i]+s.previous.reactive[i]);
    }
    s.previous=a;
    s.havePrevious=true;
    return false;
}

SensitivityStatus sensitivityStatus(const SiteLimits& d,const SensitivityState& s,
                                    std::int64_t now) noexcept {
    if (!matches(d,s) || now<s.lastMs || now<=0) return SensitivityStatus::Fixed;
    if (s.recalibrate) return SensitivityStatus::Recalibrate;
    if (now<s.coolUntil) return SensitivityStatus::Cooling;
    if (s.lastAccepted && now-s.lastAccepted>=cooldown) return SensitivityStatus::Fixed;
    if (!s.ready || now<=s.lastAccepted) return SensitivityStatus::Warming;
    return now-s.lastAccepted>=600000 ? SensitivityStatus::Frozen : SensitivityStatus::Ready;
}

bool captureSensitivity(const SiteLimits& d,const SensitivityState& s,std::int64_t now,
                        SensitivitySnapshot& out) noexcept {
    if (sensitivityStatus(d,s,now)!=SensitivityStatus::Ready) return false;
    std::memset(&out,0,sizeof out);
    out.version=1;
    out.binding=d.bindingVersion;
    out.installation=s.installation;
    out.slope=s.slope;
    out.covariance=s.covariance;
    out.squared=s.squared;
    out.accepted=s.accepted;
    std::memcpy(out.site,d.siteId,65);
    std::memcpy(out.sha,d.sha,65);
    return true;
}
bool publishSensitivity(const SiteLimits& d,const SensitivityState& s,std::int64_t now,
                        SensitivityMailbox& box) noexcept {
    if (box.pending.load(std::memory_order_acquire) || !captureSensitivity(d,s,now,box.snapshot))
        return false;
    box.capturedMs=now;
    box.pending.store(true,std::memory_order_release);
    return true;
}
bool flushSensitivity(int directory,const SiteLimits& d,SensitivityMailbox& box,
                      std::int64_t now,std::int64_t unixSeconds) noexcept {
    if (!box.pending.load(std::memory_order_acquire)) return false;
    const bool saved=now>=box.capturedMs && now-box.capturedMs<600000 &&
        saveSensitivity(directory,d,box.snapshot,unixSeconds);
    box.pending.store(false,std::memory_order_release);
    return saved;
}
namespace {
using Snapshot=SensitivitySnapshot;
static_assert(sizeof(Snapshot)==336 && offsetof(Snapshot,crc)==328,"快照版本或字段对齐改变");
const char* const slots[]={"sensitivity.0","sensitivity.1"};
unsigned checksum(const Snapshot& a) noexcept {
    unsigned value=~0u;
    const auto* bytes=reinterpret_cast<const unsigned char*>(&a);
    for (std::size_t i=0;i<offsetof(Snapshot,crc);++i) {
        value^=bytes[i];
        for (int bit=0;bit<8;++bit) value=(value>>1)^((value&1) ? 0xedb88320u : 0u);
    }
    return ~value;
}
bool usable(const SiteLimits& d,const Snapshot& a,std::uint64_t installation) noexcept {
    if (!d.adaptive.enabled || !installation || a.installation!=installation || a.version!=1 ||
        a.binding!=d.bindingVersion || std::memcmp(a.site,d.siteId,65) || std::memcmp(a.sha,d.sha,65) ||
        a.accepted<60 || !bounded(a.covariance)) return false;
    for (int i=0;i<3;++i) {
        if (!(a.squared[i]>=0 && a.squared[i]<=7.5)) return false;
        double other=0;
        for (int j=0;j<3;++j) if (i!=j) {
            if (!(abs(a.slope[i][j])<=d.adaptive.crossMax)) return false;
            other+=abs(a.slope[i][j]);
        }
        const double diagonal=-a.slope[i][i];
        if (!(diagonal>=d.adaptive.minSlope && diagonal<=d.adaptive.maxSlope && diagonal>other+.01))
            return false;
    }
    return true;
}
int newest(int directory,const SiteLimits& d,std::uint64_t installation,Snapshot& out) noexcept {
    int selected=-1;
    for (int i=0;i<2;++i) {
        const int fd=openat(directory,slots[i],O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        if (fd<0) continue;
        struct stat info{};
        Snapshot a{};
        const bool ok=!fstat(fd,&info) && S_ISREG(info.st_mode) && info.st_uid==geteuid() &&
            (info.st_mode&0777)==0600 && info.st_nlink==1 && info.st_size==sizeof a &&
            read(fd,&a,sizeof a)==sizeof a;
        close(fd);
        if (ok && a.unixSeconds>0 && a.crc==checksum(a) && usable(d,a,installation) &&
            (selected<0 || a.unixSeconds>out.unixSeconds)) {
            selected=i;
            out=a;
        }
    }
    return selected;
}
} // namespace

bool saveSensitivity(int directory,const SiteLimits& d,const Snapshot& input,std::int64_t now) noexcept {
    if (now<=0 || !usable(d,input,input.installation)) return false;
    Snapshot previous{};
    const int prior=newest(directory,d,input.installation,previous);
    if (prior>=0 && now-previous.unixSeconds<21600) return false;
    double change=0;
    for (int i=0;i<3;++i) for (int j=0;j<3;++j) {
        const double base=prior>=0 ? previous.slope[i][j] : (i==j ? -d.adaptive.nominalSlope : 0);
        change=max(change,abs(input.slope[i][j]-base)/max(abs(base),d.adaptive.minSlope));
    }
    if (change<=.05) return false;
    Snapshot a=input;
    a.unixSeconds=now;
    a.crc=checksum(a);
    // 单一后台写者；掉电遗留的临时文件绝不作为恢复来源。
    const char* temp="sensitivity.tmp";
    unlinkat(directory,temp,0);
    const int fd=openat(directory,temp,O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0600);
    if (fd<0) return false;
    const bool complete=write(fd,&a,sizeof a)==sizeof a && fsync(fd)==0;
    if (close(fd) || !complete || renameat(directory,temp,directory,slots[prior==0 ? 1 : 0])) {
        unlinkat(directory,temp,0);
        return false;
    }
    return fsync(directory)==0;
}
bool restoreSensitivity(int directory,const SiteLimits& d,std::uint64_t installation,
                        std::int64_t now,SensitivityState& s) noexcept {
    reset(d,s,installation);
    Snapshot a{};
    if (now<=0 || newest(directory,d,installation,a)<0 ||
        now<a.unixSeconds || now-a.unixSeconds>86400) return false;
    s.slope=a.slope;
    return true;
}
} // namespace edge_gateway
