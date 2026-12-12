#include "station_p12_support.hpp"
#include "agc_avc_test_fixture.hpp"
#include <cmath>
using namespace p12;
void recoveryGap(int reason) {
    Rig r;
    StationClusterAllocator alloc;
    auto t = topo();
    CHECK(alloc.commission(t, *r.gate));
    auto f = frame();
    auto &s = f.clusters.at("a");
    s.sampleSeq = 6;
    s.fault = true;
    CHECK(alloc.allocate(f).clusters[0].excluded);
    s.fault = false;
    s.sampleSeq = 7;
    CHECK(alloc.allocate(f).clusters[0].excluded);
    if (reason == 4) {
        f.configEpoch = ++t.configEpoch;
        CHECK(alloc.commission(t, *r.gate));
    } else if (reason) {
        auto bad = f;
        bad.clusters["a"].sampleSeq = 8;
        bad.clusters["a"].fault = true;
        if (reason == 1)
            bad.pcc.kva = stationMissing;
        if (reason == 2)
            bad.nowMs = bad.validUntilMs;
        if (reason == 3)
            ++bad.mappingEpoch;
        CHECK(!alloc.allocate(bad).feasible);
    }
    s.recoveryAck = true;
    s.sampleSeq = s.recoveryAckSeq = reason == 0 ? 11 : reason == 1 ? 9 : 8;
    for (int n = 0; n < 2; ++n) {
        auto a = alloc.allocate(f);
        CHECK(a.clusters.front().excluded && a.vectors.front().target.p == 0);
    }
    ++s.sampleSeq;
    CHECK(alloc.allocate(f).clusters.front().excluded); // old ack
    if (reason == 2) { // the site expired at 2000, but the fault sample itself was valid until 4000
        s.recoveryAckSeq = s.sampleSeq;
        CHECK(alloc.allocate(f).clusters.front().excluded);
        ++s.sampleSeq;
    }
    s.recoveryAckSeq = s.sampleSeq;
    auto a = alloc.allocate(f);
    CHECK(!a.clusters.front().excluded && a.vectors.front().target.p == 40);
}
void badSiteFault(bool repeat) {
    Rig r;
    StationClusterAllocator alloc;
    CHECK(alloc.commission(topo(), *r.gate));
    auto f = frame();
    auto &s = f.clusters.at("a");
    if (repeat) {
        s.sampleSeq = 6;
        s.fault = true;
        CHECK(alloc.allocate(f).clusters.front().excluded);
    }
    s.sampleSeq = 7;
    s.fault = false;
    auto before = alloc.allocate(f);
    CHECK(before.clusters.front().excluded == repeat);
    auto bad = f;
    bad.pcc.kva = stationMissing;
    bad.clusters.at("a").sampleSeq = 8;
    bad.clusters.at("a").fault = true;
    CHECK(!alloc.allocate(bad).feasible);
    if (repeat) {
        s.sampleSeq = 8;
        CHECK(alloc.allocate(f).clusters.front().excluded);
        s.recoveryAck = true;
        s.recoveryAckSeq = 9;
    }
    s.sampleSeq = 9;
    auto after = alloc.allocate(f);
    CHECK(after.clusters.front().excluded && after.vectors.front().target.p == 0);
    CHECK(!alloc.permitsComponent(f, before, before.vectors.front(), false, 40));
}
int main() {
    badSiteFault(false);
    badSiteFault(true);
    for (int reason = 0; reason <= 4; ++reason)
        recoveryGap(reason);
    Rig r;
    StationClusterAllocator alloc;
    auto t = topo();
    t.clusters.insert("b");
    CHECK(!alloc.commission(t, *r.gate));
    t.pcsGroups["second"] = {"b", "a"};
    CHECK(!alloc.commission(t, *r.gate));
    t.pcsGroups["second"] = {"b"};
    CHECK(alloc.commission(t, *r.gate));
    auto f = frame();
    f.clusters["a"] = cluster(40);
    f.clusters["b"] = cluster(30);
    f.groups["second"] = f.groups["pcs"];
    f.request = {100, 0};
    auto a = alloc.allocate(f);
    CHECK(a.feasible && a.vectors.size() == 2 && a.unserved.p == 30 && a.vectors[0].target.p == 40 &&
          a.vectors[1].target.p == 30);
    // Directional headroom and temperature/SOH derating change the split, not the physical budget.
    f.clusters["a"].soc = 80;
    f.clusters["b"].soc = 20;
    f.request.p = 20;
    a = alloc.allocate(f);
    CHECK(a.vectors[0].target.p > a.vectors[1].target.p);
    f.request.p = -20;
    a = alloc.allocate(f);
    CHECK(std::abs(a.vectors[0].target.p) < std::abs(a.vectors[1].target.p));
    f.groups["second"].nonBattery = true;
    f.request.p = 20;
    a = alloc.allocate(f);
    CHECK(a.vectors[0].target.p == 0 && a.vectors[1].target.p == 20);
    f.clusters["b"].sohFraction = 0.5;
    f.clusters["b"].riseC = 7.5;
    a = alloc.allocate(f);
    CHECK(a.clusters[1].maxDischargeKw == 7.5 && a.vectors[1].target.p == 7.5);
    f.clusters["b"] = cluster(30);
    f.clusters["a"].soc = 50;
    f.groups["second"].nonBattery = false;
    f.request.p = 100;
    f.clusters["a"].fault = true;
    a = alloc.allocate(f);
    CHECK(a.unserved.p == 70 && a.clusters[0].excludeReason == "fault");
    auto &c = f.clusters["a"];
    c.fault = false;
    ++c.sampleSeq;
    CHECK(alloc.allocate(f).clusters[0].excluded);
    CHECK(alloc.allocate(f).clusters[0].excluded);
    ++c.sampleSeq;
    CHECK(alloc.allocate(f).clusters[0].excluded);
    c.recoveryAck = true;
    CHECK(alloc.allocate(f).clusters[0].excluded);
    c.recoveryAckSeq = c.sampleSeq;
    CHECK(alloc.allocate(f).unserved.p == 30);
    c.chargeAllowed.reset();
    a = alloc.allocate(f);
    CHECK(a.clusters[0].excludeReason == "missing-safety-input" && a.unserved.p == 70);
    f.groups["pcs"].limits.kva = stationMissing;
    CHECK(!alloc.allocate(f).feasible);
    t.pcsGroups.erase("second");
    t.pcsGroups["pcs"] = {"a", "b"};
    ++t.configEpoch;
    CHECK(!alloc.commission(t, *r.gate));
    ++t.mappingEpoch;
    CHECK(alloc.commission(t, *r.gate));
    f = frame();
    f.mappingEpoch = t.mappingEpoch;
    f.configEpoch = t.configEpoch;
    f.clusters["b"] = cluster(100); // No recovery by reconfiguration.
    f.groups["pcs"].limits = env(40);
    f.request = {100, 0};
    a = alloc.allocate(f);
    CHECK(a.feasible && a.vectors.size() == 1 && a.vectors.front().target.p == 40 && a.unserved.p == 60);
    f.groups["pcs"].actual = {80, 0};
    f.groups["pcs"].maxChange = {1, 1};
    a = alloc.allocate(f);
    CHECK(a.feasible && a.vectors[0].target.p == 40);
    f.groups["pcs"] = {env(), {0, 100}, {200, 200}, true, false};
    f.request = {100, 0};
    a = alloc.allocate(f);
    CHECK(a.feasible && a.vectors[0].order == StationComponentOrder::QThenP);
    CHECK(!alloc.permitsComponent(f, a, a.vectors[0], false, 100));
    CHECK(alloc.permitsComponent(f, a, a.vectors[0], true, 0));
    f.groups["pcs"].actual = {100, 100};
    f.groups["pcs"].limits.kva = 50;
    f.request = {30, 40};
    a = alloc.allocate(f);
    CHECK(!a.feasible && a.vectors.empty());
    f.groups["pcs"].actual = {0, 0};
    f.groups["pcs"].limits = env();
    f.request = {80, 80};
    a = alloc.allocate(f);
    CHECK(a.feasible && a.vectors[0].target.p == 80 && std::abs(a.vectors[0].target.q - 60) < 1e-10);
    auto cfg = agc_test::baseConfig();
    AgcAvcController legacy(cfg);
    AgcAvcCycleInput in;
    in.nowMs = 10000;
    in.remoteEnable = true;
    in.command.sequence = 1;
    in.command.issuedAtMs = 9900;
    in.command.targetPkw = 80;
    in.command.targetQkvar = 80;
    in.command.avcMode = "reactivePower";
    AgcAvcPcsRuntimeInput pcs;
    pcs.meterCode = "PCS_1";
    pcs.online = pcs.ready = pcs.chargeAllowed = pcs.dischargeAllowed = true;
    pcs.soc = 50;
    in.pcs.push_back(pcs);
    auto ref = legacy.step(in);
    CHECK(ref.effectiveTargetPkw == a.vectors[0].target.p &&
          std::abs(ref.effectiveTargetQkvar - a.vectors[0].target.q) < 1e-8);
    f.priority = StationPqPriority::ReactiveFirst;
    a = alloc.allocate(f);
    CHECK(std::abs(a.vectors[0].target.p - 60) < 1e-10 && a.vectors[0].target.q == 80);
    f.pcc.maxAcAmps = 50;
    f.otherFlow = {10, 0};
    f.request = {100, 0};
    a = alloc.allocate(f);
    CHECK(a.feasible && a.vectors[0].target.p < 25 && a.unserved.p > 75);
    f.pcc = env();
    f.groups["pcs"].limits = env();
    f.pcc.kva = 20;
    CHECK(!alloc.permitsComponent(f, a, a.vectors[0], false, a.vectors[0].target.p));
}
