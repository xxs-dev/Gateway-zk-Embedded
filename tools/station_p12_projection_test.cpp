#include "station_p12_support.hpp"
#include "edge_gateway/agc_avc_controller.hpp"
#include "../src/maintenance_v2/v2_json.hpp"
using namespace p12;
int main() {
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
}
