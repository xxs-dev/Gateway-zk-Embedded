#include "edge_gateway/edge_policy_candidate.hpp"
#include "edge_policy_alloc_test.hpp"
#include "../src/memory_point_store_layout.hpp"
#include <fstream>
#include <unistd.h>
#include <cstring>
using namespace edge_gateway;

struct Sink {
    std::atomic<unsigned> seen{0};
    std::atomic<bool> wait{true};
    static void append(const CandidatePair& p,void* ptr) {
        auto& self=*static_cast<Sink*>(ptr);
        CHECK(p.a.version==1 && p.chainUs>=0 && p.queueUs>=0);
        CHECK(p.healthy ? p.b.version==2 : (!p.b.version && p.b.reason==PolicyFallbackReason::None));
        ++self.seen;
        while (self.wait.load()) std::this_thread::yield();
    }
};
int main(int argc,char** argv) {
    static_assert(memory_layout::kSharedStoreVersion==11,"共享内存版本改变");
#ifdef __aarch64__
    static_assert(sizeof(memory_layout::SharedStoreLayout)==15667032,"全志共享内存布局改变");
#endif
    std::cout<<"SHM v11 "<<sizeof(memory_layout::SharedStoreLayout)<<std::endl;
    CHECK(argc==5);
    const std::string root=argv[3];
    CHECK(!symlink("releases/v2",(root+"/candidate").c_str()));
    CHECK(!symlink("releases/v1",(root+"/current").c_str()));
    EdgePolicyModelStore active(getuid(),root+"/state");
    CHECK(active.reload(root,"EXAMPLE_01",1));
    const auto contents=[&] {
        std::ifstream in(root+"/state");
        return std::string(std::istreambuf_iterator<char>(in),{});
    };
    const auto before=contents();
    Sink sink;
    CandidateRunner runner(Sink::append,&sink);
    CHECK(runner.replace(root,"EXAMPLE_01",getuid()));
    CandidateTick t{};
    t.limits=checkSiteLimits(argv[1],argv[1],"EXAMPLE_01");
    auto& o=t.sample;
    o.valid=o.authorized=true;
    o.sampleMs=o.slowMs=o.slowSequence=1;
    auto& x=o.points;
    for (int i=0;i<3;++i) x[BranchU+i]=x[PcsU+i]=230;
    x[BatterySoc]=x[BatterySoc+1]=80;
    x[BatteryV]=x[BatteryV+1]=500;
    for (int i=43;i<49;++i) x[i]=200;
    x[WriteKnown]=x[DeviceEnabled]=1;
    t.rule=evaluateSite(t.limits,o,t.safety);
    CHECK(t.rule.status==SiteStatus::RULE_ONLY);
    t.baseline.version=1;
    t.sequence=1;
    const auto count=allocations;
    CHECK(runner.dispatch(t));
    while (!sink.seen.load()) std::this_thread::yield();
    for (int i=0;i<10000;++i) CHECK(!runner.dispatch(t));
    CHECK(allocations==count && runner.dropped()==10000 && runner.telemetry.lost()==9745);
    sink.wait.store(false);
    const auto send=[&]() {
        const auto seen=sink.seen.load();
        t.wallMs=t.monotonicMs+=2000;
        ++t.sequence;
        while (!runner.dispatch(t)) std::this_thread::sleep_for(std::chrono::microseconds(200));
        while (sink.seen.load()==seen) std::this_thread::sleep_for(std::chrono::microseconds(200));
    };
    for (int i=0;i<43200;++i) send();
    CHECK(runner.covered() && runner.paired()==43201 && runner.violations()==0);
    const auto healthy=runner.healthy(), failures=runner.failures();
    const auto original=t.rule;
    t.rule.box.physicalOnly=true;
    t.rule.box.shiftLimit=0;
    send();
    CHECK(runner.healthy()==healthy && runner.failures()==failures && runner.windows()==1);
    t.rule=original;
    for (auto field:{&t.identity.baseline,&t.identity.gain,&t.identity.program,&t.identity.domain,&t.identity.mapping}) {
        ++*field;
        send();
        CHECK(!runner.covered() && runner.paired()==1);
    }
    t.monotonicMs+=301000;
    send();
    t.limits.sha[0]=t.limits.sha[0]=='a'?'b':'a';
    send();
    CHECK(runner.windows()==8);
    CHECK(runner.replace(root,"EXAMPLE_01",getuid()));
    send();
    runner.stop();
    CHECK(active.infer({}).version==1 && contents()==before);
    char path[32]{};
    CHECK(readlink((root+"/current").c_str(),path,sizeof(path))==11 && !std::strcmp(path,"releases/v1"));
    CHECK(!unlink((root+"/candidate").c_str()));
    CHECK(!symlink("releases/v1",(root+"/candidate").c_str()));
    bool rejected=false;
    try { runner.replace(root,"EXAMPLE_01",getuid()); } catch (const std::exception&) { rejected=true; }
    CHECK(rejected && !runner.dispatch(t));
    std::cout<<"model="<<sizeof(EbdtModel)<<" runner="<<sizeof(CandidateRunner)<<" tick="<<sizeof(CandidateTick)
             <<" store="<<sizeof(EdgePolicyModelStore)<<" paired=43201 allocations=0\n";
}
