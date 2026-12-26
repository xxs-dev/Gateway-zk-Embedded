#include "edge_gateway/graph_ems_engine.hpp"
#include "../src/ota_query_sha256.hpp"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

using namespace edge_gateway;
using ota_query_detail::sha256Hex;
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
void write(const std::string& path,const std::string& text);
void controlledFaults(GraphEmsConfig config,GraphEmsEngineOptions options,PointStoreRouter& router,
                      MemoryPointStore& points,const std::string& path) {
    points.drainPendingWriteCommands();
    const auto writer=config.nodes.back();
    config.nodes.pop_back();
    const auto reject=[&](const GraphEmsNodeConfig& node) {
        auto bad=config;
        bad.nodes.push_back(node);
        try { GraphEmsEngine engine(bad,router,6000,path+".invalid"); }
        catch (const std::exception&) { return true; }
        return false;
    };
    for (auto key:{"mappings.0.input","mappings.0.output"}) for (auto index:{"55","61","64","66"}) {
        GraphEmsNodeConfig meter;
        meter.id=meter.type="meterAverage";
        meter.params={{"mappings.count","1"},{"mappings.0.input","1"},{"mappings.0.output","70"}};
        CHECK(!reject(meter));
        meter.params[key]=index;
        CHECK(reject(meter));
    }
    std::int64_t now=200000;
    auto input=normal();
    auto& x=input.points;
    const auto put=[&](unsigned index,double value,std::int64_t ts,bool valid=true) {
        PointValue p;
        p.index=index; p.ts=ts; p.expireAt=ts+10000; p.quality=valid; p.value=value;
        CHECK(router.putLatestByIndex(p).accepted);
    };
    const auto read=[&](unsigned index) {
        const auto p=router.getLatestByIndex(index,now);
        CHECK(p && p->ts==now);
        return p->value;
    };
    const auto seed=[&](int reset=0) {
        now+=2000;
        for (unsigned i=0;i<SitePointCount;++i) put(i+1,x[i],now);
        put(67,reset,now);
        put(68,0,now);
        put(69,x[DeviceEnabled]==0,now);
        put(70,0,now);
        put(72,reset,now);
    };
    {
        auto graph=config;
        graph.nodes.front().params["operatorPauseIndex"]="71";
        graph.nodes.front().params["operatorRemotePermitIndex"]="70";
        const auto file=path+".operator";
        auto retained=graph;
        retained.nodes.front().params["operatorPauseIndex"]="73";
        bool rejectedRetained=false;
        try { GraphEmsEngine engine(retained,router,6000,file); }
        catch (const std::exception& e) {
            rejectedRetained=std::string(e.what()).find("invalid policy pause command")!=std::string::npos;
        }
        CHECK(rejectedRetained);
        for (const auto* invalid:{"","67","68","1","71"}) {
            auto bad=graph;
            bad.nodes.front().params["operatorRemotePermitIndex"]=invalid;
            bool rejected=false;
            try { GraphEmsEngine engine(bad,router,6000,file); }
            catch (const std::exception&) { rejected=true; }
            CHECK(rejected);
        }
        const auto scan=[&](GraphEmsEngine& engine,int command,int permit=1,bool stop=false) {
            seed();
            put(70,permit,now);
            if (command>=0) put(71,command,now);
            const auto result=engine.runOnce(now);
            CHECK(!result.deviceWrites && result.errors.empty());
            CHECK(!read(65) && read(66)==(stop || bool(x[DeviceProtection])));
            return engine.policyObservation().reasons;
        };
        const auto contents=[](const std::string& name) {
            std::ifstream saved(name);
            CHECK(saved.good());
            return std::string((std::istreambuf_iterator<char>(saved)),{});
        };
        {
            GraphEmsEngine engine(graph,router,6000,file);
            engine.setOptions(options);
            CHECK(!scan(engine,0) && read(64));
            x[ConfirmedP]=x[BranchP]=x[PcsP]=4;
            CHECK((scan(engine,1)&OperatorPausing) && read(64) && read(61)==2);
        }
        {
            GraphEmsEngine engine(graph,router,6000,file);
            engine.setOptions(options);
            x[ConfirmedP]=x[BranchP]=x[PcsP]=2;
            CHECK((scan(engine,0)&OperatorPausing) && read(64) && read(61)==0);
            input=normal();
            CHECK((scan(engine,-1)&OperatorPaused) && !read(64));
            CHECK(contents(file).find("\"operatorPaused\":true")!=std::string::npos);
        }
        {
            GraphEmsEngine engine(graph,router,6000,file);
            engine.setOptions(options);
            CHECK((scan(engine,2)&OperatorPaused) && !read(64));
            CHECK((scan(engine,2)&OperatorPaused) && !read(64));
            for (int i=0;i<35;++i) CHECK((scan(engine,0)&OperatorPaused) && !read(64));
            // 先接管带载，再逐项模拟 162 表滞后、面板有功直控和人工无功调节。
            for (auto point:{BranchP,ConfirmedP,PcsQ}) {
                x[ConfirmedP]=x[BranchP]=x[PcsP]=point==PcsQ ? 0 : 3;
                CHECK(scan(engine,0)&OperatorPaused);
                x[point]=point==PcsQ ? 4 : 0;
                for (int i=0;i<4;++i) {
                    const auto reasons=scan(engine,i==3 ? 2 : 0);
                    CHECK((reasons&OperatorPaused) && (reasons&ReadbackWarning) && !(reasons&Protection));
                    CHECK(engine.policyObservation().status==SiteStatus::PAUSED && !read(64));
                }
                input=normal();
                CHECK(scan(engine,0)&OperatorPaused);
            }
            x[GridTotal]=401;
            CHECK(scan(engine,2,1,true)&Protection);
            input=normal();
            CHECK(scan(engine,0)&OperatorPaused);
            x[ConfirmedP]=x[BranchP]=x[PcsP]=3;
            CHECK((scan(engine,2)&OperatorPaused) && !read(64));
            input=normal();
            CHECK((scan(engine,0)&OperatorPaused) && !read(64));
            CHECK((scan(engine,2,0)&MissingAuthority) && !read(64));
            CHECK((scan(engine,2)&OperatorPaused) && !read(64));
            CHECK((scan(engine,0)&OperatorPaused) && !read(64));
            CHECK((scan(engine,2)&OperatorRecovering) && !read(64));
            x[PcsQ]=4;
            for (int i=1;i<=4;++i) {
                const auto reasons=scan(engine,0,1,i==3);
                CHECK(bool(reasons&Protection)==(i==3) && bool(reasons&OperatorPaused)==(i>=3));
                if (i==3) CHECK(contents(file).find("\"operatorPaused\":true")!=std::string::npos);
            }
            input=normal();
            CHECK(scan(engine,0)&OperatorPaused);
            CHECK(scan(engine,2)&OperatorRecovering);
        }
        {
            // 在真实守候存档上逐项制造错误，读档失败必须封锁写控并保留原文件。
            const auto saved=contents(file);
            const auto changed=[&](const std::string& from,const std::string& to) {
                auto bytes=saved;
                const auto pos=bytes.find(from);
                CHECK(pos!=std::string::npos);
                return bytes.replace(pos,from.size(),to);
            };
            const auto testFile=file+".restore";
            for (const auto& bytes:{changed("\"operatorPaused\":false,",""),
                                    changed("\"operatorPaused\":false","\"operatorPaused\":0"),
                                    changed("\"operatorPaused\":false","\"operatorPaused\":true"),
                                    changed("\"frozen\":false","\"frozen\":true"),
                                    changed("\"hardwareLockout\":false","\"hardwareLockout\":true")}) {
                write(testFile,bytes);
                GraphEmsEngine engine(graph,router,6000,testFile);
                engine.setOptions(options);
                seed();
                put(70,1,now);
                const auto result=engine.runOnce(now);
                CHECK(!result.errors.empty() && result.errors.front().find("restoreState: ")==0);
                CHECK(!result.deviceWrites && !read(64) && !read(65) && contents(testFile)==bytes);
            }
            write(testFile,saved);
            GraphEmsEngine removed(config,router,6000,testFile);
            removed.setOptions(options);
            for (int i=0;i<7;++i) CHECK((scan(removed,0)&OperatorPaused) && !read(64));
        }
        for (int rollback:{1000,1001}) {
            const auto testFile=file+".clock";
            write(testFile,contents(file));
            GraphEmsEngine engine(graph,router,6000,testFile);
            engine.setOptions(options);
            CHECK(scan(engine,1)&OperatorPaused);
            CHECK(scan(engine,2,0)&MissingAuthority);
            seed();
            put(70,1,now);
            put(71,0,now-2000-rollback);
            CHECK(engine.runOnce(now).errors.empty() && !read(64));
            seed();
            put(70,1,now);
            put(71,2,now-4000);
            CHECK(engine.runOnce(now).errors.empty() && !read(64));
            CHECK(engine.policyObservation().reasons&OperatorPaused);
            CHECK(scan(engine,2)&(rollback==1000 ? OperatorRecovering : OperatorPaused));
        }
        {
            GraphEmsEngine engine(graph,router,6000,file);
            engine.setOptions(options);
            for (int i=0;i<4;++i) CHECK((scan(engine,-1)&OperatorRecovering) && !read(64));
            CHECK(!scan(engine,0) && read(64));
            CHECK((scan(engine,1)&OperatorPaused) && !read(64));
            // 旧快点不能累计恢复，也不能触发普通停机去覆盖人工操作。
            CHECK(engine.runOnce(now).errors.empty() && !read(64) && !read(65) && !read(66));
            x[DeviceProtection]=deviceProtection(false,0,true);
            CHECK((scan(engine,0)&HardwareLockout) && !read(64));
            x[DeviceProtection]=0;
            seed();
            put(70,1,now);
            put(71,0,now);
            CHECK(engine.runOnce(now).errors.empty() && !read(64) && read(66));
            x[DeviceEnabled]=0;
            seed(1);
            put(70,1,now);
            CHECK(engine.runOnce(now).errors.empty() && !read(64) && !read(65) && !read(66));
            const auto reasons=engine.policyObservation().reasons;
            CHECK((reasons&OperatorPaused) && (reasons&WaitingForStart) && !(reasons&HardwareLockout));
            input=normal();
        }
        for (bool loaded:{false,true}) {
            const auto fault=file+(loaded ? ".loaded" : ".zero");
            GraphEmsEngine engine(graph,router,6000,fault);
            engine.setOptions(options);
            CHECK(!scan(engine,0) && read(64));
            CHECK(!mkdir((fault+".tmp").c_str(),0700));
            if (loaded) x[ConfirmedP]=x[BranchP]=x[PcsP]=4;
            seed();
            put(70,1,now);
            put(71,1,now);
            CHECK(!engine.runOnce(now).errors.empty() && !read(64) && !read(65));
            CHECK(engine.policyObservation().status==SiteStatus::NO_AUTH && read(57)==int(SiteStatus::NO_AUTH));
            CHECK(!rmdir((fault+".tmp").c_str()));
            input=normal();
            seed();
            put(70,1,now);
            put(71,0,now);
            CHECK(!engine.runOnce(now).errors.empty() && !read(64) && !read(65));
            CHECK(engine.policyObservation().status==SiteStatus::NO_AUTH);
        }
    }
    for (int skew:{-1,0}) {
        GraphEmsEngine engine(config,router);
        auto disabled=options;
        disabled.maxInputFutureSkewMs=skew;
        engine.setOptions(disabled);
        seed();
        put(PcsU+1,230,now+1500);
        put(BatterySoc+1,80,now+3000);
        CHECK(engine.runOnce(now).errors.empty() && read(64)==1);
        seed();
        put(BatterySoc+1,0,now,false);
        CHECK(engine.runOnce(now).errors.empty() && (engine.policyObservation().reasons&SlowHeld));
    }
    {
        GraphEmsEngine engine(config,router);
        engine.setOptions(options);
        seed();
        put(PcsU+1,230,now+500);
        CHECK(engine.runOnce(now).errors.empty() && read(64));
        put(PcsU+1,230,now+500,false);
        CHECK(engine.runOnce(++now).errors.empty() && !read(64));
        put(PcsU+1,230,now+499);
        CHECK(engine.runOnce(++now).errors.empty() && (engine.policyObservation().reasons&SampleNotNew));
        x[DeviceProtection]=1;
        x[DeviceEnabled]=0;
        seed(1);
        put(67,1,now+500);
        CHECK(engine.runOnce(now).errors.empty() && (engine.policyObservation().reasons&HardwareLockout));
        put(DeviceProtection+1,0,++now);
        put(67,0,now);
        CHECK(engine.runOnce(now).errors.empty() && (engine.policyObservation().reasons&HardwareLockout));
        put(DeviceProtection+1,0,++now);
        put(67,1,now);
        CHECK(engine.runOnce(now).errors.empty() && !(engine.policyObservation().reasons&HardwareLockout));
    }
    input=normal();
    {
        GraphEmsEngine engine(config,router,6000,path+".freeze");
        engine.setOptions(options);
        x[WriteKnown]=0;
        seed();
        CHECK(engine.runOnce(now).errors.empty() && !read(64) && !read(66));
    }
    {
        GraphEmsEngine engine(config,router,6000,path+".freeze");
        engine.setOptions(options);
        x[WriteKnown]=1;
        seed();
        CHECK(engine.runOnce(now).errors.empty() && engine.policyObservation().status==SiteStatus::UNKNOWN_WRITE);
        seed();
        CHECK(engine.runOnce(now).errors.empty() && read(64) && (engine.policyObservation().reasons&WriteRecovered));
        x[WriteKnown]=0;
        x[GridTotal]=200;
        seed();
        CHECK(engine.runOnce(now).errors.empty() && !read(64) && read(66));
        CHECK(engine.policyObservation().reasons&Protection);
        x[WriteKnown]=1;
        x[GridTotal]=0;
        for (int code:{2,1,0}) {
            x[DeviceProtection]=code;
            seed();
            CHECK(engine.runOnce(now).errors.empty() && !read(64) && read(66));
            CHECK(engine.policyObservation().status==(code ? SiteStatus::UNKNOWN_WRITE : SiteStatus::STOP_REQUIRED));
            if (!code) CHECK(engine.policyObservation().reasons&HardwareLockout);
        }
    }
    // 用同名目录阻止写临时文件，验证收紧许可和解除守候两种跃迁。
    for (bool stopping:{true,false}) {
        const auto file=path+(stopping ? ".stop" : ".enable");
        auto graph=config;
        auto action=writer;
        if (stopping) action.params["inputIndex"]=action.params["permitIndex"]="66";
        graph.nodes.push_back(action);
        GraphEmsEngine engine(graph,router,6000,file);
        engine.setOptions(options);
        input=normal();
        x[DeviceEnabled]=stopping;
        seed();
        CHECK(engine.runOnce(now).errors.empty() && read(64)==stopping);
        CHECK(mkdir((file+".tmp").c_str(),0700)==0);
        x[DeviceEnabled]=1;
        x[DeviceProtection]=stopping;
        x[PcsU]=253;
        seed();
        const auto result=engine.runOnce(now);
        CHECK(!result.errors.empty() && !read(64) && !read(65) && read(66)==stopping);
        CHECK(result.deviceWrites==unsigned(stopping));
        const auto commands=points.drainPendingWriteCommands();
        CHECK(commands.size()==unsigned(stopping) && (!stopping || commands.front().value==1));
        CHECK(rmdir((file+".tmp").c_str())==0);
    }
    for (auto index:{"66","61","65"}) {
        const bool power=std::string(index)=="61", stop=std::string(index)=="66";
        auto confirmed=writer;
        confirmed.type="confirmedControlWrite";
        confirmed.params.insert({{"resetIndex","72"},{"stoppedIndex","69"},{"feedbackIndex","70"},
            {"outputIndex","71"},{"receiptTimeoutMs","6000"},{"maxInputAgeMs","3000"},
            {"maxGapMs","2500"},{"stoppedTolerance","0.05"},{"sameDirection","true"}});
        confirmed.params["inputIndex"]=index;
        confirmed.params["permitIndex"]="67";
        CHECK(reject(confirmed));
        confirmed.params["inputIndex"]="67";
        CHECK(reject(confirmed));
        confirmed.params["inputIndex"]=index;
        confirmed.params["permitIndex"]=power ? "64" : index;
        auto graph=config;
        graph.nodes.push_back(confirmed);
        const auto file=path+".confirmed"+index;
        GraphEmsEngine engine(graph,router,6000,file);
        engine.setOptions(options);
        input=normal();
        x[DeviceEnabled]=0;
        int tick=0;
        for (int reset:{0,1,0,0}) {
            seed(reset);
            const auto idle=engine.runOnce(now);
            CHECK(idle.errors.empty() && !idle.deviceWrites && read(71)==(tick++!=0));
        }
        x[DeviceEnabled]=power || stop;
        if (power) x[PcsU]=253;
        if (stop) { x[WriteKnown]=0; x[DeviceProtection]=HardProtection; }
        seed();
        const auto sent=engine.runOnce(now);
        CHECK(sent.errors.empty() && sent.deviceWrites==1 && read(71)==2);
        const auto commands=points.drainPendingWriteCommands();
        CHECK(commands.size()==1 && commands.front().value==read(std::stoul(index)) && commands.front().value>0);
        const auto& cmd=commands.front();
        WritebackResultRecord receipt;
        receipt.cmdId=cmd.cmdId; receipt.index=cmd.index; receipt.value=cmd.value;
        receipt.requestedAt=cmd.ts; receipt.completedAt=now+1;
        receipt.success=receipt.verifyAttempted=receipt.verifyPassed=true;
        points.recordWritebackResult(receipt);
        x[DeviceEnabled]=stop || power ? 0 : 2;
        seed();
        CHECK(!engine.runOnce(now).deviceWrites && read(71)==0);
        CHECK(engine.commandObservation().find("\"confirmed\":true")!=std::string::npos);
        CHECK(mkdir((file+".tmp").c_str(),0700)==0);
        x[WriteKnown]=1;
        x[DeviceEnabled]=1;
        x[DeviceProtection]=stop ? 2 : 1;
        seed();
        const auto failed=engine.runOnce(now);
        CHECK(!failed.errors.empty() && !failed.deviceWrites);
        seed();
        CHECK(!engine.runOnce(now).deviceWrites && read(71)==-3);
        CHECK(rmdir((file+".tmp").c_str())==0);
    }
}

