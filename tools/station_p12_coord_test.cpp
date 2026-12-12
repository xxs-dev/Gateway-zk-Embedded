#include "station_p12_support.hpp"
#include "../src/maintenance_v2/v2_crypto.hpp"
#include "../src/maintenance_v2/v2_json.hpp"
#include "edge_gateway/station_coord_point_bus.hpp"
using namespace p12;
int main() {
    Rig r;
    Ledger file;
    auto clock = std::make_shared<StationClockGuard>(3, [&] { return r.now; });
    recover(*clock, r.now);
    auto cp = clock->grant(clock->challenge());
    StationAtomicSampleRing ring(16, source(), file.path);
    auto epoch = ring.beginSnapshot(2, cp.epoch());
    auto rec = sample(epoch, 1, cp.epoch());
    rec.value = 40;
    rec.receivedMonotonicMs = r.now;
    CHECK(ring.publish(rec) == StationRingResult::Ok);
    CommittedStationSample point;
    CHECK(ring.consume(point) == StationRingResult::Ok);
    auto frozen = StationMultiPointView::freeze({{point, clock, cp}}, r.now, 10, 1000);
    CHECK(frozen);
    StationCoordCatalog c;
    c.mappingEpoch = 2;
    c.points = {{1, "node-a", "inverter-a", "P", CoordAccess::Mirror, {}},
                {2, "node-a", "inverter-a", "setP", CoordAccess::Intent, r.p},
                {3, "coord", "virtual", "result", CoordAccess::LocalVirtual, {}}};
    c.catalogDigest = stationCoordCatalogDigest(c);
    // A real detached Ed25519 fixture; only the public key/signature are stored.
    const std::string pin = "151715138df259222ef7651e2ca3361f2f66b3f3622f2669dfc98224cfa0241e";
    CHECK(c.catalogDigest == pin);
    std::string pub, sig;
    CHECK(maintenance_v2::base64Decode("GiXqwAEowD2boHtrOZ254yyjvpzJCqEkE/23wgiQ4KI=", &pub));
    CHECK(maintenance_v2::base64Decode(
        "tbhy2k0pKxiHDh4DESQyjKqDehgsTpVty0tW30IYrDl3EMdcM/BtuUQatMmeOB2XGSG7yrZdKj9roQpXQXzsCQ==", &sig));
    auto real = StationCoordPointBus::ed25519Verifier(pin, pub);
    CHECK(real(pin, sig) == maintenance_v2::Crypto::instance().available());
    sig[0] ^= 1;
    CHECK(!real(pin, sig));
    c.points.push_back({4, "node-a", "inverter-a", "setQ", CoordAccess::Intent, r.q});
    c.catalogDigest = stationCoordCatalogDigest(c);
    c.signature = "test-detached";
    auto verify = [&](auto &d, auto &sig) { return d == c.catalogDigest && sig == c.signature; };
    CoordLink l{2, 1, c.catalogDigest, std::make_shared<StationMultiPointView>(*frozen)};
    auto live = [&] { return l; };
    auto mono = [&] { return r.now; };
    StationClusterAllocator allocator;
    CHECK(allocator.commission(topo(), *r.gate));
    auto f = frame();
    StationDispatchArbiter arb(*r.gate);
    StationDispatchInputs source;
    source.grant = {r.a, "subject", "session", 7, StationSoftMode::Dispatch};
    source.position = StationHardSwitch::Remote;
    source.protectionClear = source.terminalKnown = source.qualityGood = source.interlocksAllow =
        source.exclusiveHolder = true;
    source.conflict = source.isolated = false;
    source.nowMs = r.now;
    source.feedbackUntilMs = 1300;
    source.actual = {0, 0};
    source.ratePerSecond = {1000, 1000};
    source.remote = {"subject", "session", 7, 1, r.a.term, r.a.leaseEpoch, r.now, 1200, {40, 0}};
    auto seed = arb.step(source);
    CHECK(seed.writable && seed.effective.p == 0);
    r.now += 40;
    source.nowMs = r.now;
    ++source.remote.sequence;
    auto decision = arb.step(source);
    CHECK(decision.writable);
    f.request = decision.effective;
    auto a = allocator.allocate(f);
    CHECK(a.feasible && a.vectors[0].target.p == 40);
    CoordTicket ticket{{"cmd1", c.catalogDigest, 2, r.a.term, c.points[1], 40, 1200},
                       a,
                       a.vectors[0],
                       r.a,
                       "subject",
                       "session",
                       decision.seal};
    int reads = 0, tightenAt = 0;
    std::optional<CoordTicket> first;
    StationCoordCcuPolicy policy{[&](const std::string &id) -> std::optional<CoordTicket> {
                                     if (id == ticket.request.cmdId)
                                         return ticket;
                                     if (first && id == first->request.cmdId)
                                         return first;
                                     return {};
                                 },
                                 [&] {
                                     ++reads;
                                     auto v = f;
                                     v.nowMs = r.now;
                                     if (tightenAt && reads >= tightenAt)
                                         v.pcc.dischargeKw = 10;
                                     return v;
                                 },
                                 &allocator,
                                 [&] {
                                     auto i = source;
                                     i.nowMs = r.now;
                                     return i;
                                 }};
    r.approved = [&](const auto &g, const auto &i) { return policy.approves(g, i); };
    CHECK(r.gate->isOpen());
    auto port = makeStationCoordGatePort(*r.gate, policy);
    PendingWriteCommand cmd;
    cmd.cmdId = "cmd1";
    cmd.source = "agc-avc";
    cmd.index = 2;
    cmd.value = 40;
    for (int n = 0; n < 4; ++n) {
        auto bad = c;
        if (n == 0)
            bad.points.clear();
        if (n == 1)
            bad.signature = "bad";
        if (n == 2)
            bad.points[1].resource.physicalDeviceId = "other";
        if (n == 3)
            ++bad.mappingEpoch;
        StationCoordPointBus denied(bad, verify, live, mono, 30, port.get());
        CHECK(!denied.routeByIndex(1) && !denied.submitControl(cmd).accepted);
    }
    StationCoordPointBus disconnected(c, verify, live, mono, 30);
    CHECK(!disconnected.submitControl(cmd).accepted);
    StationCoordPointBus bus(c, verify, live, mono, 30, port.get());
    CHECK(bus.route("inverter-a", "P")->index == 1 && !bus.routeByIndex(77));
    auto values = bus.readSnapshot({1, 2}, 10000);
    CHECK(values.size() == 1 && values[0].value == cmd.value && values[0].quality == 1);
    auto desc = *bus.routeByIndex(2);
    PointValue v;
    v.index = 3;
    v.value = 4;
    CHECK(bus.publishVirtual(v).accepted && bus.localVirtual(3)->value == 4);
    v.index = 2;
    CHECK(!bus.publishVirtual(v).accepted && r.device->writes.empty());
    auto original = l;
    l.view.reset();
    CHECK(bus.readSnapshot({1}, 10000).empty() && !bus.submitControl(cmd).accepted);
    l = original;
    ++l.mappingEpoch;
    CHECK(!bus.routeByIndex(1) && !bus.submitControl(cmd).accepted);
    l = original;
    cmd.highPriority = true;
    CHECK(!bus.submitControl(cmd).accepted);
    cmd.highPriority = false;
    CHECK(bus.submitControl(cmd).accepted && r.device->writes.size() == 1);
    CHECK(!bus.readWriteResult(desc, cmd.cmdId));
    auto tx = r.device->writes[0].txId;
    CHECK(r.gate->markUnknown(tx, "timeout"));
    CHECK(bus.readWriteResult(desc, cmd.cmdId)->outcomeUnknown);
    CHECK(bus.readSnapshot({1}, 10000)[0].value == 40 && !bus.readWriteResult(desc, cmd.cmdId)->success &&
          !bus.readWriteResult(desc, "wrong"));
    CHECK(!bus.submitControl(cmd).accepted);
    ticket.request.cmdId = cmd.cmdId = "cmd2";
    CHECK(!bus.submitControl(cmd).accepted && r.device->writes.size() == 1);
    ReconciliationEvidence e{EvidenceKind::MatchedTerminalReceipt, tx, 1, TerminalResult::Executed, {},
                             "proof-" + std::to_string(tx)};
    CHECK(r.gate->reconcile(tx, e).code == ReconcileCode::Recorded &&
          bus.readWriteResult(desc, "cmd1")->success && r.gate->finish(tx, false, "stable"));
    // Fail specifically in the independent final policy recheck, after the witnessed MaybeSent and before
    // physical handoff.
    ticket.request.cmdId = cmd.cmdId = "cmd3";
    reads = 0;
    tightenAt = 5;
    CHECK(bus.submitControl(cmd).accepted);
    auto rejected = bus.readWriteResult(desc, "cmd3");
    CHECK(rejected && !rejected->success && !rejected->outcomeUnknown && r.device->writes.size() == 1);
    ticket.request.cmdId = cmd.cmdId = "cmd4";
    tightenAt = 0;
    source.position = StationHardSwitch::Local;
    CHECK(!bus.submitControl(cmd).accepted && r.device->writes.size() == 1);
    source.position = StationHardSwitch::Remote;
    source.nowMs = r.now;
    ++source.remote.sequence;
    CHECK(arb.step(source).writable);
    ticket.request.cmdId = cmd.cmdId = "cmd5";
    CHECK(!bus.submitControl(cmd).accepted && r.device->writes.size() == 1);
    // Two non-atomic components: reserve the whole group once, never advance by same-value telemetry.
    source.nowMs = r.now += 10;
    ++source.remote.sequence;
    source.remote.target.q = 10;
    decision = arb.step(source);
    f.request = decision.effective;
    a = allocator.allocate(f);
    CHECK(a.feasible && a.vectors.front().target.q == 10);
    ticket = {{"partP", c.catalogDigest, 2, r.a.term, c.points[1], 40, 1200},
              a,
              a.vectors.front(),
              r.a,
              "subject",
              "session",
              decision.seal,
              "partP"};
    first = ticket;
    cmd.cmdId = "partP";
    CHECK(bus.submitControl(cmd).accepted);
    auto firstChild = r.device->writes.back();
    CHECK(firstChild.parentTxId && r.device->writes.size() == 2);
    f.groups["pcs"].actual.p = 40;
    ticket.request.point = c.points.back();
    ticket.request.value = 10;
    cmd.index = 4;
    cmd.value = 10;
    ticket.request.cmdId = cmd.cmdId = "earlyQ";
    CHECK(!bus.submitControl(cmd).accepted && r.device->writes.size() == 2);
    auto confirm = [&](CcuId id) {
        return r.gate
                   ->reconcile(id, {EvidenceKind::MatchedTerminalReceipt,
                                    id,
                                    1,
                                    TerminalResult::Executed,
                                    {},
                                    "proof-" + std::to_string(id)})
                   .code == ReconcileCode::Recorded;
    };
    CHECK(confirm(firstChild.txId));
    ticket.request.cmdId = cmd.cmdId = "partQ";
    CHECK(bus.submitControl(cmd).accepted);
    auto secondChild = r.device->writes.back();
    CHECK(r.device->writes.size() == 3 && secondChild.parentTxId == firstChild.parentTxId &&
          secondChild.command.target == 10 && confirm(secondChild.txId) &&
          r.gate->query(firstChild.parentTxId)->state == "ConfirmedUnstable" &&
          r.gate->finish(firstChild.parentTxId, false, "stable"));
    r.now += 500;
    CHECK(bus.readSnapshot({1}, 10000).empty() && !bus.routeByIndex(1));
}
