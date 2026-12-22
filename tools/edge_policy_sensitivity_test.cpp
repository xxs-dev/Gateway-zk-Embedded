#include "edge_gateway/edge_policy_sensitivity.hpp"
#include "edge_gateway/edge_policy_site_safety.hpp"
#include "../src/memory_point_store_layout.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
using namespace edge_gateway;
#define CHECK(x) do { if (!(x)) { std::cerr<<"失败行 "<<__LINE__<<" "<<#x<<'\n'; std::exit(1); } } while(false)
static unsigned allocations;
extern "C" void* __real_malloc(std::size_t);
extern "C" void* __wrap_malloc(std::size_t n) { ++allocations; return __real_malloc(n); }
void* operator new(std::size_t n) {
    ++allocations;
    if (auto p=__real_malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p,std::size_t) noexcept { std::free(p); }
void operator delete[](void* p,std::size_t) noexcept { std::free(p); }

namespace {
constexpr PhaseMatrix plant{{{{-.35,-.012,-.009}},{{-.01,-.38,-.008}},{{-.008,-.009,-.37}}}};
PhaseVector response(PhaseVector x) {
    PhaseVector y{};
    for (int i=0;i<3;++i) for (int j=0;j<3;++j) y[i]+=plant[i][j]*x[j];
    return y;
}
struct Event {
    SensitivityTick ticks[6]{};
    Event(const SensitivityState& s,PhaseVector x,PhaseVector y,
          PhaseVector u={{230,230,230}},PhaseVector p={}) {
        for (int n=0;n<6;++n) {
            auto& t=ticks[n];
            t.fresh=t.observable=t.undisturbed=true;
            t.installation=1;
            t.ms=s.lastMs+2000*(n+1);
            t.sourceSequence=s.sourceSequence+n+1;
            if (n==2) { t.command=s.lastCommand+1; t.commandDelta=x; }
            if (n==3) { t.receipt=s.lastCommand+1; t.confirmedDelta=x; }
            for (int i=0;i<3;++i) {
                t.measured.power[i]=p[i]+(n>=3 ? x[i] : 0);
                t.measured.voltage[i]=u[i]+(n>=4 ? y[i] : 0);
            }
        }
    }
    bool run(const SiteLimits& d,SensitivityState& s) const {
        const unsigned before=allocations;
        for (int i=0;i<5;++i) CHECK(!observeSensitivity(d,s,ticks[i]));
        const bool updated=observeSensitivity(d,s,ticks[5]);
        CHECK(allocations==before);
        return updated;
    }
};
void emit(const PhaseVector& v) { for (double x:v) std::printf(" %.17g",x); }
void training(const SiteLimits& d,SensitivityState& s,bool trace) {
    unsigned random=17;
    auto next=[&]() { random=1664525u*random+1013904223u; return random>>16; };
    for (int n=0;n<500;++n) {
        PhaseVector x{};
        for (double& a:x) a=(int(next()%7)-3)*.5;
        if (x==PhaseVector{}) x[0]=1;
        auto y=response(x);
        for (auto& a:y) a+=(int(next()%101)-50)*.001;
        const auto old=s;
        CHECK(Event(s,x,y).run(d,s));
        CHECK(s.accepted==unsigned(n+1));
        if (n<59) CHECK(!s.ready);
        if (trace) {
            std::printf("%u %d",s.accepted,int(s.ready));
            for (const auto& a:s.slope) emit(a);
            for (const auto& a:s.covariance) emit(a);
            for (const auto& a:s.excitation) emit(a);
            emit(s.squared);
            emit(s.commonGain);
            for (const auto& a:s.shiftGain) emit(a);
            std::puts("");
        }
        if (!s.ready) continue;
        const double bases[]={d.s2.gain[1],d.s2.gainAlert,d.s2.gainDeep};
        for (int i=0;i<3;++i) {
            CHECK(std::abs(s.commonGain[i]-old.commonGain[i])<=.02*d.s1.gain[1]+1e-14);
            CHECK(s.commonGain[i]>=d.s1.gain[0] && s.commonGain[i]<=d.s1.gain[2]);
            for (int m=0;m<3;++m) {
                CHECK(std::abs(s.shiftGain[m][i]-old.shiftGain[m][i])<=.02*bases[m]+1e-14);
                CHECK(s.shiftGain[m][i]>=d.s2.gain[0] && s.shiftGain[m][i]<=d.s2.gain[2]);
            }
        }
    }
    CHECK(s.ready);
    for (int i=0;i<3;++i) for (int j=0;j<3;++j)
        CHECK(std::abs(s.slope[i][j]-plant[i][j])<.01);
}
void gates(const SiteLimits& d,const SensitivityState& trained) {
    const PhaseVector x{{1,0,0}};
    for (int n=0;n<21;++n) {
        SensitivityState s{};
        Event e(s,x,response(x));
        auto& t=e.ticks;
        switch (n) {
        case 0: t[3].receipt=0; break;
        case 1: t[3].receipt=2; break;
        case 2: t[4].receipt=1; break;
        case 3: t[3].confirmedDelta[0]=-1; break;
        case 4: t[4].sourceSequence=t[3].sourceSequence; break;
        case 5: t[1].ms=1; break;
        case 6: t[2].observable=false; break;
        case 7: t[4].undisturbed=false; break;
        case 8: t[4].command=2; break;
        case 9: t[4].measured.reactive[0]=.201; break;
        case 10: t[5].measured.voltage[0]+=.31; break;
        case 11: t[1].measured.power[1]=.101; break;
        case 12: t[5].measured.load[1]=t[4].measured.load[1]=.21; break;
        case 13: t[5].measured.power[1]=NAN; break;
        case 14: t[5].installation=2; break;
        case 15: t[5].fresh=false; break;
        case 16: t[3].receipt=0; t[5].receipt=1; t[5].confirmedDelta=x; break;
        case 17: t[5].ms+=2001; break;
        case 18: t[4].measured.power[0]=t[5].measured.power[0]=-1; break;
        case 19: t[2].command=0; break;
        case 20: t[3].measured.power[0]=1.2; break;
        }
        CHECK(!e.run(d,s) && !s.accepted);
        if (n==16) {
            auto late=t[5];
            late.receipt=0;
            late.ms+=2000; ++late.sourceSequence;
            CHECK(!observeSensitivity(d,s,late) && !s.accepted);
            late.ms+=2000; ++late.sourceSequence;
            CHECK(!observeSensitivity(d,s,late) && !s.accepted);
        }
    }
    for (double power:{.499,2.01}) {
        SensitivityState s{};
        CHECK(!Event(s,{{power,0,0}},{}).run(d,s));
    }
    for (int mode=0;mode<3;++mode) {
        SensitivityState s{};
        for (int n=0;n<500;++n) {
            const int i=n%3;
            const double p=n%2 ? -1 : 1;
            PhaseVector a{};
            a[i]=p;
            if (!mode) a[(i+1)%3]=-p;
            if (mode==1) a.fill(p);
            auto b=response(a);
            if (mode==2) b[i]=.4*p;
            Event(s,a,b).run(d,s);
            CHECK(!s.ready);
        }
        if (mode!=2) CHECK(s.accepted==500);
    }
    auto s=trained;
    auto repeat=Event(s,x,response(x));
    repeat.ticks[2].command=repeat.ticks[3].receipt=s.lastCommand;
    CHECK(!repeat.run(d,s) && s.accepted==500);
    s=trained;
    s.covariance[1][1]=-1;
    CHECK(!Event(s,x,{}).run(d,s) && !s.ready && s.accepted==0 && s.covariance[1][1]==10);
    // 网络斜率突变但未越创新门，充分激励后应跟踪新值。
    s=trained;
    for (int n=0;n<800;++n) {
        PhaseVector step{};
        step[n%3]=n%2 ? 1 : -1;
        auto y=response(step);
        y[n%3]-=.15*step[n%3];
        CHECK(Event(s,step,y).run(d,s));
    }
    CHECK(s.ready && std::abs(s.slope[0][0]+.5)<.02);
    s=trained;
    for (int n=0;n<30;++n) {
        auto y=response(x);
        y[0]+=n%2 ? .8 : -.8;
        CHECK(Event(s,x,y).run(d,s));
    }
    CHECK(!s.ready && s.squared[0]>7.5);
    s=trained;
    s.covariance[0][0]=1e-6;
    CHECK(!Event(s,x,{}).run(d,s) && !s.accepted);
    s=trained;
    s.covariance[0][0]=999;
    CHECK(!Event(s,{{0,1,0}},{}).run(d,s) && !s.accepted);
    s=trained;
    for (int n=0;n<5;++n) CHECK(!Event(s,x,{{-4,0,0}}).run(d,s));
    CHECK(s.recalibrate && !s.ready && s.rejected==5 && !Event(s,x,response(x)).run(d,s));
    s=trained;
    CHECK(sensitivityStatus(d,s,s.lastMs+600000)==SensitivityStatus::Frozen);
    CHECK(sensitivityStatus(d,s,s.lastMs+1800000)==SensitivityStatus::Fixed);
    auto idle=trained;
    auto tick=Event(idle,x,{}).ticks[0];
    for (int n=1;n<=900;++n) {
        tick.ms=trained.lastMs+n*2000;
        tick.sourceSequence=trained.sourceSequence+n;
        CHECK(!observeSensitivity(d,idle,tick));
        if (n<900) CHECK(idle.commonGain==trained.commonGain && idle.covariance==trained.covariance);
    }
    CHECK(!idle.ready && !idle.accepted && idle.commonGain[0]==d.s1.gain[1]);
    s.lastAction={};
    std::fill_n(s.reversals,3,0u);
    for (int n=0;n<5;++n) {
        const double p=n%2 ? -1 : 1;
        const PhaseVector a{{p,0,0}};
        Event(s,a,response(a),{{232.+n,230,230}}).run(d,s);
    }
    CHECK(!s.ready && !s.accepted && s.coolUntil==s.lastMs+1800000);
    CHECK(!Event(s,x,response(x)).run(d,s));
    s=trained;
    auto changed=d;
    ++changed.revision;
    CHECK(Event(s,x,response(x)).run(changed,s) && s.accepted==1 && !s.ready);
}

void persistence(const SiteLimits& d,const SensitivityState& s) {
    char path[]="phase25c-test-XXXXXX";
    CHECK(mkdtemp(path));
    int dir=open(path,O_DIRECTORY|O_RDONLY);
    CHECK(dir>=0);
    SensitivitySnapshot a{};
    SensitivityState restored{};
    CHECK(captureSensitivity(d,s,s.lastMs+1,a));
    SensitivityMailbox box{{false},{},0};
    auto before=allocations;
    CHECK(publishSensitivity(d,s,s.lastMs+1,box) && !publishSensitivity(d,s,s.lastMs+2,box));
    CHECK(before==allocations);
    CHECK(!flushSensitivity(dir,d,box,s.lastMs+600001,100000));
    CHECK(publishSensitivity(d,s,s.lastMs+1,box));
    CHECK(!saveSensitivity(dir,d,a,0) && flushSensitivity(dir,d,box,s.lastMs+2,100000));
    CHECK(!flushSensitivity(dir,d,box,s.lastMs+3,100000));
    const auto initial=a.slope;
    a.slope[0][0]*=1.01;
    CHECK(!saveSensitivity(dir,d,a,121600));
    a.slope[0][0]*=1.1;
    CHECK(!saveSensitivity(dir,d,a,121599) && saveSensitivity(dir,d,a,121600));
    CHECK(!restoreSensitivity(dir,d,2,121600,restored));
    CHECK(!restoreSensitivity(dir,d,1,121599,restored));
    CHECK(!restoreSensitivity(dir,d,1,0,restored));
    CHECK(!restoreSensitivity(dir,d,1,208001,restored));
    CHECK(restoreSensitivity(dir,d,1,208000,restored));
    CHECK(restored.slope==a.slope && !restored.ready && !restored.accepted &&
          restored.covariance[0][0]==10 && restored.excitation==PhaseMatrix{});
    struct stat st{};
    CHECK(!fstatat(dir,"sensitivity.1",&st,0) && (st.st_mode&0777)==0600);
    int file=openat(dir,"sensitivity.tmp",O_CREAT|O_WRONLY,0600);
    CHECK(file>=0 && write(file,"x",1)==1 && !close(file));
    CHECK(restoreSensitivity(dir,d,1,121600,restored) && restored.slope==a.slope);
    file=openat(dir,"sensitivity.1",O_WRONLY);
    CHECK(file>=0 && write(file,"bad",3)==3 && !close(file));
    CHECK(restoreSensitivity(dir,d,1,121600,restored) && restored.slope==initial);
    CHECK(!unlinkat(dir,"sensitivity.0",0) && !restoreSensitivity(dir,d,1,121600,restored));
    CHECK(!unlinkat(dir,"sensitivity.1",0) && !unlinkat(dir,"sensitivity.tmp",0));
    close(dir);
    CHECK(!rmdir(path));
}

void safety(SiteLimits d,const SensitivityState& s) {
    SiteObservation o{};
    o.valid=o.authorized=true;
    o.sampleMs=o.slowMs=o.slowSequence=s.lastMs+2000;
    auto& x=o.points;
    for (int i=0;i<3;++i) x[BranchU+i]=x[PcsU+i]=243;
    x[PcsU]=243.3;
    x[PcsU+2]=241;
    x[BatterySoc]=x[BatterySoc+1]=10.4;
    x[BatteryV]=x[BatteryV+1]=500;
    for (int i=43;i<49;++i) x[i]=200;
    x[WriteKnown]=x[DeviceEnabled]=1;
    SiteSafetyState state{};
    state.lockDischarge=true;
    state.revision=d.revision;
    state.lastSample=s.lastMs;
    state.releaseLow=d.soc.socLowRelease;
    state.releaseHigh=d.soc.socHighRelease;
    auto other=state;
    const auto before=allocations;
    auto fixed=evaluateSite(d,o,other);
    auto adaptive=evaluateSiteShadow(d,o,state,s);
    CHECK(state.lockDischarge && adaptive.status==SiteStatus::RULE_ONLY);
    CHECK(fixed.box.request[0]!=adaptive.box.request[0] && fixed.box.shift!=adaptive.box.shift);
    CHECK(verifySiteSteps(d,adaptive.box,adaptive.steps));
    d.adaptive.enabled=false;
    o.sampleMs+=2000;
    fixed=evaluateSite(d,o,other);
    adaptive=evaluateSiteShadow(d,o,state,s);
    CHECK(state.lockDischarge && fixed.box.request==adaptive.box.request &&
          fixed.box.shift==adaptive.box.shift && fixed.steps==adaptive.steps && before==allocations);
    // 24 小时没有可关联回执。旁算不能拿规则建议冒充实测，也不能改变原规则输出。
    d.adaptive.enabled=true;
    SensitivityState idle{};
    SensitivityTick tick{};
    tick.installation=1;
    tick.fresh=tick.observable=tick.undisturbed=true;
    for (int n=0;n<43200;++n) {
        o.sampleMs+=2000;
        o.slowMs=o.slowSequence=tick.ms=o.sampleMs;
        ++tick.sourceSequence;
        for (int i=0;i<3;++i)
            tick.measured.voltage[i]=x[PcsU+i]=230+15*std::sin(.01*n+i);
        fixed=evaluateSite(d,o,other);
        adaptive=evaluateSiteShadow(d,o,state,idle);
        CHECK(!observeSensitivity(d,idle,tick) && !idle.accepted);
        CHECK(fixed.steps==adaptive.steps && fixed.status==adaptive.status &&
              fixed.box.request==adaptive.box.request && fixed.box.shift==adaptive.box.shift);
    }
    CHECK(before==allocations);
}

struct Metrics { double excess=0,variation=0; unsigned active=0; };
Metrics day(const SiteLimits& d,SensitivityState s,bool adaptive) {
    // 7200 个 12 秒周期。前四拍保持原功率，后两拍使用带两拍延迟的实测反馈。
    Metrics result;
    PhaseVector p{};
    for (int n=0;n<7200;++n) {
        const double disturbance=244+3*std::sin(n*.016)+((n/30)%2 ? 1.5 : -1.5);
        const bool use=adaptive && s.ready && s.lastMs-s.lastAccepted<1800000;
        result.active+=use;
        auto u=response(p);
        for (int i=0;i<3;++i) u[i]+=disturbance+1.2*std::sin(n*.04+i*2.);
        const int high=int(std::max_element(u.begin(),u.end())-u.begin());
        const double common=use ? s.commonGain[high] : d.s1.gain[1];
        const double previous=p[0]+p[1]+p[2];
        const double request=u[high]>=d.voltage.uHighEnter ?
            std::min(previous+d.s1.stepKw,d.s1.startKw+common*(u[high]-d.voltage.uHighEnter)) :
            std::max(0.,previous-d.s1.stepKw);
        const double mean=(u[0]+u[1]+u[2])/3;
        PhaseVector shift{},delta{};
        for (int i=0;i<3;++i) {
            const double error=u[i]-mean;
            shift[i]=(use ? s.shiftGain[0][i] : d.s2.gain[1])*
                std::copysign(std::max(0.,std::abs(error)-d.s2.deadV),error);
        }
        const double center=(shift[0]+shift[1]+shift[2])/3;
        for (int i=0;i<3;++i) {
            delta[i]=std::max(-1.8,std::min(1.8,request/3+shift[i]-center-p[i]));
            result.variation+=std::abs(delta[i]);
        }
        const auto y=response(delta);
        Event(s,delta,y,u,p).run(d,s);
        for (int i=0;i<3;++i) {
            result.excess+=8*std::max(0.,u[i]-243)+4*std::max(0.,u[i]+y[i]-243);
            p[i]+=delta[i];
        }
    }
    return result;
}

void benchmark(const SiteLimits& d,const SensitivityState& trained,int count) {
    using Clock=std::chrono::steady_clock;
    std::vector<long long> times(count);
    const PhaseVector x{{1,0,-.5}};
    Event event(trained,x,response(x));
    auto state=trained;
    for (int n=0;n<5;++n) observeSensitivity(d,state,event.ticks[n]);
    long long overhead=0;
    for (int mode=-1;mode<3;++mode) {
        const auto before=allocations;
        for (int n=-10000;n<count;++n) {
            auto s=state;
            if (mode==2) s.covariance[0][0]=-1;
            auto tick=event.ticks[5];
            if (mode==0) s.started=s.confirmed=0;
            const auto start=Clock::now();
            bool updated=mode>=0 && observeSensitivity(d,s,tick);
            const auto end=Clock::now();
            CHECK(updated==(mode==1));
            if (mode==2) CHECK(!s.accepted);
            if (n>=0) times[n]=std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count();
        }
        CHECK(before==allocations);
        std::sort(times.begin(),times.end());
        if (mode<0) overhead=times[count/2];
        std::printf("mode=%d N=%d ns=%lld,%lld,%lld,%lld malloc/new=0\n",mode,count,
            times[count/2]-(mode<0 ? 0 : overhead),times[count*95/100]-(mode<0 ? 0 : overhead),
            times[count*99/100]-(mode<0 ? 0 : overhead),times.back()-(mode<0 ? 0 : overhead));
    }
}
} // namespace

int main(int argc,char** argv) {
    CHECK(argc>=2);
    std::ifstream file(argv[1]);
    std::string raw((std::istreambuf_iterator<char>(file)),{});
    auto approved=parseSiteLimits(raw);
    CHECK(!approved.adaptive.enabled);
    raw.replace(raw.find("false",raw.find("\"adaptive\"")),5,"true");
    for (auto ptr : {static_cast<SiteLimits*>(nullptr),&approved}) {
        bool refused=false;
        try { parseSiteLimits(raw,ptr); } catch (const std::exception&) { refused=true; }
        CHECK(refused);
    }
    approved.adaptive.enabled=true;
    auto d=parseSiteLimits(raw,&approved);
    CHECK(d.adaptive.enabled);
    const bool trace=argc==3 && std::string(argv[2])=="trace";
    SensitivityState s{};
    training(d,s,trace);
    if (trace) return 0;
    gates(d,s);
    persistence(d,s);
    safety(d,s);
    const auto fixed=day(d,s,false), tuned=day(d,s,true);
    std::printf("day integral=%.9f/%.9f variation=%.9f/%.9f active=%u\n",
        fixed.excess,tuned.excess,fixed.variation,tuned.variation,tuned.active);
    CHECK(tuned.active>0 && tuned.excess<=fixed.excess && tuned.variation<=1.05*fixed.variation);
    static_assert(memory_layout::kSharedStoreVersion==11,"共享内存版本改变");
#if defined(__aarch64__)
    static_assert(sizeof(memory_layout::SharedStoreLayout)==15667032,"全志共享内存布局改变");
#elif defined(__x86_64__)
    static_assert(sizeof(memory_layout::SharedStoreLayout)==15667024,"宿主共享内存布局改变");
#endif
    std::printf("mutex=%zu mailbox=%zu ",sizeof(pthread_mutex_t),sizeof(SensitivityMailbox));
    std::printf("state=%zu tick=%zu snapshot=%zu SHM=%u/%zu malloc/new=0\n",sizeof s,
        sizeof(SensitivityTick),sizeof(SensitivitySnapshot),memory_layout::kSharedStoreVersion,
        sizeof(memory_layout::SharedStoreLayout));
    if (argc==3) {
        const auto count=std::atoi(argv[2]);
        CHECK(count>0 && count<=1000000);
        benchmark(d,s,count);
    }
}
