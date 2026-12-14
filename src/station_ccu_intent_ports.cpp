#include "edge_gateway/station_ccu_client_bridge.hpp"
#include "station_ccu_ipc_internal.hpp"
#include <algorithm>
#include <chrono>
#include <thread>

namespace edge_gateway {
namespace {
using namespace ccu_ipc;
constexpr char proxyIdentity[] = "authenticatedUnixProxy";
struct IpcPort final : I104IntentPort {
    struct Entry {
        std::string session;
        std::shared_ptr<std::atomic<bool>> live;
        StationCcuAsyncBridge::Result reply;
        CcuId selection = 0;
        bool selecting = true;
    };
    StationCcuAsyncBridge &bridge;
    const std::string digest;
    CcuId serial = 0;
    std::map<CcuId, Entry> pending;
    IpcPort(StationCcuAsyncBridge &b, const I104Mapping &m) : bridge(b), digest(m.digest) {}
    ~IpcPort() override {
        for (auto &p : pending) p.second.live->store(false);
    }
    bool deferred() const override { return true; }
    CcuId select(const I104Mapping &m, const CcuIntent &i, int ttl) override {
        if (digest != m.digest || pending.size() >= StationCcuAsyncBridge::capacity || serial == UINT64_MAX)
            return 0;
        auto live = std::make_shared<std::atomic<bool>>(true);
        auto reply = bridge.select(i, ttl, [live] { return live->load(); });
        if (!reply.valid()) return 0;
        pending.emplace(++serial, Entry{i.sessionId, live, std::move(reply)});
        return serial;
    }
    CcuId execute(CcuId ticket, const I104Mapping &m, const CcuIntent &i) override {
        auto it = pending.find(ticket);
        if (it == pending.end() || digest != m.digest) return 0;
        auto &e = it->second;
        if (e.session != i.sessionId || !e.selecting || !e.selection) return 0;
        e.reply = bridge.operate(i, e.selection, [live = e.live] { return live->load(); });
        e.selecting = false;
        if (e.reply.valid()) return ticket;
        pending.erase(it);
        return 0;
    }
    I104Outcome outcome(CcuId ticket) override {
        auto it = pending.find(ticket);
        if (it == pending.end()) return I104Outcome::Failed;
        auto &e = it->second;
        if (e.reply.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return I104Outcome::Pending;
        auto result = e.reply.get();
        if (e.selecting && result.outcome == I104Outcome::Executed)
            e.selection = result.selectId;
        else
            pending.erase(it);
        return result.outcome;
    }
    void cancel(CcuId ticket) override {
        auto it = pending.find(ticket);
        if (it == pending.end()) return;
        it->second.live->store(false);
        pending.erase(it);
    }
    void disconnect(const std::string &session) override {
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->second.session == session) {
                it->second.live->store(false);
                it = pending.erase(it);
            } else ++it;
        }
    }
};
} // namespace
std::unique_ptr<StationCcuAsyncBridge> commissionedI104Bridge(const JsonValue &profile,
                                                               const std::string &station, const I104Mapping &m) {
    auto &authentication = text(profile, "authentication");
    if (authentication == "readOnly" && !profile.find("ccuIpc")) return {};
    if (authentication != "ccuIpcCommissioned")
        throw std::invalid_argument("unavailable authenticated control provider");
    return std::make_unique<StationCcuAsyncBridge>(field(profile, "ccuIpc"), station, &m);
}
I104PeerProof commissionedPeerProof(const StationCcuAsyncBridge &bridge) {
    return [expected = bridge.securityContext(), proxy = bridge.proxyPeer()](int fd) -> std::string {
        if (proxy) {
            int domain = 0;
            socklen_t size = sizeof(domain);
            if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size) || size != sizeof(domain)) return {};
            if (domain == AF_UNIX) {
                ucred cred{};
                size = sizeof(cred);
                if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) || size != sizeof(cred) || cred.pid <= 0)
                    return {};
                if (cred.uid == proxy->uid && cred.gid == proxy->gid) return proxyIdentity;
                return {};
            }
            if (domain != AF_INET) return {};
        }
        // Requires an independently secured, labelled transport. Never interpret address/OA as proof.
        char label[513]{};
        socklen_t n = sizeof label;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERSEC, label, &n) || !n || n > sizeof label) return {};
        if (label[n - 1] == '\0') --n;
        return std::string(label, n) == expected ? expected : std::string{};
    };
}
std::unique_ptr<I104IntentPort> makeI104IpcPort(StationCcuAsyncBridge &b, const I104Mapping &m, I104Listener &l) {
    require(!b.securityContext().empty() && l.groups.empty() && b.mappingEpoch() == m.generation);
    I104Group group{{b.securityContext()}, b.peerId(), {}, b.resources()};
    if (b.proxyPeer()) group.peerIdentities.insert(proxyIdentity);
    for (auto &p : l.readPeers) group.originators.insert(p.second.begin(), p.second.end());
    l.groups.emplace("commissioned", std::move(group));
    return std::make_unique<IpcPort>(b, m);
}
StationCoordCcuBridge::StationCoordCcuBridge(const JsonValue &app, const std::string &s, const AgcAvcConfig &cfg,
                                               bool validateOnly)
    : bridge_(field(field(field(app, "agcAvc"), "stationRt"), "ccuIpc"), s, nullptr, validateOnly) {
    const auto &r = *bridge_.resources().begin();
    const bool shadowCheck = validateOnly && cfg.shadowMode && !cfg.submitWrites;
    require(cfg.enabled && (shadowCheck || (!cfg.shadowMode && cfg.submitWrites)) &&
            cfg.pcs.size() == 1 && cfg.pcs[0].enabled &&
            cfg.pcs[0].machineCode == r.physicalDeviceId && !cfg.stationRt.sampleRing.empty() &&
            cfg.agc.enabled == (r.controlDimension == ControlDimension::ActivePower) &&
            cfg.avc.enabled == (r.controlDimension == ControlDimension::ReactivePower));
}
bool StationCoordCcuBridge::accept(const AgcSubmission &tx, const AgcAvcRealtimeEngine &engine) {
    return deliver(tx, engine).state == Receipt::Confirmed;
}
AgcRtOutlet::Receipt StationCoordCcuBridge::deliver(const AgcSubmission &tx, const AgcAvcRealtimeEngine &engine) {
    // submitOne runs on the NRT submitter. Never promote queue admission to a confirmed baseline.
    const auto startMs = stationMonotonicMs();
    if (tx.diagnosticOnly || tx.snapshot.count != 1 || !engine.ticketLive(tx)) return {Receipt::NotSent};
    const auto &r = *bridge_.resources().begin();
    const auto &cmd = tx.snapshot.command;
    auto target = r.controlDimension == ControlDimension::ActivePower ? tx.outputs[0].p : tx.outputs[0].q;
    const auto deliveryDeadline = std::min({cmd.deadline, cmd.leaseUntil, tx.snapshot.sampleUntil,
                                            tx.snapshot.permitUntil}) / 1000000;
    const auto settleDeadline = std::min({cmd.deadline / 1000000, cmd.leaseUntil / 1000000,
                                          startMs + bridge_.timeoutMs()});
    CcuIntent intent{bridge_.peerId(), "coord-" + std::to_string(cmd.lease) + "-" + std::to_string(cmd.trace),
                     "coord", {r, target, 0}, {}, deliveryDeadline};
    bool deniedBeforeSend = false;
    auto reply = bridge_.dispatch(std::move(intent), [&] {
        // Only invoked before open/select/submit and before their first byte. get() synchronizes this flag.
        deniedBeforeSend = !engine.ticketLive(tx) || stationMonotonicMs() >= settleDeadline;
        return !deniedBeforeSend;
    }, [&] { return engine.settlementLive(tx, settleDeadline); }, settleDeadline);
    if (!reply.valid()) return {Receipt::NotSent};
    const auto result = reply.get();
    if (deniedBeforeSend && !result.txId) return {Receipt::NotSent};
    if (!result.txId || result.outcome != I104Outcome::Executed || result.state != "Completed")
        return {Receipt::Unknown};
    // Let the adapter account for samples published during readback, including transient faults.
    while (engine.bus_.settlementDrainedThrough() != engine.bus_.settlementPublished()) {
        if (!engine.settlementLive(tx, settleDeadline)) return {Receipt::Unknown};
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return {stationMonotonicMs() < settleDeadline ? Receipt::Confirmed : Receipt::Unknown, settleDeadline};
}
} // namespace edge_gateway
