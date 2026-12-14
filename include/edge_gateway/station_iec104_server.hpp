#pragma once
#include "edge_gateway/station_iec104_mapping.hpp"
#include "edge_gateway/station_atomic_sample_ring.hpp"
#include <functional>

namespace edge_gateway {
struct I104Group {
    std::set<std::string> peerIdentities;
    std::string writer;
    std::set<unsigned> originators;
    std::set<PhysicalResourceKey> resources;
};
struct I104Listener {
    std::string bindAddress, interfaceName;
    unsigned port = 0;
    std::map<std::string, std::set<unsigned>> readPeers; // numeric IP -> read-only OAs, never a credential
    std::map<std::string, I104Group> groups;
    unsigned k = 12, w = 8, queueLimit = 256;
    int t0 = 30000, t1 = 15000, t2 = 10000, t3 = 20000; // milliseconds, CLOCK_MONOTONIC
    int utcOffsetMinutes = 0;
    // Optional nonblocking transport with send(2) return/errno semantics. Empty uses TCP.
    std::function<std::ptrdiff_t(int, const std::uint8_t *, std::size_t)> sendBytes{};
    std::string proxySocketPath{}; // optional additional local listener, requires independent peer proof
};
// An independently authenticated transport attests the accepted connection, never user bytes/IP/OA.
using I104PeerProof = std::function<std::string(int connectedFd)>;
// Narrow intent boundary. No bus, adapter, queue, lease mutation or reconciliation API on the server.
enum class I104Outcome { Pending, Unknown, Failed, Executed };
class I104IntentPort {
  public:
    virtual ~I104IntentPort() = default;
    virtual bool deferred() const { return false; }
    virtual void cancel(CcuId) {}
    virtual CcuId select(const I104Mapping &, const CcuIntent &, int ttl) = 0;
    virtual CcuId execute(CcuId, const I104Mapping &, const CcuIntent &) = 0;
    virtual I104Outcome outcome(CcuId) = 0;
    virtual void disconnect(const std::string &session) = 0;
};
// Instantiate only inside the authority's trust boundary; never manufacture authority in the listener.
std::unique_ptr<I104IntentPort> makeI104GatePort(StationCcuEgressGate &,
                                                 std::function<CcuAuthority()> liveAuthority);
struct I104Diagnostics {
    std::uint64_t rejected = 0, gaps = 0, coalesced = 0, sampleDuplicates = 0, acceptedTransactions = 0,
                  failedTransactions = 0, unknownTransactions = 0, clockRequests = 0;
    std::uint64_t sampleConflicts = 0, unprovenReplays = 0;
    std::optional<std::int64_t> lastClockOffsetMs;
};
// All entry points are serialized by one event loop (including reload/authorization). No socket operation
// blocks.
class StationIec104Server {
  public:
    StationIec104Server(I104Mapping, I104Listener, I104PeerProof = {}, I104IntentPort *port = nullptr,
                        std::function<std::int64_t()> mono = stationMonotonicMs);
    ~StationIec104Server();
    unsigned listenPort() const;
    void pollOnce(int maxWaitMs = 0);
    // Dedicated device-event rings carry a real event sequence, never transitions synthesized from latest.
    // The SAS1 generation fence is always checked. A permit supplied by an authenticated inlet is
    // captured with the observation, so expiry/revocation also downgrades queued data at emission.
    void consume(StationAtomicSampleRing &, bool deviceEvents = false,
                 const std::optional<ClockUsagePermit> &permit = std::nullopt);
    void reload(const std::string &approvedJson);
    void revokeGroup(const std::string &group);
    void authorizeGroup(const std::string &group, I104Group approved);
    const I104Diagnostics &diagnostics() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace edge_gateway
