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
        path = std::string(base ? base : "/var/tmp") + "/p52-XXXXXX";
        REQUIRE(mkdtemp(path.data()));
        for (auto name : {"/ledger", "/anchor", "/run", "/sender", "/ferry"})
            REQUIRE(!mkdir((path + name).c_str(), 0700));
        writeFile(path + "/key", randomBytes(32));
    }
    ~Temp() { fs::remove_all(path); }
};
struct Child {
    pid_t pid;
    std::string log;
    Child(const std::string &name, const std::string &cfg, bool app = false) : log(cfg + ".log") {
        auto exe = bin + "/" + name;
        pid = fork();
        REQUIRE(pid >= 0);
        if (!pid) {
            int fd = open(log.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
            if (fd < 0 || dup2(fd, STDERR_FILENO) < 0) _exit(126);
            execl(exe.c_str(), exe.c_str(), app ? "--app-config" : "--config", cfg.c_str(),
                  app ? "--validate" : nullptr, nullptr);
            _exit(127);
        }
    }
    ~Child() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        std::cerr << contents(log);
    }
    void finish(int code = 0) {
        if (!code) REQUIRE(!kill(pid, SIGTERM));
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        pid = -1;
        REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == code);
    }
    void pause() {
        REQUIRE(!kill(pid, SIGSTOP));
        int status = 0;
        REQUIRE(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
    }
    void resume() { REQUIRE(!kill(pid, SIGCONT)); }
};
struct Gate : Temp {
    std::string socket = path + "/run/ccu", approval = path + "/grant", key = path + "/key";
    std::unique_ptr<Child> child;
    explicit Gate(bool dry = false) {
        auto uid = std::to_string(geteuid()), gid = std::to_string(getegid());
        writeFile(path + "/gate", "{\"stationId\":\"station\",\"ledgerDir\":" + quote(path + "/ledger") +
            ",\"anchorDir\":" + quote(path + "/anchor") + ",\"socketPath\":" + quote(socket) +
            ",\"hmacKeyFile\":" + quote(key) + ",\"allowedUids\":[" + uid +
            "],\"allowedPeers\":[{\"peerId\":\"client\",\"uid\":" + uid + ",\"gid\":" + gid +
            "}],\"conflictGraph\":{\"mappingEpoch\":1,\"resources\":[" + resource + "],\"couplings\":[]}," +
            (dry ? "" : "\"adapterMode\":\"loopbackSim\",") + "\"provisionEmpty\":true}");
        child = std::make_unique<Child>("StationCcuGate", path + "/gate");
        await([&] { return fs::is_socket(socket); });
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
long cpuMs(pid_t pid) {
    clockid_t clock;
    timespec t{};
    REQUIRE(!clock_getcpuclockid(pid, &clock) && !clock_gettime(clock, &t));
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
// SQLite rollback journal mode: the big-endian header counter advances on each modifying commit.
std::uint32_t commits(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    std::uint32_t n = 0;
    REQUIRE(file.seekg(24).read(reinterpret_cast<char *>(&n), sizeof n));
    return ntohl(n);
}
void saturation(bool replay = false) {
    Temp dir;
    auto &p = dir.path;
    auto name = "/gz_sas_p52_" + std::to_string(getpid()) + (replay ? "_replay" : "");
    writeFile(p + "/source", "");
    writeFile(p + "/epoch", "");
    if (!replay) writeFile(p + "/ferry/occupied", std::string(1024, 'x'));
    auto ring = StationAtomicSampleRing::createPublisher(name, 16, station_test::source(), p + "/source");
    auto r = station_test::sample(ring->beginSnapshot(2, 1));
    REQUIRE(ring->publish(r) == StationRingResult::Ok);
    writeFile(p + "/telemetry", "{\"feed\":{\"node\":\"node-a\",\"device\":\"inverter-a\",\"ring\":" + quote(name) +
        ",\"directory\":" + quote(p + "/sender") + R"(,"sourceId":22,"mappingEpoch":2,"observer":false,)"
        R"("points":[{"code":"P","id":42}]},"stationId":11,"epochLedger":)" + quote(p + "/epoch") +
        ",\"hmacKeyFile\":" + quote(p + "/key") + R"(,"scale":1,"replayMs":10000,"output":{"mode":"B","directory":)" +
        quote(p + "/ferry") + ",\"maxFiles\":2,\"maxBytes\":1024,\"minFreeBytes\":1}}");
    Child daemon("StationTelemetryDaemon", p + "/telemetry");
    const std::string warning = "Mode B ferry refused", recovery = "telemetry handoff recovered";
    auto db = p + "/sender/telemetry.db";
    if (replay) {
        auto pair = [&]() -> fs::path {
            for (auto &f : fs::directory_iterator(p + "/ferry"))
                if (f.path().extension() == ".manifest" && fs::exists(fs::path(f.path()).replace_extension(".batch")))
                    return f.path();
            return {};
        };
        auto inject = [&] {
            REQUIRE(ring->publish(station_test::sample(ring->beginSnapshot(2, 1))) == StationRingResult::Ok);
        };
        await([&] { return !pair().empty(); });
        auto first = pair();
        // Replays are ordered by rowid. Let frame one expire between the observation and next retry,
        // otherwise it would immediately reclaim both slots when the consumer drains the directory.
        std::this_thread::sleep_for(7450ms);
        inject();
        await([&] { return contents(daemon.log).find(warning) != std::string::npos; });
        auto start = stationMonotonicMs(), last = start;
        auto baseline = commits(db), current = baseline;
        while (stationMonotonicMs() - start < 2100) {
            auto n = commits(db);
            if (n != current) {
                last = stationMonotonicMs();
                current = n;
            }
            usleep(5000);
        }
        REQUIRE(current > baseline && current - baseline <= 8);
        REQUIRE(pair() == first && std::distance(fs::directory_iterator(p + "/ferry"), fs::directory_iterator{}) == 2);
        auto log = contents(daemon.log);
        REQUIRE(log.find(recovery) == log.npos && log.find(warning, log.find(warning) + 1) == log.npos);
        REQUIRE(fs::remove(first) && fs::remove(first.replace_extension(".batch")));
        await([&] { return contents(daemon.log).find(recovery) != std::string::npos; }, 1500);
        auto gap = stationMonotonicMs() - last;
        REQUIRE(gap >= 950 && !pair().empty() && pair().stem() != first.stem());
        // Wait out the warning limiter, then time the first retry (50 ms plus the feed poll).
        while (stationMonotonicMs() - start < 5100) usleep(5000);
        inject();
        await([&] { return contents(daemon.log).find(warning, log.size()) != std::string::npos; });
        auto refused = stationMonotonicMs();
        auto count = commits(db);
        await([&] { return commits(db) != count; }, 500);
        auto retry = stationMonotonicMs() - refused;
        REQUIRE(retry >= 45 && retry < 115);
        daemon.finish();
        log = contents(daemon.log);
        REQUIRE(log.find(recovery, log.find(recovery) + 1) == log.npos);
        shm_unlink(name.c_str());
        std::cout << "PASS Mode B replay commits=" << current - baseline << " gap=" << gap << "ms reset=" << retry << "ms\n";
        return;
    }
    await([&] { return contents(daemon.log).find(warning) != std::string::npos; });
    auto baseline = commits(db);
    long before = cpuMs(daemon.pid);
    std::this_thread::sleep_for(1500ms);
    long cpu = cpuMs(daemon.pid) - before;
    auto changes = commits(db) - baseline;
    REQUIRE(changes > 0 && changes <= 16); // unthrottled 20 ms polling writes about 75 times
    auto log = contents(daemon.log);
    REQUIRE(cpu < 180 && log.find(warning, log.find(warning) + 1) == log.npos);
    REQUIRE(fs::remove(p + "/ferry/occupied"));
    auto start = stationMonotonicMs();
    await([&] {
        for (auto &f : fs::directory_iterator(p + "/ferry"))
            if (f.path().extension() == ".manifest") return true;
        return false;
    }, 1500);
    auto latency = stationMonotonicMs() - start;
    await([&] { return contents(daemon.log).find("handoff recovered") != std::string::npos; });
    start = stationMonotonicMs();
    daemon.finish();
    REQUIRE(stationMonotonicMs() - start < 500 && latency <= 1500);
    shm_unlink(name.c_str());
    std::cout << "PASS Mode B CPU=" << cpu << "ms/1500ms commits=" << changes << " recovery=" << latency << "ms\n";
}
struct Master {
    StationIec104Server &server;
    Fd socketFd;
    Bytes received;
    unsigned ns = 0, nr = 0;
    explicit Master(StationIec104Server &s) : server(s) {
        socketFd.reset(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        int one = 1;
        REQUIRE(!setsockopt(socketFd.n, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(s.listenPort());
        REQUIRE(!connect(socketFd.n, reinterpret_cast<sockaddr *>(&a), sizeof(a)));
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
    void command(std::uint8_t code, bool gi = false) {
        sendFrame({104, 14, std::uint8_t(ns++ << 1), 0, std::uint8_t(nr << 1), 0,
                   std::uint8_t(gi ? 100 : 45), 1, 6, 0, 1, 0, std::uint8_t(gi ? 0 : 20), 0, 0, code});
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
    auto profile = parseJson("{\"authentication\":\"ccuIpcCommissioned\",\"ccuIpc\":" + canonicalJson(gate.config(true)) + "}");
    auto invalid = [&](const JsonValue &v) {
        try { (void)commissionedI104Bridge(v, "station", mapping); }
        catch (const std::exception &) { return; }
        throw std::runtime_error("accepted invalid commissioning");
    };
    invalid(profile);
    invalid(parseJson(R"({"authentication":"ccuIpcCommissioned"})"));
    invalid(parseJson(R"({"authentication":"writer"})"));
    gate.grant(true, 2);
    invalid(profile);
    gate.grant(true);
    REQUIRE(!chmod(gate.approval.c_str(), 0644));
    invalid(profile);
    gate.grant(true);
    REQUIRE(!link(gate.approval.c_str(), (gate.path + "/alias").c_str()));
    invalid(profile);
    fs::remove(gate.path + "/alias");
    fs::rename(gate.approval, gate.path + "/original");
    fs::create_symlink(gate.path + "/original", gate.approval);
    invalid(profile);
    fs::remove(gate.approval);
    gate.grant(true);
    REQUIRE(!chmod(gate.key.c_str(), 0644));
    invalid(profile);
    REQUIRE(!chmod(gate.key.c_str(), 0600));
    I104Listener listener;
    listener.bindAddress = "127.0.0.1";
    listener.interfaceName = "lo";
    listener.readPeers["127.0.0.1"] = {0};
    {
        REQUIRE(!commissionedI104Bridge(parseJson(R"({"authentication":"readOnly"})"), "station", mapping));
        StationIec104Server readOnly(mapping, listener);
        Master master(readOnly);
        master.command(129);
        REQUIRE(master.next().at(2) == 71);
    }
    auto wrong = canonicalJson(profile);
    wrong.replace(wrong.find("pcs"), 3, "other");
    invalid(parseJson(wrong));
    auto owner = commissionedI104Bridge(profile, "station", mapping);
    REQUIRE(owner);
    auto &bridge = *owner;
    auto port = makeI104IpcPort(bridge, mapping, listener);
    {
        StationIec104Server unproven(mapping, listener, commissionedPeerProof(bridge), port.get());
        Master master(unproven);
        master.command(129);
        REQUIRE(master.next().at(2) == 71);
    }
    // Independent transport proof fixture only; the production path cannot promote a loopback IP.
    StationIec104Server server(mapping, listener, [](int) { return label; }, port.get());
    Master master(server);
    gate.child->pause();
    auto start = stationMonotonicMs();
    master.command(129);
    master.control(67, 131);
    master.command(20, true);
    REQUIRE(master.next().at(2) == 7);
    for (int i = 0; i < 3; ++i) REQUIRE(master.next().at(2) == 20);
    REQUIRE(master.next().at(2) == 10 && stationMonotonicMs() - start < 500);
    gate.child->resume();
    auto selected = master.next();
    REQUIRE(selected.at(2) == 7 && selected.back() == 129);
    gate.child->pause();
    start = stationMonotonicMs();
    master.command(1);
    master.control(67, 131);
    REQUIRE(stationMonotonicMs() - start < 500);
    gate.child->resume();
    REQUIRE(master.next().at(2) == 7 && master.next().at(2) == 10);
    REQUIRE(server.diagnostics().acceptedTransactions == 1);
    auto seq = number(text(gate.health(), "logSeq"));
    bool completed = false;
    for (CcuId tx = 1; tx <= seq; ++tx) {
        auto result = bridge.query(tx).get();
        if (result.state == "Completed" && result.outcome == I104Outcome::Executed) completed = true;
    }
    REQUIRE(completed);
    master.command(1);
    REQUIRE(master.next().at(2) == 71 && seq == number(text(gate.health(), "logSeq")));
    REQUIRE(!chmod(gate.approval.c_str(), 0644));
    master.command(129);
    REQUIRE(master.next().at(2) == 71 && seq == number(text(gate.health(), "logSeq")));
    gate.child->finish();
    std::cout << "PASS commissioned SBO + TESTFR/GI isolation + read-only and approval fences\n";
}
void coord(bool dry) {
    Gate gate(dry);
    gate.grant();
    auto config = agc_fixture::config();
    config.pcs.resize(1);
    config.pcs.front().machineCode = "pcs";
    config.avc.enabled = false;
    config.stationRt.sampleRing = "/gz_sas_test";
    auto app = parseJson("{\"agcAvc\":{\"stationRt\":{\"ccuIpc\":" + canonicalJson(gate.config()) + "}}}");
    StationCoordCcuBridge outlet(app, "station", config);
    agc_fixture::Bus bus;
    AgcSystemClock clock;
    AgcAvcRealtimeEngine engine(config, bus, clock);
    engine.bootstrapComplete(true); // offline fixture only, never qualifies a board
    bus.command(clock.now(), 1, 4);
    bus.s.count = 1;
    engine.adapt();
    REQUIRE(engine.cycle(clock.now()) == AgcRtResult::Queued);
    gate.child->pause();
    auto submission = std::async(std::launch::async, [&] { return engine.submitOne(&outlet); });
    REQUIRE(submission.wait_for(40ms) == std::future_status::timeout);
    auto start = stationMonotonicMs();
    REQUIRE(engine.cycle(clock.now()) == AgcRtResult::Idle);
    REQUIRE(stationMonotonicMs() - start < 20);
    gate.child->resume();
    REQUIRE(submission.get() == (dry ? AgcRtResult::Unknown : AgcRtResult::Submitted));
    auto health = gate.health();
    REQUIRE(text(health, "adapterMode") == (dry ? "dryRun" : "loopbackSim"));
    auto seq = number(text(health, "logSeq"));
    REQUIRE(seq >= 4);
    gate.child->finish();
    std::cout << "PASS coord " << (dry ? "dryRun" : "loopbackSim") << " logSeq=" << seq << '\n';
}
void bounded() {
    Gate gate;
    gate.grant();
    StationCcuAsyncBridge bridge(gate.config(false, 350), "station", nullptr);
    CcuIntent i{"client", "test", "coord", {*bridge.resources().begin(), 3, 0}, {}, stationMonotonicMs() + 3000};
    auto selected = bridge.select(i, 2000, [] { return true; }).get();
    REQUIRE(selected.selectId);
    auto seq = number(text(gate.health(), "logSeq"));
    gate.child->pause();
    auto start = stationMonotonicMs();
    auto first = bridge.operate(i, selected.selectId, [] { return true; });
    REQUIRE(first.valid() && first.wait_for(0ms) == std::future_status::timeout);
    std::vector<StationCcuAsyncBridge::Result> pending;
    for (unsigned n = 0; n < 100 && pending.size() < bridge.capacity; ++n) {
        auto f = bridge.query(1);
        if (f.valid()) pending.push_back(std::move(f));
        else usleep(1000);
    }
    REQUIRE(pending.size() == bridge.capacity && !bridge.dispatch(i, [] { return true; }).valid());
    REQUIRE(stationMonotonicMs() - start < 200);
    REQUIRE(first.get().outcome == I104Outcome::Unknown);
    gate.child->resume();
    for (auto &f : pending) f.get();
    REQUIRE(seq == number(text(gate.health(), "logSeq")));
    gate.child->finish();
    std::cout << "PASS bounded queue, timeout Unknown, no automatic replay\n";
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
} // namespace
int main(int argc, char **argv) {
    try {
        REQUIRE(argc == 1);
        umask(0077);
        bin = fs::absolute(argv[0]).parent_path().string();
        saturation();
        saturation(true);
        iec104();
        forbidden();
        coord(true);
        coord(false);
        bounded();
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
