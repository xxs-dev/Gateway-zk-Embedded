#include "edge_gateway/station_ccu_client_bridge.hpp"
#include "../src/station_ccu_ipc_internal.hpp"
#include "station_iec104_fixture.hpp"
#include "station_sample_test_support.hpp"
#include "agc_rt_fixture.hpp"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <filesystem>
#include <fstream>
#include <thread>

#include "edge_gateway/station_coord_dispatch_ingress.hpp"
#include "../src/station_history_codec.hpp"
#include <sys/un.h>
#include <poll.h>
#include <atomic>
#include <cstdlib>
#include <new>
#include <chrono>
#include <cerrno>
#include <limits>
#include <iterator>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

// Count only the actual control thread's window. Link wrapping also covers direct C allocator calls in the static
// library.
thread_local bool counting = false;
thread_local unsigned allocations = 0;
extern "C" void *__real_malloc(size_t);
extern "C" void *__real_calloc(size_t, size_t);
extern "C" void *__real_realloc(void *, size_t);
extern "C" void *__wrap_malloc(size_t n) {
    allocations += counting;
    return __real_malloc(n);
}
extern "C" void *__wrap_calloc(size_t n, size_t s) {
    allocations += counting;
    return __real_calloc(n, s);
}
extern "C" void *__wrap_realloc(void *p, size_t n) {
    allocations += counting;
    return __real_realloc(p, n);
}
void *operator new(size_t n) {
    allocations += counting;
    if (auto p = __real_malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void *operator new[](size_t n) { return ::operator new(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
void operator delete[](void *p, size_t) noexcept { std::free(p); }
namespace {
using namespace edge_gateway;
using namespace ccu_ipc;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
const std::string resource = R"({"physicalDeviceId":"pcs","controlDimension":"ActivePower"})";
const std::string label = "system_u:object_r:station_dispatch_t:s0";
std::string bin;
void writeFile(const std::string &path, const std::string &data) {
    std::ofstream out(path);
    out << data;
    out.close();
    REQUIRE(out && !chmod(path.c_str(), 0600));
}
std::string contents(const std::string &path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), {}};
}
template<class Pred> void await(Pred condition, int ms = 5000) {
    auto until = stationMonotonicMs() + ms;
    while (!condition()) {
        REQUIRE(stationMonotonicMs() < until);
        usleep(5000);
    }
}
struct Temp {
    std::string path;
    Temp() {
        auto base = getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        path = std::string(base ? base : "/var/tmp") + "/p61-XXXXXX";
        REQUIRE(mkdtemp(path.data()));
        for (auto name : {"/ledger", "/anchor", "/run", "/sender", "/ferry", "/history", "/dispatch", "/proxy"})
            REQUIRE(!mkdir((path + name).c_str(), 0700));
        writeFile(path + "/key", randomBytes(32));
    }
    ~Temp() { fs::remove_all(path); }
};
struct Child {
    pid_t pid;
    std::string log;
    Child(const std::string &name, const std::string &cfg, bool app = false, const char *option = nullptr) : log(cfg + ".log") {
        auto exe = bin + "/" + name;
        pid = fork();
        REQUIRE(pid >= 0);
        if (!pid) {
            int fd = open(log.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
            if (fd < 0 || dup2(fd, STDERR_FILENO) < 0) _exit(126);
            execl(exe.c_str(), exe.c_str(), app ? "--app-config" : "--config", cfg.c_str(),
                  app ? "--validate" : option, nullptr);
            _exit(127);
        }
    }
    ~Child() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        std::cerr << contents(log);
    }
    void finish(int code = 0, bool signal = true) {
        if (signal && !code) REQUIRE(!kill(pid, SIGTERM));
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        pid = -1;
        REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == code);
    }
};
struct Gate : Temp {
    std::string socket = path + "/run/ccu", approval = path + "/grant", key = path + "/key";
    std::unique_ptr<Child> child;
    Gate() {
        auto uid = std::to_string(geteuid()), gid = std::to_string(getegid());
        writeFile(path + "/gate", "{\"stationId\":\"station\",\"ledgerDir\":" + quote(path + "/ledger") +
            ",\"anchorDir\":" + quote(path + "/anchor") + ",\"socketPath\":" + quote(socket) +
            ",\"hmacKeyFile\":" + quote(key) + ",\"allowedUids\":[" + uid +
            "],\"allowedPeers\":[{\"peerId\":\"client\",\"uid\":" + uid + ",\"gid\":" + gid +
            "}],\"conflictGraph\":{\"mappingEpoch\":1,\"resources\":[" + resource + "],\"couplings\":[]}," +
            "\"adapterMode\":\"loopbackSim\",\"provisionEmpty\":true}");
        child = std::make_unique<Child>("StationCcuGate", path + "/gate");
        await([&] { return fs::is_socket(socket); });
        await([&] { return StationCcuIpcClient(socket, "client", key).call("health").ok; });
    }
    JsonValue config(bool iec = false, int timeout = 2000) const {
        auto extra = iec ? ",\"commandMap\":{\"20\":" + resource + ",\"21\":" + resource + ",\"22\":" + resource + "}"
                         : ",\"resource\":" + resource;
        return parseJson("{\"socketPath\":" + quote(socket) + ",\"peerId\":\"client\",\"hmacKeyFile\":" + quote(key) +
            ",\"commissioningFile\":" + quote(approval) + ",\"term\":1,\"selectTtlMs\":2000,\"timeoutMs\":" +
            std::to_string(timeout) + extra + "}");
    }
    void grant(bool iec = false, unsigned epoch = 1) {
        writeFile(approval, "{\"stationId\":\"station\",\"mappingEpoch\":" + std::to_string(epoch) +
            (iec ? ",\"peerSecurityContext\":" + quote(label) : "") + "}");
    }
    JsonValue health() {
        auto reply = StationCcuIpcClient(socket, "client", key).call("health");
        REQUIRE(reply.ok);
        return parseJson(reply.payload);
    }
};
// SQLite rollback journal mode: the big-endian header counter advances on each modifying commit.
std::uint32_t commits(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    std::uint32_t n = 0;
    REQUIRE(file.seekg(24).read(reinterpret_cast<char *>(&n), sizeof n));
    return ntohl(n);
}
void forbidden() {
    Temp dir;
    auto cfg = dir.path + "/coord";
    writeFile(cfg, R"({"nodeProfile":"coord","runtimeMode":"agc_avc","agcAvc":{"enabled":true,"submitWrites":true},
        "nodeDeployment":{"stationId":"station","nodeId":"node","manifestGeneration":1,
        "approvedUnits":["agc-avc@control.service"],"allowedConfigScopes":[],"allowedV2Routes":[],
        "allowV1Listener":false,"allowMqttPublisher":false,"approvalLedger":"/var/lib/gateway-station/witness.sqlite",
        "lifecycleState":"starting"}})");
    Child agc("AgcAvcController", cfg, true);
    agc.finish(3);
    REQUIRE(contents(agc.log).find("P0 coord write forbidden") != std::string::npos);
    std::cout << "PASS uncommissioned coord denied\n";
}
struct Samples {
    static inline std::atomic<unsigned> nextId{0};
    std::string name;
    std::unique_ptr<StationAtomicSampleRing> ring;
    CcuId epoch;
    Samples(const std::string &path, const std::string &suffix)
        : name("/gz_sas_p61_" + std::to_string(getpid()) + "_" + std::to_string(++nextId) + suffix) {
        writeFile(path + suffix, "");
        ring = StationAtomicSampleRing::createPublisher(name, 64, station_test::source(), path + suffix);
        epoch = ring->beginSnapshot(2, 1);
    }
    ~Samples() {
        ring.reset();
        shm_unlink(name.c_str());
        shm_unlink((name + ".publisher").c_str());
    }
    std::string feed(const std::string &dir, bool alarm = false) const {
        return "{\"node\":\"node-a\",\"device\":\"inverter-a\",\"ring\":" + quote(name) +
            ",\"directory\":" + quote(dir) + R"(,"sourceId":22,"mappingEpoch":2,"observer":false,)"
            R"("points":[{"code":"A","id":1)" + (alarm ? ",\"stream\":\"alarm\"" : "") +
            R"(},{"code":"B","id":2},{"code":"C","id":3}]})";
    }
    void push(int n) {
        auto r = station_test::sample(epoch, n);
        r.pointCode[0] = char('A' + (n - 1) % 3);
        r.value = n;
        r.maxAgeMs = 10000;
        r.receivedMonotonicMs = stationMonotonicMs();
        REQUIRE(ring->publish(r) == StationRingResult::Ok);
    }
    void drained() { await([&] { return ring->freeSlots() == 64; }); }
};
#include "station_p61_storage_cases.hpp"
void batching(bool once) {
    Temp dir;
    const auto &p = dir.path;
    Samples historyFeed(p + "/source", "h"), senderFeed(p + "/source", "t");
    writeFile(p + "/epoch", "");
    auto historyCfg = "{\"feed\":" + historyFeed.feed(p + "/history") +
        R"(,"queueId":1,"quotaMiB":8,"minFreeMiB":1,"flushIntervalMs":1000,"maxBatchSamples":64})";
    auto senderCfg = "{\"feed\":" + senderFeed.feed(p + "/sender") +
        R"(,"stationId":11,"epochLedger":)" + quote(p + "/epoch") +
        ",\"hmacKeyFile\":" + quote(p + "/key") + R"(,"scale":1,"replayMs":10000,"output":{"mode":"B","directory":)" +
        quote(p + "/ferry") + R"(},"flushIntervalMs":1000,"maxBatchPoints":64})";
    auto reject = [&](std::string cfg, const std::string &key, const std::string &value, const char *exe) {
        auto pos = cfg.find(quote(key) + ":");
        REQUIRE(pos != cfg.npos);
        pos += key.size() + 3;
        cfg.replace(pos, cfg.find_first_of(",}", pos) - pos, value);
        writeFile(p + "/invalid", cfg);
        Child test(exe, p + "/invalid", false, "--validate");
        test.finish(1, false);
    };
    if (once) {
        for (int n = 1; n <= 6; ++n) {
            historyFeed.push(n);
            senderFeed.push(n);
        }
        writeFile(p + "/h", historyCfg);
        senderCfg.replace(senderCfg.rfind("64"), 2, "4");
        writeFile(p + "/t", senderCfg);
        Child hist("StationHistoryDaemon", p + "/h", false, "--once");
        Child tx("StationTelemetryDaemon", p + "/t", false, "--once");
        hist.finish(0, false);
        tx.finish(0, false);
        auto samples = history::detail::Database(p + "/history/history.0.db").run("SELECT body FROM history_payload");
        auto frames = telemetry::detail::Database(p + "/sender/telemetry.db").run(
            "SELECT frame,attempt FROM ring ORDER BY seq");
        REQUIRE(samples.size() == 1 && history::detail::decode(samples.front().bytes()).size() == 6);
        REQUIRE(frames.size() == 2);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            REQUIRE(frames[i].n(1) >= 0);
            const auto &frame = frames[i].bytes();
            auto batch = telemetry::detail::restore(frame, telemetry::detail::header(frame));
            REQUIRE(batch.points.size() == (i == 0 ? 4U : 2U));
        }
        return;
    }
    reject(historyCfg, "flushIntervalMs", "99", "StationHistoryDaemon");
    reject(historyCfg, "maxBatchSamples", "2049", "StationHistoryDaemon");
    reject(senderCfg, "flushIntervalMs", "10001", "StationTelemetryDaemon");
    reject(senderCfg, "maxBatchPoints", "0", "StationTelemetryDaemon");
    writeFile(p + "/h", historyCfg);
    writeFile(p + "/t", senderCfg);
    Child historian("StationHistoryDaemon", p + "/h"), sender("StationTelemetryDaemon", p + "/t");
    const auto hdb = p + "/history/history.0.db", tdb = p + "/sender/telemetry.db";
    await([&] { return fs::exists(p + "/history/history.2.db") && fs::file_size(p + "/epoch") == 1; });
    // Ensure schema creation has committed before sampling either change counter.
    await([&] { return fs::exists(tdb) && fs::file_size(tdb) >= 24576 && !fs::exists(tdb + "-journal"); });
    auto h0 = commits(hdb), t0 = commits(tdb);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 12; ++i) {
        std::this_thread::sleep_until(start + 200ms * i);
        for (int j = 1; j <= 3; ++j) {
            historyFeed.push(3 * i + j);
            senderFeed.push(3 * i + j);
        }
        if (i == 3) REQUIRE(commits(hdb) == h0 && commits(tdb) == t0);
    }
    historyFeed.drained();
    senderFeed.drained();
    REQUIRE(commits(hdb) > h0 && commits(tdb) > t0);
    historian.finish();
    sender.finish();
    auto hWrites = commits(hdb) - h0, tWrites = commits(tdb) - t0;
    REQUIRE(hWrites <= 6 && tWrites <= 6);
    int nh = 0, nt = 0;
    for (auto &row : history::detail::Database(hdb).run(
             "SELECT p.body,s.digest FROM history_payload p JOIN history_spool s ON s.n=p.n ORDER BY p.n")) {
        REQUIRE(history::detail::sha(row.bytes()) == row.bytes(1));
        for (auto &sample : history::detail::decode(row.bytes())) {
            ++nh;
            REQUIRE(sample.sampleSeq == nh && sample.engineeringValue == nh && sample.pointCode == (nh - 1) % 3 + 1);
        }
    }
    telemetry::Secret secret{};
    auto key = readFile(p + "/key", true);
    std::memcpy(secret.data(), key.data(), secret.size());
    telemetry::KeyRing keys({10000, 1000, 12000, 11000}, [secret](telemetry::Number) { return secret; });
    keys.provision({{11, 22, telemetry::Stream::Telemetry}, telemetry::Direction::ZoneIIToIII, 1, 1, 1,
                    telemetry::detail::maxNumber, 0, {}, false});
    for (auto &row : telemetry::detail::Database(tdb).run("SELECT frame,attempt FROM ring ORDER BY seq")) {
        REQUIRE(row.n(1) >= 0);
        const auto &frame = row.bytes();
        auto batch = telemetry::detail::decode(frame, telemetry::detail::header(frame), keys, stationMonotonicMs());
        for (auto &point : batch.points) {
            ++nt;
            REQUIRE(point.scaledValue == nt && point.pointCode == (nt - 1) % 3 + 1 && point.quality == 1);
        }
    }
    REQUIRE(nh == 36 && nt == 36);
    std::cout << "PASS 36 samples per daemon, history commits=" << hWrites << " telemetry commits=" << tWrites << '\n';
}
void alarmAndTinyBatches(bool soe) {
    Temp dir;
    const auto &p = dir.path;
    Samples feed(p + "/source", "event");
    auto input = feed.feed(p + "/history", true);
    if (soe) input.replace(input.find("alarm"), 5, "soe");
    writeFile(p + "/cfg", "{\"feed\":" + input +
        R"(,"queueId":1,"quotaMiB":8,"minFreeMiB":1,"flushIntervalMs":10000,"maxBatchSamples":2})");
    Child historian("StationHistoryDaemon", p + "/cfg");
    feed.push(2);
    feed.drained();
    auto db = p + "/history/history.0.db";
    auto baseline = commits(db);
    auto eventDb = p + (soe ? "/history/history.2.db" : "/history/history.1.db");
    auto eventBaseline = commits(eventDb);
    feed.push(4);
    feed.drained();
    await([&] { return commits(db) > baseline && commits(eventDb) > eventBaseline; }, 1500);
    auto events = Db(eventDb).run("SELECT body FROM history_payload");
    REQUIRE(events.size() == 1 && history::detail::decode(events.front().bytes()).at(0).sampleSeq == 4);
    for (int i = 5; i <= 36; ++i) feed.push(i);
    feed.drained();
    historian.finish();
    int total = 0;
    for (auto lane : {"0", soe ? "2" : "1"}) {
        auto path = p + "/history/history." + lane + ".db";
        auto rows = history::detail::Database(path).run("SELECT body FROM history_payload");
        REQUIRE(!rows.empty());
        for (auto &row : rows) {
            auto batch = history::detail::decode(row.bytes());
            REQUIRE(batch.size() <= 2);
            total += int(batch.size());
        }
    }
    REQUIRE(total == 34);
}
void connectLocal(Fd &fd, const std::string &path) {
    fd.reset(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    timeval timeout{3, 0};
    REQUIRE(!setsockopt(fd.n, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    REQUIRE(path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    REQUIRE(!connect(fd.n, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
}
void refused(int fd) {
    char c;
    auto n = recv(fd, &c, 1, 0);
    REQUIRE(!n || (n < 0 && errno == ECONNRESET));
}
void badEnvelope(const std::string &path, const std::string &key, bool corrupt) {
    Fd fd;
    connectLocal(fd, path);
    std::uint32_t length;
    REQUIRE(recv(fd.n, &length, 4, MSG_WAITALL) == 4 && ntohl(length) == challengeSize);
    std::string challenge(challengeSize, '\0');
    REQUIRE(recv(fd.n, challenge.data(), challenge.size(), MSG_WAITALL) == ssize_t(challenge.size()));
    // Fresh challenge and a correctly signed, lower nonce must still fail after an authenticated call.
    auto body = std::string(R"({"nonce":"1","operation":"revoke","payload":{"leaseEpoch":"7"},)") +
        R"("peerId":"dispatch","timestampMs":)" + std::to_string(stationWallMs()) + "}";
    auto tag = mac(readFile(key, true), pack({"StationCcuGate-v1", "request", challenge, body}));
    if (corrupt) tag.front() = tag.front() == 'a' ? 'b' : 'a';
    auto data = "{\"body\":" + body + ",\"tag\":" + quote(tag) + "}";
    length = htonl(static_cast<std::uint32_t>(data.size()));
    data.insert(0, reinterpret_cast<const char *>(&length), 4);
    REQUIRE(send(fd.n, data.data(), data.size(), MSG_NOSIGNAL) == ssize_t(data.size()));
    refused(fd.n);
}
std::string peer(unsigned gid) {
    return "{\"uid\":" + std::to_string(geteuid()) + ",\"gid\":" + std::to_string(gid) + "}";
}
template<class F> void mustReject(F run) {
    try { run(); } catch (const std::exception &) { return; }
    throw std::runtime_error("unexpected commissioning");
}
#include "station_p61_dispatch_cases.hpp"
void completed(Gate &gate) {
    auto high = number(text(gate.health(), "logSeq"));
    unsigned count = 0;
    for (CcuId tx = 1; tx <= high; ++tx) {
        auto response = StationCcuIpcClient(gate.socket, "client", gate.key)
            .call("query", "{\"txId\":\"" + std::to_string(tx) + "\"}");
        if (!response.ok) {
            // Ledger logSeq also covers opening, selection and state changes without a new txId.
            REQUIRE(response.error == "unknown-transaction-or-unhealthy" && response.payload == "{}");
            continue;
        }
        auto v = parseJson(response.payload);
        REQUIRE(number(text(v, "txId")) == tx && text(v, "attemptNo") == "1");
        REQUIRE(text(v, "state") == "Completed" && text(v, "reason") == "pcc-stable");
        ++count;
    }
    REQUIRE(count == 1 && number(text(gate.health(), "logSeq")) == high);
}
void coord() {
    Gate gate;
    gate.grant();
    const auto &p = gate.path;
    const auto socket = p + "/dispatch/in", key = p + "/dispatch-key", file = p + "/permit";
    writeFile(key, randomBytes(32));
    writeFile(p + "/clock", "");
    auto peers = "[{\"peerId\":\"dispatch\"," + peer(getegid()).substr(1) + "]";
    writeFile(file, R"({"stationId":"station","mappingEpoch":1,"allowedPeers":)" + peers +
        ",\"clockEpochLedger\":" + quote(p + "/clock") + "}");
    auto app = parseJson("{\"agcAvc\":{\"stationRt\":{\"ccuIpc\":" + canonicalJson(gate.config()) +
        ",\"dispatchIngress\":{\"socketPath\":" + quote(socket) + ",\"hmacKeyFile\":" + quote(key) +
        ",\"commissioningFile\":" + quote(file) + ",\"allowedPeers\":" + peers + "}}}}");
    auto &rt = field(field(app, "agcAvc"), "stationRt");
    auto cfg = agc_fixture::config();
    cfg.pcs.resize(1);
    cfg.pcs.front().machineCode = "pcs";
    cfg.avc.enabled = false;
    cfg.stationRt.sampleRing = "/gz_sas_test";
    auto &b = cfg.pcs.front().points;
    unsigned index = 0;
    for (auto *ref : {&cfg.agc.pccActivePower, &cfg.avc.pccReactivePower, &cfg.interlocks.remoteEnable,
         &cfg.interlocks.emergencyStop, &cfg.interlocks.fireAlarm, &b.online, &b.ready, &b.soc,
         &b.actualP, &b.actualQ, &b.chargeAllowed, &b.dischargeAllowed, &b.availableChargeKw,
         &b.availableDischargeKw, &b.dynamicReactiveLimitKvar})
        ref->pointCode = "field" + std::to_string(index++);
    {
        auto missing = parseJson("{\"agcAvc\":{\"stationRt\":{\"ccuIpc\":" + canonicalJson(gate.config()) + "}}}");
        const auto &outOnly = field(field(missing, "agcAvc"), "stationRt");
        StationCoordCcuBridge validOutlet(missing, "station", cfg, true);
        REQUIRE(validOutlet.mappingEpoch() == 1 && !StationCoordDispatchIngress::enabled(&outOnly, false));
        mustReject([&] { StationCoordDispatchIngress::enabled(&outOnly, true); });
        mustReject([&] { StationCoordDispatchIngress invalid(outOnly, "station", validOutlet.mappingEpoch()); });
        REQUIRE(StationCoordDispatchIngress::enabled(&rt, true));
        StationCoordCcuBridge validation(app, "station", cfg, true);
        StationCoordDispatchIngress check(rt, "station", validation.mappingEpoch());
        REQUIRE(!fs::exists(socket) && fs::file_size(p + "/clock") == 0 && !check.command().trace);
    }
    {
        const auto ledgerPath = p + "/clock";
        fs::resize_file(ledgerPath, UINT32_MAX - 1U);
        StationCoordDispatchIngress last(rt, "station", 1);
        REQUIRE(fs::file_size(ledgerPath) == UINT32_MAX - 1U);
        fs::resize_file(ledgerPath, UINT32_MAX);
        mustReject([&] { StationCoordDispatchIngress full(rt, "station", 1); });
        mustReject([&] { last.start(); });
        REQUIRE(!fs::exists(socket) && fs::file_size(ledgerPath) == UINT32_MAX);
        fs::resize_file(ledgerPath, 0);
    }
    REQUIRE(!chmod(file.c_str(), 0644));
    mustReject([&] { StationCoordDispatchIngress invalid(rt, "station", 1); });
    REQUIRE(!chmod(file.c_str(), 0600));
    mustReject([&] { StationCoordDispatchIngress invalid(rt, "station", 2); });
    REQUIRE(!link(key.c_str(), (p + "/alias").c_str()));
    mustReject([&] { StationCoordDispatchIngress invalid(rt, "station", 1); });
    fs::remove(p + "/alias");

    clockAndSlots(rt, socket, key);
    REQUIRE(!fs::exists(socket));
    StationCoordCcuBridge outlet(app, "station", cfg);
    auto guard = std::make_shared<StationClockGuard>(7);
    auto past = stationMonotonicMs() - 11;
    station_test::recover(*guard, past);
    StationCoordDispatchIngress ingress(rt, "station", outlet.mappingEpoch(), guard);
    ingress.start();
    struct stat st{};
    REQUIRE(!lstat(socket.c_str(), &st) && S_ISSOCK(st.st_mode) && (st.st_mode & 07777) == 0600);
    StationCoordDispatchClient client(socket, "dispatch", key);
    StationCoordDispatchClient unknown(socket, "unknown", key);
    auto seq = number(text(gate.health(), "logSeq"));
    auto now = stationMonotonicMs();
    StationCoordDispatch d{4.25, 0, 1, "dispatch", now + 1000, 7, now + 1000};
    badEnvelope(socket, key, true);
    REQUIRE(!unknown.dispatch(d).ok);
    d.deadlineMonoMs = now;
    REQUIRE(!client.dispatch(d).ok);
    badEnvelope(socket, key, false);
    d.deadlineMonoMs = now + 1000;
    d.permitUntilMonoMs = now;
    REQUIRE(!client.dispatch(d).ok);
    d.permitUntilMonoMs = now + 1000;
    d.source = "other";
    REQUIRE(!client.dispatch(d).ok);
    d.source = "dispatch";
    d.activePowerKw = std::numeric_limits<double>::infinity();
    REQUIRE(!client.dispatch(d).ok);
    d.activePowerKw = 4.25;
    REQUIRE(!ingress.command().trace && !ingress.permit().serial() && !ingress.authorized({}));
    REQUIRE(number(text(gate.health(), "logSeq")) == seq);

    station_test::Ledger ledger;
    StationAtomicSampleRing ring(64, station_test::source(), ledger.path);
    const auto epoch = guard->snapshot().clockEpoch;
    const auto src = ring.beginSnapshot(1, epoch);
    const double values[] = {0, 0, 1, 0, 0, 1, 1, 50, 0, 0, 1, 1, 50, 50, 60};
    for (unsigned k = 0; k < 15; ++k) {
        auto r = station_test::sample(src, k + 1, epoch);
        auto code = "field" + std::to_string(k);
        std::strcpy(r.pointCode, code.c_str());
        r.mappingEpoch = 1;
        r.value = values[k];
        r.maxAgeMs = 1000;
        r.receivedMonotonicMs = stationMonotonicMs();
        REQUIRE(ring.publish(r) == StationRingResult::Ok);
    }
    AgcSystemClock clock;
    AgcRingAdapter bus(ring, guard, ingress, cfg, clock, 0, 0);
    bus.bindMapping(outlet.mappingEpoch());
    AgcAvcRealtimeEngine engine(cfg, bus, clock);
    engine.bootstrapComplete(true); // isolated fixture only
    engine.adapt();
    REQUIRE(engine.cycle(clock.now()) == AgcRtResult::Invalid && engine.submitOne(&outlet) == AgcRtResult::Idle);
    d.deadlineMonoMs = d.permitUntilMonoMs = stationMonotonicMs() + 3000;
    REQUIRE(client.dispatch(d).ok);
    const auto grantedAt = stationMonotonicMs();
    counting = true;
    auto cmd = ingress.command();
    auto permit = ingress.permit();
    auto valid = ingress.authorized(cmd);
    counting = false;
    REQUIRE(!allocations && valid && cmd.trace == 1 && cmd.p == 4.25 && permit.serial());
    REQUIRE(permit.deadline() <= grantedAt + 80 && permit.deadline() < d.permitUntilMonoMs);
    engine.adapt();
    counting = true;
    auto result = engine.cycle(clock.now());
    counting = false;
    REQUIRE(!allocations && result == AgcRtResult::Queued);
    REQUIRE(engine.submitOne(&outlet) == AgcRtResult::Submitted);
    completed(gate);
    REQUIRE(!client.dispatch(d).ok);
    ++d.traceId;
    REQUIRE(client.dispatch(d).ok);
    auto renewed = ingress.command();
    REQUIRE(renewed.trace == 2 && !ingress.authorized(cmd));
    REQUIRE(client.revoke(7).ok && !ingress.authorized(renewed) && !ingress.command().trace);
    ++d.traceId;
    REQUIRE(!client.dispatch(d).ok);
    ++d.leaseEpoch;
    d.permitUntilMonoMs = stationMonotonicMs() + 40;
    REQUIRE(client.dispatch(d).ok);
    await([&] { return !ingress.command().trace; }, 200);
    REQUIRE(!ingress.permit().serial());
    ++d.traceId;
    ++d.leaseEpoch;
    d.permitUntilMonoMs = stationMonotonicMs() + 1000;
    REQUIRE(client.dispatch(d).ok);
    REQUIRE(!chmod(file.c_str(), 0644));
    await([&] { return !fs::exists(socket); }, 500);
    REQUIRE(!ingress.command().trace && !ingress.authorized(renewed));
    gate.child->finish();
    std::cout << "PASS authenticated dispatch, zero hot allocations, SAS1 engine, completed Gate, revocation\n";
}
struct Master {
    StationIec104Server &server;
    Fd socketFd;
    Bytes received;
    unsigned ns = 0, nr = 0;
    explicit Master(StationIec104Server &s, const std::string &path = {}) : server(s) {
        if (!path.empty()) {
            connectLocal(socketFd, path);
        } else {
            socketFd.reset(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
            int one = 1;
            REQUIRE(!setsockopt(socketFd.n, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            a.sin_port = htons(s.listenPort());
            REQUIRE(!connect(socketFd.n, reinterpret_cast<sockaddr *>(&a), sizeof(a)));
        }
        server.pollOnce();
        control(7, 11);
    }
    void sendFrame(const Bytes &b) { REQUIRE(send(socketFd.n, b.data(), b.size(), MSG_NOSIGNAL) == ssize_t(b.size())); }
    Bytes next() {
        auto end = stationMonotonicMs() + 4000;
        while (stationMonotonicMs() < end) {
            server.pollOnce(2);
            std::uint8_t buf[1024];
            auto n = recv(socketFd.n, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) received.insert(received.end(), buf, buf + n);
            if (received.size() < 2 || received.size() < size_t(received[1]) + 2) continue;
            Bytes f(received.begin(), received.begin() + received[1] + 2);
            received.erase(received.begin(), received.begin() + f.size());
            REQUIRE(f.size() >= 6 && f[0] == 104);
            if (f[2] == 1) continue;
            if (f[2] & 1) return f;
            REQUIRE(((f[2] | f[3] << 8) >> 1) == int(nr));
            ++nr;
            return {f.begin() + 6, f.end()};
        }
        throw std::runtime_error("APCI timeout");
    }
    void control(std::uint8_t a, std::uint8_t b) {
        sendFrame({104, 4, a, 0, 0, 0});
        REQUIRE(next() == Bytes({104, 4, b, 0, 0, 0}));
    }
    void command(std::uint8_t code) {
        sendFrame({104, 14, std::uint8_t(ns++ << 1), 0, std::uint8_t(nr << 1), 0,
                   45, 1, 6, 0, 1, 0, 20, 0, 0, code});
        server.pollOnce(5);
    }
};
void iec104() {
    Gate gate;
    auto bytes = test104::mapping();
    for (auto pair : {std::make_pair(std::string("TtlMs\":50"), "TtlMs\":2000"),
                      std::make_pair(std::string("DeadlineMs\":150"), "DeadlineMs\":6000")}) {
        for (auto n = bytes.find(pair.first); n != bytes.npos; n = bytes.find(pair.first))
            bytes.replace(n, pair.first.size(), pair.second);
    }
    auto mapping = I104Mapping::compile(bytes);
    auto path = gate.path + "/proxy/iec104";
    auto profile = [&](unsigned gid) {
        auto c = canonicalJson(gate.config(true));
        c.pop_back();
        return parseJson("{\"authentication\":\"ccuIpcCommissioned\",\"ccuIpc\":" + c +
            ",\"proxySocketPath\":" + quote(path) + ",\"proxyPeer\":" + peer(gid) + "}}");
    };
    auto approve = [&](unsigned gid, const std::string &endpoint) {
        writeFile(gate.approval, R"({"stationId":"station","mappingEpoch":1,"peerSecurityContext":)" +
            quote(label) + ",\"proxyPeer\":" + peer(gid) +
            (endpoint.empty() ? "" : ",\"proxySocketPath\":" + quote(endpoint)) + "}");
    };
    I104Listener l;
    l.interfaceName = "lo";
    l.bindAddress = "127.0.0.1";
    l.readPeers[l.bindAddress] = {0};
    auto seq = number(text(gate.health(), "logSeq"));
    {
        REQUIRE(!commissionedI104Bridge(parseJson(R"({"authentication":"readOnly"})"), "station", mapping));
        StationIec104Server readOnly(mapping, l);
        Master tcp(readOnly);
        tcp.command(129);
        REQUIRE(tcp.next().at(2) == 71 && !fs::exists(path));
    }
    {
        gate.grant(true);
        auto original = parseJson("{\"authentication\":\"ccuIpcCommissioned\",\"ccuIpc\":" +
                                  canonicalJson(gate.config(true)) + "}");
        auto plain = contents(gate.approval);
        plain.pop_back();
        writeFile(gate.approval, plain + ",\"proxySocketPath\":" + quote(path) + "}");
        mustReject([&] { commissionedI104Bridge(original, "station", mapping); });
        gate.grant(true);
        auto bridge = commissionedI104Bridge(original, "station", mapping);
        auto listener = l;
        auto port = makeI104IpcPort(*bridge, mapping, listener);
        StationIec104Server server(mapping, listener, commissionedPeerProof(*bridge), port.get());
        Master tcp(server);
        tcp.command(129);
        REQUIRE(tcp.next().at(2) == 71 && bridge->proxySocketPath().empty() && !fs::exists(path));
        mustReject([&] { commissionedI104Bridge(profile(getegid()), "station", mapping); });
    }
    {
        auto wrong = getegid() == 0 ? 1U : 0U;
        approve(getegid(), "");
        mustReject([&] { commissionedI104Bridge(profile(getegid()), "station", mapping); });
        approve(getegid(), path + "-other");
        mustReject([&] { commissionedI104Bridge(profile(getegid()), "station", mapping); });
        approve(wrong, path);
        mustReject([&] { commissionedI104Bridge(profile(getegid()), "station", mapping); });
        auto bridge = commissionedI104Bridge(profile(wrong), "station", mapping);
        auto listener = l;
        bridge->configureProxy(listener);
        auto port = makeI104IpcPort(*bridge, mapping, listener);
        StationIec104Server server(mapping, listener, commissionedPeerProof(*bridge), port.get());
        Fd denied;
        connectLocal(denied, path);
        server.pollOnce(10);
        refused(denied.n);
        REQUIRE(!server.diagnostics().acceptedTransactions);
    }
    REQUIRE(!fs::exists(path) && seq == number(text(gate.health(), "logSeq")));
    approve(getegid(), path);
    auto bridge = commissionedI104Bridge(profile(getegid()), "station", mapping);
    bridge->configureProxy(l);
    REQUIRE(l.proxySocketPath == path);
    auto port = makeI104IpcPort(*bridge, mapping, l);
    StationIec104Server server(mapping, l, commissionedPeerProof(*bridge), port.get());
    struct stat st{};
    REQUIRE(!lstat(path.c_str(), &st) && S_ISSOCK(st.st_mode) && (st.st_mode & 07777) == 0600);
    Master tcp(server);
    tcp.command(129);
    REQUIRE(tcp.next().at(2) == 71 && seq == number(text(gate.health(), "logSeq")));
    Master local(server, path);
    local.command(129);
    auto selected = local.next();
    REQUIRE(selected.at(2) == 7 && selected.back() == 129);
    local.command(1);
    REQUIRE(local.next().at(2) == 7 && local.next().at(2) == 10);
    REQUIRE(server.diagnostics().acceptedTransactions == 1);
    completed(gate);
    seq = number(text(gate.health(), "logSeq"));
    local.command(1);
    REQUIRE(local.next().at(2) == 71 && seq == number(text(gate.health(), "logSeq")));
    gate.child->finish();
    std::cout << "PASS kernel-authenticated Unix proxy SBO and TCP isolation\n";
}
} // namespace
int main(int argc, char **argv) {
    try {
        REQUIRE(argc == 1);
        umask(0077);
        bin = fs::absolute(argv[0]).parent_path().string();
        batching(false);
        batching(true);
        alarmAndTinyBatches(false);
        alarmAndTinyBatches(true);
        smallFerry();
        actualTick();
        historyRetention();
        for (auto mode : {StopCase::Recover, StopCase::Once, StopCase::Terminate}) {
            storagePressure(false, mode);
            storagePressure(true, mode);
        }
        pausedSubmit();
        forbidden();
        coord();
        iec104();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
