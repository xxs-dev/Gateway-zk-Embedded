#include "station_p12_support.hpp"
#include "edge_gateway/agc_avc_controller.hpp"
#include "../src/maintenance_v2/v2_station_health.hpp"
#include <sys/wait.h>
using namespace p12;
void healthProjection() {
    using namespace maintenance_v2;
    auto model = std::make_shared<StationAgcReadModel>();
    StationSafetyRuntime runtime("fixture", 1, "", model);
    Options options;
    options.stationSafety = [&] { return runtime.snapshot(); };
    auto inspect = [&](const char *reason, bool available) {
        Writer w;
        w.beginObject();
        writeStationHealth(w, options);
        w.endObject();
        auto doc = parseJson(w.text());
        auto h = doc.find("stationAgcAvc");
        CHECK(h && h->find("availabilityReason")->asString() == reason);
        CHECK(h->find("available")->asBool() == available && h->find("sourceState")->isNull() != available);
    };
    inspect("missing", false);
    StationAgcAvcSnapshot h;
    h.sampledMs = stationMonotonicMs() - 10;
    h.validUntilMs = h.sampledMs + 5000;
    model->publish(h);
    inspect("ok", true);
    h.validUntilMs = h.sampledMs + 1;
    model->publish(h);
    CHECK(!model->read(stationMonotonicMs()));
    inspect("expired", false);
}
int main() {
    // Never start the real runtime against host paths. The child sees no boot ID or device files.
    if (!geteuid()) {
        char jail[] = "/tmp/projection-XXXXXX";
        CHECK(mkdtemp(jail));
        auto pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            CHECK(!chroot(jail) && !chdir("/"));
            healthProjection();
            _exit(0);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid && status == 0);
        CHECK(!rmdir(jail));
    }
    StationDispatchInputs i;
    i.nowMs = 100;
    i.position = StationHardSwitch::Remote;
    i.grant.mode = StationSoftMode::Dispatch;
    i.grant.sessionEpoch = 7;
    StationAllocation a;
    a.mappingEpoch = 2;
    a.unserved = {30, 4};
    a.reason = "capacity-or-slew-limited";
    a.clusters.push_back({"private-cluster", "private-pcs", 10, 20, 3, true, "untrusted-raw-detail"});
    StationDispatchDecision d{StationDispatchSourceState::RemoteTracking, 2, true, {100, 10}, {70, 6}};
    StationLoopEvidence ev;
    ev.pccError = {1, 2};
    ev.stableWindowMs = 200;
    ev.stable = false;
    ev.unknownCount = 3;
    ev.recent = StationConfirmation{14, StationConfirmationStatus::Executed, 9000};
    ev.latencyUs = {1, 2, 3, 4};
    auto h = stationAgcProjection(i, d, AgcAvcRuntimeState::Active, a, ev, 200);
    StationAgcReadModel store;
    store.publish(h);
    const auto &readonly = store;
    CHECK(readonly.read(110) && !readonly.read(200));
    auto json = stationAgcDiagnostic(&h, 110);
    auto doc = maintenance_v2::parseJson(json);
    CHECK(doc.find("sourceState")->asString() == "RemoteTracking" &&
          doc.find("runtimeState")->asString() == "ACTIVE" &&
          doc.find("commandSource")->asString() == "remote");
    CHECK(doc.find("effectiveTargetPkw")->asNumber() == 70 && doc.find("unservedPkw")->asNumber() == 30 &&
          doc.find("unknownTransactionCount")->asNumber() == 3);
    CHECK(doc.find("pccErrorKvar")->asNumber() == 2 &&
          doc.find("latencySummary")->find("confirmUs")->asNumber() == 4 &&
          doc.find("recentConfirmation")->asObject().values.size() == 3);
    CHECK(json.find("private-") == std::string::npos && json.find("untrusted-raw") == std::string::npos);
    auto stale = maintenance_v2::parseJson(stationAgcDiagnostic(&h, 200));
    CHECK(!stale.find("available")->asBool() && stale.find("rawTargetQkvar")->isNull() &&
          stale.find("unknownTransactionCount")->isNull());
    auto missing = maintenance_v2::parseJson(stationAgcDiagnostic(nullptr, 100));
    CHECK(missing.find("availabilityReason")->asString() == "missing");
    CHECK(stale.find("availabilityReason")->asString() == "expired");
    CHECK(maintenance_v2::parseJson(store.diagnostic(200)).find("availabilityReason")->asString() == "expired");
    for (auto key : {"sourceState", "runtimeState", "hardSwitchPosition", "softMode", "latencyDistribution"})
        CHECK(missing.find(key)->isNull() && stale.find(key)->isNull());
    h.sourceState = StationDispatchSourceState::Failsafe;
    h.position = StationHardSwitch::Invalid;
    h.runtimeState = AgcAvcRuntimeState::Failsafe;
    h.validUntilMs = 2000;
    for (unsigned n = 1; n <= 1024; ++n) {
        h.sampledMs = 100 + n;
        h.evidence.latencyUs = {n, n * 2, {}, n};
        if (n == 1024)
            h.evidence.latencyUs[3].reset();
        h.evidence.latencyLimitUs = {1000, 2000, 1, 1000};
        store.publish(h);
    }
    auto current = maintenance_v2::parseJson(store.diagnostic(1124));
    CHECK(current.find("availabilityReason")->asString() == "ok" &&
          current.find("sourceState")->asString() == "Failsafe" &&
          current.find("runtimeState")->asString() == "FAILSAFE" &&
          current.find("hardSwitchPosition")->asString() == "invalid");
    auto dist = current.find("latencyDistribution");
    auto sample = dist->find("sample");
    CHECK(sample->find("count")->asNumber() == 1024 && sample->find("lastUs")->asNumber() == 1024 &&
          sample->find("p50Us")->asNumber() == 512 && sample->find("p95Us")->asNumber() == 973 &&
          sample->find("p999Us")->asNumber() == 1023 && sample->find("maxUs")->asNumber() == 1024 &&
          sample->find("exceededCount")->asNumber() == 24 && sample->find("missingCount")->asNumber() == 0);
    CHECK(dist->find("compute")->find("p95Us")->asNumber() == 1946 &&
          dist->find("submit")->find("missingCount")->asNumber() == 1024 &&
          dist->find("submit")->find("maxUs")->isNull());
    auto confirm = dist->find("confirm");
    CHECK(confirm->find("count")->asNumber() == 1023 && confirm->find("lastUs")->isNull() &&
          confirm->find("missingCount")->asNumber() == 1 && confirm->find("exceededCount")->asNumber() == 23 &&
          confirm->find("p999Us")->asNumber() == 1022 && store.read(1124)->latency[3].maxUs == 1023);
}
