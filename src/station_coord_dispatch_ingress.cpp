#include "edge_gateway/station_coord_dispatch_ingress.hpp"
#include "station_daemon.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <future>
#include <sched.h>
#include <sys/utsname.h>
#include <thread>
#include <utility>

namespace edge_gateway {
namespace {
using namespace ccu_ipc;
using maintenance_v2::Writer;
constexpr AgcNs nsPerMs = 1000000;
constexpr unsigned empty = 3;
struct Snapshot {
    AgcRtCommand command;
    ClockUsagePermit permit;
};
struct Slot {
    std::atomic<int> readers{0}; // -1 while the single writer owns this unpublished slot
    Snapshot data;
};
static_assert(std::atomic<int>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free);
double power(const JsonValue &body, const char *name) {
    const auto &token = text(body, name);
    auto value = parseJson(token, 1).asNumber();
    require(std::isfinite(value) && std::abs(value) <= 1e12 && maintenance_v2::number(value) == token);
    return value;
}
std::string directory(const std::string &path) { return path.substr(0, path.rfind('/')); }
void verifyBoard(const std::string &path, const std::string &station, const std::string &key) {
    // readFile pins each path component and checks ownership against the effective uid.
    // Also disallow a sticky, writable leaf directory (allowed for ancestors such as /tmp).
    require(geteuid() == 0);
    Fd parent;
    openDirectory(parent, directory(path), false);
    struct stat st{};
    require(!fstat(parent.n, &st) && !(st.st_mode & 022));
    const auto bytes = readFile(path, true);
    const auto board = parseJson(bytes, 16);
    fields(board, {"stationId", "machine", "kernelRelease", "maxJitterUs", "hmacSha256"});
    utsname host{};
    require(canonicalJson(board) == bytes && !uname(&host) && id(board, "stationId") == station &&
            text(board, "machine") == host.machine && text(board, "kernelRelease") == host.release &&
            integer(board, "maxJitterUs", 5000) > 0);
    JsonValue::Object signedFields;
    for (const auto &member : board.asObject().values)
        if (member.key != "hmacSha256") signedFields.values.push_back(member);
    const auto message = canonicalJson(JsonValue::makeObject(std::move(signedFields)));
    require(equalTag(mac(key, message), text(board, "hmacSha256")));
}
} // namespace

struct StationCoordDispatchIngress::Impl {
    const std::string path, keyFile, approval, key, approved;
    bool qualified = false;
    Peers peers;
    Fd ledger;
    std::shared_ptr<StationClockGuard> guard;
    std::unique_ptr<StationTimeCollector> collector;
    std::thread server, clockWorker, sampleWorker;
    std::atomic<bool> stop{false};
    std::array<Slot, empty> slots{};
    std::atomic<unsigned> current{empty};
    CcuId trace = 0, lease = 0, revoked = 0;
    std::string owner;

