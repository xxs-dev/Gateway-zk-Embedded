#include "edge_gateway/station_ccu_mpst_adapter.hpp"
#include "station_ccu_ipc_internal.hpp"
#include "edge_gateway/station_ha_ipc.hpp"
#include "station_ups_permit.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <sstream>

namespace edge_gateway {
namespace {
using namespace ccu_ipc;
using maintenance_v2::Writer;
struct Config {
    std::string station, ledger, anchor, socket, key, digest;
    CcuId epoch = 0;
    Peers peers;
    std::optional<StationHaClient> witness;
    std::optional<StationUpsPermit> ups;
    std::set<PhysicalResourceKey> resources;
    bool loopback = false, provision = false;
    std::string mode;
    std::shared_ptr<StationCcuMpstAdapter> mpst;
    ConflictGraph graph{0, {}};
};
PhysicalResourceKey resourceKey(const std::string &station, const JsonValue &v) {
    static const std::map<std::string, ControlDimension> dimensions{
        {"ActivePower", ControlDimension::ActivePower}, {"ReactivePower", ControlDimension::ReactivePower},
        {"Breaker", ControlDimension::Breaker}, {"Mode", ControlDimension::Mode},
        {"ProtectionDomain", ControlDimension::ProtectionDomain}};
    return {station, id(v, "physicalDeviceId"), dimensions.at(text(v, "controlDimension"))};
}
PhysicalResourceKey resource(const std::string &station, const JsonValue &v) {
    fields(v, {"physicalDeviceId", "controlDimension"});
    return resourceKey(station, v);
}
std::vector<MpstSouthboundBinding> bindings(const std::string &station, const JsonValue &v) {
    std::vector<MpstSouthboundBinding> result;
    for (const auto &p : v.asArray().values) {
        fields(*p, {"physicalDeviceId", "controlDimension", "shmName", "writeIndex", "readbackIndex",
                    "minValue", "maxValue", "readbackTolerance", "safeFallbackValue", "readbackTimeoutMs",
                    "maxReadbackAgeMs"});
        result.push_back({resourceKey(station, *p), text(*p, "shmName"),
            static_cast<std::uint32_t>(integer(*p, "writeIndex", UINT32_MAX)),
            static_cast<std::uint32_t>(integer(*p, "readbackIndex", UINT32_MAX)),
            field(*p, "minValue").asNumber(), field(*p, "maxValue").asNumber(),
            field(*p, "readbackTolerance").asNumber(), field(*p, "safeFallbackValue").asNumber(),
            integer(*p, "readbackTimeoutMs"), integer(*p, "maxReadbackAgeMs")});
    }
    return result;
}
void preflight(const Config &c) {
    Fd socket, ledger, anchor;
    checkSocketPath(c.socket, socket);
    safeDirectory(ledger, c.ledger);
    safeDirectory(anchor, c.anchor);
    require(flock(socket.n, LOCK_EX | LOCK_NB) == 0);
    for (auto dir : {ledger.n, anchor.n}) {
        struct stat st{};
        require(fstat(dir, &st) == 0 && (st.st_mode & 07777) == 0700);
    }
    // Provisioning is an explicit, one-time commissioning action. Refuse partial initialization.
    if (c.provision)
        require(std::filesystem::is_empty(c.ledger) && std::filesystem::is_empty(c.anchor));
    else {
        struct stat st{};
        require(fstatat(ledger.n, "ledger.db", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) &&
                st.st_uid == geteuid() && st.st_nlink == 1 && !(st.st_mode & 077));
    }
}
Config load(const std::string &path) {
    auto v = parseJson(readFile(path, false), 4096);
    std::set<std::string> keys{"stationId", "ledgerDir", "anchorDir", "socketPath", "hmacKeyFile",
        "allowedUids", "allowedPeers", "conflictGraph", "adapterMode", "provisionEmpty", "haWitness",
        "upsGuard", "commissioningFile", "southboundBindings"};
    for (const auto &m : v.asObject().values) {
        require(keys.erase(m.key));
        // Binding limits allow fractional numbers. Exact fields() + scalar type checks there
        // reject duplicates; preserve the integer-only canonical validator everywhere else.
        if (m.key != "southboundBindings")
            canonicalJson(*m.value);
    }
    Config c;
    c.station = id(v, "stationId");
    c.ledger = text(v, "ledgerDir");
    c.anchor = text(v, "anchorDir");
    c.socket = text(v, "socketPath");
    c.key = readFile(text(v, "hmacKeyFile"), true);
    if (auto ups = v.find("upsGuard")) {
        fields(*ups, {"dataDir", "runDir"});
        c.ups.emplace(text(*ups, "dataDir"), text(*ups, "runDir"));
    }
    if (auto ha = v.find("haWitness")) {
        fields(*ha, {"socketPath", "hmacKeyFile"});
        require(readFile(text(*ha, "hmacKeyFile"), true) != c.key);
        c.witness.emplace(c.station, text(*ha, "socketPath"), "ccu", text(*ha, "hmacKeyFile"));
    }
    c.provision = v.find("provisionEmpty") && field(v, "provisionEmpty").asBool();
    c.mode = v.find("adapterMode") ? text(v, "adapterMode") : "dryRun";
    c.loopback = c.mode == "loopbackSim";
    if (c.mode != "mpstControlled")
        require((c.mode == "dryRun" || c.loopback) && !v.find("southboundBindings") && !v.find("commissioningFile"));
    std::set<uid_t> uids;
    for (auto &u : field(v, "allowedUids").asArray().values) {
        auto n = u->asNumber();
        require(u->isUnsignedIntegerToken() && n < UINT32_MAX && uids.insert(static_cast<uid_t>(n)).second);
    }
    for (auto &p : field(v, "allowedPeers").asArray().values) {
        fields(*p, {"peerId", "uid", "gid"});
        uid_t uid = integer(*p, "uid", UINT32_MAX - 1);
        gid_t gid = integer(*p, "gid", UINT32_MAX - 1);
        require(uids.count(uid) && c.peers.emplace(id(*p, "peerId"), std::make_pair(uid, gid)).second);
    }
    require(!c.peers.empty() && c.peers.size() <= 128);
    const auto &graph = field(v, "conflictGraph");
    fields(graph, {"mappingEpoch", "resources", "couplings"});
    auto epoch = integer(graph, "mappingEpoch");
    require(epoch > 0);
    c.digest = ota_query_detail::sha256Hex(canonicalJson(graph));
    if (c.mode == "mpstControlled") {
        const auto &list = field(v, "southboundBindings");
        require(text(v, "commissioningFile") != text(v, "hmacKeyFile"));
        c.digest = ota_query_detail::sha256Hex(pack({c.mode, c.digest, maintenance_v2::toJson(list)}));
    }
    c.epoch = epoch;
    c.graph = ConflictGraph(epoch, c.digest);
    for (auto &item : field(graph, "resources").asArray().values) {
        auto key = resource(c.station, *item);
        require(c.resources.insert(key).second);
        c.graph.add(key);
    }
    require(!c.resources.empty());
    for (auto &edge : field(graph, "couplings").asArray().values) {
        auto &pair = edge->asArray().values;
        require(pair.size() == 2);
        auto a = resource(c.station, *pair[0]), b = resource(c.station, *pair[1]);
        require(c.resources.count(a) && c.resources.count(b));
        c.graph.couple(a, b);
    }
    if (c.mode == "mpstControlled")
        c.mpst = std::make_shared<StationCcuMpstAdapter>(c.station, c.epoch, c.digest,
            text(v, "commissioningFile"), c.resources, bindings(c.station, field(v, "southboundBindings")));
    preflight(c);
    return c;
}

// This adapter owns no field-bus handle, queues or retries. Proofs refer only to attempts that
// actually entered this process's simulator. After a crash missing evidence stays unknown.
struct Simulation final : IPhysicalWriteAdapter {
    explicit Simulation(bool simulate) : loopback(simulate) {}
    struct Record {
        PhysicalAttempt attempt;
        std::string receipt, stable;
    };
    const bool loopback;
    std::map<CcuId, Record> records;
    bool controlledCancellation() const override { return true; }
    bool hiddenQueueOrRetry() const override { return false; }
    void dispatch(const PhysicalAttempt &a) override {
        auto prefix = loopback ? "sim-" : "dry-";
        Record r{a, prefix + maintenance_v2::toHex(randomBytes(16)), {}};
        require(records.emplace(a.txId, r).second);
    }
    CcuDrainReport cancelUndeliveredAndJoin() override { return {true, {}, {}, {}}; }
    bool verifyTerminalAndDrain(const PhysicalAttempt &a, const ReconciliationEvidence &e) override {
        const auto &r = records.at(a.txId);
        return e.kind == EvidenceKind::MatchedTerminalReceipt && e.txId == a.txId &&
               e.attemptNo == r.attempt.attemptNo && e.proof == r.receipt && a.term == r.attempt.term &&
               a.deviceCommandSeq == r.attempt.deviceCommandSeq && e.deviceCommandSeq == a.deviceCommandSeq &&
               e.result == (loopback ? TerminalResult::Executed : TerminalResult::ProvenNotSent);
    }
    bool verifyClosedLoop(CcuId tx, bool abort, const std::string &proof) override {
        return loopback && !abort && !proof.empty() && records.at(tx).stable == proof;
    }
};
CcuIpcReply result(bool ok, const std::string &data = "{}", const char *error = "gate-denied") {
    return {ok, ok ? "" : error, data};
}
void appendEvidence(Writer &out, const MpstEvidence &e, const CcuLedgerRow &row) {
    out.field("commandId", e.commandId).fieldInt("deliveredMonoMs", e.deliveredMonoMs)
        .field("receiptStatus", e.receiptStatus).field("readbackStatus", e.readbackStatus)
        .field("rollbackCommandId", e.rollbackCommandId).field("rollbackStatus", e.rollbackStatus);
    if (e.receiptStatus == "succeeded")
        out.field("receipt", e.commandId);
    if (e.readbackValue)
        out.field("readbackValue", maintenance_v2::number(*e.readbackValue));
    if (e.rollbackReadbackValue)
        out.field("rollbackReadbackValue", maintenance_v2::number(*e.rollbackReadbackValue));
    if (!e.closedLoopProof.empty()) {
        out.field("closedLoopProof", e.closedLoopProof);
        if (e.readbackStatus == "matched")
            out.field("stable", e.closedLoopProof);
    }
    if (row.state == "Completed" && row.reason == "pcc-stable" && row.evidence == e.closedLoopProof)
        out.field("closedLoopStatus", "ConfirmedStable");
}
class Host {
    const Config &config;
    const volatile std::sig_atomic_t &stopping;
    std::shared_ptr<FileMonotonicAnchor> anchor;
    std::shared_ptr<Simulation> adapter;
    StationPermitClient clock{1};
    CcuAuthority lease;
    StationCcuEgressGate gate;
    std::int64_t handoffDeadline = INT64_MAX;

