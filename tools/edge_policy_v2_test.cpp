#include "edge_gateway/edge_policy_model_store.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

using namespace edge_gateway;

#define CHECK(x) do { if (!(x)) { std::cerr<<"失败行 "<<__LINE__<<'\n'; std::exit(1); } } while(false)

static thread_local unsigned allocations=0;
extern "C" void* __real_malloc(std::size_t);
extern "C" void* __wrap_malloc(std::size_t n) {
    ++allocations;
    return __real_malloc(n);
}
void* operator new(std::size_t n) {
    ++allocations;
    if (void* p=__real_malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p,std::size_t) noexcept { std::free(p); }
void operator delete[](void* p,std::size_t) noexcept { std::free(p); }

namespace {
SiteObservation normal() {
    SiteObservation o{};
    o.valid=o.authorized=true;
    o.sampleMs=o.slowMs=o.slowSequence=1;
    auto& x=o.points;
    for (int i=0;i<3;++i) x[BranchU+i]=x[PcsU+i]=230;
    x[BatterySoc]=x[BatterySoc+1]=80;
    x[BatteryV]=x[BatteryV+1]=500;
    for (int i=43;i<49;++i) x[i]=200;
    x[WriteKnown]=x[DeviceEnabled]=1;
    return o;
}
std::string readFile(const std::string& path) {
    std::ifstream file(path,std::ios::binary);
    CHECK(file.good());
    return std::string(std::istreambuf_iterator<char>(file),{});
}

void checkCore(const SiteLimits& d) {
    std::array<unsigned char,120> bytes{};
    std::memcpy(bytes.data(),"GWEBDT01",8);
    const auto put=[&](unsigned i,unsigned n) { std::memcpy(bytes.data()+i,&n,4); };
    put(8,1);
    put(12,1);
    put(16,kPolicySchemaV2);
    put(20,63+(7<<16));
    put(24,1);
    put(28,1);
    put(32,1);
    put(36,0xc43f5bed);
    put(40,0xbfe00000); // 偏置 -1.75，叶子 2，原始建议为 0.25。
    put(64,0x3f800000);
    put(104,65535);
    put(116,0x40000000);
    EbdtModel model;
    const auto load=[&]() { return model.loadFromBytes(bytes.data(),bytes.size()); };
    CHECK(load()==EbdtLoadError::None);
    auto o=normal();
    SiteSafetyState state{};
    auto rule=evaluateSite(d,o,state);
    PolicyV2State guard{};
    PolicyFrameV2 frame{};
    RawScores scores{};
    const auto before=allocations;
    CHECK(policyFrameV2(d,o,state,rule,frame));
    CHECK(model.infer(frame,scores) && scores.values[0]==.25);
    CHECK(inferSiteV2(model,1,d,o,state,rule,guard).reason==PolicyFallbackReason::None);
    auto physical=rule;
    physical.box.physicalOnly=true;
    guard.largeClips=9;
    for (int i=0;i<12;++i) {
        if (i==6) physical.box.shiftLimit=0;
        const auto held=inferSiteV2(model,1,d,o,state,physical,guard);
        CHECK(!held.version && !held.generation && held.reason==PolicyFallbackReason::None);
        CHECK(!held.clipKw && held.steps==rule.steps && guard.largeClips==9 && !guard.recovery);
    }
    CHECK(before==allocations);
    frame.missingMask=1ULL<<63;
    CHECK(!model.infer(frame,scores));
    frame.missingMask=1ULL<<62;
    CHECK(model.infer(frame,scores));
    frame.values[62]=NAN;
    CHECK(!model.infer(frame,scores));
    PolicyActionProposal legacy{};
    CHECK(!model.infer(PolicyFeatureFrame{},legacy));
    put(16,kPolicySchemaHash);
    CHECK(load()==EbdtLoadError::BadDimensions);
    put(16,9);
    CHECK(load()==EbdtLoadError::BadSchema);
    put(16,kPolicySchemaV2);
    put(52,0x3f800000);
    CHECK(load()==EbdtLoadError::BadOutput);
    scores.values={{-.5,.5,0,0,0,0,1}};
    SiteEnvelope b{};
    b.lo={{-4,-4,2}};
    b.hi={{8,8,6}};
    SitePhases decoded{};
    CHECK(decodeSignedBox(scores,b,decoded));
    CHECK(decoded[0]==-2 && decoded[1]==4 && decoded[2]==2);
    scores.values[5]=.000011;
    CHECK(!decodeSignedBox(scores,b,decoded));
    auto outside=d;
    outside.capacity.energyKwh=5*d.capacity.ratedKw;
    CHECK(!policyFrameV2(outside,o,state,rule,frame));
    rule.box.shiftLimit=rule.box.shiftStep=1;
    rule.box.shift={{.34,.33,-.67}};
    SiteSteps steps{};
    CHECK(projectSiteModel(d,rule,rule.box.shift,steps));
    CHECK(steps[0]==4 && steps[1]==3 && steps[2]==-7);
    std::cout<<"allocations=0 zeroSum=4,3,-7\n";
}

void replay(const char* binary,const std::string& root,int groups) {
    EbdtModel model;
    const auto bytes=readFile(binary);
    CHECK(model.loadFromBytes(bytes.data(),bytes.size())==EbdtLoadError::None);
    unsigned samples=0,applied=0;
    double maxDelta=0;
    for (int group=0;group<groups;++group) {
        const auto base=root+"/"+std::to_string(group);
        const auto d=parseSiteLimits(readFile(base+".json"));
        std::ifstream input(base+".bin",std::ios::binary);
        CHECK(input.good());
        SiteSafetyState safety{};
        PolicyV2State guard{};
        SiteObservation o{};
        unsigned row=0;
        while (input.peek()!=EOF) {
            int flags[4];
            SiteSteps expected{};
            SitePhases decoded{};
            input.read(reinterpret_cast<char*>(o.points.data()),54*8);
            input.read(reinterpret_cast<char*>(flags),16);
            input.read(reinterpret_cast<char*>(expected.data()),12);
            input.read(reinterpret_cast<char*>(decoded.data()),24);
            CHECK(input.good());
            o.utcMinute=flags[0];
            o.gap=flags[1];
            o.valid=flags[2];
            o.authorized=true;
            o.sampleMs=o.slowMs=o.slowSequence=++row*d.periodMs;
            const auto before=allocations;
            const auto rule=evaluateSite(d,o,safety);
            const auto result=inferSiteV2(model,1,d,o,safety,rule,guard);
            CHECK(before==allocations);
            const bool used=result.version && result.reason==PolicyFallbackReason::None;
            const auto status=used ? SiteStatus::MODEL_OK : rule.status;
            if (static_cast<int>(status)!=flags[3] || result.steps!=expected) {
                std::cerr<<"group="<<group<<" row="<<row<<" status="<<int(status)
                         <<" expected="<<flags[3]<<" reason="<<int(result.reason)<<'\n';
                CHECK(false);
            }
            if (rule.status==SiteStatus::RULE_ONLY) CHECK(verifySiteSteps(d,rule.box,result.steps));
            if (used) {
                for (int i=0;i<3;++i) maxDelta=std::max(maxDelta,std::abs(result.decoded[i]-decoded[i]));
                ++applied;
            }
            ++samples;
        }
        CHECK(row>0);
    }
    std::cout<<"rows="<<samples<<" used="<<applied<<" maxDecode="<<maxDelta
             <<" integerMismatch=0 allocations=0\n";
    CHECK(applied && maxDelta<=1e-5);
}
} // namespace

int main(int argc,char** argv) {
    if (argc==4) replay(argv[1],argv[2],std::stoi(argv[3]));
    else {
        CHECK(argc==2);
        checkCore(parseSiteLimits(readFile(argv[1])));
    }
}