void graphHeadroom(const GraphEmsConfig& config,GraphEmsEngineOptions options,
                   PointStoreRouter& router,const std::string& path) {
    const auto input=normal();
    const auto sample=[&](std::int64_t now,double soc,int fastOffset,int gridAge,int branchAge) {
        for (unsigned i=0;i<SitePointCount;++i) {
            PointValue point;
            point.index=i+1;
            point.quality=1;
            point.value=i<3 ? 2 : (i==BatterySoc || i==BatterySoc+1 ? soc : input.points[i]);
            point.ts=now;
            if (i<3) point.ts-=gridAge;
            if (i>=BranchP && i<BranchP+3) point.ts-=branchAge;
            if (i>=PcsU && i<PcsU+3) point.ts+=fastOffset;
            CHECK(router.putLatestByIndex(point).accepted);
        }
    };
    const auto check=[&](GraphEmsEngine& graph,std::int64_t now,bool discharge,bool error=false) {
        const auto result=graph.runOnce(now);
        CHECK(!result.deviceWrites && (!result.errors.empty())==error);
        CHECK(graph.policyObservation().status==SiteStatus::RULE_ONLY);
        CHECK(graph.policyObservation().steps==(discharge ? SiteSteps{{-2,-2,-2}} : SiteSteps{}));
        CHECK(graph.commandObservation().find("\"storageFault\":false")!=std::string::npos);
    };
    std::int64_t now=9*3600000;
    {
        GraphEmsEngine graph(config,router,6000,path);
        graph.setOptions(options);
        sample(now,80,0,0,0);
        check(graph,now,true);
        // 快点已经跨入下一分钟，SOC 已低于进入线，不能误清当夜锁存。
        now+=40*60000+59900;
        sample(now,70,300,0,0);
        check(graph,now,true);
    }
    {
        GraphEmsEngine graph(config,router,6000,path);
        graph.setOptions(options);
        now+=30000;
        sample(now,70,0,20000,20000);
        check(graph,now,false);
        now+=30000;
        sample(now,70,0,501,0);
        check(graph,now,false);
        now+=30000;
        sample(now,70,0,0,500);
        check(graph,now,true);
    }
    {
        const auto file=path+".soft";
        GraphEmsEngine graph(config,router,6000,file);
        graph.setOptions(options);
        CHECK(mkdir((file+".tmp").c_str(),0700)==0);
        for (int i=0;i<2;++i) {
            now+=10000;
            sample(now,i ? 70 : 80,0,0,0);
            check(graph,now,true,true);
        }
        CHECK(rmdir((file+".tmp").c_str())==0);
        now+=10000;
        sample(now,70,0,0,0);
        check(graph,now,true);
        // 同一落盘故障遇到硬保护时仍须封锁命令，不能被待重试的软状态掩盖。
        CHECK(mkdir((file+".tmp").c_str(),0700)==0);
        now+=10000;
        sample(now,65,0,0,0);
        check(graph,now,false,true);
        now+=10000;
        sample(now,80,0,0,0);
        PointValue protection;
        protection.index=DeviceProtection+1;
        protection.ts=now+1;
        protection.value=HardProtection;
        protection.quality=1;
        CHECK(router.putLatestByIndex(protection).accepted);
        const auto result=graph.runOnce(now+1);
        CHECK(!result.errors.empty() && !result.deviceWrites);
        CHECK(graph.policyObservation().status==SiteStatus::STOP_REQUIRED);
        CHECK(graph.commandObservation().find("\"storageFault\":true")!=std::string::npos);
        CHECK(rmdir((file+".tmp").c_str())==0);
        now+=10000;
        sample(now,70,0,0,0);
        CHECK(!graph.runOnce(now).deviceWrites && graph.policyObservation().status==SiteStatus::NO_AUTH);
    }
}

