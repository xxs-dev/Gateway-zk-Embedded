#pragma once
#include "edge_gateway/edge_policy_v2.hpp"
#include <atomic>
#include <memory>
#include <cstddef>

namespace edge_gateway {
// 只传数字。功率、电压、电量百分比均保留两位小数，INT32_MIN 表示无效。
struct PolicyTelemetry {
    std::uint64_t station, boot, sequence, elapsedMs, response;
    std::uint32_t schema, baseline, candidate, config, quality, events;
    std::int32_t period, gridP[3], gridQ[3], voltage[3], auxiliary, soc[2], limits[2];
    std::int32_t proposal[3], rule[3], applied[3], measured[3], clip;
    std::uint32_t alarms, reserved;
};
static_assert(sizeof(PolicyTelemetry)==184 && offsetof(PolicyTelemetry,schema)==40 &&
    offsetof(PolicyTelemetry,period)==64 && offsetof(PolicyTelemetry,gridP)==68 &&
    offsetof(PolicyTelemetry,soc)==108 && offsetof(PolicyTelemetry,proposal)==124 &&
    offsetof(PolicyTelemetry,alarms)==176, "遥测字段顺序和长度不可漂移");

class TelemetryRing {
    PolicyTelemetry entries_[256]{};
    std::atomic<unsigned> head_{0}, tail_{0};
    std::atomic<std::uint64_t> lost_{0};
public:
    bool push(const PolicyTelemetry&) noexcept;
    bool pop(PolicyTelemetry&) noexcept;
    std::uint64_t lost() const noexcept { return lost_.load(); }
};
static_assert(sizeof(TelemetryRing)<=65536 && ATOMIC_INT_LOCK_FREE==2 && ATOMIC_LLONG_LOCK_FREE==2,
              "控制线程只使用无锁计数和定长环");
PolicyTelemetry encodeTelemetry(const SiteLimits&,const SiteObservation&,const SiteResult&,
    const PolicyV2Result&,std::uint64_t sequence,std::uint64_t elapsedMs) noexcept;

// 每个批次独立封口。段号、轮换代号和启动代由边端产生，云端用四元组去重。
struct UploadKey {
    std::uint64_t station, boot, segment;
    std::string digest;
};
using UploadBatch = bool (*)(const UploadKey&,const void*,std::size_t,void*);
struct TelemetryStats {
    std::uint64_t retained=0, discarded=0, gaps=0, isolated=0, bytesToday=0, sent=0, retries=0;
    std::uint64_t delayMaxMs=0;
};
class TelemetrySpool {
    struct Storage;
    std::unique_ptr<Storage> data_;
public:
    TelemetrySpool();
    ~TelemetrySpool();
    static bool eligible(std::uint64_t available,std::uint64_t capacity,bool distinct,
                         std::uint64_t reserve) noexcept;
    bool open(const std::string& directory,std::uint64_t reserve=32u<<20);
    void consume(PolicyTelemetry record,std::uint32_t utcDay,std::uint64_t nowMs);
    bool upload(std::uint64_t nowMs,UploadBatch authorized,void* context,unsigned bytesPerSecond=32768);
    const TelemetryStats& stats() const noexcept;
};
} // namespace edge_gateway
