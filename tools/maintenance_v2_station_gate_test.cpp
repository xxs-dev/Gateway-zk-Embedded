#include "edge_gateway/station_time_sync.hpp"
#include "edge_gateway/station_safety_runtime.hpp"
// Service and loopback TLS regressions with a private queue and an independent Modbus sink.
#include "../src/maintenance_v2/v2_files.hpp"
#include "../src/maintenance_v2/v2_json.hpp"
#include "../src/maintenance_v2/v2_process.hpp"
#include "../src/maintenance_v2/v2_service.hpp"
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/json_value.hpp"
#include "edge_gateway/writeback_service.hpp"
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unistd.h>
using namespace edge_gateway;
using namespace maintenance_v2;
namespace fs = std::filesystem;
void check(bool v, const char *why) {
    if (!v)
        throw std::runtime_error(why);
}
// This counter belongs to the transport, not the ingress queue. Exercise it once
// through real queue scheduling and CommandExecutor before trusting a zero delta.
class FieldSink final : public IModbusClient {
  public:
    unsigned writes = 0;
    std::vector<uint16_t> readCoils(int, int, int) override { return {1}; }
    std::vector<uint16_t> readDiscreteInputs(int, int, int) override { return {1}; }
    std::vector<uint16_t> readHoldingRegisters(int, int, int) override { return {1}; }
    std::vector<uint16_t> readInputRegisters(int, int, int) override { return {1}; }
    void writeSingleCoil(int, int, bool) override { ++writes; }
    void writeSingleRegister(int, int, uint16_t) override { ++writes; }
    void writeMultipleRegisters(int, int, const std::vector<uint16_t> &) override { ++writes; }
};
int main() {
    char dir[] = "/tmp/station-v2-XXXXXX";
    check(mkdtemp(dir) != nullptr, "temporary directory");
    const std::string root = dir, shm = "station_gate_" + std::to_string(getpid());
    struct Cleanup {
        std::string root, shm;
        ~Cleanup() {
            fs::remove_all(root);
            fs::remove("/dev/shm/" + shm);
        }
    } cleanup{root, shm};
    Options o;
    o.stationGuardCommand = {"/usr/bin/python3", "-B", STATION_FIXTURE, "--guard", root + "/fixture"};
    o.stationPolicy.nodeProfile = "coord";
    o.stationPolicy.nodeId = "test-node";
    o.stationPolicy.manifestGeneration = 1;
    o.stateDirectory = root + "/state";
    o.materialDirectory = root + "/material";
    DirectConfig c;
    c.identityConfigFile = root + "/config/runtime/device_identity.json";
    c.appConfigFile = root + "/config/runtime/apps/monitor.json";
    fs::create_directories(o.stateDirectory);
    fs::create_directories(o.materialDirectory);
    fs::create_directories(parentOf(c.appConfigFile));
    writeFileAtomic(c.identityConfigFile, R"({"machineCode":"UNIT-STATION"})");
    writeFileAtomic(c.appConfigFile, "{\"mqttDriver\":{\"sharedMemoryName\":\"" + shm + "\"}}");
    writeFileAtomic(o.materialDirectory + "/trusted-ticket-keys.json",
                    R"({"keys":[{"keyId":"test","publicKey":"/sZQW++eadMoPfK6W7nz5IwffRbhCM4qtn0lpccvWW8="}]})");
    Request r;
    r.method = "POST";
    r.body =
        R"({"machineCode":"UNIT-STATION","dryRun":false,"commands":[{"index":101,"value":1,"cmdId":"test"}]})";
    SessionStore sessions(o.stateDirectory + "/sessions.json", 60000, 60000);
    std::int64_t expiry;
    r.headers["authorization"] = "Bearer " + sessions.create("test", nowMs(), &expiry);
    r.headers["x-gz-field-ticket"] =
        "eyJhY3Rpb25zIjpbImNvbnRyb2wuYmF0Y2giXSwiY29uc3RyYWludHMiOnsicG9pbnRJbmRleGVzIjpbMTAxXX0sImV4cGlyZXNBdCI6N"
        "DEwMjQ0NDgwMDAwMCwiaXNzdWVkQXQiOjAsImtleUlkIjoidGVzdCIsImxldmVsIjozLCJtYWNoaW5lQ29kZSI6IlVOSVQtU1RBVElPTi"
        "IsIm5vdEJlZm9yZSI6MCwib25lVGltZSI6dHJ1ZSwidGlja2V0SWQiOiJzdGF0aW9uLW5lZ2F0aXZlIiwidGlja2V0VmVyc2lvbiI6MX0"
        ".chcMjMBxqxpShuFwH3TaP-F2rrJgPeCPSljZKpQ6Qo4CqaMlKC8IOwGNpF4sc-hrHIzHaZtdp5RKYy3sQMNEDw";
    const auto otherToken = sessions.create("other", nowMs(), &expiry);
    TicketRequirement req;
    req.machineCode = "UNIT-STATION";
    req.action = "control.batch";
    req.level = 3;
    req.points = {101};
    req.nowMs = nowMs();
    std::string why;
    check(verifyTicket(r.headers["x-gz-field-ticket"],
                       loadTrustedKeys(o.materialDirectory + "/trusted-ticket-keys.json", &why), req)
              .ok,
          "valid signed L3 control ticket");
    MemoryStoreConfig cfg;
    cfg.sharedMemoryName = shm;
    MemoryPointStore store(cfg);
    PointDefinition point;
    point.index = 101;
    point.name = point.pointCode = "offline_probe";
    point.write.enable = true;
    point.write.function = 6;
    point.write.dataType = "uint16";
    point.write.byteOrder = "AB";
    point.write.length = 1;
    point.write.verifyAfterWrite = false;
    DeviceConfig device;
    device.machineCode = "UNIT-STATION";
    device.meterCode = "fixture";
    device.protocol.type = "modbus_rtu";
    device.points.push_back(point);
    auto sink = std::make_shared<FieldSink>();
    CommandExecutor executor(device, store, sink);
    WritebackService writeback(store, executor);
    PendingWriteCommand sentinel;
    sentinel.cmdId = "calibration";
    sentinel.index = 101;
    sentinel.value = 1;
    sentinel.ts = nowMs();
    store.submitWriteCommand(sentinel);
    writeback.processPendingWrites(nowMs());
    check(sink->writes == 1, "independent physical transport probe calibrated");
    const auto baseline = sink->writes;
    auto noWrites = [&] {
        const auto pending = store.peekPendingWriteCommands().size();
        writeback.processPendingWrites(nowMs());
        check(pending == 0 && sink->writes == baseline, "no queue or terminal transport writes");
    };
    for (auto role : {NodeProfile::Ccu, NodeProfile::Coord, NodeProfile::StationScada}) {
        o.stationPolicy.profile = role;
        o.stationPolicy.nodeProfile = role == NodeProfile::Coord ? "coord"
                                      : role == NodeProfile::Ccu ? "ccu"
                                                                 : "station-scada";
        std::string fixture = root + "/" + o.stationPolicy.nodeProfile;
        check(
            runCommand({"/usr/bin/python3", "-B", STATION_FIXTURE, "--seed", fixture, o.stationPolicy.nodeProfile},
                       10000)
                    .exitCode == 0,
            "fixture enrollment");
        o.stationGuardCommand = {"/usr/bin/python3", "-B", STATION_FIXTURE, "--guard", fixture};
        o.stationPolicy.allowedV2Routes = {"GET /api/v2/health", "POST /api/v2/config/apply",
                                           "POST /api/v2/config/restore"};
        o.stationTimeDiagnostic = [] { return std::string(R"({"timeSyncState":"Desync","permitActive":false})"); };
        int timingCase = 0;
        o.stationSafety = [&timingCase] {
            StationSafetyHealth h;
            if (timingCase) {
                StationAgcAvcSnapshot sample; sample.sampledMs = stationMonotonicMs(); sample.validUntilMs = sample.sampledMs+5000;
                sample.sourceState = StationDispatchSourceState::RemoteTracking; sample.raw = {100,10}; sample.unserved={30,0};
                sample.evidence.recent=StationConfirmation{17,StationConfirmationStatus::Executed,1000};
                h.stationAgcAvc=std::make_shared<const StationAgcAvcSnapshot>(sample);
            }
            h.network.state=LanState::DegradedSinglePath;h.network.active=LanPath::B;
            h.network.reason=LanReason::BusinessBlackhole;h.network.switches=2;
            h.ups.state=UpsState::OrderedShutdown;h.ups.watchdogBlocked=true;h.ups.reason=UpsReason::DualLow;
            if (timingCase) {
                h.ups.telemetryMeasured = timingCase == 1; // valid mains telemetry, no measured remaining time
                h.ups.outageSeconds = timingCase == 1 ? 7 : 0;
                h.ups.outageTimingBasis = timingCase == 1 ? OutageTiming::ElapsedMonotonic : OutageTiming::NoOutage;
            }
            return h;
        };
        Service server(c, o, "test");
        for (auto path :
             {"control/batch", "diag/execute", "debug-mode", "ota/uploads", "ota/jobs", "config/delete",
              "config/restore", "control.foo", "config/%61pply", "config//apply", "other"}) {
            r.path = std::string("/api/v2/") + path;
            Response denied;
            check(server.stationDenied(r, &denied) && denied.status == 403, "pre-body station denial");
            check(server.handle(r).status == 403, "dispatcher refused");
            noWrites();
        }
        check(readFileOr(o.stateDirectory + "/audit.jsonl").find("route outside station upper bound") !=
                  std::string::npos,
              "audited reason");
        if (role == NodeProfile::Coord) {
            const auto client = (fs::path(STATION_FIXTURE).parent_path() / "station_socket_probe.py").string();
            const auto port = runCommand({"/usr/bin/python3", "-I", "-B", client, "port"}, 3000);
            check(port.exitCode == 0, "loopback port allocation");
            auto tls = c;
            tls.v2.enabled = true;
            tls.v2.listenHosts = {"127.0.0.1"};
            tls.v2.listenPort = std::stoi(port.output);
            tls.allowedClientCidrs = {"127.0.0.1/32"};
            check(initTls(tls, o, std::cout, std::cerr) == 0, "create isolated TLS material");
            const auto headers = root + "/fixture-headers";
            writeFileAtomic(headers, "Authorization: " + r.headers["authorization"] +
                                         "\r\nX-GZ-Field-Ticket: " + r.headers["x-gz-field-ticket"] + "\r\n");
            int serverRc = -1;
            std::thread listener([&] { serverRc = run(tls, o); });
            const auto result = runCommand({"/usr/bin/python3", "-I", "-B", client,
                                            std::to_string(tls.v2.listenPort), headers, o.materialDirectory},
                                           20000);
            requestStop();
            listener.join();
            if (result.exitCode != 0)
                std::cerr << result.output;
            check(result.exitCode == 0 && serverRc == 0, "pre-body TLS path variants");
            noWrites();
        }
        r.path = "/api/v2/health";
        r.method = "GET";
        auto health = server.handle(r);
        check(health.status == 200, "authenticated health");
        auto healthDoc=json::JsonParser(health.body).parse();
        auto agc = healthDoc.find("stationAgcAvc");
        check(agc && !agc->find("available")->asBool() && agc->find("rawTargetPkw")->isNull(),
              "station dispatch projection missing producer is unavailable, not zero");
        auto forbiddenHealth = r;
        forbiddenHealth.method = "POST";
        check(server.handle(forbiddenHealth).status == 403, "station health is not a command channel");
        auto net=healthDoc.find("stationNetwork"),ups=healthDoc.find("stationUps");
        check(net && net->asObject().values.size()==6 && net->find("activePath")->asString()=="B" &&
              net->find("reason")->asString()=="BusinessBlackhole" && net->find("switchCount")->asNumber()==2,"network allowlist");
        check(ups && ups->asObject().values.size()==7 && ups->find("watchdogBlocked")->asBool() &&
              ups->find("outageSeconds")->isNull() && ups->find("outageTimingBasis")->asString()=="Unknown" &&
              !ups->find("timingBasis") && ups->find("reason")->asString()=="DualLow", "UPS allowlist");
        for (timingCase = 1; timingCase <= 2; ++timingCase) {
            auto actual = json::JsonParser(server.handle(r).body).parse();
            auto projection = actual.find("stationAgcAvc");
            check(projection && projection->find("available")->asBool() && projection->find("unservedPkw")->asNumber()==30 &&
                  projection->find("recentConfirmation")->asObject().values.size()==3,"fresh station health projection");
            const auto *u = actual.find("stationUps");
            check(u && u->find("telemetryMeasured")->asBool() == (timingCase == 1) &&
                  u->find("outageTimingBasis")->asString() == (timingCase == 1 ? "ElapsedMonotonic" : "NoOutage"),
                  "outage clock is independent of remaining telemetry or normal zero seconds");
        }
        check(health.body.find("\"timeSyncState\":\"Desync\"") != std::string::npos, "station clock diagnostics");
        r.method = "POST";
        r.path = "/api/v2/config/apply";
        for (auto key : {"nodeProfile", "allowV1Listener", "allowedV2Routes"}) {
            r.body = "{\"dryRun\":true,\"" + std::string(key) + "\":true}";
            check(server.handle(r).status == 403, "protected field");
        }
    }
    {
        o.stationPolicy.profile = NodeProfile::Coord;
        o.stationPolicy.nodeProfile = "coord";
        o.stationPolicy.allowedConfigScopes = {"control-group-limit"};
        o.stationPolicy.allowedV2Routes.push_back("GET /api/v2/config/transactions/{id}");
        o.stationGuardCommand = {"/usr/bin/python3", "-B", STATION_FIXTURE, "--guard", root + "/coord"};
        auto conf = c;
        conf.identityConfigFile = root + "/coord/image/config/runtime/device_identity.json";
        writeFileAtomic(
            o.materialDirectory + "/trusted-ticket-keys.json",
            R"({"keys":[{"keyId":"test","publicKey":"0HUjn2C7d7CFlrmYmg8XRsD8iOzKTrY0hR2enF0sQA0="}]})");
        r.headers["x-gz-field-ticket"] =
            "eyJhY3Rpb25zIjpbImNvbmZpZy5hcHBseSJdLCJjb25zdHJhaW50cyI6eyJjb25maWdQYXRocyI6WyIvb3B0L21vZGJ1cy1nYXRld"
            "2F5L2NvbmZpZy9ydW50aW1lL3N0YXRpb24vY29udHJvbC1ncm91cC1saW1pdC9wcm9qZWN0Lmpzb24iXX0sImV4cGlyZXNBdCI6ND"
            "EwMjQ0NDgwMDAwMCwiaXNzdWVkQXQiOjAsImtleUlkIjoidGVzdCIsImxldmVsIjozLCJtYWNoaW5lQ29kZSI6InRlc3Qtbm9kZSI"
            "sIm5vdEJlZm9yZSI6MCwib25lVGltZSI6dHJ1ZSwidGlja2V0SWQiOiJzdGF0aW9uLWFwcGx5IiwidGlja2V0VmVyc2lvbiI6MX0."
            "46CiOGe4hUklXLEZENpwk-p2mip9CbSjfDRCTX1OHrVOd6aILDHvwblfAodewxKBTKm0tB-WIJcEkyRRs6iNBw";
        Service server(conf, o, "fixture");
        const std::string fields = R"("scope":"control-group-limit","transitionId":"T","objectId":"project")";
        r.body = "{\"dryRun\":true," + fields + "}";
        auto trial = server.handle(r);
        if (trial.status != 200)
            std::cerr << trial.body << std::endl;
        check(trial.status == 200, "authenticated device dry run");
        const auto permit = str(parseJson(trial.body), "permit");
        check(!permit.empty(), "preview permit returned");
        r.body =
            "{\"dryRun\":false,\"reason\":\"isolated fixture\",\"permit\":" + quote(permit) + "," + fields + "}";
        auto lifecycle = [&](const char *state) {
            check(runCommand({"/usr/bin/python3", "-B", STATION_FIXTURE, "--state", root + "/coord", state}, 10000)
                          .exitCode == 0,
                  "local lifecycle authority");
        };
        for (auto state : {"starting", "degraded", "recovering"}) {
            lifecycle(state);
            check(server.handle(r).status == 403, "nonready node refused the old commit");
            lifecycle("ready");
            check(server.handle(r).status == 403, "recovery did not revive the old permit");
            r.body = "{\"dryRun\":true," + fields + "}";
            trial = server.handle(r);
            check(trial.status == 200, "fresh preview after ready");
            r.body = "{\"dryRun\":false,\"reason\":\"fixture\",\"permit\":" +
                     quote(str(parseJson(trial.body), "permit")) + "," + fields + "}";
        }
        auto commit = server.handle(r);
        if (commit.status != 200)
            std::cerr << commit.body << std::endl;
        check(commit.status == 200 && str(parseJson(commit.body), "state") == "healthy",
              "authenticated station commit");
        check(server.handle(r).status == 403, "consumed ticket/preview refused");
        auto tx = str(parseJson(commit.body), "transactionId");
        r.method = "GET";
        r.path = "/api/v2/config/transactions/" + tx;
        check(server.handle(r).status == 200, "own transaction visible");
        auto other = r;
        other.headers["authorization"] = "Bearer " + otherToken;
        check(server.handle(other).status == 403, "other session cannot inspect transaction");
        r.method = "POST";
        r.path = "/api/v2/config/apply";
    }
    fs::create_directories(root + "/data/runtime-production");
    o.stationPolicy = NodeDeploymentManifest{};
    r.body = R"({"machineCode":"UNIT-STATION","dryRun":false,"requestId":"legacy","files":[{"path":"/test"}]})";
    for (auto name : {"", "all-in-one"}) {
        o.stationPolicy.nodeProfile = name;
        Service legacy(c, o, "");
        auto probe = r;
        probe.method = "GET";
        probe.path = "/api/v2/health";
        const auto h = legacy.handle(probe);
        const auto legacyDoc = json::JsonParser(h.body).parse();
        check(h.status == 200 && legacyDoc.asObject().values.size() == 6 && h.body.find("station") == std::string::npos,
              "legacy health has no station extension");
        for(const auto* key : {"success", "status", "apiVersion", "maintenanceApi", "ts", "message"})
            check(legacyDoc.find(key) != nullptr, "legacy health key preserved");
        auto locked = legacy.handle(r);
        check(locked.status == 409 && locked.body.find("production_runtime_locked") != std::string::npos,
              "legacy production lock unchanged");
    }
    std::cout << "three station roles: valid L3; queue delta=0; simulated field-write delta="
              << (sink->writes - baseline) << "; legacy 409 intact\n";
}