void shadow(SiteLimitsStore& store,unsigned revision,EdgePolicyModelStore* models=nullptr,bool expected=false,
            const std::string& statePath="") {
    MemoryStoreConfig memory;
    memory.sharedMemoryName="site_shadow_"+std::to_string(getpid());
    memory.maxLatestPoints=80;
    memory.maxPendingWrites=8;
    memory.maxPersistentSamples=32;
    {
        MemoryPointStore points(memory);
        PointStoreRouter router;
        router.addStore(memory.sharedMemoryName,points);
        GraphEmsNodeConfig node;
        node.id="site";
        node.type="policyModel";
        node.params={{"mode","shadow"},{"siteInputs.count","54"},{"bindingVersion","3"},
            {"siteContract","ABC-import-charge-kW-kvar-kVA-V-A-percent-auxA-v1"},{"siteId","zhangzhuang_01"},
            {"activeOutput","55"},{"versionOutput","56"},{"inferenceUsOutput","57"},{"clipDeltaKwOutput","58"},
            {"fallbackReasonOutput","59"},{"rollbackReasonOutput","60"}};
        const auto o=normal();
        for (unsigned i=0;i<73;++i) {
            PointStoreRoute route;
            route.index=i+1;
            route.retain=route.index==73;
            route.protocolType=i==67 ? "modbus_rtu" : "ems_virtual";
            route.writable=i==67;
            if (route.writable) {
                route.write.enable=route.write.verifyAfterWrite=route.write.verifyByRead=true;
                route.write.minValue=-2;
                route.write.maxValue=2;
            }
            route.sharedMemoryName=memory.sharedMemoryName;
            route.machineCode="EXAMPLE_01";
            route.meterCode="EMS";
            route.pointCode="p"+std::to_string(i);
            router.addRoute(route);
            if (i>=SitePointCount) continue;
            node.params["siteInputs."+std::to_string(i)]=std::to_string(route.index);
            node.params["siteCodes."+std::to_string(i)]="EMS/"+route.pointCode;
            PointValue point;
            point.index=i+1;
            point.ts=10;
            point.quality=1;
            point.value=o.points[i];
            CHECK(router.putLatestByIndex(point).accepted);
        }
        GraphEmsConfig config;
        config.nodes.push_back(node);
        GraphEmsEngine engine(config,router);
        GraphEmsEngineOptions options;
        options.siteStore=&store;
        options.policyStore=models;
        options.sitePeriodMs=2000;
        engine.setOptions(options);
        const auto result=engine.runOnce(10);
        CHECK(result.deviceWrites==0 && result.latestWrites==6 && result.errors.empty());
        CHECK(engine.policyObservation().version==revision);
        const auto status=expected ? SiteStatus::MODEL_OK : SiteStatus::RULE_ONLY;
        CHECK(engine.policyObservation().status==(revision ? status : SiteStatus::STOP_REQUIRED));
        CHECK(engine.policyObservation().siteModelVersion==(expected ? 2u : 0u));
        if (expected) {
            PointValue p;
            p.index=PcsP+1; p.quality=1; p.value=1; p.ts=11;
            CHECK(router.putLatestByIndex(p).accepted);
            CHECK(engine.runOnce(11).errors.empty());
            const auto& stats=engine.policyObservation();
            CHECK(stats.status==SiteStatus::RULE_ONLY && (stats.reasons&ReadbackWarning));
            CHECK(!stats.siteModelVersion && !stats.inferenceUs && stats.fallback==PolicyFallbackReason::None);
            CHECK(!models->processRollback());
        }
        CHECK(engine.runOnce(5000).deviceWrites==0 && engine.policyObservation().status==SiteStatus::STOP_REQUIRED);
        if (revision) {
            // 先验证停机许可只进诊断，再让前一个点过期且保护位只出现一拍。
            for (int step=1;step<=12;++step) {
                const auto now=5000+step*2000+(step>=6 ? 4000 : 0);
                for (unsigned i=0;i<SitePointCount;++i) {
                    if (step==6 && i==GridP) continue;
                    PointValue point;
                    point.index=i+1;
                    point.ts=now;
                    point.quality=1;
                    point.value=i==DeviceEnabled ? 0 : (i==DeviceProtection ? (step==6) : o.points[i]);
                    CHECK(router.putLatestByIndex(point).accepted);
                }
                const auto tick=engine.runOnce(now);
                CHECK(!tick.deviceWrites && tick.latestWrites==6 && tick.errors.empty());
                const auto& stats=engine.policyObservation();
                CHECK(stats.status==SiteStatus::STOP_REQUIRED && stats.steps==SiteSteps{});
                CHECK(bool(stats.reasons&StartEligible)==(step==5));
                CHECK(bool(stats.reasons&HardwareLockout)==(step>=6));
            }
        }
        CHECK(router.peekPendingWrites().empty());
        if (!statePath.empty()) {
            SiteLimitsStore::Read read(store);
            if (read.get()->headroomRelease.enabled) {
                // 两次分别创建影子引擎，第二次 SOC 已经低于进入线，必须从文件恢复。
                for (int run=0;run<2;++run) {
                    const auto now=34000+run*2000;
                    for (unsigned i=0;i<SitePointCount;++i) {
                        PointValue point;
                        point.index=i+1;
                        point.ts=now;
                        point.quality=1;
                        point.value=i<3 ? 2 : (i==BatterySoc || i==BatterySoc+1 ? 80-10*run : o.points[i]);
                        CHECK(router.putLatestByIndex(point).accepted);
                    }
                    GraphEmsEngine restored(config,router,6000,statePath+".night");
                    restored.setOptions(options);
                    const auto tick=restored.runOnce(now);
                    CHECK(!tick.deviceWrites && tick.errors.empty());
                    CHECK((restored.policyObservation().steps==SiteSteps{{-2,-2,-2}}));
                }
            }
            const auto shadowConfig=config;
            GraphEmsNodeConfig writer;
            writer.type="controlWrite";
            writer.id="writeA";
            writer.params={{"inputIndex","61"},{"permitIndex","64"},{"targetIndex","68"},
                           {"submitWrites","true"},{"minValue","-2"},{"maxValue","2"}};
            auto& policy=config.nodes.front().params;
            policy.erase("mode");
            GraphEmsEngine implicitShadow(config,router);
            implicitShadow.setOptions(options);
            CHECK(!implicitShadow.runOnce(40000).deviceWrites && !implicitShadow.policyObservation().controlled);
            policy["mode"]="controlled";
            unsigned port=61;
            for (auto key:{"commandAOutput","commandBOutput","commandCOutput","controlPermitOutput",
                           "startEligibleOutput","stopRequestOutput","manualResetIndex"})
                policy[key]=std::to_string(port++);
            config.nodes.push_back(writer);
            for (auto invalid:{"diagnostic","permit","shadow","round","order"}) {
                auto bad=config;
                const std::string kind=invalid;
                if (kind=="diagnostic") bad.nodes.back().params["inputIndex"]="55";
                if (kind=="permit") bad.nodes.back().params.erase("permitIndex");
                if (kind=="shadow") bad.nodes.front().params.erase("mode");
                if (kind=="round") bad.nodes.back().params["valueMode"]="round";
                if (kind=="order") std::swap(bad.nodes.front(),bad.nodes.back());
                bool rejected=false;
                try { GraphEmsEngine invalidEngine(bad,router); }
                catch (const std::exception&) { rejected=true; }
                CHECK(rejected);
            }
            std::int64_t now=50000;
            auto input=normal();
            input.points[PcsU]=253;
            const auto sample=[&](int reset,int missing=-1,int skew=0,int future=0) {
                now+=2000;
                for (unsigned i=0;i<=SitePointCount;++i) {
                    PointValue p;
                    p.index=i==SitePointCount ? 67 : i+1;
                    p.quality=int(i)!=missing;
                    p.value=i==SitePointCount ? reset : input.points[i];
                    p.ts=now-(i<PcsP ? 12000 : (i==BatterySoc ? 7000 : 0));
                    if (i==PcsU) p.ts-=skew;
                    if (i==PcsU+2) p.ts+=future;
                    CHECK(router.putLatestByIndex(p).accepted);
                }
            };
            const auto value=[&](unsigned index) { return router.getLatestByIndex(index,now)->value; };
            {
                auto tight=config;
                tight.nodes.back().params["maxValue"]="0";
                GraphEmsEngine bounded(tight,router);
                bounded.setOptions(options);
                sample(0);
                const auto attempt=bounded.runOnce(now);
                CHECK(!attempt.deviceWrites && !attempt.errors.empty() && value(61)>0);
            }
            {
                GraphEmsEngine live(config,router,6000,statePath);
                live.setOptions(options);
                sample(0,-1,0,1000);
                const auto active=live.runOnce(now);
                CHECK(active.errors.empty() && active.deviceWrites==1 && active.latestWrites==12);
                CHECK(live.policyObservation().controlled && value(64)==1 && value(66)==0);
                CHECK(value(61)==live.policyObservation().steps[0]/10. && value(61)>0);
                CHECK(router.peekPendingWrites().front().value==value(61));
                for (int i=1;i<=4;++i) {
                    sample(0,BatterySoc);
                    live.runOnce(now);
                    CHECK(value(64)==(i<=3) && value(66)==(i==4));
                    CHECK(live.policyObservation().reasons&(i<=3 ? SlowHeld : MissingInput));
                }
                sample(0,-1,2001);
                CHECK(!live.runOnce(now).deviceWrites && value(64)==0);
                sample(0,-1,0,1001);
                CHECK(!live.runOnce(now).deviceWrites && value(64)==0);
                input.points[DeviceProtection]=HardProtection;
                sample(1,GridP);
                CHECK(!live.runOnce(now).deviceWrites && !value(64) && value(66));
                CHECK(live.policyObservation().reasons&HardwareLockout);
            }
            {
                GraphEmsEngine restored(config,router,6000,statePath);
                restored.setOptions(options);
                input.points[DeviceEnabled]=input.points[DeviceProtection]=0;
                input.points[PcsU]=230;
                int number=0;
                for (int reset:{1,1,0,1}) {
                    sample(reset);
                    CHECK(!restored.runOnce(now).deviceWrites && !value(64));
                    CHECK(bool(restored.policyObservation().reasons&HardwareLockout)==(++number<4));
                }
                CHECK(!(restored.policyObservation().reasons&HardwareLockout));
                for (int i=1;i<=5;++i) {
                    sample(1);
                    CHECK(!restored.runOnce(now).deviceWrites && value(65)==(i==5));
                }
                input.points[DeviceEnabled]=2;
                sample(1);
                CHECK(!restored.runOnce(now).deviceWrites && !value(65) && !value(66) && !value(64));
            }
            controlledFaults(config,options,router,points,statePath);
            if (read.get()->headroomRelease.enabled)
                graphHeadroom(shadowConfig,options,router,statePath+".headroom");
            std::cout<<"controlled=passed"<<'\n';
        }
    }
    MemoryPointStore::cleanupOrphanedSegment(memory.sharedMemoryName);
}

