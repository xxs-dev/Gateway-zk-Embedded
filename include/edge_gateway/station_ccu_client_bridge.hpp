#pragma once
#include "edge_gateway/agc_avc_realtime.hpp"
#include "edge_gateway/json_value.hpp"
#include "edge_gateway/station_iec104_server.hpp"
#include <cstdint>
#include <future>
#include <optional>

namespace edge_gateway {
// A ticket is local, not a ledger identifier. Invalid future = rejected before admission.
struct StationCcuResult {
    I104Outcome outcome = I104Outcome::Unknown;
    CcuId selectId = 0, txId = 0;
    std::string state;
};
class StationCcuAsyncBridge {
  public:
    struct ProxyPeer { std::uint32_t uid, gid; };
    using Result = std::future<StationCcuResult>;
    using Live = std::function<bool()>;
    static constexpr unsigned capacity = 32;
    // Only non-RT callers. A mapping selects the 104 schema; otherwise require a single coord binding.
    StationCcuAsyncBridge(const json::JsonValue &config, const std::string &station, const I104Mapping *mapping,
                          bool validateOnly = false);
    ~StationCcuAsyncBridge();
    Result select(CcuIntent, int ttlMs, Live);
    Result operate(CcuIntent, CcuId selection, Live);
    // The settlement check is first invoked after an authenticated submit response with a txId.
    Result dispatch(CcuIntent, Live, Live settlement = {}, std::int64_t settleDeadlineMs = 0);
    int timeoutMs() const;
    Result query(CcuId txId);
    const std::set<PhysicalResourceKey> &resources() const;
    const std::string &peerId() const;
    const std::string &securityContext() const;
    // Only expose the socket and peer approved together. Recheck the grant before binding.
    void configureProxy(I104Listener &) const;
    const std::string &proxySocketPath() const;
    std::optional<ProxyPeer> proxyPeer() const;
    CcuId mappingEpoch() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
// Only a kernel-attested security context (or an independent transport in the embedding server)
// can establish the remote identity. The IPC peer ID authenticates a different hop.
std::unique_ptr<StationCcuAsyncBridge> commissionedI104Bridge(const json::JsonValue &profile,
                                                               const std::string &station, const I104Mapping &);
I104PeerProof commissionedPeerProof(const StationCcuAsyncBridge &);
std::unique_ptr<I104IntentPort> makeI104IpcPort(StationCcuAsyncBridge &, const I104Mapping &, I104Listener &);

class StationCoordCcuBridge final : public AgcRtOutlet {
  public:
    StationCoordCcuBridge(const json::JsonValue &app, const std::string &station, const AgcAvcConfig &,
                          bool validateOnly = false);
    bool accept(const AgcSubmission &, const AgcAvcRealtimeEngine &) override;
    Receipt deliver(const AgcSubmission &, const AgcAvcRealtimeEngine &) override;
    CcuId mappingEpoch() const { return bridge_.mappingEpoch(); }

  private:
    StationCcuAsyncBridge bridge_;
};
} // namespace edge_gateway
