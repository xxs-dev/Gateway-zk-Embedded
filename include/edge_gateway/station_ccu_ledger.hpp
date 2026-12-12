#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace edge_gateway {
using CcuId = std::uint64_t;
struct CcuWatermark {
    std::string stationId;
    CcuId term = 0, logSeq = 0;
    std::string digest;
    bool operator==(const CcuWatermark &b) const;
};
// CAS must durably persist before returning success. nullopt means positively unprovisioned;
// unavailable/unreadable anchors MUST throw, never answer nullopt. No same-disk fallback.
class IMonotonicAnchor {
  public:
    virtual ~IMonotonicAnchor() = default;
    virtual std::optional<CcuWatermark> read() = 0;
    virtual bool advance(const std::optional<CcuWatermark> &previous, const CcuWatermark &next) = 0;
};
// Single-station, process-lifetime fixture only. Not a production rollback witness.
std::shared_ptr<IMonotonicAnchor> makeMemoryCcuAnchorForTesting();

struct CcuMeta {
    CcuId term = 0, leaseEpoch = 0, mappingEpoch = 0, clockEpoch = 0;
    std::string ownerId, mappingDigest;
    bool egressOpen = false;
};
struct CcuLedgerRow {
    CcuId txId = 0, parentTxId = 0, selectId = 0, attemptNo = 0, term = 0;
    std::string state, conflictSet, mappingDigest, deviceCommandSeq, body, reason, evidence;
};
// The gate owns this exclusively. No public transaction mutation or administrative unlock API.
class StationCcuLedger {
    friend class StationCcuEgressGate;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    CcuMeta meta_;
    CcuWatermark head_;
    bool healthy_ = false;
    StationCcuLedger(const std::string &directory, const std::string &station,
                     std::shared_ptr<IMonotonicAnchor> anchor, bool provisionEmpty,
                     const std::function<void(const CcuLedgerRow &)> &restore);
    void append(const CcuLedgerRow &, const CcuMeta &);
    bool witnessed();

  public:
    ~StationCcuLedger();
};
} // namespace edge_gateway
