#pragma once
#include "edge_gateway/edge_policy_site_limits.hpp"
#include <type_traits>

namespace edge_gateway {
using SitePhases = std::array<double,3>;
using SiteSteps = std::array<int,3>;
enum class SiteStatus { MODEL_OK, RULE_ONLY, STOP_REQUIRED, NO_AUTH, UNKNOWN_WRITE, PAUSED };
enum SiteReason : unsigned {
    MissingInput=1, Protection=2, SocSpread=4, VoltageStop=8, EmptyBox=16,
    NoIntegerAction=32, GridCorrection=64, MissingClock=128, PolicyConflict=256, ChangingLimits=512,
    VoltageHigh=1024, VoltageLow=2048, HardwareLockout=4096, WaitingForStart=8192,
    StartEligible=16384, MissingAuthority=32768, WriteUncertain=65536, SampleNotNew=131072,
    ReadbackWarning=262144, WriteRecovered=524288, GridTrip=1048576, SlowHeld=2097152,
    OperatorPausing=4194304, OperatorPaused=8388608, OperatorRecovering=16777216
};

// 三相字段从该位置起连续排列，顺序为逻辑 A、B、C。两路字段按电池编号排列。
enum SitePoint : unsigned {
    GridP=0, GridQ=3, GridS=6, BranchP=9, BranchQ=12, BranchU=15,
    PcsP=18, PcsQ=21, PcsU=24, PcsS=27, ConfirmedP=30, HeldQ=33,
    GridTotal=36, PcsTotal, Auxiliary, BatterySoc, BatteryV=41, ChargeA=43, DischargeA=45,
    AvailableCharge=47, AvailableDischarge, DemandMean, DemandSlope, DeviceEnabled,
    DeviceProtection, WriteKnown, SitePointCount
};
// 采集适配层仅将严重故障、三级告警和急停映射为保护。低级告警只影响允许量。
inline bool deviceProtection(bool pcsFault,unsigned bmsLevel,bool emergencyStop) noexcept {
    return pcsFault || bmsLevel>=3 || emergencyStop;
}
// 纯电网跳停仅在设备已确认原因、且没有任何硬故障时编码为 2。
enum SiteProtection { HardProtection=1, RecoverableGridTrip=2 };
struct SiteObservation {
    std::array<double,SitePointCount> points;
    std::int64_t sampleMs, slowMs, slowSequence;
    int utcMinute;
    bool valid, authorized, maintenance, gap, held, powerHeld;
    // 两个独立事件。没有新指令时都为假，不得把缺测当作恢复。
    bool operatorPause, operatorResume;
};
struct SiteSafetyState {
    std::uint32_t revision;
    bool lockCharge, lockDischarge, voltageStop, frozen, gap;
    bool hardwareLockout, waitingForStart, headroomLatch;
    bool operatorPausing, operatorPaused, operatorRecovering;
    std::int64_t headroomSinceMs, lastPowerMs, lastPowerSequence;
    std::uint32_t headroomRevision;
    std::array<bool,3> low, high;
    unsigned healthy, required, readbackFailures, writeConfirmations;
    SitePhases confirmed;
    bool hasConfirmed;
    char modelContractSha[65];
    double releaseLow, releaseHigh, recoverLow, recoverHigh;
    std::int64_t lastSample, lastVoltageMs, slowMs, slowSequence;
};
struct SiteEnvelope {
    SitePhases previous, load, gridQ, pcsQ, lo, hi, shift, priorShift;
    double charge, discharge, grossCharge, grossDischarge, netMin, netMax;
    double shiftLimit, shiftStep, target;
    std::array<double,6> request;
    unsigned reasons;
    bool physicalOnly;
};
struct SiteResult {
    SiteStatus status;
    SiteSteps steps;
    SiteEnvelope box;
    // 仅供上层判断能否尝试启动。停机时不产生功率指令。
    bool startEligible;
};
static_assert(std::is_pod<SiteObservation>::value && std::is_pod<SiteResult>::value &&
              std::is_pod<SiteSafetyState>::value, "站级热路径仅允许固定数据");
SiteResult evaluateSite(const SiteLimits&, const SiteObservation&, SiteSafetyState&) noexcept;
// 仅由人工确认入口调用，消耗一个新样本。成功后从下一拍重新守候。
bool resetHardwareLockout(const SiteLimits&, const SiteObservation&, SiteSafetyState&) noexcept;
bool projectSiteModel(const SiteLimits&,const SiteResult&,const SitePhases&,SiteSteps&) noexcept;
struct SensitivityState;
// 仅供旁算对照。生产图继续调用固定增益入口，实机时延和写回执链验收前不切换。
SiteResult evaluateSiteShadow(const SiteLimits&, const SiteObservation&, SiteSafetyState&,
                              const SensitivityState&) noexcept;
bool verifySiteSteps(const SiteLimits&, const SiteEnvelope&, const SiteSteps&) noexcept;
} // namespace edge_gateway
