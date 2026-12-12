#include "edge_gateway/station_iec104_server.hpp"
#include "station_iec104_dedup.hpp"
namespace edge_gateway {
namespace {
class GatePort final : public I104IntentPort {
    StationCcuEgressGate &gate;
    std::function<CcuAuthority()> authority;
    i104::DedupBatch exits;
    CcuId epoch = 0, dispatchedThrough = 0;
    std::mutex mutex;
    bool matches(const CcuAuthority &a, const I104Mapping &m) const {
        return a.mappingEpoch == m.generation && a.mappingDigest == m.digest;
    }

  public:
    GatePort(StationCcuEgressGate &g, std::function<CcuAuthority()> a) : gate(g), authority(std::move(a)) {}
    CcuId select(const I104Mapping &m, const CcuIntent &i, int ttl) override {
        std::lock_guard<std::mutex> lock(mutex);
        auto a = authority();
        if (!matches(a, m) || m.generation < epoch)
            return 0;
        epoch = m.generation;
        return gate.select(a, i, ttl);
    }
    CcuId execute(CcuId s, const I104Mapping &m, const CcuIntent &i) override {
        std::lock_guard<std::mutex> lock(mutex);
        auto a = authority();
        if (!matches(a, m) || m.generation != epoch)
            return 0;
        auto tx = gate.execute(s, a, i);
        // New txIds are monotonic ledger sequence numbers. A replay outside the recent LAN batch
        // can query its old result but can never dispatch, even if the first handoff was uncertain.
        if (tx && exits.next(epoch).consumeTransaction(epoch, std::to_string(tx)) && tx > dispatchedThrough) {
            dispatchedThrough = tx;
            gate.dispatch(tx, a);
        }
        return tx;
    }
    I104Outcome outcome(CcuId tx) override {
        auto row = gate.query(tx);
        if (!row || row->state == "Unknown")
            return I104Outcome::Unknown;
        if (row->state == "Rejected" || row->state == "ProvenNotSent")
            return I104Outcome::Failed;
        if (row->state == "ConfirmedUnstable" || row->state == "Completed")
            return gate.hasExecutedReceipt(tx) ? I104Outcome::Executed : I104Outcome::Unknown;
        return I104Outcome::Pending;
    }
    void disconnect(const std::string &session) override { gate.disconnect(session); }
};
} // namespace
std::unique_ptr<I104IntentPort> makeI104GatePort(StationCcuEgressGate &gate,
                                                 std::function<CcuAuthority()> a) {
    return std::make_unique<GatePort>(gate, std::move(a));
}
} // namespace edge_gateway