    // Server-issued, local simulation lease and short-lived P0 clock permit. No caller-supplied
    // fencing, protection, freshness or device evidence booleans are accepted on the wire.
    // The coordinator is not the authority. In HA mode independently check the live third vote
    // at admission and again at dispatch; even a delayed authenticated old peer cannot reopen.
    std::int64_t liveUntil() const {
        auto until = lease.leaseUntilMonoMs;
        if (config.ups)
            until = std::min(until, config.ups->liveUntil());
        if (!config.witness || !until)
            return until;
        auto g = config.witness->request("query");
        return g && g->live(lease.ownerId, lease.term) ? std::min(g->untilMonoMs, until) : 0;
    }
    CcuPermit permit() {
        CcuPermit p;
        auto now = stationMonotonicMs();
        const auto until = liveUntil();
        if (stopping || now >= until)
            return p;
        p.exclusiveLease = lease;
        p.fencingEffective = p.protectionAllows = true;
        p.safety.network.allowNewCommands = p.safety.ups.allowNewDispatch = true;
        p.safety.network.dataStale = p.safety.ups.watchdogBlocked = false;
        p.safetyUntilMonoMs = std::min<std::int64_t>(now + 75, until);
        p.clock = clock.acquire(lease.clockEpoch, 0, [](const auto &req) { return StationPermitReply{req, 75}; });
        return p;
    }
    bool approved(const CcuIntent &i) const {
        return i.subjectId == lease.ownerId && i.steps.empty() && config.resources.count(i.command.resource) &&
               i.commandDeadlineMonoMs <= lease.leaseUntilMonoMs && std::isfinite(i.command.target) &&
               (!config.mpst || config.mpst->approves(i.command));
    }
    CcuIpcReply command(const std::string &peer, const JsonValue &v, bool selecting) {
        if (v.find("mappingEpoch")) {
            fields(v, {"term", "intent", selecting ? "ttlMs" : "selectId", "stationId", "mappingEpoch"});
            require(id(v, "stationId") == config.station && CcuId(integer(v, "mappingEpoch")) == config.epoch);
        } else if (selecting)
            fields(v, {"term", "intent", "ttlMs"});
        else
            fields(v, {"term", "intent", "selectId"});
        if (lease.ownerId != peer || number(text(v, "term")) != lease.term)
            return result(false, "{}", "not-owner");
        const auto &intent = field(v, "intent");
        fields(intent, {"sessionId", "resource", "target", "qualifier", "deadlineMonoMs"});
        CcuIntent i;
        i.subjectId = peer;
        i.sessionId = id(intent, "sessionId");
        i.source = config.mode;
        i.command.resource = resource(config.station, field(intent, "resource"));
        i.command.qualifier = integer(intent, "qualifier", UINT32_MAX);
        i.commandDeadlineMonoMs = integer(intent, "deadlineMonoMs");
        std::istringstream target(text(intent, "target"));
        target.imbue(std::locale::classic());
        require((target >> std::noskipws >> i.command.target) && target.eof() && std::isfinite(i.command.target));
        if (selecting) {
            auto selection = gate.select(lease, i, integer(v, "ttlMs", 10000));
            return result(selection != 0, Writer().beginObject().field("selectId", std::to_string(selection)).endObject().text());
        }
        auto tx = gate.execute(number(text(v, "selectId")), lease, i);
        if (!tx)
            return result(false);
        handoffDeadline = i.commandDeadlineMonoMs;
        auto sent = gate.dispatch(tx, lease, std::to_string(tx));
        handoffDeadline = INT64_MAX;
        return result(sent, Writer().beginObject().field("txId", std::to_string(tx)).endObject().text(),
                      "not-dispatched-query-tx");
    }

