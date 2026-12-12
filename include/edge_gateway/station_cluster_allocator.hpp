#pragma once
#include "edge_gateway/station_dispatch_types.hpp"
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
namespace edge_gateway {
class StationCcuEgressGate;
struct StationEnvelope {
    double chargeKw = stationMissing, dischargeKw = stationMissing, kvar = stationMissing,
           kva = stationMissing;
    double lineVolts = stationMissing, maxAcAmps = stationMissing; // conservative measured line-line RMS
};
struct StationAllocationTopology {
    std::uint64_t mappingEpoch = 0, configEpoch = 0;
    std::set<std::string> clusters; // independent inventory; map keys are physical PCS IDs, not aliases
    std::map<std::string, std::vector<std::string>> pcsGroups;
    unsigned consecutiveHealthyRequired = 0;
};
struct StationClusterSample {
    bool online = false, fault = true, trusted = false, recoveryAck = false;
    std::uint64_t sampleSeq = 0, recoveryAckSeq = 0;
    std::int64_t validUntilMs = 0;
    std::optional<bool> chargeAllowed, dischargeAllowed;
    double soc = stationMissing, socLow = stationMissing, socHigh = stationMissing,
           sohFraction = stationMissing;
    double riseC = stationMissing, derateStartC = stationMissing, stopC = stationMissing;
    double availableChargeKw = stationMissing, availableDischargeKw = stationMissing,
           availableKvar = stationMissing;
};
struct StationGroupSample {
    StationEnvelope limits;
    StationPq actual, maxChange; // proven prior output and approved maximum change for this interval
    bool nonAtomicPqWrite = true, nonBattery = false;
};
enum class StationPqPriority { ActiveFirst, ReactiveFirst };
enum class StationComponentOrder { Atomic, PThenQ, QThenP };
struct StationAllocationFrame {
    std::uint64_t mappingEpoch = 0, configEpoch = 0;
    std::int64_t nowMs = -1, validUntilMs = 0; // authenticated, coherent complete frame; CCU local time
    StationEnvelope transformer, pcc;
    StationPq otherFlow; // measured net non-controlled flow at the common transformer/PCC
    StationTarget request;
    StationPqPriority priority = StationPqPriority::ActiveFirst;
    std::map<std::string, StationClusterSample> clusters;
    std::map<std::string, StationGroupSample> groups;
};
struct StationClusterLimit {
    std::string clusterId, pcsGroupId;
    double maxChargeKw = 0, maxDischargeKw = 0, maxReactiveKvar = 0;
    bool excluded = true;
    std::string excludeReason;
};
struct StationPcsVector {
    std::string pcsGroupId;
    StationPq from, target;
    StationComponentOrder order = StationComponentOrder::Atomic;
};
struct StationAllocation {
    bool feasible = false;
    std::uint64_t mappingEpoch = 0, configEpoch = 0;
    std::vector<StationClusterLimit> clusters;
    std::vector<StationPcsVector> vectors; // ordered; empty on rejection (no partial writes)
    StationTarget request;
    StationPq unserved;
    std::int64_t validUntilMs = 0;
    std::string reason;
};
class StationClusterAllocator {
  public:
    // Immutable map within each epoch. Even reconfiguration (including group moves) drains old permits.
    bool commission(const StationAllocationTopology &, StationCcuEgressGate &);
    StationAllocation allocate(const StationAllocationFrame &);
    // Check the exact next physical component against fresh telemetry, limits, and both generations.
    bool permitsComponent(const StationAllocationFrame &, const StationAllocation &, const StationPcsVector &,
                          bool reactive, double requested) const;

  private:
    struct Recovery {
        bool faulted = false;
        unsigned healthy = 0;
        std::uint64_t seq = 0;
    };
    void interruptRecovery();
    StationAllocationTopology topology_;
    std::map<std::string, Recovery> recovery_;
};
} // namespace edge_gateway
