#pragma once
#include "edge_gateway/agc_avc_realtime.hpp"
#include <thread>

namespace edge_gateway {
class StationCoordDispatchIngress;
struct RealtimeBootstrapReport {
    bool allInitiallyNormal{}, prefaulted{}, mlockVerified{}, schedVerified{}, affinityVerified{},
        helperNonRtVerified{}, helperAffinityVerified{}, protectedOnline{}, rollbackAttempted{}, rollbackVerified{}, writeEligible{};
    bool lockAcquired{}, unlockAttempted{}, unlockVerified{};
    std::uint64_t limitBytes{}, vmKb{}, lockedKb{}, rssKb{};
    long minorFaults{}, majorFaults{};
    unsigned warmupPcs{};
    int policy{-1}, priority{}, cpu{-1};
    std::string reason;
};
class RealtimeBootstrapOps {
  public:
    virtual ~RealtimeBootstrapOps() = default;
    virtual bool initiallyNormal() = 0;
    virtual bool prefault() = 0;
    virtual bool lockAndProbe(RealtimeBootstrapReport &) = 0;
    virtual void configureAndReadback(RealtimeBootstrapReport &) = 0;
    virtual bool helpersNormal() = 0;
    virtual bool helpersIsolated() = 0;
    virtual bool restoreControl() = 0;
    virtual bool unlockAndVerify() noexcept = 0;
};
class RealtimeThreadBootstrap {
  public:
    static RealtimeBootstrapReport verify(RealtimeBootstrapOps &, bool lockEnabled, bool boardLoadQualified);
};
// Adapter, submitter, and the calling/logging thread stay SCHED_OTHER. The RT thread never owns a transport.
int runStationAgc(const AgcAvcConfig &, AgcRtBus &, const AgcRtClock &, bool once, bool (*running)(),
                  RealtimeBootstrapReport *observed = nullptr, AgcRtOutlet *outlet = nullptr,
                  const StationCoordDispatchIngress *dispatch = nullptr);
} // namespace edge_gateway
