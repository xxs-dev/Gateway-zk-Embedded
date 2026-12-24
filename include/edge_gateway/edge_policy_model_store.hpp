#pragma once

#include "edge_gateway/edge_ebdt_model.hpp"
#include "edge_gateway/edge_policy_v2.hpp"
#include <atomic>
#include <map>
#include <string>

namespace edge_gateway {

struct PolicyInference {
    PolicyActionProposal action{};
    std::uint32_t version = 0;
    std::uint32_t generation = 0;
    bool valid = false;
};

enum class PolicyLoadStatus : unsigned { Absent, Ready, Rejected, RolledBack };

class EdgePolicyModelStore {
public:
    // 传空路径仅保留进程内状态，供独立测试使用。
    explicit EdgePolicyModelStore(unsigned publisherUid = 0,
        const std::string& statePath = "/opt/modbus-gateway/data/edge_policy_model_state.json")
        : publisherUid_(publisherUid), statePath_(statePath) {}
    static constexpr std::uint32_t kNoActiveSlot = 0xffffffffu;
    static constexpr std::int64_t kObservationMs = 86400000;

    // 供 OTA 切换软链前在独立进程中干跑。这里只读已验签的暂存目录。
    static void checkRelease(const std::string& directory, const std::string& machineCode);
    // reload 和 processRollback 只由同一个加载线程调用。时间取单调时钟，避免校时缩短观察窗。
    // 生产传 -1，待验证和刷盘完成后读取时钟。测试可传入模拟时刻。
    bool reload(const std::string& root, const std::string& machineCode, std::int64_t nowMs);
    // 加载线程和候选线程共用只读验签回执、清单及黄金向量检查。
    static std::string loadVerified(EbdtModel&, const std::string& root, const char* link,
                                    const std::string& machine, unsigned publisher);
    void recordHealthy(std::uint32_t generation, std::int64_t now) noexcept;
    void configure(const std::string& digest, unsigned periodMs, const std::string& originalSha = {});
    void shutdown() noexcept;
    bool processRollback() noexcept;
    PolicyInference infer(const PolicyFeatureFrame& frame) const noexcept;
    PolicyV2Result inferSite(const SiteLimits&,const SiteObservation&,const SiteSafetyState&,
                             const SiteResult&,PolicyV2State&) const noexcept;
    void reportFault(std::uint32_t generation, PolicyFallbackReason reason, std::int64_t nowMs) noexcept;
    PolicyLoadStatus status() const noexcept { return status_.load(); }
    PolicyFallbackReason rollbackReason() const noexcept { return rollback_.load(); }

private:
    const unsigned publisherUid_;
    // 下列记录只由加载线程访问。按模型文件摘要识别同一模型，换目录或换清单不能解除熔断。
    struct ModelState {
        std::uint32_t version = 0;
        std::int64_t started = 0;
        bool accepted = false;
        PolicyFallbackReason fault = PolicyFallbackReason::None;
        bool observing = false;
        unsigned deployment = 0;
        std::string config;
    };
    std::string root_, machine_, config_, originalSha_;
    unsigned periodMs_ = 2000;
    std::atomic<unsigned> observing_{0}, healthy_{0};
    std::atomic<std::int64_t> lastPeriod_{-1};
    const std::string statePath_;
    std::map<std::string, ModelState> states_;
    std::string bootId_;
    bool stateLoaded_ = false;
    bool stateError_ = false;
    void readState();
    void writeState();
    void acceptIfDue(std::int64_t now);
    struct Slot {
        EbdtModel model;
        std::string sha, config;
        unsigned periodMs = 2000;
        std::uint32_t generation = 0;
        std::int64_t started = 0;
    } slots_[2];
    std::atomic<std::uint32_t> activeSlot_{kNoActiveSlot};
    mutable std::atomic<unsigned> readers_{0};
    std::atomic<std::uint64_t> fault_{0};
    std::atomic<PolicyLoadStatus> status_{PolicyLoadStatus::Absent};
    std::atomic<PolicyFallbackReason> rollback_{PolicyFallbackReason::None};
    std::uint32_t generation_ = 0;
    std::string lastRelease_;
};

struct PolicyVector {
    PolicyFeatureFrame frame{};
    PolicyFrameV2 universal{};
    std::array<double, 7> expected{};
};

namespace json { class JsonValue; }
PolicyVector parsePolicyVector(const json::JsonValue& row, bool golden, std::uint32_t schema=kPolicySchemaHash);
const json::JsonValue& policyField(const json::JsonValue& object, const std::string& name);
std::uint32_t checkPolicySchema(const json::JsonValue& document);
double policyError(const RawScores&, const PolicyVector&) noexcept;
double policyError(const PolicyActionProposal& action, const PolicyVector& vector) noexcept;
// 特征已包含台区安全盒。规则基线和上一周期实际功率由调用方补入。
bool policyLimits(const PolicyFeatureFrame& frame, double ratedKw, PolicyShieldInput& input) noexcept;
std::int64_t policyClockMs() noexcept;

} // namespace edge_gateway