  public:
    Host(const Config &c, const volatile std::sig_atomic_t &stop, std::shared_ptr<FileMonotonicAnchor> a)
        : config(c), stopping(stop), anchor(std::move(a)), adapter(c.mpst ? nullptr : std::make_shared<Simulation>(c.loopback)),
          gate(c.ledger, c.station, c.graph,
               {stationMonotonicMs, [this](const auto &) { return permit(); },
                [this](const auto &, const auto &i) { return approved(i); }}, anchor, c.provision) {
        require(gate.healthy());
        if (c.mpst) {
            c.mpst->arm(c.ledger, [this](CcuId term) {
                const auto until = std::min(liveUntil(), handoffDeadline);
                return !stopping && gate.isOpen() && term == lease.term && until > stationMonotonicMs();
            });
            require(gate.registerAdapter(c.mpst));
        } else
            require(gate.registerAdapter(adapter));
    }
    void tick() {
        if (gate.isOpen() && stationMonotonicMs() >= liveUntil())
            require(close());
        if (config.mpst) {
            // The watchdog may need a safety handoff without any new client request.
            if (gate.isOpen() && !gate.permits(lease))
                require(close());
            config.mpst->tick();
        }
    }
    bool close() {
        lease = {};
        clock.invalidate();
        return gate.revoke();
    }
    CcuIpcReply handle(const std::string &peer, const std::string &op, const JsonValue &v) {
        tick();
        if (op == "health") {
            fields(v, {});
            gate.permits(lease); // verify the live witness even when closed
            if (!gate.healthy())
                return result(false, "{\"healthy\":false}", "storage-unavailable");
            auto w = anchor->read().value();
            Writer info;
            info.beginObject();
            if (config.ups)
                info.fieldBool("upsBlocked", !config.ups->liveUntil());
            if (config.witness)
                info.fieldBool("haWitness", true);
            return result(true, info.fieldBool("healthy", true).fieldBool("open", gate.isOpen())
                .field("term", std::to_string(w.term)).field("logSeq", std::to_string(w.logSeq))
                .field("stationId", config.station).fieldInt("mappingEpoch", config.epoch).field("adapterMode", config.mode)
                .endObject().text());
        }
        if (op == "open") {
            if (v.find("mappingEpoch")) {
                fields(v, {"term", "stationId", "mappingEpoch"});
                require(id(v, "stationId") == config.station && CcuId(integer(v, "mappingEpoch")) == config.epoch);
            } else
                fields(v, {"term"});
            if (gate.isOpen())
                return result(false);
            auto term = number(text(v, "term"));
            lease = {term, term, config.epoch, 1, peer, randomBytes(32), config.digest,
                     config.witness ? INT64_MAX : stationMonotonicMs() + 30000};
            if (!gate.open(lease)) {
                lease = {};
                return result(false);
            }
            return result(true, Writer().beginObject().fieldInt("leaseUntilMonoMs", liveUntil())
                .endObject().text());
        }
        if (op == "close") {
            fields(v, {"term"});
            return result(lease.ownerId == peer && lease.term == number(text(v, "term")) && close());
        }
        if (op == "select" || op == "submit")
            return command(peer, v, op == "select");
        auto tx = number(text(v, "txId"));
        if (op == "query") {
            fields(v, {"txId"});
            auto r = gate.query(tx);
            if (!r)
                return result(false, "{}", "unknown-transaction-or-unhealthy");
            Writer out;
            out.beginObject().field("state", r->state).field("term", std::to_string(r->term))
                .field("attemptNo", std::to_string(r->attemptNo)).field("reason", r->reason)
                .field("txId", std::to_string(tx)).field("deviceCommandSeq", r->deviceCommandSeq);
            if (config.mpst) {
                if (auto e = config.mpst->query(tx))
                    appendEvidence(out, *e, *r);
            } else {
                auto it = adapter->records.find(tx);
                if (it != adapter->records.end())
                    out.field("receipt", it->second.receipt).field("stable", it->second.stable);
            }
            return result(true, out.endObject().text());
        }
        if (config.witness || config.mpst) {
            auto row = gate.query(tx);
            require(row && lease.ownerId == peer && row->term == lease.term && gate.permits(lease));
        }
        if (op == "reconcile") {
            fields(v, {"txId", "attemptNo", "deviceCommandSeq", "proof"});
            ReconciliationEvidence evidence{EvidenceKind::MatchedTerminalReceipt, tx, number(text(v, "attemptNo")),
                (config.loopback || config.mpst) ? TerminalResult::Executed : TerminalResult::ProvenNotSent,
                id(v, "deviceCommandSeq"), id(v, "proof")};
            auto code = gate.reconcile(tx, evidence);
            if (code && config.loopback)
                adapter->records.at(tx).stable = "stable-" + maintenance_v2::toHex(randomBytes(16));
            else if (code && adapter)
                adapter->records.erase(tx);
            return result(bool(code), Writer().beginObject().fieldInt("code", static_cast<int>(code.code))
                          .endObject().text(), "reconciliation-denied");
        }
        if (op == "finish") {
            fields(v, {"txId", "proof"});
            bool done = gate.finish(tx, false, id(v, "proof"));
            if (done && adapter)
                adapter->records.erase(tx);
            return result(done);
        }
        return result(false, "{}", "unsupported-operation");
    }
};
} // namespace
int runStationCcuGate(const std::string &path, bool validate, bool once,
                      const volatile std::sig_atomic_t &stopping) {
    auto c = load(path);
    auto anchor = std::make_shared<FileMonotonicAnchor>(c.anchor);
    if (!c.provision)
        require(anchor->read().value().stationId == c.station);
    if (validate)
        return 0;
    Host host(c, stopping, anchor);
    ccu_ipc::serve(c.socket, c.peers, c.key, [&](const auto &peer, const auto &op, const auto &body) {
        return host.handle(peer, op, body);
    }, once, stopping, [&] { host.tick(); });
    return host.close() ? 0 : 1;
}
} // namespace edge_gateway
