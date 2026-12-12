#pragma once
#include "edge_gateway/station_cluster_allocator.hpp"
#include "edge_gateway/station_dispatch_arbiter.hpp"
#include "station_sample_test_support.hpp"
#include <cstdlib>
#include <filesystem>
namespace p12 {
using namespace station_test;
struct Adapter final : IPhysicalWriteAdapter {
    std::vector<PhysicalAttempt> writes;
    bool joined = true;
    int drains = 0;
    bool controlledCancellation() const override { return true; }
    bool hiddenQueueOrRetry() const override { return false; }
    void dispatch(const PhysicalAttempt &p) override { writes.push_back(p); }
    CcuDrainReport cancelUndeliveredAndJoin() override {
        ++drains;
        return {joined, 0, 0, 0};
    }
    bool verifyTerminalAndDrain(const PhysicalAttempt &p, const ReconciliationEvidence &r) override {
        return r.proof == "proof-" + std::to_string(p.txId);
    }
    bool verifyClosedLoop(CcuId, bool, const std::string &proof) override { return proof == "stable"; }
};
struct Rig {
    std::string directory;
    std::int64_t now = 1000;
    CcuAuthority a{1, 1, 2, 1, "owner", "test-lease", std::string(64, 'a'), 5000};
    PhysicalResourceKey p{"site", "pcs", ControlDimension::ActivePower},
        q{"site", "pcs", ControlDimension::ReactivePower},
        other{"site", "other", ControlDimension::ActivePower};
    std::shared_ptr<Adapter> device = std::make_shared<Adapter>();
    StationPermitClient issuer{1, [this] { return now; }};
    ClockUsagePermit permit;
    std::function<bool(const CcuAuthority &, const CcuIntent &)> approved = [](const auto &, const auto &) {
        return true;
    };
    std::unique_ptr<StationCcuEgressGate> gate;
    std::shared_ptr<IMonotonicAnchor> anchor = makeMemoryCcuAnchorForTesting();
    Rig() {
        auto root = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        directory = std::string(root ? root : "/var/tmp") + "/p12-XXXXXX";
        CHECK(mkdtemp(directory.data()));
        boot(true);
    }
    void boot(bool provision) {
        gate.reset();
        ConflictGraph graph(a.mappingEpoch, a.mappingDigest);
        graph.couple(p, q);
        graph.add(other);
        refresh();
        CcuChecks checks{[this] { return now; },
                         [this](const auto &) {
                             CcuPermit l;
                             l.exclusiveLease = a;
                             l.safetyUntilMonoMs = 5000;
                             l.clock = permit;
                             l.safety.network.allowNewCommands = true;
                             l.safety.network.dataStale = false;
                             l.safety.ups.allowNewDispatch = true;
                             l.protectionAllows = l.fencingEffective = true;
                             return l;
                         },
                         [this](const auto &a1, const auto &i) { return approved(a1, i); }};
        gate = std::make_unique<StationCcuEgressGate>(directory, "site", graph, checks,
                                                      anchor, provision);
        CHECK(gate->registerAdapter(device));
    }
    ~Rig() {
        gate.reset();
        std::filesystem::remove_all(directory);
    }
    void refresh() {
        permit = issuer.acquire(a.clockEpoch, 0, [](auto &req) { return StationPermitReply{req, 500}; });
    }
    void next() {
        ++a.term;
        ++a.leaseEpoch;
        refresh();
    }
    CcuIntent intent(PhysicalResourceKey key) {
        return {"subject", "session", "test", {key, 11., 0}, {}, now + 50};
    }
};
inline StationEnvelope env(double p = 100) { return {p, p, 100, 100, 400, 1000}; }
inline StationAllocationTopology topo() { return {2, 1, {"a"}, {{"pcs", {"a"}}}, 2}; }
inline StationClusterSample cluster(double p) {
    StationClusterSample s;
    s.online = s.trusted = true;
    s.fault = false;
    s.sampleSeq = 1;
    s.validUntilMs = 4000;
    s.chargeAllowed = s.dischargeAllowed = true;
    s.soc = 50;
    s.socLow = 0;
    s.socHigh = 100;
    s.sohFraction = 1;
    s.riseC = 0;
    s.derateStartC = 5;
    s.stopC = 10;
    s.availableChargeKw = s.availableDischargeKw = p;
    s.availableKvar = 100;
    return s;
}
inline StationAllocationFrame frame() {
    StationAllocationFrame f;
    f.mappingEpoch = 2;
    f.configEpoch = 1;
    f.nowMs = 1000;
    f.validUntilMs = 2000;
    f.transformer = f.pcc = env();
    f.otherFlow = {0, 0};
    f.request = {40, 0};
    f.groups["pcs"] = {env(), {0, 0}, {100, 100}, true, false};
    f.clusters["a"] = cluster(100);
    return f;
}
} // namespace p12
