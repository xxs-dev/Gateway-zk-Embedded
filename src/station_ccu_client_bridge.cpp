#include "edge_gateway/station_ccu_client_bridge.hpp"
#include "station_ccu_ipc_internal.hpp"
#include "ota_query_sha256.hpp"
#include <algorithm>
#include <cmath>
#include <cerrno>
#include <sched.h>
#include <semaphore.h>
#include <thread>

namespace edge_gateway {
namespace {
using namespace ccu_ipc;
using maintenance_v2::Writer;
const std::map<ControlDimension, std::string> dimensions{
    {ControlDimension::ActivePower, "ActivePower"}, {ControlDimension::ReactivePower, "ReactivePower"},
    {ControlDimension::Breaker, "Breaker"}, {ControlDimension::Mode, "Mode"},
    {ControlDimension::ProtectionDomain, "ProtectionDomain"}};
PhysicalResourceKey binding(const JsonValue &v, const std::string &station) {
    fields(v, {"physicalDeviceId", "controlDimension"});
    for (auto &d : dimensions)
        if (d.second == text(v, "controlDimension"))
            return {station, id(v, "physicalDeviceId"), d.first};
    throw std::invalid_argument("invalid CCU resource");
}
StationCcuResult denied() { return {I104Outcome::Failed, 0, 0, "Rejected"}; }
struct Rejected {};
struct Uncertain {};
} // namespace
struct StationCcuAsyncBridge::Impl {
    const std::string station, peer, key, approval, term;
    const std::string approvedBytes, keyDigest;
    std::string context, mode, proxyPath;
    std::optional<ProxyPeer> proxyPeer;
    CcuId epoch;
    const int ttl, timeout;
    bool opened = false, attempted = false;
    std::set<PhysicalResourceKey> allowed;
    StationCcuIpcClient client;
    using Job = std::packaged_task<StationCcuResult()>;
    // Producers never contend with the worker. A concurrent second producer fails closed.
    std::mutex producer;
    std::array<Job, capacity> jobs;
    std::atomic<std::uint64_t> head{0}, tail{0};
    std::atomic<bool> stopping{false};
    sem_t ready{};
    std::thread worker;

