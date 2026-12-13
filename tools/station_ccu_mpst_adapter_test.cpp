#include "../src/station_ccu_ipc_internal.hpp"
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/station_time_sync.hpp"
#include "edge_gateway/writeback_outcome.hpp"
#include "edge_gateway/writeback_service.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/mman.h>
#include <sys/wait.h>

namespace {
using namespace edge_gateway;
using namespace edge_gateway::ccu_ipc;
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #x); } while (0)
const std::string resource = R"({"physicalDeviceId":"test-pcs","controlDimension":"ActivePower"})";
const std::string approval = R"({"stationId":"test-site","mappingEpoch":7})";
const std::string term = R"({"term":"1"})";
constexpr std::uint32_t output = 1234, input = 4321; // isolated fixture only
constexpr double target = 2.75, safe = -0.5;
void writeFile(const std::string &path, const std::string &body) {
    std::ofstream file(path);
    file << body;
    file.close();
    CHECK(file && chmod(path.c_str(), 0600) == 0);
}
void waitChild(pid_t pid, int expected = 0) {
    int status = 0;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == expected);
}
std::string replace(std::string s, const std::string &from, const std::string &to) {
    return s.replace(s.find(from), from.size(), to);
}
JsonValue success(const StationCcuIpcClient &c, const std::string &op, const std::string &body = "{}") {
    auto r = c.call(op, body);
    if (!r.ok)
        throw std::runtime_error(op + ": " + r.error);
    return parseJson(r.payload);
}
struct Fixture {
    std::string exe, root, socket, marker, key, config, binding;
    std::string shm = "/p51_" + maintenance_v2::toHex(randomBytes(12));
    MemoryPointStore store{shm, MemoryStoreOpenMode::CreateExclusive};
    pid_t gate = -1, driver = -1;
    explicit Fixture(const std::string &program) : exe(program) {
        auto base = std::getenv("GATEWAY_MIGRATION_TEST_BACKUP_DIR");
        root = std::string(base ? base : "/var/tmp") + "/p51-XXXXXX";
        CHECK(mkdtemp(root.data()));
        for (auto name : {"/ledger", "/anchor", "/run"})
            CHECK(mkdir((root + name).c_str(), 0700) == 0);
        socket = root + "/run/gate.sock";
        marker = root + "/approval";
        key = root + "/key";
        config = root + "/config";
        writeFile(key, randomBytes(48));
        writeFile(marker, approval);
        binding = resource.substr(0, resource.size() - 1) + ",\"shmName\":" + quote(shm) +
            ",\"writeIndex\":" + std::to_string(output) + ",\"readbackIndex\":" + std::to_string(input) +
            R"(,"minValue":-5,"maxValue":5,"readbackTolerance":0.05,"safeFallbackValue":-0.5,)"
            R"("readbackTimeoutMs":500,"maxReadbackAgeMs":3000})";
    }
    ~Fixture() {
        for (auto child : {driver, gate}) {
            if (child > 0) {
                kill(child, SIGKILL);
                waitpid(child, nullptr, 0);
            }
        }
        shm_unlink(shm.c_str());
        fs::remove_all(root);
    }
    std::string body(bool controlled = true) const {
        std::string b = "{\"stationId\":\"test-site\",\"ledgerDir\":" + quote(root + "/ledger") +
            ",\"anchorDir\":" + quote(root + "/anchor") + ",\"socketPath\":" + quote(socket) +
            ",\"hmacKeyFile\":" + quote(key) + R"(,"allowedUids":[0],"allowedPeers":[{"peerId":"a","uid":0,"gid":)" +
            std::to_string(getegid()) + R"(}],"provisionEmpty":true,"conflictGraph":{"mappingEpoch":7,"resources":[)" +
            resource + R"(],"couplings":[]})";
        if (controlled)
            b += R"(,"adapterMode":"mpstControlled","commissioningFile":)" + quote(marker) +
                ",\"southboundBindings\":[" + binding + "]";
        return b + "}";
    }
    void spawn(const std::string &json, bool validate = false) {
        writeFile(config, json);
        gate = fork();
        CHECK(gate >= 0);
        if (!gate) {
            execl(exe.c_str(), exe.c_str(), "--config", config.c_str(), validate ? "--validate" : nullptr, nullptr);
            _exit(127);
        }
    }
    void reject(const std::string &json) {
        spawn(json, true);
        waitChild(gate, 1);
        gate = -1;
        CHECK(store.getStats().writeSequence == 0);
    }
    StationCcuIpcClient start(bool controlled = true) {
        spawn(body(controlled));
        for (int i = 0; i < 800 && !fs::exists(socket); ++i)
            usleep(10000);
        StationCcuIpcClient c(socket, "a", key, 5000);
        CHECK(text(success(c, "health"), "adapterMode") == (controlled ? "mpstControlled" : "dryRun"));
        return c;
    }
    void stop() {
        CHECK(kill(gate, SIGTERM) == 0);
        waitChild(gate);
        gate = -1;
    }
};
void invalid(const std::string &exe) {
    Fixture f(exe);
    auto valid = f.body();
    CHECK(!unlink(f.marker.c_str()));
    f.reject(valid);
    writeFile(f.marker, approval);
    CHECK(!chmod(f.marker.c_str(), 0644));
    f.reject(valid);
    writeFile(f.marker, replace(approval, "7", "8"));
    f.reject(valid);
    writeFile(f.marker, replace(approval, "test-site", "other"));
    f.reject(valid);
    writeFile(f.marker, approval);
    auto alias = f.marker + "-alias";
    CHECK(!link(f.marker.c_str(), alias.c_str()));
    f.reject(valid);
    CHECK(!unlink(alias.c_str()) && !symlink(f.marker.c_str(), alias.c_str()));
    f.reject(replace(valid, f.marker, alias));
    f.reject(replace(valid, f.binding, ""));
    f.reject(replace(valid, "\"adapterMode\":\"mpstControlled\",", ""));
    f.reject(replace(valid, f.binding, f.binding + "," + f.binding));
    f.reject(replace(valid, f.binding, replace(f.binding, "test-pcs", "other")));
    f.reject(replace(valid, "mpstControlled", "dryRun"));
    f.reject(replace(valid, "-0.5", "6"));
    f.reject(replace(valid, "0.05", "-1"));
    f.reject(replace(valid, "500,", "49,"));
    f.reject(replace(valid, "3000}", "0}"));
    f.reject(replace(valid, ":1234,", ":0,"));
    f.reject(replace(valid, f.binding, replace(f.binding, ":1234,", ":1234,\"extra\":true,")));
    f.reject(replace(valid, f.shm, "/invalid/name"));
    auto missing = f.shm + "_absent";
    f.reject(replace(valid, f.shm, missing));
    CHECK(shm_open(missing.c_str(), O_RDWR, 0) == -1 && errno == ENOENT);
}
std::string startCommand(Fixture &f, const StationCcuIpcClient &c) {
    auto lease = success(c, "open", term);
    auto base = "{\"term\":\"1\",\"intent\":{\"sessionId\":\"s\",\"resource\":" + resource +
        ",\"target\":\"2.75\",\"qualifier\":0,\"deadlineMonoMs\":" +
        std::to_string(integer(lease, "leaseUntilMonoMs") - 1) + "},";
    auto select = base + "\"ttlMs\":8000}";
    CHECK(!c.call("select", replace(select, "2.75", "5.01")).ok);
    CHECK(!c.call("select", replace(select, "test-pcs", "other")).ok);
    CHECK(f.store.getStats().writeSequence == 0);
    auto selected = success(c, "select", select);
    auto submit = base + "\"selectId\":" + quote(text(selected, "selectId")) + "}";
    CHECK(!c.call("submit", replace(submit, "2.75", "-6")).ok);
    CHECK(!c.call("submit", replace(submit, "test-pcs", "other")).ok);
    CHECK(f.store.getStats().writeSequence == 0);
    return text(success(c, "submit", submit), "txId");
}
enum class Scenario { Success, Refused, Silent, Transport, WrongValue, Deviation, Stale, BadQuality, RollbackDenied, Disconnected };
void drive(const std::string &name, const std::string &id, Scenario scenario, bool rollbackExpected) {
    MemoryPointStore s(name, MemoryStoreOpenMode::OpenExisting);
    for (int i = 0; i <= int(rollbackExpected); ++i) {
        std::vector<PendingWriteCommand> requests;
        for (int n = 0; n < 600 && requests.empty(); ++n) {
            usleep(10000);
            requests = s.drainPendingWriteCommands();
        }
        CHECK(requests.size() == 1);
        const auto &c = requests.front();
        CHECK(!c.highPriority && c.index == output && c.acceptedMonotonicMs && c.value == (i ? safe : target));
        CHECK(i ? c.cmdId != id && c.cmdId.find("safe-") == 0 : c.cmdId == id);
        if (scenario == Scenario::Silent)
            return;
        auto r = beginWritebackResult(c, stationWallMs());
        bool ok = scenario != Scenario::Refused && !(i && scenario == Scenario::RollbackDenied);
        auto stage = !ok ? kWritebackFailedStage : scenario == Scenario::Transport ? kWritebackSubmittedStage :
            kWritebackSucceededStage;
        completeWritebackResult(r, ok, "fixture", stage, stationWallMs());
        if (scenario == Scenario::WrongValue)
            r.value += 1;
        s.recordWritebackResult(r);
        PointValue p;
        p.index = input;
        p.value = i ? safe : target;
        if (!i && (scenario == Scenario::Deviation || scenario == Scenario::RollbackDenied ||
                   scenario == Scenario::Disconnected))
            p.value = 4;
        while (stationWallMs() <= c.ts)
            usleep(1000);
        p.ts = stationWallMs();
        if (!i && scenario == Scenario::Stale)
            p.ts -= 6000;
        if (!i && scenario == Scenario::BadQuality)
            p.quality = 0;
        s.putLatest(p);
    }
}
void exercise(const std::string &exe, Scenario scenario) {
    Fixture f(exe);
    auto c = f.start();
    auto tx = startCommand(f, c);
    auto query = "{\"txId\":" + quote(tx) + "}";
    auto row = success(c, "query", query);
    auto id = text(row, "commandId");
    CHECK(text(row, "receiptStatus") == "pending" && !row.find("receipt"));
    auto proof = "{\"txId\":" + quote(tx) + ",\"proof\":";
    auto suffix = ",\"attemptNo\":\"1\",\"deviceCommandSeq\":" + quote(tx) + "}";
    auto evidence = proof + quote(id) + suffix;
    CHECK(!c.call("reconcile", evidence).ok);
    bool rollback = scenario == Scenario::Deviation || scenario == Scenario::BadQuality ||
        scenario == Scenario::Stale || scenario == Scenario::RollbackDenied || scenario == Scenario::Disconnected;
    f.driver = fork();
    CHECK(f.driver >= 0);
    if (!f.driver) {
        try {
            drive(f.shm, id, scenario, rollback);
            _exit(0);
        } catch (const std::exception &e) {
            std::cerr << e.what() << '\n';
            _exit(1);
        }
    }
    if (scenario == Scenario::Disconnected) {
        // No query, reconcile or finish while the independent driver awaits the safety write.
        waitChild(f.driver);
        f.driver = -1;
        row = success(c, "query", query);
        CHECK(text(row, "rollbackStatus") == "matched" && !row.find("closedLoopStatus"));
        CHECK(!c.call("reconcile", evidence).ok && f.store.getStats().writeSequence == 2);
        f.stop();
        return;
    }
    if (!rollback) {
        waitChild(f.driver);
        f.driver = -1;
    }
    if (scenario == Scenario::Silent)
        usleep(550000);
    for (int i = 0; i < 100; ++i) {
        row = success(c, "query", query);
        if (!rollback || text(row, "receiptStatus") == "succeeded")
            break;
        usleep(10000);
    }
    CHECK(!c.call("reconcile", proof + "\"fake\"" + suffix).ok);
    if (scenario != Scenario::Success && !rollback) {
        CHECK(!row.find("receipt") && !row.find("stable") && !c.call("reconcile", evidence).ok);
        CHECK(!c.call("finish", proof + quote(id) + "}").ok);
        CHECK(text(success(c, "query", query), "state") == "MaybeSent");
        CHECK(f.store.getStats().writeSequence == 1);
    } else {
        CHECK(text(row, "receipt") == id && text(row, "receiptStatus") == "succeeded");
        success(c, "reconcile", evidence);
        row = success(c, "query", query);
        CHECK(text(row, "state") == "ConfirmedUnstable" && !row.find("closedLoopStatus"));
        auto finish = proof + quote(text(row, "closedLoopProof")) + "}";
        CHECK(!c.call("finish", proof + "\"fake\"}").ok);
        if (!rollback) {
            CHECK(text(row, "stable") == text(row, "closedLoopProof"));
            success(c, "finish", finish);
            row = success(c, "query", query);
            CHECK(text(row, "state") == "Completed" && text(row, "closedLoopStatus") == "ConfirmedStable");
            CHECK(text(row, "readbackValue") == "2.75" && f.store.getStats().writeSequence == 1);
        } else {
            CHECK(!row.find("stable") && !c.call("finish", finish).ok);
            waitChild(f.driver);
            f.driver = -1;
            CHECK(!c.call("finish", finish).ok);
            row = success(c, "query", query);
            CHECK(!row.find("stable") && !row.find("closedLoopStatus") && text(row, "state") == "ConfirmedUnstable");
            CHECK(text(row, "rollbackStatus") == (scenario == Scenario::RollbackDenied ? "failed" : "matched"));
            CHECK(f.store.getWritebackResult(text(row, "rollbackCommandId"), output));
            CHECK(f.store.getStats().writeSequence == 2 && f.store.getStats().pendingWriteCount == 0);
            auto audit = readFile(f.root + "/ledger/mpst-audit.jsonl", false);
            CHECK(audit.find(id) != audit.npos && audit.find(text(row, "rollbackCommandId")) != audit.npos &&
                  audit.find("rollback-result") != audit.npos);
        }
    }
    f.stop();
}
} // namespace
int main(int argc, char **argv) {
    try {
        CHECK(argc == 2 && geteuid() == 0);
        umask(0077);
        invalid(argv[1]);
        {
            Fixture f(argv[1]);
            auto c = f.start(false);
            success(c, "open", term);
            CHECK(f.store.getStats().writeSequence == 0);
            f.stop();
        }
        for (auto scenario : {Scenario::Success, Scenario::Refused, Scenario::Silent, Scenario::Transport,
                              Scenario::WrongValue, Scenario::Deviation, Scenario::Stale, Scenario::BadQuality,
                              Scenario::RollbackDenied, Scenario::Disconnected})
            exercise(argv[1], scenario);
        std::cout << "station_ccu_mpst_adapter PASS\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