    Impl(const JsonValue &v, const JsonValue &gate, const std::string &station, CcuId mapping,
         std::shared_ptr<StationClockGuard> clock)
        : path(text(v, "socketPath")), keyFile(text(v, "hmacKeyFile")), approval(text(v, "commissioningFile")),
          key(readFile(keyFile, true)), approved(readFile(approval, true)), guard(std::move(clock)) {
        canonicalJson(v);
        fields(v, {"socketPath", "hmacKeyFile", "commissioningFile", "allowedPeers"});
        Fd parent;
        checkSocketPath(path, parent);
        require(directory(path) != directory(text(gate, "socketPath")) && keyFile != approval &&
                key != readFile(text(gate, "hmacKeyFile"), true) &&
                approval != text(gate, "commissioningFile") && keyFile != text(gate, "commissioningFile") &&
                approval != text(gate, "hmacKeyFile"));
        auto grant = parseJson(approved, 1024);
        canonicalJson(grant);
        fields(grant, {"stationId", "mappingEpoch", "allowedPeers", "clockEpochLedger"});
        require(mapping && id(grant, "stationId") == station && CcuId(integer(grant, "mappingEpoch")) == mapping &&
                canonicalJson(field(grant, "allowedPeers")) == canonicalJson(field(v, "allowedPeers")));
        for (auto &p : field(v, "allowedPeers").asArray().values) {
            fields(*p, {"peerId", "uid", "gid"});
            uid_t uid = integer(*p, "uid", UINT32_MAX - 1);
            gid_t gid = integer(*p, "gid", UINT32_MAX - 1);
            require(peers.emplace(id(*p, "peerId"), std::make_pair(uid, gid)).second);
        }
        require(!peers.empty() && peers.size() <= 128);
        const auto &counter = text(grant, "clockEpochLedger");
        require(counter != approval && counter != keyFile && counter != text(gate, "commissioningFile") &&
                counter != text(gate, "hmacKeyFile"));
        daemon::ledgerFile(ledger, counter);
        nextIncarnation(); // --validate must reject an exhausted ledger without modifying it
    }
    off_t nextIncarnation() const {
        struct stat st{};
        require(!fstat(ledger.n, &st) && st.st_size >= 0 && st.st_size < UINT32_MAX);
        return st.st_size + 1;
    }
    ~Impl() {
        stop.store(true);
        current.store(empty);
        if (server.joinable()) server.join();
        if (clockWorker.joinable()) clockWorker.join();
        if (sampleWorker.joinable()) sampleWorker.join();
    }
    // Bounded reader pin. No allocation, I/O, mutex or guard snapshot on the RT path.
    Snapshot read(bool settling = false) noexcept {
        auto i = current.load();
        if (i == empty) return {};
        auto &slot = slots[i];
        auto n = slot.readers.load();
        for (unsigned attempt = 0; attempt < 4; ++attempt) {
            if (n < 0 || n >= 1024) return {};
            if (!slot.readers.compare_exchange_strong(n, n + 1)) continue;
            const auto &cmd = slot.data.command;
            const auto &permit = slot.data.permit;
            const auto now = agcMonotonicNs();
            Snapshot result;
            // Keep the pin through the last identity check so this slot cannot be recycled underneath us.
            if (cmd.trace && now >= cmd.received && now < cmd.deadline && now < cmd.leaseUntil &&
                (settling || now / nsPerMs < permit.deadline()) &&
                guard->localFenceOpen(permit.epoch(), now / nsPerMs) &&
                !stop.load() && current.load() == i)
                result = slot.data;
            slot.readers.fetch_sub(1);
            return result;
        }
        return {};
    }
    void publish(const Snapshot &next) {
        for (unsigned i = 0; i < slots.size(); ++i) {
            auto &slot = slots[i];
            int free = 0;
            if (current.load() == i || !slot.readers.compare_exchange_strong(free, -1)) continue;
            slot.data = next;
            slot.readers.store(0);
            current.store(i);
            return;
        }
        throw std::runtime_error("dispatch readers busy");
    }
    void checkFiles() {
        try {
            require(readFile(approval, true) == approved && readFile(keyFile, true) == key);
        } catch (...) {
            current.store(empty);
            stop.store(true);
            throw;
        }
    }
    CcuIpcReply handle(const std::string &peer, const std::string &op, const JsonValue &v) {
        require(!stop.load());
        checkFiles();
        auto epoch = number(text(v, "leaseEpoch"));
        require(epoch && epoch <= INT64_MAX && epoch >= lease && epoch > revoked);
        if (op == "revoke") {
            fields(v, {"leaseEpoch"});
            current.store(empty);
            revoked = epoch;
            return {true, {}, "{}"};
        }
        fields(v, {"activePowerKw", "reactivePowerKvar", "traceId", "source", "deadlineMonoMs",
                   "leaseEpoch", "permitUntilMonoMs"});
        require(op == "dispatch" && id(v, "source") == peer && (epoch > lease || peer == owner));
        const auto serial = number(text(v, "traceId"));
        require(serial > trace && serial <= INT64_MAX);
        const auto deadline = integer(v, "deadlineMonoMs", INT64_MAX / nsPerMs) * nsPerMs;
        const auto until = integer(v, "permitUntilMonoMs", INT64_MAX / nsPerMs) * nsPerMs;
        const auto p = power(v, "activePowerKw"), q = power(v, "reactivePowerKvar");
        const auto now = agcMonotonicNs();
        require(now > 0 && now < deadline && now < until);
        // A signed dispatch can only shorten local authority. It never asserts clock health.
        const auto permit = guard->grant(guard->challenge());
        require(guard->issuedHere(permit) && guard->usable(permit, permit.epoch()));
        const auto end = agcMonotonicNs();
        require(end < deadline && end < until && end / nsPerMs < permit.deadline());
        auto nextOwner = peer;
        publish({{serial, epoch, now, deadline, until, p, q}, permit});
        trace = serial;
        lease = epoch;
        owner.swap(nextOwner);
        return {true, {}, "{}"};
    }
    void start() {
        require(!server.joinable() && !clockWorker.joinable() && !sampleWorker.joinable() &&
                !stop.load() && sched_getscheduler(0) == SCHED_OTHER);
        checkFiles();
        if (!guard) {
            require(!flock(ledger.n, LOCK_EX | LOCK_NB));
            const auto next = nextIncarnation();
            require(!ftruncate(ledger.n, next) && !fsync(ledger.n));
            guard = std::make_shared<StationClockGuard>(next);
            if (!collector) collector = linuxStationTimeCollector({});
            require(bool(collector));
        }
        if (collector) {
            // A blocking chronyc/pmc probe must never starve the independent 80 ms witness.
            clockWorker = std::thread([this] {
                try {
                    while (!stop.load()) {
                        const auto next = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
                        guard->observeEvents(collector->events());
                        std::this_thread::sleep_until(next);
                    }
                } catch (...) {
                    guard->collectorStopped();
                    stop.store(true);
                }
            });
            sampleWorker = std::thread([this] {
                while (!stop.load()) {
                    const auto next = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
                    guard->poll(*collector);
                    std::this_thread::sleep_until(next);
                }
            });
        }
        std::promise<void> started;
        auto ready = started.get_future();
        server = std::thread([this, signal = std::move(started)]() mutable {
            bool running = false;
            try {
                // Only this worker accesses the signal-compatible flag used by the P4 poll loop.
                volatile std::sig_atomic_t done = 0;
                serve(path, peers, key, [this](const auto &peer, const auto &op, const auto &body) {
                    return handle(peer, op, body);
                }, false, done, [&] {
                    if (stop.load()) {
                        done = 1;
                        return;
                    }
                    checkFiles();
                    if (collector) guard->observeEvents(collector->events());
                    if (!running) {
                        signal.set_value();
                        running = true;
                    }
                });
            } catch (...) {
                if (!running) signal.set_exception(std::current_exception());
            }
            stop.store(true);
            current.store(empty);
        });
        ready.get();
    }
};

bool StationCoordDispatchIngress::enabled(const JsonValue *rt, bool writing) {
    const bool configured = rt && rt->find("dispatchIngress");
    if (rt && rt->find("boardQualificationFile") && !writing)
        throw std::invalid_argument("boardQualificationFile requires commissioned writes");
    if (writing && !configured) throw std::invalid_argument("P0 coord write forbidden");
    return configured;
}
StationCoordDispatchIngress::StationCoordDispatchIngress(const JsonValue &rt, const std::string &station,
                                                         CcuId mapping, std::shared_ptr<StationClockGuard> guard,
                                                         std::unique_ptr<StationTimeCollector> collector)
    : impl_(std::make_unique<Impl>(field(rt, "dispatchIngress"), field(rt, "ccuIpc"), station, mapping,
                                   std::move(guard))) {
    impl_->collector = std::move(collector);
    if (rt.find("boardQualificationFile")) {
        try {
            verifyBoard(text(rt, "boardQualificationFile"), station, impl_->key);
            impl_->qualified = true;
        } catch (...) {
            throw std::invalid_argument("invalid boardQualificationFile");
        }
    }
}
bool StationCoordDispatchIngress::boardQualified() const noexcept { return impl_->qualified; }
StationCoordDispatchIngress::~StationCoordDispatchIngress() = default;
void StationCoordDispatchIngress::start() { impl_->start(); }
std::shared_ptr<StationClockGuard> StationCoordDispatchIngress::clockGuard() const { return impl_->guard; }
AgcRtCommand StationCoordDispatchIngress::command() noexcept { return impl_->read().command; }
ClockUsagePermit StationCoordDispatchIngress::permit() noexcept { return impl_->read().permit; }
bool StationCoordDispatchIngress::authorized(const AgcRtCommand &cmd) noexcept {
    return cmd.trace && cmd.matches(impl_->read().command);
}
bool StationCoordDispatchIngress::settlementCurrent(const AgcRtCommand &cmd) noexcept {
    return cmd.trace && cmd.matches(impl_->read(true).command);
}
StationCoordDispatchClient::StationCoordDispatchClient(std::string path, std::string peer, std::string keyFile)
    : ipc_(std::move(path), std::move(peer), std::move(keyFile)) {}
CcuIpcReply StationCoordDispatchClient::dispatch(const StationCoordDispatch &d) const {
    if (!std::isfinite(d.activePowerKw) || !std::isfinite(d.reactivePowerKvar))
        return {false, "invalid-power", {}};
    return ipc_.call("dispatch", Writer().beginObject()
        .field("activePowerKw", maintenance_v2::number(d.activePowerKw))
        .field("reactivePowerKvar", maintenance_v2::number(d.reactivePowerKvar))
        .field("traceId", std::to_string(d.traceId)).field("source", d.source)
        .fieldInt("deadlineMonoMs", d.deadlineMonoMs).field("leaseEpoch", std::to_string(d.leaseEpoch))
        .fieldInt("permitUntilMonoMs", d.permitUntilMonoMs).endObject().text());
}
CcuIpcReply StationCoordDispatchClient::revoke(std::uint64_t epoch) const {
    return ipc_.call("revoke", Writer().beginObject().field("leaseEpoch", std::to_string(epoch)).endObject().text());
}
} // namespace edge_gateway
