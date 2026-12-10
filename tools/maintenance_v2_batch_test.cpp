// Isolated Service::handle tests: private SHM and SQLite, no listener or driver.
#include "../src/maintenance_v2/v2_files.hpp"
#include "../src/maintenance_v2/v2_json.hpp"
#include "../src/maintenance_v2/v2_process.hpp"
#include "../src/maintenance_v2/v2_service.hpp"
#include "edge_gateway/memory_point_store.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace edge_gateway;
using namespace edge_gateway::maintenance_v2;
using namespace std::chrono_literals;

namespace {
void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

void testPair(const std::string& root) {
    const auto key = root + "/key", cert = root + "/cert";
    const auto tmpKey = key + ".tmp", tmpCert = cert + ".tmp";
    auto conflict = [&] {
        writeFileAtomic(tmpKey, "new");
        writeFileAtomic(tmpCert, "new");
        int error = 0;
        require(!publishNewPair(tmpKey, key, tmpCert, cert, &error) && error == EEXIST, "publish conflict");
        require(!exists(tmpKey) && !exists(tmpCert), "both temporaries removed");
    };
    writeFileAtomic(cert, "old");
    conflict();
    require(!exists(key) && readFileOr(cert) == "old", "new key retracted, existing certificate preserved");
    removeFile(cert);
    writeFileAtomic(key, "old");
    conflict();
    require(!exists(cert) && readFileOr(key) == "old", "existing key preserved");
}

// Synthetic one-time vectors. Only this temporary fixture trusts the test public key.
std::string ticket(const std::string& id, const std::string& signature) {
    const std::string payload = R"({"actions":["control.batch"],"constraints":{"pointIndexes":[101,102,103]},)"
        R"("expiresAt":4102444800000,"issuedAt":0,"keyId":"test","level":2,"machineCode":"UNIT-BATCH",)"
        R"("notBefore":0,"oneTime":true,"ticketId":)" + quote(id) + R"(,"ticketVersion":1})";
    auto encoded = base64Encode(payload);
    while (encoded.back() == '=') encoded.pop_back();
    std::replace(encoded.begin(), encoded.end(), '+', '-');
    std::replace(encoded.begin(), encoded.end(), '/', '_');
    return encoded + "." + signature;
}

void testBatch(const std::string& root, const std::string& shm) {
    Options options;
    require(options.controlBatchDeadlineMs == 6000 && options.controlPointMinWaitMs == 500, "production budgets");
    options.controlBatchDeadlineMs = 600;
    options.controlPointMinWaitMs = 100;
    options.stateDirectory = root + "/state";
    options.materialDirectory = root + "/material";
    DirectConfig config;
    config.v2.enabled = true;
    config.identityConfigFile = root + "/device_identity.json";
    config.appConfigFile = root + "/apps/test.json";
    const auto ledger = root + "/dedup.db";
    makeDirectories(options.materialDirectory);
    makeDirectories(options.stateDirectory);
    makeDirectories(parentOf(config.appConfigFile));
    writeFileAtomic(config.identityConfigFile, R"({"machineCode":"UNIT-BATCH"})");
    writeFileAtomic(options.materialDirectory + "/trusted-ticket-keys.json",
                    R"({"keys":[{"keyId":"test","publicKey":"1F/3xDheHd7gtck4OGwgm7QKXhP7DYH56C7r/kxJ4ts="}]})");
    std::string points;
    for (int i = 101; i <= 103; ++i) {
        if (!points.empty()) points += ',';
        points += "{\"index\":" + std::to_string(i) + ",\"pointCode\":\"mode" + std::to_string(i) +
            R"(","category":"command","write":{"enable":true,"dataType":"uint8","scale":1,)"
            R"("can":{"frameId":"0x)" + std::to_string(i) + R"(","bitLength":8}}})";
    }
    writeFileAtomic(root + "/can.json", R"({"protocol":{"type":"can_socketcan","can":{"interfaceName":"vcan0"}},)"
        R"("memoryStore":{"sharedMemoryName":)" + quote(shm) + ",\"controlDedupPath\":" + quote(ledger) +
        R"(},"meters":[{"meterCode":"UNIT-CAN","points":[)" + points + "]}]}");
    writeFileAtomic(config.appConfigFile, "{\"identityConfigFile\":" + quote(config.identityConfigFile) +
        ",\"deviceConfigFiles\":[" + quote(root + "/can.json") + "],\"mqttDriver\":{\"sharedMemoryName\":" + quote(shm) + "}}");
    MemoryStoreConfig cfg;
    cfg.sharedMemoryName = shm;
    MemoryPointStore store(cfg);
    Request first;
    first.method = "POST";
    first.path = "/api/v2/control/batch";
    SessionStore sessions(options.stateDirectory + "/sessions.json", 60000, 60000);
    std::int64_t expiresAt;
    first.headers["authorization"] = "Bearer " + sessions.create("unit", nowMs(), &expiresAt);
    first.headers["x-gz-field-ticket"] = ticket("first", "sWyr_krapwAnvoYSRwqQ189C9tESzycJdnKYwmZg-j9lrJMfgp8d3GothlWRBzPOnC2ZHek5OS4joZqWbPApBA");
    first.body = R"({"machineCode":"UNIT-BATCH","dryRun":false,"commands":[{"index":101,"value":1,"cmdId":"a"},)"
                 R"({"index":102,"value":1,"cmdId":"b"},{"index":103,"value":1,"cmdId":"c"}]})";
    auto second = first;
    second.headers["x-gz-field-ticket"] = ticket("second", "erBa7HfRwCvHk2wlVJ46rj-AQIv50dmz_5-i8wXG0WH3xZBPp23yWVvKoWcYlgsEW9pQT9ZWzBfj70N1c1zhAA");
    second.body = R"({"machineCode":"UNIT-BATCH","dryRun":false,"commands":[{"index":102,"value":1,"cmdId":"retry"}]})";
    auto dry = first;
    dry.headers.erase("x-gz-field-ticket");
    dry.body.replace(dry.body.find("false"), 5, "true");
    Service service(config, options, "");
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto running = std::async(std::launch::async, [&] {
        auto response = service.handle(first);
        return std::make_pair(response, Clock::now() - start);
    });
    // Synchronize on actual admission rather than a fixed scheduling delay.
    while (store.peekPendingWriteCommands().empty() && running.wait_for(2ms) != std::future_status::ready &&
           Clock::now() - start < 900ms) {}
    const auto busy = service.handle(second);
    const auto preview = service.handle(dry);
    const auto [reply, elapsed] = running.get();
    const auto body = parseJson(reply.body);
    require(reply.status == 200 && body.find("results"), reply.body);
    const auto& rows = body.find("results")->asArray().values;
    require(rows.size() == 3 && str(*rows[0], "stage") == "writeback-timeout", reply.body);
    require(elapsed < 900ms, "batch exceeded 900ms");
    for (int i : {1, 2}) {
        const auto& row = *rows[i];
        require(str(row, "stage") == "batch-timeout" && str(row, "driverStage") == "not-submitted" &&
                str(row, "rejectReason") == "batch_timeout" && !boolean(row, "accepted", true) &&
                !boolean(row, "verifyPassed", true) && str(row, "outcome") == "failed" &&
                row.find("adoptedValue") && row.find("adoptedValue")->isNull(), reply.body);
    }
    std::int64_t n;
    require(integer(body, "notSubmitted", &n) && n == 2 && integer(body, "batchDeadlineMs", &n) && n == 600 &&
            integer(body, "resultWaitMs", &n) && n > 600, reply.body);
    require(busy.status == 409 && str(parseJson(busy.body), "code") == "control_busy", busy.body);
    require(preview.status == 200 && boolean(parseJson(preview.body), "success", false) &&
            integer(parseJson(preview.body), "accepted", &n) && n == 3, preview.body);
    const auto pending = store.peekPendingWriteCommands();
    require(pending.size() == 1 && pending.front().cmdId == "a", "only first command queued");
    // result() hides reserved rows; inspect the complete isolated ledger instead.
    std::string python;
    require(findExecutable("python3", &python), "python3 required for ledger inspection");
    const auto ids = runCommand({python, "-c", "import sqlite3,sys; print(*[r[0] for r in sqlite3.connect(sys.argv[1])"
        ".execute('SELECT cmd FROM control_dedup_v1')])", ledger}, 5000);
    require(ids.exitCode == 0 && ids.output == "a\n", "unexpected ledger: " + ids.output);
    const auto audit = readFileOr(options.stateDirectory + "/audit.jsonl");
    require(audit.find("102:batch-timeout,103:batch-timeout") != std::string::npos, "missing audit outcomes");
    const auto retry = service.handle(second);
    require(retry.status == 200, "busy consumed one-time ticket: " + retry.body);
    const auto replay = service.handle(second);
    require(replay.status == 403 && str(parseJson(replay.body), "code") == "replayed", "one-time replay not refused");
    std::cout << "batch elapsed=" << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
              << "ms; notSubmitted=2; queue/ledger/audit, busy retry, dry-run and pair conflicts passed\n";
}
}  // namespace

int main() {
    char pattern[] = "/tmp/gz-batch-XXXXXX";
    const char* dir = ::mkdtemp(pattern);
    if (!dir) return 1;
    const auto shm = "gz_batch_" + std::to_string(::getpid());
    int result = 0;
    try {
        testPair(dir);
        testBatch(dir, shm);
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        result = 1;
    }
    MemoryPointStore::cleanupOrphanedSegment(shm);
    std::filesystem::remove_all(dir);
    return result;
}
