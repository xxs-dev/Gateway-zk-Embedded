#include "edge_gateway/station_ups.hpp"
#include "../src/station_ups_permit.hpp"
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/station_ha_ipc.hpp"
#include "edge_gateway/station_mpst_bridge.hpp"
#include "../src/memory_point_store_layout.hpp"
#include "../src/station_daemon.hpp"
#include "../src/station_history_codec.hpp"
#include <arpa/inet.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/mman.h>
#include <sys/wait.h>

namespace {
using namespace edge_gateway;
using namespace daemon;
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #x); } while (0)
std::string bin, launcher;
void writeFile(const std::string &path, const std::string &bytes) {
    std::ofstream file(path, std::ios::binary);
    file << bytes;
    file.close();
    CHECK(file && !chmod(path.c_str(), 0600));
}
struct Temp {
    std::string root, segment, ring;
    Temp() {
        auto base = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        root = std::string(base ? base : "/var/tmp") + "/mp-XXXXXX";
        CHECK(mkdtemp(root.data()));
        auto tag = maintenance_v2::toHex(randomBytes(8));
        segment = "mpst_" + tag;
        ring = "/gz_sas_" + tag;
        for (auto name : {"a", "b", "gate", "vote", "ledger", "anchor", "data", "run", "sender", "ferry", "history"})
            CHECK(!mkdir((root + "/" + name).c_str(), 0700));
        for (auto name : {"gate.key", "vote.key", "local.key", "tx.key"})
            writeFile(root + "/" + name, randomBytes(32));
        for (auto name : {"term", "epoch", "sender.epoch"})
            writeFile(root + "/" + name, "");
    }
    ~Temp() {
        shm_unlink(("/" + segment).c_str());
        shm_unlink(ring.c_str());
        shm_unlink((ring + ".publisher").c_str());
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};
struct Child {
    pid_t pid;
    Child(const std::string &name, const std::string &cfg, const char *flag = nullptr) {
        auto path = bin + "/" + name;
        pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            if (launcher.empty())
                execl(path.c_str(), path.c_str(), "--config", cfg.c_str(), flag, nullptr);
            else
                execl(launcher.c_str(), launcher.c_str(), path.c_str(), "--config", cfg.c_str(), flag, nullptr);
            _exit(127);
        }
    }
    void finish(int sig = SIGTERM, int code = 0) {
        CHECK(pid > 0);
        if (sig)
            CHECK(!kill(pid, sig));
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        pid = -1;
        if (sig == SIGKILL)
            CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        else
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == code);
    }
    ~Child() {
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    }
};
template <class Test> void await(const std::string &label, Test test) {
    const auto until = stationMonotonicMs() + 12000;
    while (!test()) {
        if (stationMonotonicMs() > until)
            throw std::runtime_error("timeout: " + label);
        usleep(10000);
    }
}
// Inspect the closed gate and history spools without opening them as a new writer.
std::vector<std::string> rows(const std::string &path, const char *sql) {
    using namespace telemetry::detail;
    static Sql api;
    auto openDb = api.load<int (*)(const char *, sqlite3 **, int, const char *)>("sqlite3_open_v2");
    sqlite3 *db = nullptr;
    CHECK(!openDb(path.c_str(), &db, 1, nullptr));
    std::unique_ptr<sqlite3, decltype(api.close)> close(db, api.close);
    Sql::Stmt stmt = nullptr;
    CHECK(!api.prepare(db, sql, -1, &stmt, nullptr));
    std::unique_ptr<sqlite3_stmt, decltype(api.finish)> finalize(stmt, api.finish);
    std::vector<std::string> out;
    int rc;
    while ((rc = api.step(stmt)) == 100)
        out.emplace_back(static_cast<const char *>(api.data(stmt, 0)), api.size(stmt, 0));
    CHECK(rc == 101);
    return out;
}
const std::string resource = R"({"physicalDeviceId":"pcs1","controlDimension":"ActivePower"})";
std::string request(const std::string &term) {
    return Writer().beginObject().field("term", term).key("intent").beginObject().field("sessionId", "station")
        .key("resource").raw(resource).field("target", "2.75").fieldInt("qualifier", 0)
        .fieldInt("deadlineMonoMs", stationMonotonicMs() + 3000).endObject().endObject().text();
}
void ha(const std::string &r) {
    auto vote = r + "/vote/ipc", gate = r + "/gate/ipc", key = r + "/vote.key";
    writeFile(r + "/w", Writer().beginObject().field("stationId", "S").field("socketPath", vote)
        .field("hmacKeyFile", key).field("termLedger", r + "/term").fieldInt("leaseMs", 650)
        .field("nodeA", "a").field("nodeB", "b").endObject().text());
    auto uid = std::to_string(geteuid()), ids = ",\"uid\":" + uid + ",\"gid\":" + std::to_string(getegid()) + "}";
    writeFile(r + "/g", Writer().beginObject().field("stationId", "S").field("socketPath", gate)
        .field("ledgerDir", r + "/ledger").field("anchorDir", r + "/anchor").field("hmacKeyFile", r + "/gate.key")
        .fieldBool("provisionEmpty", true).field("adapterMode", "loopbackSim").key("haWitness").beginObject()
        .field("socketPath", vote).field("hmacKeyFile", key).endObject().key("allowedUids").raw("[" + uid + "]")
        .key("allowedPeers").raw("[{\"peerId\":\"a\"" + ids + ",{\"peerId\":\"b\"" + ids + "]")
        .key("conflictGraph").beginObject().fieldInt("mappingEpoch", 1).key("resources").raw("[" + resource + "]")
        .key("couplings").raw("[]").endObject().endObject().text());
    for (std::string n : {"a", "b"}) {
        std::string peer = n == "a" ? "b" : "a";
        writeFile(r + "/" + n + ".cfg", Writer().beginObject().field("stationId", "S").field("node", n)
            .field("other", peer).field("socketPath", r + "/" + n + "/ipc").field("peerSocket", r + "/" + peer + "/ipc")
            .field("statusPath", r + "/" + n + "/status").field("localKeyFile", r + "/local.key")
            .field("witnessSocket", vote).field("witnessKeyFile", key).field("ccuSocket", gate)
            .field("ccuKeyFile", r + "/gate.key").fieldInt("fifoPriority", 0).fieldBool("requireRealtime", false)
            .endObject().text());
    }
    CHECK(!chmod(key.c_str(), 0644));
    Child("StationHaWitness", r + "/w", "--validate").finish(0, 1);
    CHECK(!chmod(key.c_str(), 0600));
    Child w("StationHaWitness", r + "/w"), g("StationCcuGate", r + "/g");
    StationCcuIpcClient old(gate, "a", r + "/gate.key"), current(gate, "b", r + "/gate.key");
    StationHaClient witness("S", vote, "b", key);
    await("ipc", [&] { return witness.request("query") && old.call("health").ok; });
    CHECK(!old.call("open", R"({"term":"99"})").ok);
    Child a("StationCoordDaemon", r + "/a.cfg");
    const auto aStatus = r + "/a/status", bStatus = r + "/b/status";
    await("A leader", [&] { return fs::exists(aStatus) && text(config(aStatus), "role") == "Leader"; });
    auto t1 = text(config(aStatus), "term");
    CHECK(!witness.request("claim", number(t1)) && !witness.request("release", number(t1)));
    Child b("StationCoordDaemon", r + "/b.cfg");
    StationCcuIpcClient ca(r + "/a/ipc", "operator", r + "/local.key"), cb(r + "/b/ipc", "operator", r + "/local.key");
    await("B follower", [&] { return fs::exists(bStatus) && text(config(bStatus), "mirrorTerm") == t1; });
    CHECK(!cb.call("intent", request(t1)).ok);
    auto first = ca.call("intent", request(t1));
    CHECK(first.ok && text(parseJson(old.call("query", first.payload).payload), "state") == "Completed");
    await("authenticated mirror", [&] { return integer(config(bStatus), "mirrorSubmitted") == 1; });
    const auto start = stationMonotonicMs();
    a.finish(SIGKILL);
    await("B takeover", [&] { return text(config(bStatus), "role") == "Leader"; });
    auto t2 = text(config(bStatus), "term");
    auto elapsed = stationMonotonicMs() - start;
    CHECK(number(t2) > number(t1) && elapsed < 5000);
    CHECK(!cb.call("intent", request(t1)).ok);
    CHECK(!old.call("open", R"({"term":"99"})").ok);
    auto stale = request(t1);
    stale.pop_back();
    CHECK(!old.call("select", stale + ",\"ttlMs\":100}").ok);
    auto second = cb.call("intent", request(t2));
    CHECK(second.ok && second.payload != first.payload);
    auto row = parseJson(current.call("query", second.payload).payload);
    CHECK(text(row, "state") == "Completed" && text(row, "term") == t2);
    auto status = config(bStatus);
    CHECK(integer(status, "submitted") == 1 && integer(field(status, "elapsedMs"), "pccStable") < 5000);
    b.finish();
    g.finish();
    w.finish();
    auto log = rows(r + "/ledger/ledger.db", "SELECT term FROM tx_ledger WHERE state='MaybeSent' ORDER BY logSeq");
    CHECK(log == std::vector<std::string>({t1, t2}));
    Child restart("StationHaWitness", r + "/w");
    await("witness restart", [&] { return witness.request("query").has_value(); });
    auto next = witness.request("claim", number(t2));
    CHECK(next && next->term > number(t2) && !witness.request("renew", number(t1)));
    restart.finish();
    std::cout << "PASS SIGKILL leader takeover ms=" << elapsed << " terms=" << t1 << ',' << t2 << " attempts=2\n";
}
void ups(const std::string &r) {
    const auto run = r + "/run", data = r + "/data", path = run + "/ups-health.json";
    writeFile(r + "/mains", "1\n");
    writeFile(r + "/low", "0\n");
    writeFile(r + "/ups", Writer().beginObject().key("mains").beginObject().field("path", r + "/mains")
        .fieldBool("activeLow", false).endObject().key("low").beginObject().field("path", r + "/low")
        .fieldBool("activeLow", false).endObject().fieldInt("intervalMs", 20).fieldInt("debounceSamples", 3)
        .fieldInt("lowHoldMs", 40).field("dataDir", data).field("runDir", run).fieldBool("offline", true).endObject().text());
    Child guard("StationUpsGuard", r + "/ups", "--dry-run-poweroff");
    await("mains", [&] { return fs::exists(path) && field(config(path), "allowNewDispatch").asBool(); });
    StationUpsPermit proof(data, run);
    CHECK(proof.liveUntil() > stationMonotonicMs());
    writeFile(r + "/mains", "0\n");
    writeFile(r + "/low", "1\n");
    await("UPS dual fence", [&] { return field(config(path), "poweroffSuppressed").asBool(); });
    auto h = config(path);
    CHECK(!field(h, "allowNewDispatch").asBool() && field(h, "watchdogBlocked").asBool() &&
          field(h, "drained").asBool() && field(h, "servicesStopped").asBool());
    CHECK(validUpsLatch(readFile(data + "/station-ups-shutdown.lock", false)));
    CHECK(readFile(run + "/station-ups-shutdown.runtime.lock", false) == "UPSR1 " + text(h, "boot") + "\n");
    CHECK(proof.liveUntil() == 0);
    guard.finish();
    std::cout << "PASS GPIO dry-run, permit withdrawn, durable and runtime latches\n";
}
std::string feed(const Temp &t, bool observer) {
    return Writer().beginObject().field("node", "edge").field("device", "pcs").field("ring", t.ring)
        .field("directory", t.root + (observer ? "/history" : "/sender")).fieldInt("sourceId", 22)
        .fieldInt("mappingEpoch", 1).fieldBool("observer", observer).key("points")
        .raw(R"([{"code":"power","id":42}])").endObject().text();
}
void udpReplay(const Temp &t) {
    const auto &r = t.root;
    Fd listener;
    listener.reset(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(listener.n, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)));
    socklen_t size = sizeof(addr);
    CHECK(!getsockname(listener.n, reinterpret_cast<sockaddr *>(&addr), &size));
    char ip[INET_ADDRSTRLEN]{};
    CHECK(inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip)));
    writeFile(r + "/udp", Writer().beginObject().key("feed").raw(feed(t, false)).fieldInt("stationId", 11)
        .field("epochLedger", r + "/sender.epoch").field("hmacKeyFile", r + "/tx.key").fieldInt("scale", 100)
        .fieldInt("replayMs", 5000).key("output").beginObject().field("mode", "A").field("address", ip)
        .fieldInt("port", ntohs(addr.sin_port)).endObject().endObject().text());
    Child sender("StationTelemetryDaemon", r + "/udp");
    std::set<std::string> packets;
    await("Mode A fixed-window replay", [&] {
        char data[1500];
        auto n = recv(listener.n, data, sizeof(data), MSG_DONTWAIT);
        return n > 0 && !packets.emplace(data, n).second;
    });
    sender.finish();
    std::cout << "PASS Mode A loopback replay\n";
}
void boundedFerry(const Temp &t) {
    namespace tx = telemetry;
    const auto &r = t.root;
    const auto dir = r + "/limited", cfg = r + "/limited.json", epoch = r + "/sender.epoch";
    CHECK(!mkdir(dir.c_str(), 0700));
    auto configure = [&](int bytes, int files, std::int64_t reserve) {
        writeFile(cfg, Writer().beginObject().key("feed").raw(feed(t, false)).fieldInt("stationId", 11)
            .field("epochLedger", epoch).field("hmacKeyFile", r + "/tx.key").fieldInt("scale", 100)
            .fieldInt("replayMs", 500).key("output").beginObject().field("mode", "B").field("directory", dir)
            .fieldInt("maxBytes", bytes).fieldInt("maxFiles", files).fieldInt("minFreeBytes", reserve)
            .endObject().endObject().text());
    };
    auto snapshot = [&] {
        std::map<std::string, std::string> result;
        std::size_t bytes = 0;
        for (auto &entry : fs::directory_iterator(dir)) {
            bytes += entry.file_size();
            result.emplace(entry.path().filename().string(), readFile(entry.path().string(), false));
        }
        CHECK(result.size() <= 3 && bytes <= 1024);
        return result;
    };
    configure(1024, 10, 9007199254740991LL);
    Child("StationTelemetryDaemon", cfg, "--once").finish(0, 1);
    CHECK(snapshot().empty());
    configure(1024, 10, 1);
    writeFile(dir + "/old.tmp", std::string(850, 'x')); // batch alone fits, manifest does not
    Child("StationTelemetryDaemon", cfg, "--once").finish(0, 1);
    CHECK(snapshot().size() == 1);
    writeFile(dir + "/old.tmp", "keep");
    configure(1024, 3, 1);
    auto ready = [&] {
        for (auto &entry : fs::directory_iterator(dir))
            if (entry.path().extension() == ".manifest")
                return true;
        return false;
    };
    Child first("StationTelemetryDaemon", cfg);
    await("first ferry manifest", ready);
    auto saved = snapshot();
    CHECK(saved.size() == 3 && saved.at("old.tmp") == "keep");
    usleep(650000);
    first.finish();
    CHECK(snapshot() == saved);
    // Only one pair fits; it may already have aged out of the 500 ms ring.
    CHECK(rows(r + "/sender/telemetry.db", "SELECT frame FROM ring WHERE attempt>=0").size() <= 1);
    CHECK(rows(r + "/sender/telemetry.db", "SELECT frame FROM ring WHERE attempt=-1").size() > 1);
    auto previous = fs::file_size(epoch);
    Child restarted("StationTelemetryDaemon", cfg);
    await("ferry restart", [&] { return fs::file_size(epoch) > previous; });
    usleep(650000);
    CHECK(snapshot() == saved);
    for (auto &item : saved)
        if (item.first != "old.tmp")
            CHECK(fs::remove(dir + "/" + item.first));
    await("ferry recovery", ready);
    restarted.finish();
    auto recovered = snapshot();
    CHECK(recovered.size() == 3 && recovered != saved && recovered.at("old.tmp") == "keep");
    tx::Secret secret{};
    std::memcpy(secret.data(), readFile(r + "/tx.key", true).data(), secret.size());
    tx::KeyRing keys({500, 1000, 2500, 1500}, [&](auto) { return secret; });
    auto boot = static_cast<tx::Number>(fs::file_size(epoch));
    keys.provision({{11, 22, tx::Stream::Telemetry}, tx::Direction::ZoneIIToIII, boot, boot, 1, 10000, 0, {}, false});
    tx::Receiver receiver(r + "/limited.db", keys, stationMonotonicMs);
    for (auto &entry : recovered) {
        const fs::path path(entry.first);
        if (path.extension() != ".batch")
            continue;
        CHECK(tx::UnidirectionalFileFerry::ingest(dir, path.stem().string(), receiver) == tx::Receipt::Accepted);
        auto batch = tx::detail::decode(entry.second, tx::detail::header(entry.second), keys, stationMonotonicMs());
        CHECK(batch.points.at(0).scaledValue == 325 && batch.points[0].pointCode == 42);
        std::cout << "PASS Mode B free space, byte/file limits, restart and automatic recovery\n";
        return;
    }
    throw std::runtime_error("missing recovered batch");
}
void bridge(const Temp &t) {
    const auto &r = t.root;
    MemoryPointStore store(t.segment, MemoryStoreOpenMode::CreateExclusive);
    PointValue p;
    p.index = 27;
    p.value = 3.25;
    p.ts = stationWallMs();
    p.expireAt = p.ts + 60000;
    store.putLatest(p);
    p.index = 28;
    p.expireAt = p.ts - 1;
    store.putLatest(p);
    p.index = 29; // not on the whitelist
    store.putLatest(p);
    Fd sourceFile;
    sourceFile.reset(shm_open(("/" + t.segment).c_str(), O_RDONLY | O_CLOEXEC, 0));
    auto header = [&] {
        memory_layout::SharedStoreHeader h{};
        CHECK(pread(sourceFile.n, &h, sizeof(h), 0) == sizeof(h) && h.version == 11);
        return h;
    };
    auto before = header();
    writeFile(r + "/bridge", Writer().beginObject().fieldInt("intervalMs", 80).key("channels").beginArray()
        .beginObject().field("node", "edge").field("device", "pcs").field("ring", t.ring).fieldInt("capacity", 1024)
        .field("epochLedger", r + "/epoch").fieldInt("mappingEpoch", 1).fieldInt("clockEpoch", 1)
        .key("inputs").beginArray().beginObject().field("segment", t.segment).key("points")
        .raw(R"([{"index":27,"code":"power","maxAgeMs":60000},{"index":28,"code":"expired","maxAgeMs":60000}])")
        .endObject().endArray().endObject().endArray().endObject().text());
    Child("StationMpstBridge", r + "/bridge", "--validate").finish(0);
    CHECK(fs::file_size(r + "/epoch") == 0);
    Child process("StationMpstBridge", r + "/bridge");
    auto identity = source(parseJson(feed(t, false)));
    StationAtomicSampleRing::Observer tap;
    StationAtomicSampleRecord record{};
    await("bridge", [&] { return tap.read(t.ring, identity, record) == StationRingResult::Ok; });
    CHECK(std::string(record.pointCode) == "power" && record.value == 3.25 && record.quality == 1 &&
          record.receivedMonotonicMs > 0 && record.deviceTsMs == p.ts && !stationSampleDeadline(record));
    await("expired", [&] { return tap.read(t.ring, identity, record) == StationRingResult::Ok; });
    CHECK(std::string(record.pointCode) == "expired" && record.quality == int(StationMpstQuality::Expired));
    std::cout << "PASS live MPST v11 whitelist and expiry -> SAS1\n";
    writeFile(r + "/telemetry", Writer().beginObject().key("feed").raw(feed(t, false)).fieldInt("stationId", 11)
        .field("epochLedger", r + "/sender.epoch").field("hmacKeyFile", r + "/tx.key").fieldInt("scale", 100)
        .fieldInt("replayMs", 5000).key("output").beginObject().field("mode", "B").field("directory", r + "/ferry")
        .endObject().endObject().text());
    writeFile(r + "/hist", Writer().beginObject().key("feed").raw(feed(t, true)).fieldInt("queueId", 5)
        .fieldInt("quotaMiB", 16).fieldInt("minFreeMiB", 1).endObject().text());
    Child sender("StationTelemetryDaemon", r + "/telemetry", "--once");
    Child history("StationHistoryDaemon", r + "/hist", "--once");
    sender.finish(0);
    history.finish(0);
    udpReplay(t);
    boundedFerry(t);
    process.finish();
    auto after = header();
    CHECK(before.pointUpdateSequence == after.pointUpdateSequence && before.writeSequence == after.writeSequence &&
          before.persistentSequence == after.persistentSequence && before.latestCount == after.latestCount);
    namespace tx = telemetry;
    tx::Secret secret{};
    std::memcpy(secret.data(), readFile(r + "/tx.key", true).data(), secret.size());
    tx::KeyRing keys({5000, 1000, 7000, 6000}, [&](auto) { return secret; });
    keys.provision({{11, 22, tx::Stream::Telemetry}, tx::Direction::ZoneIIToIII, 1, 1, 1, 10000, 0, {}, false});
    tx::Receiver receiver(r + "/receiver.db", keys, stationMonotonicMs);
    unsigned found = 0;
    for (auto &file : fs::directory_iterator(r + "/ferry")) {
        auto path = file.path();
        if (path.extension() != ".manifest")
            continue;
        CHECK(tx::UnidirectionalFileFerry::ingest(r + "/ferry", path.stem().string(), receiver) == tx::Receipt::Accepted);
        auto bytes = readFile(path.replace_extension(".batch").string(), false);
        auto batch = tx::detail::decode(bytes, tx::detail::header(bytes), keys, stationMonotonicMs());
        CHECK(batch.points.at(0).scaledValue == 325 && batch.points[0].pointCode == 42);
        ++found;
    }
    CHECK(found > 0);
    auto batches = rows(r + "/history/history.0.db", "SELECT body FROM history_payload ORDER BY n");
    CHECK(!batches.empty());
    auto sample = history::detail::decode(batches.front()).at(0);
    CHECK(sample.sourceId == 22 && sample.pointCode == 42 && sample.engineeringValue == 3.25 && !sample.valueQuality);
    std::cout << "PASS same SAS1: signed Mode B ferry + SQLite bounded history; MPST counts unchanged\n";
}
} // namespace
int main(int argc, char **argv) {
    try {
        umask(0077);
        bin = argc > 1 ? argv[1] : fs::absolute(argv[0]).parent_path().string();
        if (argc > 2)
            launcher = argv[2]; // optional local QEMU user-mode wrapper for fork/exec children
        Temp t;
        ha(t.root);
        ups(t.root);
        bridge(t);
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
