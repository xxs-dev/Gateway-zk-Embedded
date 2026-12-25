#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <string>

namespace edge_gateway {
struct SiteLimits {
    std::uint32_t format;
    char siteId[65];
    char machineCode[65];
    std::uint32_t revision;
    std::uint32_t bindingVersion;
    std::uint32_t periodMs;
    std::uint32_t maxAgeMs;
    std::uint32_t maxSkewMs;
    std::uint32_t fastMaxAgeMs, bmsMaxAgeMs, slowMeterMaxAgeMs, groupMaxSkewMs, slowHoldTicks;
    std::uint32_t readbackDebounceCycles;
    double branchReadbackToleranceKw, readbackRampAllowance;
    double readbackToleranceKw;
    double heldQToleranceKvar;
    struct {
        double transformerKva;
        double gridKva;
        double gridPhaseKva;
        double gridUseKva;
        double pcsKva;
        double pcsPhaseKva;
        double pcsUseKva;
        double ratedKw;
        double energyKwh;
        double importKw;
        double exportKw;
        double chargeKw;
        double dischargeKw;
        double dcFactor;
        double rampPhaseKw;
        double qMarginKvar;
    } capacity;
    struct {
        double socMin;
        double socLowRelease;
        double socDischargeRampEnd;
        double socChargeRampStart;
        double socHighRelease;
        double socMax;
        double maxSpread;
    } soc;
    struct {
        double uHardMin;
        double uDerateLow;
        double uDeepLow;
        double uLowTrigger;
        double uLowExit;
        double uChargeMin;
        double uChargeAux;
        double uChargeSpread;
        double spreadV;
        double auxKw;
        double uHighExit;
        double uHighEnter;
        double uBoost;
        double uDerateHigh;
        double uHardMax;
        std::uint32_t recoverCycles;
    } voltage;
    struct {
        std::array<double, 3> gain;
        double startKw;
        double stepKw;
        double boostStepKw;
        double limitKw;
    } s1;
    struct {
        std::array<double, 3> gain;
        double gainAlert;
        double gainDeep;
        double deadV;
        double retain;
        std::array<double, 2> stepKw;
        std::array<double, 2> limitKw;
    } s2;
    struct {
        double demandKw;
        std::uint32_t windowMin;
    } s3;
    struct {
        bool trueExport;
        double marginKw;
        std::array<double, 3> gain;
        double stepKw;
        double limitKw;
    } s4;
    struct {
        bool tou;
        double reserveSoc;
        double reserveKw;
        std::array<double, 4> planKw;
    } s5;
    struct {
        bool enabled;
        int startMinuteOfDay, endMinuteOfDay;
        double enterSocPct, exitSocPct, exportGuardKw, reverseRetreatKw;
        double maxDischargeKw, rampPhaseKw, uMaxHoldV, uMaxRetreatV;
    } headroomRelease;
    struct {
        double maintenanceKw;
    } s6;
    std::array<bool, 6> enabled;
    std::array<double, 6> weight;
    struct {
        int utcOffsetMin;
        std::array<double, 4> price;
        unsigned count;
        std::array<std::array<int, 3>, 96> segments;
    } tariff;
    struct {
        double lambda;
        double minDeltaKw;
        std::uint32_t settleMs;
        double minSlope;
        double nominalSlope;
        double maxSlope;
        double crossMax;
        bool enabled;
    } adaptive;
    char sha[65], modelContractSha[65];
    double hardTransformer, hardPcs, hardPcsPhase;
};

// 只有离线仿真可省略铭牌。加载线程从独立只读目录读取核定值。
SiteLimits parseSiteLimits(const std::string& raw, const SiteLimits* approved = nullptr);
SiteLimits checkSiteLimits(const std::string& path, const std::string& approvedPath,
                           const std::string& machine);

class SiteLimitsStore {
public:
    class Read {
    public:
        explicit Read(SiteLimitsStore& store) noexcept;
        ~Read() noexcept;
        Read(const Read&) = delete;
        Read& operator=(const Read&) = delete;
        const SiteLimits* get() const noexcept;
    private:
        SiteLimitsStore& store_;
        int slot_;
    };
    // 单一加载线程调用，读者仍占用旧槽时留到下一轮再切换。
    bool reload(const std::string& root, const std::string& machine, std::string& error);
private:
    std::atomic<int> active_{-1};
    std::atomic<unsigned> readers_[2]{{0}, {0}};
    SiteLimits slots_[2]{};
};
} // namespace edge_gateway