void write(const std::string& path,const std::string& text) {
    std::ofstream out(path,std::ios::binary);
    CHECK(out<<text);
}
void stress(const std::string& root,const std::string& bytes,const std::string& modelRoot="") {
    EdgePolicyModelStore models(getuid(),"");
    const auto activate=[&](const char* name) {
        CHECK(symlink(name,(modelRoot+"/next").c_str())==0);
        CHECK(rename((modelRoot+"/next").c_str(),(modelRoot+"/current").c_str())==0);
        return models.reload(modelRoot,"EXAMPLE_01",100);
    };
    if (!modelRoot.empty()) {
        CHECK(activate("releases/v1"));
        CHECK(!symlink("releases/v1",(modelRoot+"/previous").c_str()));
        PolicyFeatureFrame frame{};
        const auto generation=models.infer(frame).generation;
        for (int i=0;i<43200;++i) models.recordHealthy(generation,100+2000LL*i);
        CHECK(!models.reload(modelRoot,"EXAMPLE_01",100+models.kObservationMs));
    }
    SiteLimitsStore store;
    std::string error;
    CHECK(!store.reload(root,"EXAMPLE_01",error));
    shadow(store,0);
    write(root+"/approved.json",bytes);
    std::atomic<bool> done{false};
    std::atomic<unsigned> reads{0},timeouts{0};
    std::thread readers[3];
    for (auto& reader:readers) reader=std::thread([&] {
        while (!done.load()) {
            SiteLimitsStore::Read read(store);
            if (const auto* p=read.get()) {
                const auto revision=p->revision;
                CHECK(revision%2==0 && p->capacity.chargeKw==revision%29+1);
                SiteSafetyState state{};
                const auto before=allocations;
                const auto action=evaluateSite(*p,normal(),state);
                CHECK(before==allocations && action.status==SiteStatus::RULE_ONLY && p->revision==revision);
                if (!modelRoot.empty()) {
                    PolicyV2State policy{};
                    const auto result=models.inferSite(*p,normal(),state,action,policy);
                    CHECK(before==allocations && p->revision==revision);
                    // 计时包含线程被抢占的时间。只允许超时回到本拍规则档，其他异常仍报错。
                    const bool timeout=result.version==2 && result.reason==PolicyFallbackReason::Timeout;
                    if (timeout) ++timeouts;
                    const bool valid=(result.version==2 && result.reason==PolicyFallbackReason::None) ||
                        (!result.version && result.reason!=PolicyFallbackReason::None) ||
                        (timeout && result.steps==action.steps);
                    if (!valid) std::cerr<<"version="<<result.version<<" reason="<<static_cast<int>(result.reason)<<'\n';
                    CHECK(valid);
                    CHECK(verifySiteSteps(*p,action.box,result.steps));
                }
                ++reads;
            }
        }
    });
    // 构造已验签的本地回执，发布器的真实签名和断电注入另测。
    for (unsigned i=18;i<2018;++i) {
        const std::string name=std::to_string(i), path=root+"/"+name;
        CHECK(mkdir(path.c_str(),0755)==0);
        auto raw=bytes;
        raw.replace(raw.find("\"revision\": 17"),14,"\"revision\": "+name);
        raw.replace(raw.find("\"chargeKw\": 30"),14,"\"chargeKw\": "+std::to_string(i%29+1));
        if (i%2) raw.replace(raw.find("\"socMin\": 10"),12,"\"socMin\": 99");
        if (i==2016 && modelRoot.empty()) raw.insert(1,"\"headroomRelease\":{\"enabled\":true},");
        const auto sha=sha256Hex(raw);
        write(path+"/policy_site_limits.json",raw);
        write(path+"/FILES.sha256",sha+"  policy_site_limits.json\n");
        const std::string meta="{\"packageType\":\"policyLimits\",\"operation\":\"apply\","
            "\"machineCode\":\"EXAMPLE_01\",\"siteId\":\"zhangzhuang_01\",\"revision\":"+name+
            ",\"sha256\":\""+sha+"\",\"filesSha256\":\""+sha256Hex(sha+"  policy_site_limits.json\n")+
            "\",\"approvedSha256\":\""+sha256Hex(bytes)+"\"}";
        write(path+"/manifest.json",meta);
        write(root+"/transaction.json","{\"phase\":\"committed\",\"revision\":"+name+",\"sha256\":\""+sha+"\"}");
        write(path+"/manifest.sig","test");
        write(path+"/.verified",sha256Hex(bytes)+"\n"+sha256Hex(meta)+"\n"+sha256Hex("test")+"\n"+sha+"\n"+name+"\n");
        CHECK(symlink(name.c_str(),(root+"/next").c_str())==0);
        CHECK(rename((root+"/next").c_str(),(root+"/current").c_str())==0);
        bool ok=false;
        for (int retry=0;retry<100;++retry) {
            ok=store.reload(root,"EXAMPLE_01",error);
            if (ok || error.find("busy")==std::string::npos) break;
        }
        CHECK(ok==(i%2==0));
        if (!modelRoot.empty() && i%10==0) activate(i%20 ? "releases/v1" : "releases/v2");
        SiteLimitsStore::Read read(store);
        CHECK(read.get() && read.get()->revision==i-i%2);
    }
    done=true;
    for (auto& reader:readers) reader.join();
    CHECK(reads>0);
    shadow(store,2016,nullptr,false,root+"/state.json");
    if (!modelRoot.empty()) {
        // 并发段里第二槽一旦进入观察即拒绝再次切换。正常停机再单独验证两份合同。
        models.shutdown();
        CHECK(activate("releases/v1"));
        shadow(store,2016,&models);
        CHECK(activate("releases/v2"));
        shadow(store,2016,&models,true);
        PolicyFeatureFrame legacy{};
        legacy.signConvention=PolicySignConvention::PositiveCharge;
        CHECK(!models.infer(legacy).version);
        SiteLimitsStore::Read read(store);
        SiteSafetyState state{};
        PolicyV2State policy{};
        const auto rule=evaluateSite(*read.get(),normal(),state);
        const auto result=models.inferSite(*read.get(),normal(),state,rule,policy);
        CHECK(result.generation && result.reason==PolicyFallbackReason::None);
        // 单独加载已验签的 v2，修改运维参数后必须继续使用同一个模型槽。
        EdgePolicyModelStore stable(getuid(),"");
        const auto limits=parseSiteLimits(bytes);
        auto tuned=bytes;
        tuned.replace(tuned.find("\"revision\": 17"),14,"\"revision\": 18, \"readbackToleranceKw\": 1.2, \"groupMaxSkewMs\": 3000");
        const auto next=parseSiteLimits(tuned);
        CHECK(std::strcmp(limits.sha,next.sha) && !std::strcmp(limits.modelContractSha,next.modelContractSha));
        stable.configure(limits.modelContractSha,limits.periodMs,limits.sha);
        CHECK(stable.reload(modelRoot,"EXAMPLE_01",100));
        auto sample=normal();
        SiteSafetyState safety{};
        PolicyV2State modelState{};
        auto action=evaluateSite(limits,sample,safety);
        const auto first=stable.inferSite(limits,sample,safety,action,modelState);
        stable.configure(next.modelContractSha,next.periodMs,next.sha);
        ++sample.sampleMs;
        action=evaluateSite(next,sample,safety);
        const auto after=stable.inferSite(next,sample,safety,action,modelState);
        CHECK(first.version==2 && after.generation==first.generation && after.reason==PolicyFallbackReason::None);
        CHECK(stable.rollbackReason()!=PolicyFallbackReason::ConfigChanged);
        stable.configure(read.get()->modelContractSha,next.periodMs);
        CHECK(stable.rollbackReason()==PolicyFallbackReason::ConfigChanged);
        models.reportFault(result.generation,PolicyFallbackReason::Drift,101);
        CHECK(models.processRollback() && models.infer(legacy).version==1);
        shadow(store,2016,&models);
    }
    std::cout<<"reload=2000 reads="<<reads<<" mixed=0 lost=0 writes=0 timeouts="<<timeouts<<'\n';
}
void operatorPause(const SiteLimits& d) {
    for (const auto& phase:{SitePhases{{5,5,5}},SitePhases{{-4,-4,-4}},SitePhases{{5,-3,-2}}}) {
        auto o=normal();
        SiteSafetyState state{};
        state.headroomLatch=true;
        auto& x=o.points;
        auto previous=phase;
        const auto tick=[&]() {
            o.sampleMs+=d.periodMs;
            o.slowMs=o.slowSequence=o.sampleMs;
            const auto before=allocations;
            const auto r=evaluateSite(d,o,state);
            CHECK(allocations==before);
            return r;
        };
        o.operatorPause=true;
        for (int cycle=0;cycle<10;++cycle) {
            for (int i=0;i<3;++i)
                x[GridP+i]=x[BranchP+i]=x[PcsP+i]=x[ConfirmedP+i]=previous[i];
            const auto r=tick();
            o.operatorPause=false;
            CHECK(!state.hardwareLockout && !state.headroomLatch && !r.startEligible);
            CHECK(!(r.box.reasons&(EmptyBox|NoIntegerAction)));
            if (previous==SitePhases{}) {
                CHECK(state.operatorPaused && !state.operatorPausing && r.status==SiteStatus::PAUSED);
                break;
            }
            CHECK(r.status==SiteStatus::RULE_ONLY && r.box.physicalOnly && (r.box.reasons&OperatorPausing));
            CHECK(state.operatorPausing && !state.operatorPaused && verifySiteSteps(d,r.box,r.steps));
            for (int i=0;i<3;++i) {
                const double p=r.steps[i]/10.;
                CHECK(p*previous[i]>=0 && std::abs(p)==std::max(0.,std::abs(previous[i])-d.capacity.rampPhaseKw));
                previous[i]=p;
            }
        }
        CHECK(state.operatorPaused);
        for (int i=0;i<40;++i) {
            const auto r=tick();
            CHECK(r.status==SiteStatus::PAUSED && (r.box.reasons&OperatorPaused) && r.steps==SiteSteps{});
            CHECK(!r.startEligible && !state.healthy);
        }
        o.operatorResume=true;
        o.authorized=false;
        CHECK(tick().status==SiteStatus::NO_AUTH && state.operatorPaused);
        o.authorized=true;
        x[WriteKnown]=0;
        CHECK(tick().status==SiteStatus::UNKNOWN_WRITE && state.operatorPaused);
        x[WriteKnown]=1;
        CHECK(tick().status==SiteStatus::UNKNOWN_WRITE && state.operatorPaused);
        CHECK(tick().status==SiteStatus::PAUSED && state.operatorPaused && !state.frozen);
        CHECK(tick().status==SiteStatus::PAUSED && !state.operatorPaused && state.operatorRecovering);
        o.operatorResume=false;
        x[PcsU]=254;
        CHECK(tick().status==SiteStatus::PAUSED && !state.healthy);
        x[PcsU]=230;
        for (unsigned i=1;i<d.voltage.recoverCycles;++i) {
            const auto r=tick();
            CHECK(r.status==SiteStatus::PAUSED && state.healthy==i && !r.startEligible);
        }
        CHECK(tick().status==SiteStatus::RULE_ONLY && !state.operatorRecovering && !state.headroomLatch);
        o.operatorPause=true;
        CHECK(tick().status==SiteStatus::PAUSED);
        o.operatorPause=false;
        x[DeviceProtection]=deviceProtection(false,3,false);
        CHECK((tick().box.reasons&HardwareLockout) && state.operatorPaused);
        x[DeviceProtection]=0;
        x[DeviceEnabled]=0;
        o.operatorResume=true;
        CHECK((tick().box.reasons&HardwareLockout) && state.operatorPaused);
        o.sampleMs+=d.periodMs;
        CHECK(resetHardwareLockout(d,o,state) && state.operatorPaused);
        o.operatorResume=false;
        CHECK(tick().status==SiteStatus::PAUSED && !state.hardwareLockout);
        for (unsigned i=1;i<=d.voltage.recoverCycles;++i) {
            o.operatorResume=i==1;
            CHECK(tick().startEligible==(i==d.voltage.recoverCycles));
        }
    }
}
void operatorHandover(SiteLimits d) {
    auto o=normal();
    auto& x=o.points;
    SiteSafetyState state{};
    const auto tick=[&]() {
        o.sampleMs+=d.periodMs;
        o.slowMs=o.slowSequence=o.sampleMs;
        const auto before=allocations;
        const auto r=evaluateSite(d,o,state);
        CHECK(allocations==before && !r.startEligible);
        o.operatorPause=o.operatorResume=false;
        return r;
    };
    const auto recover=[&]() {
        o=normal();
        state={};
        o.operatorPause=true;
        CHECK(tick().status==SiteStatus::PAUSED);
        o.operatorResume=true;
        CHECK((tick().box.reasons&OperatorRecovering) && state.healthy==1);
    };
    // 回读告警在守候中须连续计拍。触发保护撤回申请后，第四拍已交权，只保留告警。
    recover();
    x[PcsQ]=4;
    for (unsigned i=1;i<=4;++i) {
        const auto r=tick();
        CHECK((r.box.reasons&ReadbackWarning) && !state.gap && !state.healthy);
        CHECK(state.readbackFailures==std::min(i,d.readbackDebounceCycles));
        CHECK(bool(r.box.reasons&Protection)==(i==3));
        CHECK(r.status==(i==3 ? SiteStatus::STOP_REQUIRED : SiteStatus::PAUSED));
        CHECK(state.operatorPaused==(i>=3) && state.operatorRecovering==(i<3));
    }
    // 放宽允许的瞬时跟踪误差，单独覆盖实测非零而确认值仍为零的分支。
    d.readbackToleranceKw=.5;
    for (auto point:{GridTotal,PcsTotal,GridS,PcsS,BranchU,PcsU,DeviceEnabled,ConfirmedP,PcsP}) {
        recover();
        const bool hard=point!=DeviceEnabled && point!=ConfirmedP && point!=PcsP;
        if (point==DeviceEnabled) x[point]=2;
        else if (point==ConfirmedP) { x[point]=1; o.held=true; }
        else if (point==PcsP) x[BranchP]=x[point]=.2;
        else x[point]=point==BranchU ? 0 : 401;
        auto r=tick();
        CHECK(state.operatorPaused && !state.operatorRecovering && !state.hardwareLockout);
        CHECK((r.box.reasons&OperatorPaused) && !(r.box.reasons&OperatorRecovering));
        CHECK(bool(r.box.reasons&Protection)==hard);
        CHECK(r.status==(hard ? SiteStatus::STOP_REQUIRED : SiteStatus::PAUSED));
        if (hard) CHECK(tick().box.reasons&Protection);
        x=normal().points;
        o.held=false;
        for (unsigned i=0;i<=d.voltage.recoverCycles;++i) CHECK(tick().status==SiteStatus::PAUSED);
        o.operatorResume=true;
        CHECK(tick().box.reasons&OperatorRecovering);
    }
    recover();
    state.frozen=true;
    CHECK((tick().box.reasons&OperatorPaused) && !state.operatorRecovering);
    for (bool held:{false,true}) {
        o=normal();
        state={};
        x[DeviceEnabled]=0;
        CHECK((tick().box.reasons&WaitingForStart) && state.waitingForStart);
        x[DeviceEnabled]=1;
        x[ConfirmedP]=x[PcsP]=x[BranchP]=5;
        o.operatorPause=true;
        CHECK(tick().steps[0]==30 && state.operatorPausing);
        x[ConfirmedP]=x[PcsP]=x[BranchP]=3;
        o.held=held;
        if (!held) x[PcsQ]=4;
        const auto r=tick();
        CHECK((r.box.reasons&(held ? SlowHeld : ReadbackWarning)) && r.status==SiteStatus::RULE_ONLY);
        CHECK(r.steps[0]==10 && r.box.physicalOnly && state.operatorPausing);
    }
}
void recovery(const SiteLimits& d) {
    auto o=normal();
    auto& x=o.points;
    SiteSafetyState state{};
    const auto tick=[&]() {
        ++o.sampleMs;
        const auto before=allocations;
        const auto r=evaluateSite(d,o,state);
        CHECK(before==allocations);
        if (!x[DeviceEnabled] || r.status!=SiteStatus::RULE_ONLY) CHECK(r.steps==SiteSteps{});
        CHECK(!r.startEligible || (!x[DeviceEnabled] && r.status==SiteStatus::STOP_REQUIRED));
        CHECK(r.startEligible==bool(r.box.reasons&StartEligible));
        return r;
    };
    const auto reset=[&]() {
        ++o.sampleMs;
        const auto before=allocations;
        const bool ok=resetHardwareLockout(d,o,state);
        CHECK(before==allocations);
        return ok;
    };
    const auto wait=[&]() {
        for (unsigned i=1;i<d.voltage.recoverCycles;++i) {
            const auto r=tick();
            CHECK((r.box.reasons&WaitingForStart) && !r.startEligible && state.healthy==i);
        }
        CHECK(tick().startEligible && !state.voltageStop);
    };
    for (int i=0;i<3;++i) for (double u:{198.,204.9,250.1,254.9,255.}) {
        state={};
        o=normal();
        x[DeviceEnabled]=0;
        x[PcsU+i]=u;
        for (int n=0;n<6;++n) {
            const auto r=tick();
            CHECK(!r.startEligible && (r.box.reasons&WaitingForStart));
            CHECK(r.box.reasons&(u<205 ? VoltageLow : VoltageHigh));
            CHECK(state.healthy==0 && state.lastSample==o.sampleMs);
        }
        x[PcsU+i]=u<205 ? 205 : 250;
        wait();
        CHECK(tick().startEligible);
        x[DeviceEnabled]=1;
        const auto r=tick();
        CHECK(r.status==SiteStatus::RULE_ONLY && verifySiteSteps(d,r.box,r.steps));
        for (int step:r.steps) CHECK(std::abs(step)/10.<=d.capacity.rampPhaseKw);
        x[DeviceEnabled]=0;
        wait();
    }
    // 停机时三相和为零不够。外部开机后，只要回读一致就从当前设定接着调。
    for (const auto& previous:{SitePhases{{-.1,.1,0}},SitePhases{{3.5,-.4,2.6}}}) {
        state={};
        o=normal();
        x[DeviceEnabled]=0;
        x[PcsU]=197;
        CHECK(tick().box.reasons&VoltageStop);
        x[PcsU]=230;
        o.valid=false;
        for (int i=0;i<3;++i) CHECK(tick().box.reasons&MissingInput);
        o.valid=true;
        CHECK(!tick().startEligible && state.healthy==1);
        for (int i=0;i<3;++i) x[BranchP+i]=x[PcsP+i]=x[ConfirmedP+i]=previous[i];
        for (unsigned i=0;i<=d.voltage.recoverCycles;++i) {
            const auto r=tick();
            CHECK(!r.startEligible && !state.healthy && (r.box.reasons&WaitingForStart));
        }
        x[DeviceEnabled]=1;
        x[PcsU+2]=246;
        const auto r=tick();
        CHECK(r.status==SiteStatus::RULE_ONLY && verifySiteSteps(d,r.box,r.steps));
        CHECK(!state.waitingForStart && !state.voltageStop && !state.required && !state.healthy);
        CHECK(r.steps[2]>0);
        for (int i=0;i<3;++i) CHECK(std::abs(r.steps[i]/10.-previous[i])<=d.capacity.rampPhaseKw);
    }
    for (bool missing:{false,true}) {
        state={};
        o=normal();
        x[DeviceEnabled]=0;
        CHECK(!tick().startEligible && state.healthy==1);
        if (missing) {
            o.valid=false;
            for (int i=0;i<3;++i) CHECK(tick().box.reasons&MissingInput);
            o.valid=true;
        }
        x[DeviceEnabled]=1;
        x[BranchP]=x[PcsP]=x[ConfirmedP]=-.1;
        x[BranchP+1]=x[PcsP+1]=x[ConfirmedP+1]=.1;
        CHECK(tick().status==SiteStatus::RULE_ONLY && !state.waitingForStart && !state.required);
        x[DeviceEnabled]=0;
        CHECK(!tick().startEligible);
        x[DeviceEnabled]=1;
        x[WriteKnown]=0;
        CHECK(tick().status==SiteStatus::UNKNOWN_WRITE && state.waitingForStart);
        x[WriteKnown]=1;
        CHECK(tick().status==SiteStatus::UNKNOWN_WRITE);
    }
    state={};
    o=normal();
    x[DeviceEnabled]=0;
    CHECK(!tick().startEligible && state.healthy==1);
    x[DeviceEnabled]=1;
    x[PcsP]=1;
    CHECK((tick().box.reasons&ReadbackWarning) && state.waitingForStart && !state.hardwareLockout);
    x[PcsP]=0;
    x[GridS]=x[GridS+1]=d.hardTransformer;
    CHECK((tick().box.reasons&Protection) && state.waitingForStart && !state.hardwareLockout);
    x[GridS]=x[GridS+1]=0;
    o.authorized=false;
    CHECK(tick().status==SiteStatus::NO_AUTH && state.waitingForStart);
    o.authorized=true;
    x[DeviceProtection]=deviceProtection(false,3,false);
    CHECK((tick().box.reasons&HardwareLockout) && state.waitingForStart);
    x[DeviceProtection]=0;
    for (int i=0;i<10;++i) CHECK(tick().status==SiteStatus::STOP_REQUIRED && state.hardwareLockout);
    // 不允许拿触发拍或更早的采样替换成正常电压。
    for (int back:{0,1}) {
        state={};
        o=normal();
        o.sampleMs=100;
        x[DeviceEnabled]=0;
        x[PcsU]=255;
        CHECK(tick().box.reasons&VoltageHigh);
        x[PcsU]=230;
        o.sampleMs=100-back;
        CHECK((tick().box.reasons&SampleNotNew) && !state.healthy && state.lastSample==101);
        o.sampleMs=101;
        wait();
    }
    state={};
    o=normal();
    x[DeviceEnabled]=0;
    wait();
    x[PcsU+1]=250.1;
    CHECK(!tick().startEligible && !state.healthy);
    x[PcsU+1]=230;
    wait();
    o.valid=false;
    CHECK((tick().box.reasons&MissingInput) && !state.healthy);
    o.valid=true;
    wait();
    o.authorized=false;
    x[DeviceProtection]=1;
    CHECK(tick().status==SiteStatus::NO_AUTH && state.hardwareLockout);
    o.authorized=true;
    CHECK(!reset());
    x[DeviceProtection]=0;
    for (int i=0;i<10;++i) CHECK((tick().box.reasons&HardwareLockout) && !state.healthy);
    --o.sampleMs;
    CHECK(!reset());
    x[DeviceEnabled]=1;
    CHECK(!reset());
    x[DeviceEnabled]=0;
    x[PcsU]=251;
    CHECK(!reset());
    x[PcsU]=230;
    o.valid=false;
    CHECK(!reset());
    o.valid=true;
    o.authorized=false;
    CHECK(!reset());
    o.authorized=true;
    CHECK(reset() && !state.hardwareLockout && !state.healthy);
    wait();
    x[DeviceEnabled]=1;
    CHECK(tick().status==SiteStatus::RULE_ONLY);
    x[DeviceProtection]=1;
    CHECK(tick().box.reasons&HardwareLockout);
    x[DeviceProtection]=0;
    for (int i=0;i<10;++i) CHECK(tick().status==SiteStatus::STOP_REQUIRED && state.hardwareLockout);
    x[DeviceProtection]=1;
    x[WriteKnown]=0;
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE && state.hardwareLockout);
    x[WriteKnown]=1;
    x[DeviceProtection]=x[DeviceEnabled]=0;
    CHECK(!reset() && !state.frozen && (tick().box.reasons&HardwareLockout));
}

