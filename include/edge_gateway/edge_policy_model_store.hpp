#pragma once

#include "edge_gateway/edge_ebdt_model.hpp"
#include "edge_gateway/edge_policy_shield.hpp"
#include <atomic>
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
    explicit EdgePolicyModelStore(unsigned publisherUid = 0) : publisherUid_(publisherUid) {}
    static constexpr std::uint32_t kNoActiveSlot = 0xffffffffu;
    static constexpr std::int64_t kObservationMs = 86400000;

    // 供 OTA 切换软链前在独立进程中干跑。这里只读已验签的暂存目录。
    static void checkRelease(const std::string& directory, const std::string& machineCode);
    // reload 和 processRollback 只由同一个加载线程调用。时间取单调时钟，避免校时缩短观察窗。
    bool reload(const std::string& root, const std::string& machineCode, std::int64_t nowMs);
    bool processRollback() noexcept;
    PolicyInference infer(const PolicyFeatureFrame& frame) const noexcept;
    void reportFault(std::uint32_t generation, PolicyFallbackReason reason, std::int64_t nowMs) noexcept;
    PolicyLoadStatus status() const noexcept { return status_.load(); }
    PolicyFallbackReason rollbackReason() const noexcept { return rollback_.load(); }

private:
    const unsigned publisherUid_;
    struct Slot {
        EbdtModel model;
        std::uint32_t generation = 0;
        std::int64_t started = 0;
    } slots_[2];
    std::atomic<std::uint32_t> activeSlot_{kNoActiveSlot};
    mutable std::atomic<unsigned> readers_{0};
    std::atomic<std::uint64_t> fault_{0};
    std::atomic<PolicyLoadStatus> status_{PolicyLoadStatus::Absent};
    std::atomic<PolicyFallbackReason> rollback_{PolicyFallbackReason::None};
    std::uint32_t previous_ = kNoActiveSlot;
    std::uint32_t generation_ = 0;
    std::string lastRelease_;
};

struct PolicyVector {
    PolicyFeatureFrame frame{};
    std::array<double, 7> expected{};
};

namespace json { class JsonValue; }
PolicyVector parsePolicyVector(const json::JsonValue& row, bool golden);
const json::JsonValue& policyField(const json::JsonValue& object, const std::string& name);
void checkPolicySchema(const json::JsonValue& document);
double policyError(const PolicyActionProposal& action, const PolicyVector& vector) noexcept;
// 特征已包含台区安全盒。规则基线和上一周期实际功率由调用方补入。
bool policyLimits(const PolicyFeatureFrame& frame, double ratedKw, PolicyShieldInput& input) noexcept;
std::int64_t policyClockMs() noexcept;

} // namespace edge_gateway
