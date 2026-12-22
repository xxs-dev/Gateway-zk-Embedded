#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "edge_gateway/graph_ems_engine.hpp"
#include "edge_gateway/models.hpp"
#include "edge_gateway/point_mapping_stage.hpp"
#include "edge_gateway/point_store_router.hpp"

namespace edge_gateway {

struct ComputeInputState {
    bool present = false;
    bool valid = false;
    bool stale = false;
    double value = 0.0;
    int quality = 0;
    std::int64_t ts = 0;
};

class ComputeEngineService {
public:
    ComputeEngineService(
        ComputeEngineConfig config,
        PointStoreRouter& router,
        std::string machineCode = {}
    );
    ~ComputeEngineService();

    ComputeEngineService(const ComputeEngineService&) = delete;
    ComputeEngineService& operator=(const ComputeEngineService&) = delete;

    void start();
    void stop();
    void runOnce(std::int64_t nowMs);
    // Number of point mapping entries loaded (0 = no mapping file, graphs unrestricted).
    std::size_t pointMappingEntries() const { return pointMapping_ ? pointMapping_->size() : 0; }

private:
    struct RuleState {
        std::int64_t lastEvalMs = 0;
        std::unordered_map<std::uint32_t, StoredPointValue> lastInputs;
    };

    struct OutputState {
        std::int64_t lastWriteMs = 0;
        double lastValue = 0.0;
        int lastQuality = 0;
        bool hasLastValue = false;
    };

    struct GraphEmsRuntimeState {
        GraphEmsConfig config;
        std::unique_ptr<GraphEmsEngine> engine;
        // Captured from the options actually passed to this engine at preload.
        std::string executionObservation;
    };

    void loop();
    void runOnceWithClock(std::int64_t nowMs, const std::function<std::int64_t()>& snapshotClock);
    void recordAndPublishHealth(double durationMs, bool failed, std::int64_t wallNowMs);
    bool shouldEvaluate(
        const ComputeRuleConfig& rule,
        const std::unordered_map<std::uint32_t, StoredPointValue>& currentInputs,
        std::int64_t nowMs
    );
    void evaluateRule(
        const ComputeRuleConfig& rule,
        const std::unordered_map<std::uint32_t, StoredPointValue>& currentInputs,
        std::int64_t nowMs,
        std::size_t& deviceWritesThisScan,
        const std::function<std::int64_t()>& snapshotClock
    );
    void preloadGraphEmsEngine(const ComputeRuleConfig& rule);
    void loadPointMapping();
    void runRules(std::int64_t nowMs, std::size_t& deviceWritesThisScan,
                  const std::function<std::int64_t()>& snapshotClock);
    void runPointMapping(const PointMappingRunResult& result, const char* phase);
    void validateEnabledRuleIndexOwnership() const;
    GraphEmsEngine& graphEmsEngineFor(const ComputeRuleConfig& rule);
    bool shouldSubmitOutput(
        const ComputeRuleConfig& rule,
        const ComputeOutputConfig& output,
        double value,
        int quality,
        std::int64_t nowMs
    );
    int outputQuality(
        const ComputeRuleConfig& rule,
        const ComputeOutputConfig& output,
        const std::unordered_map<std::string, ComputeInputState>& inputs,
        bool expressionOk
    ) const;
    std::string outputStateKey(const ComputeRuleConfig& rule, const ComputeOutputConfig& output) const;

    ComputeEngineConfig config_;
    PointStoreRouter& router_;
    std::atomic<bool> running_;
    std::thread worker_;
    std::thread modelLoader_, telemetryWorker_;
    std::string machineCode_;
    std::unique_ptr<CandidateRunner> candidate_;
    std::unique_ptr<EdgePolicyModelStore> policyStore_;
    std::unique_ptr<SiteLimitsStore> siteStore_;
    void reloadSiteLimits();
    std::unordered_map<std::string, RuleState> ruleStates_;
    std::unordered_map<std::string, OutputState> outputStates_;
    std::unordered_map<std::string, std::unique_ptr<GraphEmsRuntimeState>> graphEmsStates_;
    std::unique_ptr<PointMappingStage> pointMapping_;
    PointMappingStage::OutputTimestamps mappedOutputTimes_;
    std::int64_t lastMappingStatusMs_ = 0;
    std::size_t ruleCursor_ = 0;
    std::deque<double> cycleDurationsMs_;
    std::deque<bool> cycleFailures_;
    std::deque<bool> cycleDeadlineMisses_;
    std::deque<bool> cycleExecutionFailures_;
    std::uint64_t totalCycles_ = 0;
    std::uint64_t deadlineMissCycles_ = 0;
    std::uint64_t failedCycles_ = 0;
    std::uint64_t evaluatedRulesTotal_ = 0;
    std::uint64_t outputsWrittenTotal_ = 0;
    std::int64_t healthStartedAtMs_ = 0;
    std::int64_t lastHealthPublishMs_ = 0;
    std::string processIdentity_;
    // Set by evaluateRule when a graph rule reported node errors during the current scan.
    bool graphErrorsThisScan_ = false;
};

}  // namespace edge_gateway