void continuous(SiteLimits d) {
    const auto directed=[&](SitePhases u,SitePhases previous,int phase,int sign) {
        auto o=normal();
        SiteSafetyState state{};
        for (int i=0;i<3;++i) {
            o.points[PcsU+i]=u[i];
            o.points[BranchP+i]=o.points[PcsP+i]=o.points[ConfirmedP+i]=previous[i];
            o.points[GridP+i]=phase==2 ? -10 : 1;
        }
        const auto before=allocations;
        const auto rule=evaluateSite(d,o,state);
        SiteSteps steps{};
        CHECK(projectSiteModel(d,rule,previous,steps));
        CHECK(allocations==before && verifySiteSteps(d,rule.box,steps));
        for (auto p:{rule.steps,steps}) for (int i=0;i<3;++i)
            if (phase!=i) CHECK(sign*p[phase]>sign*p[i]);
    };
    directed({{239.6,241.4,246.7}},{{4.1,3.4,2.4}},2,1);
    directed({{212,208.8,211.6}},{{-.3,.7,-.4}},1,-1);
    directed({{206.4,221.7,219.1}},{{0,.4,-.4}},0,-1);
    CHECK(deviceProtection(true,0,false) && deviceProtection(false,3,false) && deviceProtection(false,0,true));
    for (unsigned level:{1u,2u}) for (double u:{197.,256.}) {
        auto o=normal();
        SiteSafetyState state{};
        auto& x=o.points;
        x[PcsU]=u;
        x[DeviceProtection]=deviceProtection(false,level,false);
        x[ChargeA]=x[DischargeA]=level==1 ? 4 : 2;
        x[AvailableCharge]=x[AvailableDischarge]=1.5;
        const auto r=evaluateSite(d,o,state);
        CHECK(!state.hardwareLockout && r.status==SiteStatus::RULE_ONLY && verifySiteSteps(d,r.box,r.steps));
        CHECK(r.box.grossCharge==(level==1 ? 1.5 : .95) && r.box.grossDischarge==r.box.grossCharge);
        CHECK(u>250 ? r.steps[0]>0 : r.steps[0]<0);
    }
    auto o=normal();
    SiteSafetyState state{};
    o.points[PcsP]=.5;
    o.points[PcsQ]=1;
    CHECK(evaluateSite(d,o,state).box.reasons==ReadbackWarning && !state.hardwareLockout);
    ++o.sampleMs;
    d.branchReadbackToleranceKw=d.readbackToleranceKw=.5;
    d.heldQToleranceKvar=1;
    CHECK(evaluateSite(d,o,state).status==SiteStatus::RULE_ONLY);
}

