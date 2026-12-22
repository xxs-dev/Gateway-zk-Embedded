#pragma once
#include "edge_gateway/edge_policy_site_limits.hpp"
#include <type_traits>

namespace edge_gateway {
using PhaseVector = std::array<double,3>;
using PhaseMatrix = std::array<PhaseVector,3>;
struct SensitivityReading {
    PhaseVector power, voltage, load, reactive;
};

// 每拍仅传入新鲜的独立实测。命令、回执分别只在发生时填序号，否则为零。
// undisturbed 要求无投切、调档、光伏突变、二次动作、保护、饱和、越权及跳拍。
// installation 随拓扑、符号、设备或测点变更而改变，零表示无法核实。
struct SensitivityTick {
    SensitivityReading measured;
    PhaseVector commandDelta, confirmedDelta;
    std::int64_t ms, sourceSequence, command, receipt;
    std::uint64_t installation;
    bool fresh, observable, undisturbed;
};

enum class SensitivityStatus { Fixed, Warming, Ready, Frozen, Cooling, Recalibrate };
struct SensitivityState {
    PhaseMatrix slope, covariance, excitation;
    PhaseVector errors[30], squared, commonGain, shiftGain[3];
    unsigned positive[3], negative[3], accepted, rejected, clipped, outliers;
    SensitivityReading before, previous;
    PhaseVector requested, lastAction, lastError;
    unsigned reversals[3];
    std::int64_t lastMs, sourceSequence, lastCommand, started, confirmed;
    std::int64_t lastAccepted, coolUntil;
    std::uint64_t installation;
    char sha[65];
    unsigned period, binding, revision;
    bool havePrevious, stablePair, havePost, ready, recalibrate;
};

// 控制侧只复制固定大小的数据，由调用方移交给单独的后台任务，禁止跨线程读写同一份状态。
struct SensitivitySnapshot {
    std::uint64_t installation;
    std::int64_t unixSeconds;
    PhaseMatrix slope, covariance;
    PhaseVector squared;
    unsigned version, binding, accepted;
    char site[65], sha[65];
    unsigned crc;
};
// 每站单生产者、单消费者。按 SensitivityMailbox box{{false},{},0} 初始化。
struct SensitivityMailbox {
    std::atomic<bool> pending;
    SensitivitySnapshot snapshot;
    std::int64_t capturedMs;
};
static_assert(std::is_pod<SensitivityState>::value && std::is_pod<SensitivityTick>::value &&
              std::is_pod<SensitivitySnapshot>::value, "辨识器只允许固定大小的数据");
static_assert(ATOMIC_BOOL_LOCK_FREE==2,"控制侧交接不能加锁");
static_assert(sizeof(SensitivityState)+sizeof(SensitivityMailbox)+sizeof(SensitivityTick)<=3072,
              "辨识、输入和后台交接合计超出预算");

// 每拍在规则计算之后调用，返回值表示是否消费了一个合格事件。
bool observeSensitivity(const SiteLimits&, SensitivityState&, const SensitivityTick&) noexcept;
SensitivityStatus sensitivityStatus(const SiteLimits&, const SensitivityState&,
                                    std::int64_t now) noexcept;
bool captureSensitivity(const SiteLimits&, const SensitivityState&, std::int64_t now,
                        SensitivitySnapshot&) noexcept;
bool publishSensitivity(const SiteLimits&, const SensitivityState&, std::int64_t now,
                        SensitivityMailbox&) noexcept;

// 仅后台调用。目录由站点独占，时钟不可信时传零，恢复只用于冷启动。
bool saveSensitivity(int directory, const SiteLimits&, const SensitivitySnapshot&,
                     std::int64_t unixSeconds) noexcept;
bool flushSensitivity(int directory, const SiteLimits&, SensitivityMailbox&, std::int64_t now,
                      std::int64_t unixSeconds) noexcept;
bool restoreSensitivity(int directory, const SiteLimits&, std::uint64_t installation,
                        std::int64_t unixSeconds, SensitivityState&) noexcept;
} // namespace edge_gateway