    Impl(const JsonValue &v, std::string name, const I104Mapping *mapping, bool validateOnly)
        : station(std::move(name)), peer(id(v, "peerId")), key(text(v, "hmacKeyFile")),
          approval(text(v, "commissioningFile")), term(std::to_string(integer(v, "term"))),
          approvedBytes(readFile(approval, true)), keyDigest(ota_query_detail::sha256Hex(readFile(key, true))),
          ttl(v.find("selectTtlMs") ? integer(v, "selectTtlMs", 10000) : 1000),
          timeout(v.find("timeoutMs") ? integer(v, "timeoutMs", 10000) : 1000),
          client(text(v, "socketPath"), peer, key, timeout) {
        canonicalJson(v);
        require(identifier(station) && term != "0" && key != approval && ttl && timeout);
        Fd parent;
        checkSocketPath(text(v, "socketPath"), parent);
        auto grant = parseJson(approvedBytes, 32);
        canonicalJson(grant);
        epoch = integer(grant, "mappingEpoch");
        require(epoch && id(grant, "stationId") == station);
        if (mapping) {
            if (v.find("proxySocketPath") || v.find("proxyPeer")) {
                fields(v, {"socketPath", "peerId", "hmacKeyFile", "commissioningFile", "term", "selectTtlMs",
                           "timeoutMs", "commandMap", "proxySocketPath", "proxyPeer"});
                fields(grant, {"stationId", "mappingEpoch", "peerSecurityContext", "proxyPeer", "proxySocketPath"});
                proxyPath = text(v, "proxySocketPath");
                require(proxyPath == text(grant, "proxySocketPath"));
                Fd local;
                checkSocketPath(proxyPath, local);
                const auto &remote = text(v, "socketPath");
                require(proxyPath.substr(0, proxyPath.rfind('/')) != remote.substr(0, remote.rfind('/')));
                const auto &proxy = field(v, "proxyPeer");
                const auto &approvedProxy = field(grant, "proxyPeer");
                fields(proxy, {"uid", "gid"});
                fields(approvedProxy, {"uid", "gid"});
                const auto uid = integer(proxy, "uid", UINT32_MAX - 1);
                const auto gid = integer(proxy, "gid", UINT32_MAX - 1);
                require(uid == integer(approvedProxy, "uid", UINT32_MAX - 1) &&
                        gid == integer(approvedProxy, "gid", UINT32_MAX - 1));
                proxyPeer = ProxyPeer{static_cast<std::uint32_t>(uid), static_cast<std::uint32_t>(gid)};
            } else {
                fields(v, {"socketPath", "peerId", "hmacKeyFile", "commissioningFile", "term", "selectTtlMs",
                           "timeoutMs", "commandMap"});
                fields(grant, {"stationId", "mappingEpoch", "peerSecurityContext"});
            }
            context = text(grant, "peerSecurityContext");
            require(context.size() <= 512 && context.find('\0') == context.npos &&
                    context.find(":object_r:") != context.npos && context.find("unlabeled") == context.npos &&
                    context.find("unconfined") == context.npos && epoch == mapping->generation);
            const auto &map = field(v, "commandMap");
            std::set<unsigned> seen;
            for (auto &entry : mapping->points) {
                const auto &p = entry.second;
                if (!p.command()) continue;
                const auto &catalog = mapping->catalog.at(p.commandRef);
                auto resource = binding(field(map, std::to_string(p.ioa).c_str()), station);
                require(seen.insert(p.ioa).second && !(resource < catalog.resource) &&
                        !(catalog.resource < resource) && ttl <= catalog.selectTtlMs);
                allowed.insert(resource);
            }
            require(!seen.empty() && seen.size() == map.asObject().values.size());
        } else {
            fields(grant, {"stationId", "mappingEpoch"});
            std::set<std::string> keys{"socketPath", "peerId", "hmacKeyFile", "commissioningFile", "term",
                                       "selectTtlMs", "timeoutMs", "resource"};
            for (auto &item : v.asObject().values) require(keys.erase(item.key));
            auto r = binding(field(v, "resource"), station);
            require(r.controlDimension == ControlDimension::ActivePower ||
                    r.controlDimension == ControlDimension::ReactivePower);
            allowed.insert(r);
        }
        if (validateOnly) {
            stopping.store(true);
            return;
        }
        // Never inherit FIFO/RR scheduling for transport work.
        require(sched_getscheduler(0) == SCHED_OTHER && sem_init(&ready, 0, 0) == 0);
        try {
            worker = std::thread([this] {
                for (;;) {
                    while (sem_wait(&ready) < 0)
                        if (errno != EINTR) std::terminate();
                    auto pos = tail.load();
                    if (pos == head.load()) return; // final shutdown token, all jobs drained
                    auto job = std::move(jobs[pos % capacity]);
                    tail.store(pos + 1);
                    job();
                }
            });
        } catch (...) {
            sem_destroy(&ready);
            throw;
        }
    }
    ~Impl() {
        if (!worker.joinable()) return;
        stopping.store(true);
        sem_post(&ready);
        worker.join();
        sem_destroy(&ready);
    }
    Result enqueue(Job job) {
        std::unique_lock<std::mutex> lock(producer, std::try_to_lock);
        if (!lock || stopping.load()) return {};
        auto pos = head.load();
        if (pos - tail.load() >= capacity) return {};
        auto result = job.get_future();
        jobs[pos % capacity] = std::move(job);
        head.store(pos + 1);
        sem_post(&ready);
        return result;
    }
    JsonValue exchange(const std::string &op, const std::string &body, const Live &live = {},
                       std::int64_t deadline = INT64_MAX) {
        auto authorized = [&] {
            try {
                return readFile(approval, true) == approvedBytes &&
                       ota_query_detail::sha256Hex(readFile(key, true)) == keyDigest && (!live || live());
            } catch (...) {
                return false;
            }
        };
        if (!authorized()) throw Rejected{};
        auto reply = client.call(op, body, live ? Live(authorized) : Live{}, deadline);
        if (reply.error == "revoked-before-send") throw Rejected{};
        if (reply.payload.empty() || reply.error == "not-dispatched-query-tx") throw Uncertain{};
        if (!reply.ok) throw Rejected{};
        return parseJson(reply.payload);
    }
    void open(const Live &live) {
        if (opened) return;
        if (attempted) throw Rejected{}; // no automatic lease reopening, even after an ambiguous exchange
        attempted = true;
        auto health = exchange("health", "{}");
        require(id(health, "stationId") == station && CcuId(integer(health, "mappingEpoch")) == epoch);
        mode = id(health, "adapterMode");
        exchange("open", Writer().beginObject().field("term", term).field("stationId", station)
            .fieldInt("mappingEpoch", epoch).endObject().text(), live);
        opened = true;
    }
    JsonValue query(CcuId tx, const Live &live = {}, std::int64_t deadline = INT64_MAX) {
        auto v = exchange("query", Writer().beginObject().field("txId", std::to_string(tx)).endObject().text(),
                          live, deadline);
        require(text(v, "term") == term && number(text(v, "txId")) == tx);
        return v;
    }
    void settle(StationCcuResult &result, std::int64_t deadline, const Live &settlement) {
        const auto tx = std::to_string(result.txId);
        const Live live = [&] {
            return !stopping.load() && stationMonotonicMs() < deadline && (!settlement || settlement());
        };
        if (!live()) return;
        auto inspect = [&] { return query(result.txId, live, deadline); };
        auto v = inspect();
        // Only query may repeat. Never fabricate evidence or replay a state-changing operation.
        auto waitEvidence = [&](const char *name) {
            while (!v.find(name) || text(v, name).empty()) {
                const auto remaining = deadline - stationMonotonicMs();
                if (mode != "mpstControlled" || remaining <= 0 || !live()) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min<std::int64_t>(25, remaining)));
                v = inspect();
            }
            return true;
        };
        if (!waitEvidence("receipt")) return;
        exchange("reconcile", Writer().beginObject().field("txId", tx).field("attemptNo", text(v, "attemptNo"))
            .field("deviceCommandSeq", id(v, "deviceCommandSeq")).field("proof", id(v, "receipt")).endObject().text(),
            live, deadline);
        v = inspect();
        result.state = text(v, "state");
        if (mode == "dryRun") {
            result.outcome = I104Outcome::Failed;
            return;
        }
        if (!waitEvidence("stable")) return;
        exchange("finish", Writer().beginObject().field("txId", tx).field("proof", id(v, "stable")).endObject().text(),
                 live, deadline);
        v = inspect();
        result.state = text(v, "state");
        if (result.state == "Completed" && text(v, "reason") == "pcc-stable" && live())
            result.outcome = I104Outcome::Executed;
    }
    Result request(CcuIntent i, int window, CcuId selection, bool execute, Live live, Live settlement = {},
                   std::int64_t settleDeadlineMs = 0) {
        if (!live || !allowed.count(i.command.resource) || i.subjectId != peer || !identifier(i.sessionId) ||
            !i.steps.empty() || !std::isfinite(i.command.target) || window <= 0) return {};
        return enqueue(Job([this, i = std::move(i), window, selection, execute, live = std::move(live),
                            settlement = std::move(settlement), settleDeadlineMs] {
            StationCcuResult result;
            try {
                auto valid = [&] { return live() && stationMonotonicMs() < i.commandDeadlineMonoMs; };
                if (!valid()) return denied();
                open(valid);
                auto &r = i.command.resource;
                Writer msg;
                msg.beginObject().field("term", term).field("stationId", station).fieldInt("mappingEpoch", epoch)
                    .key("intent").beginObject().field("sessionId", i.sessionId).key("resource").beginObject()
                    .field("physicalDeviceId", r.physicalDeviceId).field("controlDimension", dimensions.at(r.controlDimension))
                    .endObject().field("target", maintenance_v2::number(i.command.target)).fieldInt("qualifier", i.command.qualifier)
                    .fieldInt("deadlineMonoMs", i.commandDeadlineMonoMs).endObject();
                result.selectId = selection;
                if (!selection) {
                    auto select = msg;
                    auto v = exchange("select", select.fieldInt("ttlMs", std::min(ttl, window)).endObject().text(), valid);
                    result.selectId = number(text(v, "selectId"));
                    require(result.selectId);
                }
                if (!execute) {
                    result.outcome = I104Outcome::Executed;
                    return result;
                }
                auto v = exchange("submit", msg.field("selectId", std::to_string(result.selectId)).endObject().text(), valid);
                result.txId = number(text(v, "txId"));
                require(result.txId);
                const auto now = stationMonotonicMs();
                // No authenticated admission timestamp. A late response cannot start settlement.
                if (settlement && now >= i.commandDeadlineMonoMs) return result;
                const auto until = settleDeadlineMs ? settleDeadlineMs : i.commandDeadlineMonoMs;
                settle(result, std::min(until, now + timeout), settlement);
            } catch (const Rejected &) {
                if (!result.txId) return denied();
            } catch (...) { /* ambiguous: do not submit again */ }
            return result;
        }));
    }
};
StationCcuAsyncBridge::StationCcuAsyncBridge(const JsonValue &v, const std::string &s, const I104Mapping *m,
                                               bool validateOnly)
    : impl_(std::make_unique<Impl>(v, s, m, validateOnly)) {}