void headroom(const std::string& bytes) {
    const auto config=[&](const std::string& fields) {
        return parseSiteLimits("{\"headroomRelease\":{"+fields+"},"+bytes.substr(bytes.find('{')+1));
    };
    CHECK(!std::strcmp(parseSiteLimits(bytes).modelContractSha,config("\"enabled\":false").modelContractSha));
    for (auto bad:{"\"enabled\":1","\"enabled\":true,\"maxDischargeKw\":31","\"enterSocPct\":65",
                   "\"endMinuteOfDay\":1020","\"uMaxHoldV\":239","\"rampPhaseKw\":0",
                   "\"enterSocPct\":80,\"enterSocPct\":81","\"unexpected\":0"}) {
        bool rejected=false;
        try { config(bad); } catch (const std::exception&) { rejected=true; }
        CHECK(rejected);
    }
    auto d=config("\"enabled\":true");
    CHECK(std::strcmp(parseSiteLimits(bytes).modelContractSha,d.modelContractSha));
    d.voltage.uHighEnter=240;
    d.voltage.uHighExit=236;
    auto o=normal();
    auto& x=o.points;
    SiteSafetyState state{};
    const auto tick=[&](int minute,double soc,double load,double voltage=230.) {
        o.utcMinute=(minute+1440-d.tariff.utcOffsetMin)%1440;
        o.slowSequence=o.slowMs=++o.sampleMs;
        x[BatterySoc]=x[BatterySoc+1]=soc;
        for (int i=0;i<3;++i) {
            x[GridP+i]=load/3+x[BranchP+i];
            x[PcsU+i]=voltage;
        }
        const auto before=allocations;
        const auto r=evaluateSite(d,o,state);
        if (r.status==SiteStatus::RULE_ONLY) {
            CHECK(verifySiteSteps(d,r.box,r.steps));
            SiteSteps projected{};
            CHECK(projectSiteModel(d,r,{{-22,-22,-22}},projected));
            CHECK(verifySiteSteps(d,r.box,projected));
            for (int i=0;i<3;++i) x[BranchP+i]=x[PcsP+i]=x[ConfirmedP+i]=r.steps[i]/10.;
        }
        CHECK(before==allocations);
        return r;
    };
    const auto net=[](const SiteResult& r) {
        CHECK(r.status==SiteStatus::RULE_ONLY);
        return r.steps[0]+r.steps[1]+r.steps[2];
    };
    CHECK(net(tick(1019,80,5))==0 && !state.headroomLatch);
    CHECK(net(tick(1020,75,5))==-6 && state.headroomLatch);
    CHECK(net(tick(1439,70,5))==-12);
    SiteSafetyState restored{};
    restored.headroomLatch=state.headroomLatch;
    restored.headroomRevision=state.headroomRevision;
    restored.headroomSinceMs=state.headroomSinceMs;
    state=restored;
    CHECK(net(tick(0,70,5,236))==-12 && state.headroomLatch);
    CHECK(net(tick(1,70,5,238.9))==-12);
    CHECK(net(tick(2,70,5,239))==-6);
    o.held=true;
    CHECK(net(tick(3,70,5))==-6);
    o.held=false;
    o.powerHeld=true;
    CHECK(net(tick(4,70,5))==-6);
    o.powerHeld=false;
    CHECK(net(tick(5,70,.5))==0);
    CHECK(net(tick(6,65,5))==0 && !state.headroomLatch);
    CHECK(net(tick(7,74,5))==0);
    for (int i=0;i<20;++i) CHECK(net(tick(8+i,80,1.55))==(i ? -10 : -6));
    o.held=true;
    CHECK(net(tick(28,80,1.55,241))==-4);
    o.held=false;
    // 回撤后分相档位不等，先留出 S2 调整量，下一拍补足目标。
    CHECK(net(tick(508,80,1.55))==-9);
    CHECK(net(tick(509,80,1.55))==-10);
    CHECK(net(tick(510,80,1.55))==0 && !state.headroomLatch);
    x[BranchU]=232;
    auto balance=tick(1020,80,5);
    CHECK(balance.steps[0]>balance.steps[2] && net(balance)<=0);
    auto alarm=tick(1021,80,5,245);
    CHECK(net(alarm)>0 && !alarm.box.request[4]);
    x[DeviceProtection]=HardProtection;
    CHECK(tick(1022,80,5).status==SiteStatus::STOP_REQUIRED);
}

