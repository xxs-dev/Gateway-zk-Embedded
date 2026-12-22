#include "edge_gateway/edge_policy_telemetry.hpp"
#include "edge_policy_alloc_test.hpp"
#include <fstream>
#include <cmath>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
using namespace edge_gateway;

// 只改变当前测试进程读到的剩余容量，避免在宿主或编译机实际填满分区。
static bool full=false;
extern "C" int __real_fstatvfs(int,struct statvfs*);
extern "C" int __wrap_fstatvfs(int fd,struct statvfs* info) {
    const int result=__real_fstatvfs(fd,info);
    if (!result && full) info->f_bavail=0;
    return result;
}

struct Network {
    bool online=false;
    std::string digest;
    static bool send(const UploadKey& key,const void*,std::size_t n,void* context) {
        auto& net=*static_cast<Network*>(context);
        CHECK(n>=65536 && n<=262144 && key.digest.size()==64 && key.station && key.boot && key.segment);
        if (!net.digest.empty()) CHECK(net.digest==key.digest);
        net.digest=key.digest;
        return net.online;
    }
};
int main() {
    TelemetryRing ring;
    SiteObservation observation{};
    observation.valid=observation.authorized=true;
    observation.points[GridP]=NAN;
    observation.points[GridQ]=1e12;
    const auto start=allocations;
    auto r=encodeTelemetry({},observation,{},{},0,0);
    CHECK(!r.quality && r.gridP[0]==INT32_MIN && r.gridQ[0]==INT32_MIN);
    for (unsigned i=0;i<256;++i) { r.sequence=i; CHECK(ring.push(r)); }
    for (unsigned i=0;i<10000;++i) CHECK(!ring.push(r));
    CHECK(ring.lost()==10000);
    for (unsigned i=0;i<256;++i) CHECK(ring.pop(r) && r.sequence==i);
    CHECK(!ring.pop(r) && allocations==start);
    CHECK(!TelemetrySpool::eligible(511u<<20,1024u<<20,true,0));
    CHECK(!TelemetrySpool::eligible(512u<<20,6ULL<<30,true,0));
    CHECK(!TelemetrySpool::eligible(512u<<20,1024u<<20,true,520u<<20));
    CHECK(!TelemetrySpool::eligible(1u<<30,2u<<30,false,0));
    TelemetrySpool ram;
    CHECK(!ram.open("/") && !ram.open("/no-such-telemetry"));
    for (unsigned sec=0;sec<=130;sec+=2) {
        r.elapsedMs=sec*1000;
        r.events=sec==40 || sec==60;
        ram.consume(r,1,r.elapsedMs);
    }
    CHECK(ram.stats().retained==42);
    char name[]="/dev/shm/gw-telemetry-XXXXXX";
    CHECK(mkdtemp(name));
    const std::string path=name;
    Network net;
    r.events=1;
    {
        TelemetrySpool pressure;
        CHECK(pressure.open(path));
        full=true;
        for (unsigned i=0;i<3*43200;++i) {
            r.elapsedMs=i*2000ULL;
            pressure.consume(r,1+i/43200,r.elapsedMs);
        }
        CHECK(pressure.stats().bytesToday==0 && pressure.stats().discarded>120000);
        full=false;
    }
    for (unsigned day=1;day<=5;++day) {
        TelemetrySpool spool;
        CHECK(spool.open(path));
        for (unsigned i=0;i<43200;++i) {
            r.elapsedMs=i*2000;
            spool.consume(r,day,r.elapsedMs);
            if (day>=2) {
                net.online=false;
                net.digest.clear();
                CHECK(!spool.upload(r.elapsedMs,Network::send,&net));
            }
            ram.consume(r,day,r.elapsedMs);
        }
        CHECK(spool.stats().bytesToday==60*(65536+4096) && spool.stats().discarded>0);
        CHECK(ram.stats().bytesToday==0);
        if (day==1) {
            CHECK(!spool.upload(0,Network::send,&net));
            CHECK(!spool.upload(1000,Network::send,&net) && spool.stats().retries==1);
            net.online=true;
            CHECK(spool.upload(2000,Network::send,&net));
        }
        if (day>=2) CHECK(spool.stats().retries>10 && spool.stats().retries<100);
        if (day==5) CHECK(spool.stats().gaps==44);
        std::cout<<"day="<<day<<" bytes="<<spool.stats().bytesToday<<" gaps="<<spool.stats().gaps<<" retries="<<spool.stats().retries<<'\n';
    }
    std::fstream file(path+"/segment-0",std::ios::in|std::ios::out|std::ios::binary);
    file.seekp(100);
    file.put(73);
    file.close();
    {
        TelemetrySpool reboot;
        CHECK(reboot.open(path) && reboot.stats().isolated==1);
        for (int i=0;i<1000;++i) reboot.consume(r,5,r.elapsedMs);
        CHECK(reboot.stats().bytesToday==60*(65536+4096) && reboot.stats().discarded>0);
    }
    for (int i=0;i<8;++i) CHECK(!unlink((path+"/segment-"+std::to_string(i)).c_str()));
    CHECK(!unlink((path+"/budget").c_str()) && !rmdir(name));
    std::cout<<"record="<<sizeof(r)<<" ring="<<sizeof(ring)<<" allocations=0 ramBytes=0\n";
}