StationCcuAsyncBridge::~StationCcuAsyncBridge() = default;
StationCcuAsyncBridge::Result StationCcuAsyncBridge::select(CcuIntent i, int ttl, Live live) {
    return impl_->request(std::move(i), ttl, 0, false, std::move(live));
}
StationCcuAsyncBridge::Result StationCcuAsyncBridge::operate(CcuIntent i, CcuId selection, Live live) {
    if (!selection) return {};
    return impl_->request(std::move(i), impl_->ttl, selection, true, std::move(live));
}
int StationCcuAsyncBridge::timeoutMs() const { return impl_->timeout; }
StationCcuAsyncBridge::Result StationCcuAsyncBridge::dispatch(CcuIntent i, Live live, Live settlement,
                                                            std::int64_t settleDeadlineMs) {
    if (!impl_->context.empty()) return {}; // IEC must present the original SBO selection
    if (settleDeadlineMs && !settlement) return {};
    return impl_->request(std::move(i), impl_->ttl, 0, true, std::move(live), std::move(settlement), settleDeadlineMs);
}
StationCcuAsyncBridge::Result StationCcuAsyncBridge::query(CcuId tx) {
    return impl_->enqueue(Impl::Job([impl = impl_.get(), tx] {
        StationCcuResult result;
        result.txId = tx;
        try {
            auto v = impl->query(tx);
            result.state = text(v, "state");
            if (result.state == "Completed" && text(v, "reason") == "pcc-stable") result.outcome = I104Outcome::Executed;
            if (result.state == "Rejected" || result.state == "ProvenNotSent") result.outcome = I104Outcome::Failed;
        } catch (...) {}
        return result;
    }));
}
const std::set<PhysicalResourceKey> &StationCcuAsyncBridge::resources() const { return impl_->allowed; }
const std::string &StationCcuAsyncBridge::peerId() const { return impl_->peer; }
const std::string &StationCcuAsyncBridge::securityContext() const { return impl_->context; }
void StationCcuAsyncBridge::configureProxy(I104Listener &listener) const {
    require(!impl_->context.empty() && readFile(impl_->approval, true) == impl_->approvedBytes);
    listener.proxySocketPath = impl_->proxyPath;
}
const std::string &StationCcuAsyncBridge::proxySocketPath() const { return impl_->proxyPath; }
std::optional<StationCcuAsyncBridge::ProxyPeer> StationCcuAsyncBridge::proxyPeer() const {
    return impl_->proxyPeer;
}
CcuId StationCcuAsyncBridge::mappingEpoch() const { return impl_->epoch; }
} // namespace edge_gateway