void headroomFaults(SiteLimits d) {
    d.headroomRelease.enabled=true;
    d.readbackToleranceKw=d.branchReadbackToleranceKw=.05;
    SiteSafetyState state{};
    SiteObservation o{};
    auto& x=o.points;
    const auto seed=[&](double power) {
        state={};
        o=normal();
        o.utcMinute=540;
        for (int i=0;i<3;++i) x[BranchP+i]=x[ConfirmedP+i]=x[PcsP+i]=power;
    };
    const auto tick=[&](double load,bool repeat=false) {
        ++o.sampleMs;
        if (!repeat) o.slowSequence=o.slowMs=o.sampleMs;
        for (int i=0;i<3;++i) x[GridP+i]=x[BranchP+i]+load/3;
        const auto before=allocations;
        const auto r=evaluateSite(d,o,state);
        if (r.status==SiteStatus::RULE_ONLY) {
            CHECK(verifySiteSteps(d,r.box,r.steps));
            SiteSteps projected{};
            CHECK(projectSiteModel(d,r,{{22,22,22}},projected));
            CHECK(verifySiteSteps(d,r.box,projected));
            if (r.box.physicalOnly) CHECK(projected==r.steps);
            for (int i=0;i<3;++i) x[BranchP+i]=x[ConfirmedP+i]=x[PcsP+i]=r.steps[i]/10.;
        }
        CHECK(before==allocations);
        return r;
    };
    const auto expect=[](const SiteResult& r,SiteSteps steps) {
        CHECK(r.status==SiteStatus::RULE_ONLY && r.steps==steps);
        CHECK(!(r.box.reasons&(EmptyBox|NoIntegerAction|GridCorrection)));
    };
    for (double load:{.1,4.5}) {
        seed(-4);
        expect(tick(load),{{-20,-20,-20}});
        expect(tick(load),load<1 ? SiteSteps{} : SiteSteps{{-13,-13,-14}});
    }
    for (bool held:{false,true}) {
        seed(-4);
        tick(14);
        x[BranchP]= -4.05;
        o.held=held;
        const auto r=tick(.1);
        expect(r,{{-21,-20,-20}});
        CHECK(r.box.physicalOnly && r.box.netMin== -6.1 && r.box.netMax== -6.1);
    }
    seed(-8);
    state.low.fill(true);
    for (int step:{-60,-40,-20}) expect(tick(6.5),{{step,step,step}});
    seed(0);
    x[GridP]=24;
    x[PcsU]=237;
    const auto overload=evaluateSite(d,o,state);
    CHECK(overload.status==SiteStatus::RULE_ONLY && overload.steps[0]<=-10);
    CHECK(verifySiteSteps(d,overload.box,overload.steps));
    seed(0);
    x[DemandMean]=90;
    for (int net:{-60,-120,-180,-200}) {
        const auto r=tick(20);
        CHECK(r.status==SiteStatus::RULE_ONLY && r.steps[0]+r.steps[1]+r.steps[2]==net);
    }
    seed(0);
    d.enabled[5]=o.maintenance=true;
    d.s6.maintenanceKw= -12;
    expect(tick(6),{{-20,-20,-20}});
    seed(-3);
    expect(tick(-5),{{-10,-10,-10}});
    const auto pv=tick(-5);
    CHECK(pv.status==SiteStatus::RULE_ONLY && pv.steps[0]>0 && pv.box.request[3]>0);
    for (bool held:{false,true}) {
        seed(-4);
        tick(14);
        x[PcsU]=208;
        o.held=held;
        if (!held) x[PcsP]+=1;
        expect(tick(.1),{{-40,-40,-40}});
        seed(0);
        o.held=held;
        if (!held) x[PcsP]=1;
        tick(6);
        CHECK(!state.headroomLatch);
        o.held=false;
        expect(tick(6,true),{});
        expect(tick(6),{{-2,-2,-2}});
    }
    for (int fault=0;fault<9;++fault) {
        seed(0);
        if (fault==0) x[DeviceEnabled]=0;
        if (fault==1) x[DeviceEnabled]=2;
        if (fault==2) state.frozen=true;
        if (fault==3) x[PcsP]=1;
        if (fault==4) x[DeviceProtection]=HardProtection;
        if (fault==5) state.required=1;
        if (fault==6) state.waitingForStart=true;
        if (fault==7) x[GridTotal]=200;
        if (fault==8) x[WriteKnown]=0;
        tick(6);
        CHECK(!state.headroomLatch);
    }
    seed(0);
    tick(6);
    CHECK(state.headroomLatch);
    ++d.revision;
    --d.maxAgeMs;
    x[BatterySoc]=x[BatterySoc+1]=70;
    tick(6);
    CHECK(state.headroomLatch && state.headroomRevision==d.revision);
    x[DeviceProtection]=HardProtection;
    tick(6);
    CHECK(!state.headroomLatch && state.hardwareLockout);
    x[DeviceProtection]=x[DeviceEnabled]=0;
    for (int i=0;i<3;++i) x[BranchP+i]=x[PcsP+i]=x[ConfirmedP+i]=0;
    o.slowSequence=o.slowMs=++o.sampleMs;
    CHECK(resetHardwareLockout(d,o,state));
    for (unsigned i=1;i<=d.voltage.recoverCycles;++i) CHECK(tick(6).startEligible==(i==d.voltage.recoverCycles));
    x[DeviceEnabled]=1;
    expect(tick(6),{});
    CHECK(!state.headroomLatch);
}

