#include "edge_gateway/station_ha_ipc.hpp"
#include "edge_gateway/station_ha_failover.hpp"
#include "edge_gateway/station_coord_ha.hpp"
#include "src/station_daemon.hpp"
#include <sched.h>
#include <sys/mman.h>

namespace {
using namespace edge_gateway;
using namespace daemon;
struct Coordinator {
    const std::string station, node, other, socket, status, key;
    StationHaClient witness;
    StationCcuIpcClient gate, peer;
    StationHaRole role = StationHaRole::Follower;
    StationHaGrant grant;
    std::unique_ptr<StationFailoverStopwatch> watch;
    std::int64_t nextTick = 0, lastMirror = 0, lastStatus = 0, origin = 0;
    CcuId submitted = 0, mirrored = 0, mirrorTerm = 0, lastTx = 0;
    std::string lastIntent = "{}", outcome = "none";
    bool degraded = false;
    explicit Coordinator(const JsonValue &v)
        : station(id(v, "stationId")), node(id(v, "node")), other(id(v, "other")),
          socket(text(v, "socketPath")), status(text(v, "statusPath")), key(readFile(text(v, "localKeyFile"), true)),
          witness(station, text(v, "witnessSocket"), node, text(v, "witnessKeyFile")),
          gate(text(v, "ccuSocket"), node, text(v, "ccuKeyFile"), 500),
          peer(text(v, "peerSocket"), node, text(v, "localKeyFile"), 100) {
        fields(v, {"stationId", "node", "other", "socketPath", "statusPath", "localKeyFile", "witnessSocket",
                   "witnessKeyFile", "ccuSocket", "ccuKeyFile", "peerSocket", "fifoPriority", "requireRealtime"});
        Fd dir;
        for (auto name : {"socketPath", "ccuSocket"})
            checkSocketPath(text(v, name), dir);
        fileAt(dir, status);
        auto wk = readFile(text(v, "witnessKeyFile"), true), ck = readFile(text(v, "ccuKeyFile"), true);
        require(node != other && node != "operator" && other != "operator" && wk != ck && wk != key && ck != key);
    }
    bool leader() const { return role == StationHaRole::Leader && grant.live(node, grant.term); }
    std::string termBody() const { return "{\"term\":" + quote(std::to_string(grant.term)) + "}"; }
    std::string snapshot() const {
        Writer w;
        w.beginObject().field("stationId", station).field("node", node).field("role", leader() ? "Leader" : "Follower")
            .field("term", std::to_string(grant.term)).fieldInt("untilMonoMs", grant.untilMonoMs)
            .fieldInt("observedMonoMs", stationMonotonicMs()).fieldBool("rtDegraded", degraded)
            .fieldInt("submitted", submitted).fieldInt("mirrorSubmitted", mirrored).fieldInt("lastMirrorMs", lastMirror)
            .field("mirrorTerm", std::to_string(mirrorTerm)).field("lastTx", std::to_string(lastTx))
            .fieldInt("failoverOriginMonoMs", origin).field("outcome", outcome).key("lastIntent").raw(lastIntent).key("elapsedMs").beginObject();
        unsigned i = 0;
        for (auto name : {"fencingEffective", "newLeaderReady", "ccuAdmitted", "deviceConfirmed", "pccStable"}) {
            w.key(name);
            if (watch && watch->times()[i])
                w.integer(*watch->times()[i]);
            else
                w.null();
            ++i;
        }
        return w.endObject().endObject().text();
    }
    void save() {
        publish(status, snapshot());
        lastStatus = stationMonotonicMs();
    }
    void relinquish() {
        role = StationHaRole::Follower;
        if (grant.owner == node && grant.term) {
            gate.call("close", termBody());
            witness.request("release", grant.term);
        }
        watch.reset();
        origin = 0;
        grant.owner.clear();
        grant.untilMonoMs = 0;
        save();
    }
    void beginTrial() {
        origin = stationMonotonicMs();
        watch = std::make_unique<StationFailoverStopwatch>(stationMonotonicMs);
        watch->inject();
    }
    void pullMirror() {
        auto reply = peer.call("mirror");
        if (!reply.ok) {
            if (!watch)
                beginTrial();
            return;
        }
        auto v = parseJson(reply.payload);
        if (text(v, "node") != other || text(v, "stationId") != station || text(v, "role") != "Leader" ||
            number(text(v, "term")) != grant.term || !grant.live(other, grant.term))
            return;
        // A fresh challenge authenticates a complete snapshot, never a command to re-execute.
        lastIntent = canonicalJson(field(v, "lastIntent"));
        lastTx = number(text(v, "lastTx"));
        outcome = text(v, "outcome");
        mirrored = integer(v, "submitted");
        mirrorTerm = grant.term;
        lastMirror = stationMonotonicMs();
        watch.reset();
        origin = 0;
    }
    void tick() {
        auto now = stationMonotonicMs();
        if (now < nextTick)
            return;
        nextTick = now + 45;
        const bool active = role == StationHaRole::Leader;
        auto g = active ? witness.request("renew", grant.term) : witness.request("query");
        if (!g || (active && !g->live(node, grant.term))) {
            relinquish();
            return;
        }
        grant = *g;
        if (active) {
            if (now - lastStatus >= 100) {
                auto reply = gate.call("health");
                if (!reply.ok || !field(parseJson(reply.payload), "open").asBool()) {
                    relinquish();
                    return;
                }
            }
        } else if (grant.owner == other) {
            pullMirror();
        } else if (grant.owner.empty()) {
            auto health = gate.call("health");
            if (!health.ok)
                return;
            auto h = parseJson(health.payload);
            require(text(h, "stationId") == station && field(h, "haWitness").asBool());
            if ((h.find("upsBlocked") && field(h, "upsBlocked").asBool()) || field(h, "open").asBool() ||
                number(text(h, "term")) > grant.term)
                return;
            // Include detection and election; the E2E parent separately times the actual OS kill.
            if (!watch)
                beginTrial();
            auto claim = witness.request("claim", grant.term);
            if (!claim || !claim->live(node, grant.term + 1))
                return;
            grant = *claim;
            auto opened = gate.call("open", termBody());
            if (!opened.ok || integer(parseJson(opened.payload), "leaseUntilMonoMs") <= stationMonotonicMs() ||
                !grant.live(node, grant.term)) {
                relinquish();
                return;
            }
            watch->mark(StationMilestone::FencingEffective);
            role = StationHaRole::Leader;
            watch->mark(StationMilestone::NewLeaderReady);
            save();
        }
        if (now - lastStatus >= 100)
            save();
    }
    JsonValue checked(const std::string &op, const std::string &body) const {
        require(!stopping && leader());
        auto r = gate.call(op, body);
        require(r.ok);
        return parseJson(r.payload);
    }
    CcuIpcReply execute(const JsonValue &v) {
        fields(v, {"term", "intent"});
        require(leader() && number(text(v, "term")) == grant.term);
        auto intent = canonicalJson(field(v, "intent"));
        auto select = checked("select", Writer().beginObject().field("term", text(v, "term"))
            .key("intent").raw(intent).fieldInt("ttlMs", 1000).endObject().text());
        lastIntent = intent;
        outcome = "unknown-no-retry";
        lastTx = 0;
        save();
        auto submission = checked("submit", Writer().beginObject().field("term", text(v, "term"))
            .key("intent").raw(intent).field("selectId", text(select, "selectId")).endObject().text());
        const auto tx = text(submission, "txId");
        lastTx = number(tx);
        ++submitted;
        if (!watch->times()[2])
            watch->mark(StationMilestone::CcuAdmitted);
        auto query = Writer().beginObject().field("txId", tx).endObject().text();
        auto row = checked("query", query);
        require(text(row, "term") == text(v, "term"));
        checked("reconcile", Writer().beginObject().field("txId", tx).field("attemptNo", text(row, "attemptNo"))
            .field("deviceCommandSeq", text(row, "deviceCommandSeq")).field("proof", text(row, "receipt"))
            .endObject().text());
        auto reconciled = checked("query", query);
        if (text(reconciled, "state") == "ProvenNotSent") {
            outcome = "dryRun-not-sent";
        } else {
            watch->mark(StationMilestone::DeviceConfirmed);
            checked("finish", Writer().beginObject().field("txId", tx).field("proof", text(reconciled, "stable"))
                .endObject().text());
            watch->mark(StationMilestone::PccStable);
            outcome = "loopbackSim-complete";
        }
        save();
        return {true, "", query};
    }
    void run() {
        auto handle = [&](const std::string &caller, const std::string &op, const JsonValue &v) {
            if (caller == other && op == "mirror") {
                fields(v, {});
                return CcuIpcReply{leader(), "", snapshot()};
            }
            require(caller == "operator" && op == "intent");
            return execute(v);
        };
        serve(socket, localPeers({other, "operator"}), key, handle, false, stopping, [&] { tick(); });
        relinquish();
    }
};
void run(const Options &o) {
    auto v = config(o.path);
    Coordinator coordinator(v);
    sched_param p{};
    p.sched_priority = integer(v, "fifoPriority", 99);
    bool strict = field(v, "requireRealtime").asBool();
    require(!strict || p.sched_priority);
    if (o.validate)
        return;
    if (p.sched_priority && (mlockall(MCL_CURRENT | MCL_FUTURE) || sched_setscheduler(0, SCHED_FIFO, &p))) {
        munlockall();
        require(!strict);
        coordinator.degraded = true;
        std::fputs("StationCoordDaemon: realtime scheduling unavailable; degraded\n", stderr);
    }
    coordinator.run();
}
} // namespace
int main(int argc, char **argv) { return edge_gateway::daemon::launch(argc, argv, run); }
