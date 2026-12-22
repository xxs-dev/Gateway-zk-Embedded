#include "edge_gateway/edge_policy_telemetry.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <random>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

namespace edge_gateway {
bool TelemetryRing::push(const PolicyTelemetry& value) noexcept {
    const auto head=head_.load(std::memory_order_relaxed);
    if (head-tail_.load(std::memory_order_acquire)==256) {
        lost_.fetch_add(1,std::memory_order_relaxed);
        return false;
    }
    entries_[head%256]=value;
    head_.store(head+1,std::memory_order_release);
    return true;
}
bool TelemetryRing::pop(PolicyTelemetry& value) noexcept {
    const auto tail=tail_.load(std::memory_order_relaxed);
    if (tail==head_.load(std::memory_order_acquire)) return false;
    value=entries_[tail%256];
    tail_.store(tail+1,std::memory_order_release);
    return true;
}
PolicyTelemetry encodeTelemetry(const SiteLimits& d,const SiteObservation& sample,const SiteResult& rule,
        const PolicyV2Result& model,std::uint64_t sequence,std::uint64_t elapsed) noexcept {
    PolicyTelemetry r{};
    r.sequence=sequence;
    r.elapsedMs=elapsed;
    r.response=sequence ? sequence-1 : 0;
    r.schema=kPolicySchemaV2;
    r.baseline=model.version;
    // 只发送配置摘要索引，原始地址和设备身份均不进入记录。
    for (unsigned i=0;i<8 && d.sha[i];++i) {
        const char c=d.sha[i];
        r.config=r.config*16+(c>='a' ? c-'a'+10 : c-'0');
    }
    r.period=sample.utcMinute;
    r.quality=sample.valid && sample.authorized && !sample.gap;
    const auto scale=[&](double x) {
        if (!std::isfinite(x) || std::abs(x)>21474836.47) {
            r.quality=0;
            return INT32_MIN;
        }
        return static_cast<std::int32_t>(std::round(x*100));
    };
    const auto& x=sample.points;
    for (unsigned i=0;i<3;++i) {
        r.gridP[i]=scale(x[GridP+i]);
        r.gridQ[i]=scale(x[GridQ+i]);
        r.voltage[i]=scale(x[BranchU+i]);
        r.proposal[i]=scale(model.steps[i]/10.);
        r.rule[i]=scale(rule.steps[i]/10.);
        r.applied[i]=scale(x[ConfirmedP+i]);
        r.measured[i]=scale(x[PcsP+i]);
    }
    r.auxiliary=scale(x[Auxiliary]);
    r.soc[0]=scale(x[BatterySoc]);
    r.soc[1]=scale(x[BatterySoc+1]);
    r.limits[0]=scale(rule.box.charge);
    r.limits[1]=scale(rule.box.discharge);
    r.clip=scale(model.clipKw);
    r.alarms=rule.box.reasons;
    r.events=r.alarms || !r.quality || model.clipKw>0 ||
             (model.generation && model.reason!=PolicyFallbackReason::None);
    return r;
}

namespace {
constexpr unsigned batch=65536, slots=8*32, page=4096, cap=4u<<20;
constexpr unsigned count=(batch-64)/sizeof(PolicyTelemetry);
struct Block {
    std::uint64_t serial, station, boot, segment;
    std::uint32_t day, crc;
    std::uint32_t previousCrc;
    char reserved[20];
    PolicyTelemetry records[count];
    char padding[batch-64-count*sizeof(PolicyTelemetry)];
};
struct Ledger {
    std::uint64_t serial;
    std::uint32_t day, spent, crc;
    char reserved[page-20];
};
static_assert(sizeof(Block)==batch && sizeof(Ledger)==page,"固定磁盘布局");
template<class T> unsigned checksum(T& value) {
    const auto saved=value.crc;
    value.crc=0;
    unsigned crc=~0u;
    const auto* bytes=reinterpret_cast<unsigned char*>(&value);
    for (unsigned i=0;i<sizeof(T);++i) {
        crc^=bytes[i];
        for (unsigned bit=0;bit<8;++bit) crc=(crc>>1)^((crc&1)?0xedb88320u:0);
    }
    value.crc=saved;
    return ~crc;
}
std::uint64_t alias() {
    std::random_device random;
    return (std::uint64_t(random())<<32) | random() | 1;
}
}

struct TelemetrySpool::Storage {
    TelemetryStats stats;
    std::deque<PolicyTelemetry> pending;
    std::uint64_t boot=alias(), station=alias(), reserve=0, nextSample=UINT64_MAX, until=0, next=0, retry=1000;
    std::uint64_t serial[slots]{};
    std::uint32_t crc[slots]{};
    bool isolated[8]{};
    void isolate(unsigned i) {
        const auto segment=i/32;
        if (!isolated[segment]) ++stats.isolated;
        isolated[segment]=true;
        for (unsigned j=0;j<32;++j) serial[segment*32+j]=0;
    }
    unsigned day=0, used=0;
    Block block{};
    Ledger ledger{};
#ifndef _WIN32
    int directory=-1, book=-1, files[8]{-1,-1,-1,-1,-1,-1,-1,-1};
    ~Storage() {
        for (int fd:files) if (fd>=0) close(fd);
        if (book>=0) close(book);
        if (directory>=0) close(directory);
    }
    bool safe(std::uint64_t extra) const {
        struct stat root{}, data{};
        struct statvfs space{};
        return directory>=0 && !stat("/",&root) && !fstat(directory,&data) && !fstatvfs(directory,&space) &&
            eligible(space.f_bavail*space.f_frsize,space.f_blocks*space.f_frsize,
                     root.st_dev!=data.st_dev,reserve+extra);
    }
    int file(const std::string& name,off_t length) {
        const int fd=openat(directory,name.c_str(),O_NOFOLLOW|O_CLOEXEC|O_RDWR|O_CREAT,0600);
        if (fd<0) return -1;
        struct stat s{}, base{};
        if (fstat(fd,&s) || fstat(directory,&base) || s.st_dev!=base.st_dev || !S_ISREG(s.st_mode) ||
            s.st_nlink!=1 || s.st_uid!=geteuid() || (s.st_mode&0077) || (s.st_size && s.st_size!=length) ||
            posix_fallocate(fd,0,length)) {
            close(fd);
            return -1;
        }
        return fd;
    }
    bool read(unsigned i,Block& b) {
        if (pread(files[i/32],&b,batch,(i%32)*batch)!=batch) return false;
        if (!b.serial || b.serial>ledger.serial || (b.serial-1)%slots!=i ||
            b.segment!=(b.serial-1)/32+1 || checksum(b)!=b.crc) return false;
        // 每批的校验包含前一批的校验值，末批同时封住整个 2 MiB 段。
        if (!(i%32)) return !b.previousCrc;
        return serial[i-1]!=b.serial-1 || b.previousCrc==crc[i-1];
    }
    bool flush() {
        // 先同步额度，再写数据。掉电至多损失一个批次，不能多用一次额度。
        if (book<0 || !safe(batch+page) || day<ledger.day) return false;
        const auto spent=day==ledger.day ? ledger.spent : 0;
        if (spent>cap-batch-page) return false;
        ledger.day=day;
        ledger.spent=spent+batch+page;
        ++ledger.serial;
        ledger.crc=checksum(ledger);
        stats.bytesToday=ledger.spent;
        if (pwrite(book,&ledger,page,0)!=page || fdatasync(book)) {
            close(book);
            book=-1;
            return false;
        }
        const unsigned i=(ledger.serial-1)%slots;
        if (!(i%32)) isolated[i/32]=false;
        if (isolated[i/32]) return false;
        if (serial[i]) ++stats.gaps;
        serial[i]=0;
        block.serial=ledger.serial;
        block.segment=(ledger.serial-1)/32+1;
        block.day=day;
        block.station=station;
        block.boot=boot;
        block.previousCrc=i%32 ? crc[i-1] : 0;
        block.crc=checksum(block);
        const auto fd=files[i/32];
        if (pwrite(fd,&block,batch,(i%32)*batch)!=batch || fdatasync(fd)) {
            isolate(i);
            return false;
        }
        serial[i]=ledger.serial;
        crc[i]=block.crc;
        return true;
    }
#else
    bool flush() { return false; }
#endif
};

TelemetrySpool::TelemetrySpool():data_(new Storage) {}
TelemetrySpool::~TelemetrySpool()=default;
const TelemetryStats& TelemetrySpool::stats() const noexcept { return data_->stats; }
bool TelemetrySpool::eligible(std::uint64_t available,std::uint64_t capacity,bool distinct,
                              std::uint64_t reserve) noexcept {
    return distinct && available>=std::max<std::uint64_t>(512u<<20,capacity/10) &&
           available>=reserve && available-reserve>=(16u<<20);
}
bool TelemetrySpool::open(const std::string& path,std::uint64_t reserve) {
#ifndef _WIN32
    std::unique_ptr<Storage> s(new Storage);
    s->reserve=reserve;
    s->directory=::open(path.c_str(),O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC|O_RDONLY);
    struct stat prior{};
    if (fstatat(s->directory,"budget",&prior,AT_SYMLINK_NOFOLLOW) &&
        !fstatat(s->directory,"segment-0",&prior,AT_SYMLINK_NOFOLLOW)) return false;
    if (!s->safe((16u<<20)+page) || flock(s->directory,LOCK_EX|LOCK_NB)) return false;
    s->book=s->file("budget",page);
    auto& log=s->ledger;
    if (s->book<0 || pread(s->book,&log,page,0)!=page || log.spent>cap ||
        (log.serial ? checksum(log)!=log.crc : (log.spent || log.day || log.crc))) return false;
    for (unsigned i=0;i<8;++i) {
        s->files[i]=s->file("segment-"+std::to_string(i),2u<<20);
        if (s->files[i]<0) return false;
    }
    if (fsync(s->directory)) return false;
    for (unsigned i=0;i<slots;++i) {
        if (s->isolated[i/32]) continue;
        if (s->read(i,s->block)) {
            s->serial[i]=s->block.serial;
            s->crc[i]=s->block.crc;
        } else if (s->block.serial || log.serial>i) {
            if (!log.serial) return false;
            s->isolate(i);
        }
    }
    s->block={};
    s->stats.bytesToday=log.spent;
    data_.swap(s);
    return true;
#else
    (void)path; (void)reserve;
    return false;
#endif
}

void TelemetrySpool::consume(PolicyTelemetry r,std::uint32_t day,std::uint64_t now) {
    auto& s=*data_;
    if (!day || day<s.day || day<s.ledger.day) { ++s.stats.discarded; return; }
    if (s.day!=day) {
        s.stats.discarded+=s.used;
        s.used=0;
        s.day=day;
        s.station=alias();
        s.stats.bytesToday=day==s.ledger.day ? s.ledger.spent : 0;
    }
    if (now>=r.elapsedMs) s.stats.delayMaxMs=std::max(s.stats.delayMaxMs,now-r.elapsedMs);
    // 保留尚可能属于事件前窗的记录，待窗口确定后只输出一次。
    const auto retain=[&](PolicyTelemetry row) {
        row.boot=s.boot;
        row.station=s.station;
        s.block.records[s.used++]=row;
        ++s.stats.retained;
        if (s.used==count) {
            if (!s.flush()) s.stats.discarded+=count;
            s.used=0;
        }
    };
    while (!s.pending.empty() && s.pending.front().elapsedMs+30000<r.elapsedMs) {
        const auto row=s.pending.front();
        if (row.elapsedMs/10000!=s.nextSample) {
            retain(row);
            s.nextSample=row.elapsedMs/10000;
        }
        s.pending.pop_front();
    }
    if (r.events) {
        for (auto row:s.pending) retain(row);
        s.pending.clear();
        s.until=r.elapsedMs+30000;
    }
    if (r.elapsedMs<=s.until) {
        retain(r);
        s.nextSample=r.elapsedMs/10000;
    } else {
        if (s.pending.size()>=256) { s.pending.pop_front(); ++s.stats.discarded; }
        s.pending.push_back(r);
    }
}

bool TelemetrySpool::upload(std::uint64_t now,UploadBatch authorized,void* context,unsigned rate) {
#ifndef _WIN32
    auto& s=*data_;
    if (!authorized || !rate || now<s.next) return false;
    Block b{};
    unsigned i=slots;
    for (unsigned j=0;j<slots;++j)
        if (s.serial[j] && (i==slots || s.serial[j]<s.serial[i])) i=j;
    if (i==slots) return false;
    if (!s.read(i,b) || b.serial!=s.serial[i]) {
        s.isolate(i);
        return false;
    }
    const UploadKey key{b.station,b.boot,b.segment,
        ota_query_detail::sha256Hex(std::string(reinterpret_cast<const char*>(&b),batch))};
    rate=std::min(32768u,rate);
    s.next=now+(1000ULL*batch+rate-1)/rate;
    if (!authorized(key,&b,batch,context)) {
        ++s.stats.retries;
        s.next=std::max(s.next,now+s.retry);
        s.retry=std::min<std::uint64_t>(s.retry*2,3600000);
        return false;
    }
    s.serial[i]=0;
    ++s.stats.sent;
    s.retry=1000;
    return true;
#else
    (void)now; (void)authorized; (void)context; (void)rate;
    return false;
#endif
}
} // namespace edge_gateway
