#pragma once
#include "edge_gateway/station_ccu_egress_gate.hpp"
#include <array>

namespace edge_gateway {
// Both members address ONE station gate. No cabinet capacities or resource replicas.
enum class StationHaNode { NodeA, NodeB };
enum class StationHaLink { Business, CrossConnect };
enum class StationHaRole { Follower, Candidate, Takeover, Leader };
struct StationCoordMirrorFrame {
    std::string stationId, sourceId;
    CcuId generation = 0, term = 0, sequence = 0;
    bool full = false;
    std::string configDigest, mappingDigest;
    std::string targetSource, pqPriority;
    double targetP = 0, targetQ = 0, rampP = 0, rampQ = 0;
    double piP = 0, piQ = 0, pccP = 0, pccQ = 0;
    std::string leaseDigest, allocationDigest, pendingDigest, recentReceipt;
    std::string mac; // binds the complete snapshot, never a bearer token
};
std::string stationMirrorMac(const StationCoordMirrorFrame &, const std::string &key);
bool verifyStationMirror(const StationCoordMirrorFrame &, const std::string &key);
struct StationHaBallot {
    std::string stationId, candidate, configDigest, mappingDigest, snapshotMac;
    CcuId predecessor = 0;
    bool planned = false;
};
// Independent authenticated authority. Persist one vote per strictly increasing term,
// bind every field (including approved planned handoff); current rejects superseded,
// expired or unverifiable votes. No I/O or lease issuance on this interface.
class IStationHaWitness {
  public:
    virtual ~IStationHaWitness() = default;
    virtual std::optional<CcuId> vote(const StationHaBallot &) = 0;
    virtual bool current(const StationHaBallot &, CcuId term) = 0;
};
struct StationHaConfig {
    StationHaNode node;
    std::string stationId, configDigest, mappingDigest;
    std::int64_t heartbeatTimeoutMs, mirrorMaxAgeMs;
};
struct StationHaInputs {
    // Independent live authenticated watermark, not derived from the offered frame.
    // Unhealthy inputs, stale source, loss of sync or unavailable => empty.
    std::function<std::string()> healthyMirrorMac;
    // CCU-side provider only. Issue after persisted fencing, or extend the same live
    // grant on renewal. Absolute timestamps remain opaque to the coordinator.
    std::function<std::optional<CcuAuthority>(const StationHaBallot &, CcuId, bool renew)> lease;
    std::function<std::int64_t()> localMonoMs = stationMonotonicMs;
};
struct StationHaSubmission {
    CcuId txId = 0; // preserved even if handoff outcome is unknown; never retry automatically
    bool handedOff = false;
};
// One serialized event loop per coordinator; independent loops may race at the same CCU.
// Providers must be bounded, non-reentrant local checks (also called inside dispatchChecked).
class StationCoordHa {
  public:
    StationCoordHa(StationHaConfig, StationHaInputs, std::string mirrorKey,
                   StationCcuEgressGate &, IStationHaWitness &);
    StationCoordHa(const StationCoordHa &) = delete;
    StationCoordHa &operator=(const StationCoordHa &) = delete;
    StationHaRole role() const { return role_; }
    const std::string &alarm() const { return alarm_; }
    const StationCoordMirrorFrame *mirror() const { return synced_ ? &frame_ : nullptr; }
    // Authenticated peer round-trip ACKs; sequence is a local, non-reused challenge number.
    bool heartbeat(StationHaLink, CcuId sequence);
    bool reachable(StationHaLink);
    bool receive(const StationCoordMirrorFrame &);
    bool fence(bool planned = false);
    bool activate();
    bool poll(); // each supervision tick and immediately on dependency change
    bool renew();
    void returnAsFollower();
    bool ready(const PhysicalResourceKey &);
    // Single command only; intent deadline is supplied in the CCU execution domain.
    StationHaSubmission submit(const CcuIntent &, std::int64_t selectTtlMs, const std::string &deviceSeq);

  private:
    std::int64_t now();
    bool fresh(std::int64_t t) const;
    bool aligned();
    bool supported();
    bool stop(const char *reason);
    struct LinkSample { CcuId sequence = 0; std::int64_t at = -1; };
    StationHaConfig config_;
    StationHaInputs inputs_;
    std::string key_, owner_, alarm_;
    StationCcuEgressGate &gate_;
    IStationHaWitness &witness_;
    StationHaRole role_ = StationHaRole::Follower;
    std::array<LinkSample, 2> links_{};
    std::int64_t peerObservationStartMs_ = -1, last_ = -1, received_ = -1;
    StationCoordMirrorFrame frame_;
    bool synced_ = false;
    StationHaBallot ballot_;
    CcuId term_ = 0;
    CcuAuthority authority_;
};
} // namespace edge_gateway