void parity(SiteLimits d) {
    SiteSafetyState s{};
    SiteObservation o{};
    int reset=0,mask=0,mode=0;
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    std::cout<<std::setprecision(17);
    while (std::cin>>reset>>mask>>mode>>o.sampleMs>>o.slowMs>>o.slowSequence>>o.valid>>o.authorized>>o.gap
                   >>o.utcMinute>>o.held>>o.powerHeld>>d.s6.maintenanceKw) {
        o.maintenance=d.s6.maintenanceKw!=0;
        // 对拍专用扩展位，只在新增向量中传递人工事件和回传状态。
        const bool operatorCase=mask&256;
        o.operatorPause=mask&64;
        o.operatorResume=mask&128;
        if (reset==1 || reset==3) { s={}; s.frozen=reset==3; }
        d.s4.trueExport=mode;
        for (unsigned i=0;i<6;++i) d.enabled[i]=(mask>>i)&1;
        for (auto& value:o.points) CHECK(std::cin>>value);
        const auto before=allocations;
        if (reset==2) {
            const bool cleared=resetHardwareLockout(d,o,s);
            CHECK(before==allocations);
            std::cout<<cleared<<' '<<s.hardwareLockout<<' '<<s.healthy<<' '<<s.lastSample;
            if (operatorCase) std::cout<<' '<<s.operatorPausing<<' '<<s.operatorPaused<<' '<<s.operatorRecovering;
            std::cout<<'\n';
            continue;
        }
        const auto r=evaluateSite(d,o,s);
        if (r.status==SiteStatus::RULE_ONLY) CHECK(verifySiteSteps(d,r.box,r.steps));
        CHECK(before==allocations);
        std::cout<<int(r.status)<<' '<<s.lockCharge<<' '<<s.lockDischarge<<' '<<s.voltageStop;
        for (bool y:s.low) std::cout<<' '<<y;
        for (bool y:s.high) std::cout<<' '<<y;
        for (int n:r.steps) std::cout<<' '<<n;
        std::cout<<' '<<r.box.reasons<<' '<<r.startEligible<<' '<<s.hardwareLockout
                 <<' '<<s.waitingForStart<<' '<<s.healthy<<' '<<s.required<<' '<<s.lastSample
                 <<' '<<s.slowMs<<' '<<s.slowSequence<<' '<<s.frozen<<' '<<s.gap<<' '<<s.revision
                 <<' '<<s.lastVoltageMs<<' '<<s.readbackFailures<<' '<<s.writeConfirmations<<' '<<s.hasConfirmed<<' '<<r.box.physicalOnly
                 <<' '<<s.confirmed[0]<<' '<<s.confirmed[1]<<' '<<s.confirmed[2]
                 <<' '<<s.releaseLow<<' '<<s.releaseHigh<<' '<<s.recoverLow<<' '<<s.recoverHigh
                 <<' '<<r.box.charge<<' '<<r.box.discharge<<' '<<r.box.grossCharge<<' '<<r.box.grossDischarge
                 <<' '<<s.headroomLatch<<' '<<s.headroomSinceMs<<' '<<s.headroomRevision;
        for (double value:r.box.request) std::cout<<' '<<value;
        if (r.status==SiteStatus::RULE_ONLY) {
            const auto& b=r.box;
            for (const auto& phases:{b.lo,b.hi,b.shift,b.load,b.previous,b.gridQ,b.pcsQ})
                for (double value:phases) std::cout<<' '<<value;
            std::cout<<' '<<b.shiftLimit<<' '<<b.shiftStep<<' '<<b.netMin<<' '<<b.netMax<<' '<<b.target;
            for (double value:b.priorShift) std::cout<<' '<<value;
        }
        std::cout<<' '<<s.lastPowerMs<<' '<<s.lastPowerSequence;
        if (operatorCase) std::cout<<' '<<s.operatorPausing<<' '<<s.operatorPaused<<' '<<s.operatorRecovering;
        std::cout<<'\n';
    }
}
} // namespace
int main(int argc,char** argv) {
    CHECK(argc>=2);
    std::ifstream file(argv[1],std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(file)),std::istreambuf_iterator<char>());
    auto d=parseSiteLimits(bytes);
    if (argc==5) { stress(argv[2],bytes,argv[3]); return 0; }
    if (argc==4) {
        SiteLimitsStore store;
        std::string error;
        CHECK(store.reload(argv[2],d.machineCode,error));
        SiteLimitsStore::Read read(store);
        CHECK(read.get() && read.get()->revision==std::stoul(argv[3]));
        return 0;
    }
    if (argc==3 && std::string(argv[2])=="contract") { std::cout<<d.modelContractSha; return 0; }
    if (argc==3 && std::string(argv[2])=="parity") { parity(d); return 0; }
    if (argc==3) { stress(argv[2],bytes); return 0; }
    headroom(bytes);
    headroomFaults(d);
    recovery(d);
    operatorPause(d);
    operatorHandover(d);
    continuous(d);
    const auto optional=[&](const std::string& extra) { return parseSiteLimits("{"+extra+","+bytes.substr(bytes.find('{')+1)); };
    CHECK(optional("\"readbackToleranceKw\":0.5,\"heldQToleranceKvar\":1").readbackToleranceKw==.5);
    for (auto bad:{"\"readbackToleranceKw\":3.01","\"heldQToleranceKvar\":3.1","\"heldQToleranceKvar\":true"}) {
        bool rejected=false;
        try { optional(bad); } catch (const std::exception&) { rejected=true; }
        CHECK(rejected);
    }
    SiteSafetyState state{};
    auto o=normal();
    auto& x=o.points;
    EdgePolicyShield shield;
    const auto tick=[&]() {
        ++o.sampleMs;
        const auto before=allocations;
        const auto r=shield.applySite(d,o,state);
        CHECK(before==allocations);
        return r;
    };
    for (double code:{-1.,.25,3.,4.}) {
        x[DeviceProtection]=code;
        o.authorized=false;
        CHECK((tick().box.reasons&HardwareLockout) && state.hardwareLockout);
        o.authorized=true;
        x[DeviceProtection]=0;
        CHECK(tick().box.reasons&HardwareLockout);
        state={};
    }
    for (double code:{NAN,INFINITY,-INFINITY}) {
        x[DeviceProtection]=code;
        CHECK(tick().box.reasons==MissingInput && !state.hardwareLockout);
    }
    x[DeviceProtection]=0;
    x[WriteKnown]=0;
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE);
    x[WriteKnown]=1;
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE && state.writeConfirmations==1);
    o.sampleMs+=2*d.periodMs;
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE && state.writeConfirmations==1);
    CHECK((tick().box.reasons&WriteRecovered) && !state.frozen);
    state={};
    state.frozen=true;
    x[BatterySoc]=5;
    CHECK(tick().box.reasons==(SocSpread|WriteUncertain));
    x[BatterySoc]=80;
    x[BatteryV]=0;
    CHECK(tick().box.reasons==(MissingInput|WriteUncertain));
    x[BatteryV]=500;
    x[DeviceEnabled]=0;
    const double tolerance=d.readbackToleranceKw;
    d.readbackToleranceKw=3;
    x[BranchP+2]=x[PcsP+2]=-1;
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE);
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE);
    x[BranchP+2]=x[PcsP+2]=.05;
    CHECK((tick().box.reasons&WriteRecovered) && !state.frozen);
    d.readbackToleranceKw=tolerance;
    o=normal();
    state={};
    x[BatterySoc]=10;
    x[BatterySoc+1]=11;
    CHECK(tick().box.discharge==0);
    x[BatterySoc]=10.4;
    CHECK(tick().box.discharge==0);
    x[BatterySoc]=10.5;
    CHECK(tick().box.discharge==7.5);
    x[BatterySoc]=x[BatterySoc+1]=12;
    CHECK(tick().box.discharge==30);
    x[BatterySoc]=97;
    x[BatterySoc+1]=98;
    CHECK(tick().box.charge==0);
    x[BatterySoc+1]=97.6;
    CHECK(tick().box.charge==0);
    x[BatterySoc+1]=97.5;
    CHECK(tick().box.charge==15);
    x[BatterySoc+1]=97;
    CHECK(tick().box.charge==30);
    x[BatteryV]=600;
    x[ChargeA]=20;
    x[ChargeA+1]=30;
    CHECK(tick().box.charge==9.5);
    x[ChargeA]=x[ChargeA+1]=200;
    x[GridP]=10;
    x[GridQ]=13.7;
    d.capacity.rampPhaseKw=12;
    CHECK(std::abs(tick().box.hi[0]-8.4)<1e-10);
    x[GridP]=0;
    x[GridQ]=22.9;
    CHECK(tick().box.hi[0]==0);
    x[GridQ]=23;
    CHECK(tick().status==SiteStatus::STOP_REQUIRED);
    x[GridQ]=0;
    for (double u:{198.,255.}) {
        x[PcsU]=u;
        const auto action=tick();
        CHECK(action.status==SiteStatus::RULE_ONLY && !state.voltageStop);
        CHECK(u==198 ? action.steps[0]<0 : action.steps[0]>0);
        CHECK(verifySiteSteps(d,action.box,action.steps));
        x[PcsU]=230;
        CHECK(tick().status==SiteStatus::RULE_ONLY);
    }
    x[GridP]=x[GridP+1]=x[GridP+2]=-7.02;
    x[PcsU]=236.2;
    CHECK(tick().box.request[3]>0);
    d.s4.trueExport=false;
    CHECK(tick().box.request[3]==0);
    d.enabled={{false,true,false,false,false,false}};
    x[BranchU]=235;
    for (int i=0;i<10001;++i) {
        ++o.slowSequence;
        ++o.slowMs;
        auto result=tick();
        CHECK(result.status==SiteStatus::RULE_ONLY);
        CHECK(result.steps[0]>0 && result.steps[0]+result.steps[1]+result.steps[2]==0);
    }
    CHECK(tick().steps[0]==0);
    ++d.revision;
    CHECK(tick().status==SiteStatus::RULE_ONLY);
    x[WriteKnown]=0;
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE);
    x[WriteKnown]=1;
    CHECK(tick().status==SiteStatus::UNKNOWN_WRITE);
    CHECK(tick().box.reasons&WriteRecovered);
    CHECK(!state.frozen);
    x[DeviceProtection]=NAN;
    CHECK((tick().box.reasons&MissingInput) && !state.hardwareLockout);
    x[DeviceEnabled]=0;
    x[DeviceProtection]=RecoverableGridTrip;
    CHECK((tick().box.reasons&GridTrip) && state.voltageStop && !state.hardwareLockout);
    x[DeviceProtection]=0;
    for (unsigned i=1;i<=d.voltage.recoverCycles;++i) CHECK(tick().startEligible==(i==d.voltage.recoverCycles));
    x[DeviceEnabled]=2;
    const auto starting=tick();
    CHECK(starting.box.reasons==WaitingForStart && !starting.startEligible && starting.steps==SiteSteps{});
    x[DeviceEnabled]=1;
    x[BranchP]=1;
    for (unsigned i=1;i<=4;++i) {
        const auto r=tick();
        CHECK((r.box.reasons&ReadbackWarning) && !state.hardwareLockout && state.waitingForStart);
        CHECK(bool(r.box.reasons&Protection)==(i>=3));
    }
    x[BranchP]=0;
    CHECK(tick().status==SiteStatus::RULE_ONLY && !state.waitingForStart);
    d.capacity.rampPhaseKw=2;
    for (int sign:{-1,1}) {
        for (int i=0;i<3;++i) x[BranchP+i]=x[PcsP+i]=x[ConfirmedP+i]=sign*(i==0 ? 9 : 3);
        const auto r=tick();
        CHECK(r.status==SiteStatus::RULE_ONLY && verifySiteSteps(d,r.box,r.steps));
        CHECK(r.steps[0]+r.steps[1]+r.steps[2]==sign*90 && r.box.physicalOnly);
    }
    std::cout<<"allocations=0 limits="<<sizeof(d)<<" store="<<sizeof(SiteLimitsStore)
             <<" state="<<sizeof(state)<<" result="<<sizeof(SiteResult)<<'\n';
}
