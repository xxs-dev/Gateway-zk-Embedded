#pragma once
#include "edge_gateway/station_ccu_egress_gate.hpp"

namespace edge_gateway {
struct MpstSouthboundBinding {
    PhysicalResourceKey resource;
    std::string shmName;
    std::uint32_t writeIndex, readbackIndex;
    double minValue, maxValue, readbackTolerance, safeFallbackValue;
    std::int64_t readbackTimeoutMs, maxReadbackAgeMs;
};
struct MpstEvidence {
    std::string commandId, receiptStatus, closedLoopProof, readbackStatus;
    std::string rollbackCommandId, rollbackStatus;
    std::int64_t deliveredMonoMs = 0;
    std::optional<double> readbackValue, rollbackReadbackValue;
};
// Single owner: StationCcuGate's serial IPC loop. No sender thread, replay or private send queue.
class StationCcuMpstAdapter final : public IPhysicalWriteAdapter {
  public:
    StationCcuMpstAdapter(const std::string &station, CcuId epoch, const std::string &mappingDigest,
                          const std::string &commissioningFile, const std::set<PhysicalResourceKey> &resources,
                          const std::vector<MpstSouthboundBinding> &bindings);
    ~StationCcuMpstAdapter() override;
    void arm(const std::string &ledgerDir, std::function<bool(CcuId)> liveAuthority);
    bool approves(const CcuCommand &) const;
    bool controlledCancellation() const override { return true; }
    bool hiddenQueueOrRetry() const override { return false; }
    void dispatch(const PhysicalAttempt &attempt) override { deliver(attempt); }
    void deliver(const PhysicalAttempt &);
    CcuDrainReport cancelUndeliveredAndJoin() override;
    bool verifyTerminalAndDrain(const PhysicalAttempt &, const ReconciliationEvidence &) override;
    bool verifyClosedLoop(CcuId, bool safeAbort, const std::string &proof) override;
    // Advance bounded observations independently of client progress, including after disconnect.
    void tick();
    std::optional<MpstEvidence> query(CcuId) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace edge_gateway
