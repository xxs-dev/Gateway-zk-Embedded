#pragma once
#include "edge_gateway/agc_avc_service.hpp"
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include "edge_gateway/station_dispatch_arbiter.hpp"
#include "edge_gateway/station_cluster_allocator.hpp"
namespace edge_gateway {
enum class CoordAccess { Mirror, Intent, LocalVirtual };
struct CoordPoint {
    std::uint32_t index = 0;
    std::string node, device, code;
    CoordAccess access = CoordAccess::Mirror;
    PhysicalResourceKey resource;
};
struct StationCoordCatalog {
    CcuId mappingEpoch = 0;
    std::string catalogDigest, signature;
    std::vector<CoordPoint> points;
};
std::string stationCoordCatalogDigest(const StationCoordCatalog &);
struct CoordLink {
    CcuId mappingEpoch = 0, term = 0;
    std::string catalogDigest;
    std::shared_ptr<const StationMultiPointView> view; // trusted link returns no view on disconnect
};
struct CoordRequest {
    std::string cmdId, catalogDigest;
    CcuId mappingEpoch = 0, term = 0;
    CoordPoint point;
    double value = 0;
    std::int64_t remainingTtlMs = 0; // authenticated duration, never a sender monotonic timestamp
};
struct CoordBudgetProof {
    // Independently retained by CCU: start of one-shot challenge and verified combined uncertainty.
    std::int64_t challengeStartMs = -1, uncertaintyMs = -1;
};
enum class CoordOutcome { Pending, Unknown, Executed, Failed };
class IStationCoordIntentPort {
  public:
    virtual ~IStationCoordIntentPort() = default;
    virtual CcuId submit(const CoordRequest &) = 0;
    virtual CoordOutcome query(CcuId) = 0;
};
// A separately approved, single-component execution ticket, NOT derived from the incoming cmdId/value.
struct CoordTicket {
    CoordRequest request;
    StationAllocation allocation;
    StationPcsVector vector;
    CcuAuthority authority;
    std::string subject, session;
    std::shared_ptr<const StationDispatchSeal> sourceSeal = nullptr;
    // For a multi-component allocation: stable cmdId of its first step. All tickets bind the same plan.
    std::string firstCmdId{};
    std::int64_t ccuDeadlineMs = 0; // local ticket only; not supplied by coord
};
struct StationCoordCcuPolicy {
    std::function<std::optional<CoordTicket>(const std::string &cmdId)> lookup;
    std::function<StationAllocationFrame()> liveFrame;
    const StationClusterAllocator *allocator = nullptr;
    std::function<StationDispatchInputs()> liveSource;
    // Verify authenticated full request, issuer, clock trust and consume its bound challenge once.
    std::function<std::optional<CoordBudgetProof>(const CoordRequest &)> authenticateBudget{};
    std::int64_t maxCommandTtlMs = 0;
    std::function<std::int64_t()> ccuNow = stationMonotonicMs;
    // Install as CcuChecks::approvedIntent: gate re-runs after the durable MaybeSent marker.
    bool permitsStep(const CcuAuthority &, const CcuIntent &) const;
    bool approves(const CcuAuthority &, const CcuIntent &) const;
};
std::unique_ptr<IStationCoordIntentPort> makeStationCoordGatePort(StationCcuEgressGate &,
                                                                  StationCoordCcuPolicy);
class StationCoordPointBus final : public IAgcAvcPointBus {
  public:
    // The verifier checks a detached signature against the independently pinned signer/commissioning
    // manifest.
    using Verify = std::function<bool(const std::string &digest, const std::string &signature)>;
    static Verify ed25519Verifier(std::string approvedDigest, std::string signerPublicKey);
    StationCoordPointBus(const StationCoordCatalog &, Verify, std::function<CoordLink()> authenticatedLink,
                         std::function<std::int64_t()> mono, std::int64_t intentTtlMs,
                         IStationCoordIntentPort *port = nullptr);
    Optional<PointStoreRoute> routeByIndex(std::uint32_t) const override;
    Optional<PointStoreRoute> route(const std::string &device, const std::string &pointCode) const;
    std::vector<StoredPointValue> readSnapshot(const std::vector<std::uint32_t> &,
                                               std::int64_t nowMs) const override;
    CommandSubmitResult publishVirtual(PointValue) override;
    CommandSubmitResult submitControl(const PendingWriteCommand &) override;
    Optional<WritebackResultRecord> readWriteResult(const PointStoreRoute &,
                                                    const std::string &) const override;
    Optional<PointValue> localVirtual(std::uint32_t index) const;

  private:
    CoordLink link() const;
    CcuId epoch_ = 0;
    std::string digest_;
    std::map<std::uint32_t, CoordPoint> points_;
    std::function<CoordLink()> link_;
    std::function<std::int64_t()> mono_;
    std::int64_t ttl_;
    IStationCoordIntentPort *port_;
    std::map<std::uint32_t, PointValue> virtuals_;
    struct Sent {
        CcuId tx;
        std::uint32_t index;
        double value;
    };
    std::map<std::string, Sent> sent_; // single owner; never drop old correlation and resubmit
};
} // namespace edge_gateway
