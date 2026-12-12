#include "station_p12_support.hpp"
#include "../src/maintenance_v2/v2_crypto.hpp"
#include "../src/maintenance_v2/v2_json.hpp"
#include "edge_gateway/station_coord_point_bus.hpp"
using namespace p12;
StationDispatchInputs inputs(Rig &r, bool ramp) {
    StationDispatchInputs i;
    i.protectionClear = i.terminalKnown = i.qualityGood = i.interlocksAllow = i.exclusiveHolder = true;
    i.isolated = i.conflict = false;
    i.position = StationHardSwitch::Remote;
    i.nowMs = r.now;
    i.actual = {0, 0};
    i.ratePerSecond = {100, 100};
    i.feedbackUntilMs = 1450;
    i.grant = {r.a, "s", "u", 7, ramp ? StationSoftMode::LossRamp : StationSoftMode::Dispatch};
    i.remote = {"s", "u", 7, 9, r.a.term, r.a.leaseEpoch, r.now, 1400, {10, 0}};
    i.remoteRevoked = i.remoteSourceLost = i.lossRampCcuApproved = ramp;
    i.rampUntilMs = 1400;
    return i;
}
void lossRamp(bool swap, int sign, bool reactive) {
    Rig r;
    StationClusterAllocator allocator;
    auto t = topo();
    t.clusters.insert("b");
    t.pcsGroups["second"] = {"b"};
    CHECK(allocator.commission(t, *r.gate));
    auto f = frame();
    f.groups["second"] = f.groups.at("pcs");
    f.clusters["b"] = cluster(100);
    auto active = swap ? "pcs" : "second";
    StationDispatchArbiter arb(*r.gate);
    auto i = inputs(r, true);
    i.actual = f.groups.at(active).actual = {60. * sign, reactive ? -20. * sign : 0.};
    CHECK(arb.step(i).writable);
    f.nowMs = i.nowMs = r.now += 100;
    r.refresh();
    auto d = arb.step(i);
    CHECK(d.writable && d.effective.ramp && d.effective.p == 50 * sign);
    f.request = d.effective;
    auto a = allocator.allocate(f);
    CHECK(a.feasible && a.vectors.size() == 2 && a.validUntilMs == i.rampUntilMs);
    auto v = a.vectors.at(swap ? 0 : 1);
    auto idle = a.vectors.at(swap ? 1 : 0);
    CHECK(idle.target.p == 0 && idle.target.q == 0 && v.pcsGroupId == active &&
          v.target.p == 50 * sign && v.target.q == (reactive ? -10 * sign : 0));
    CHECK(allocator.permitsComponent(f, a, v, false, v.target.p));
    auto resource = r.p;
    resource.physicalDeviceId = active;
    CoordPoint p{1, "node", active, "setP", CoordAccess::Intent, resource};
    CoordTicket ticket{{"one", "digest", 2, 1, p, v.target.p}, a, v, r.a, "s", "u", d.seal, "one", 1350};
    StationCoordCcuPolicy policy{[&](const auto &) { return ticket; }, [&] { return f; }, &allocator,
                                 [&] { return i; }};
    CcuIntent intent{"s", "u", "coord-one", {resource, v.target.p, 0}, {}, 1200};
    CHECK(policy.permitsStep(r.a, intent));
    i.ratePerSecond.p = 1;
    CHECK(!policy.permitsStep(r.a, intent));
    i.ratePerSecond.p = 100;
    f.request.ramp.reset();
    CHECK(!policy.permitsStep(r.a, intent));
    f.request = d.effective;
    ticket.vector.target.p = ticket.request.value = intent.command.target = 61 * sign;
    ticket.allocation.vectors[swap ? 0 : 1] = ticket.vector;
    CHECK(!policy.permitsStep(r.a, intent));
    if (reactive) {
        CHECK(!allocator.permitsComponent(f, a, v, true, v.target.q));
        i.actual.p = f.groups.at(active).actual.p = v.target.p;
        CHECK(allocator.permitsComponent(f, a, v, true, v.target.q));
    }
    f.nowMs = a.validUntilMs;
    CHECK(!allocator.allocate(f).feasible);
}
void clockOffset(int offset, int delay) {
    Rig r;
    StationClusterAllocator allocator;
    CHECK(allocator.commission(topo(), *r.gate));
    StationDispatchArbiter arb(*r.gate);
    auto i = inputs(r, false);
    CHECK(arb.step(i).writable);
    r.now += 100;
    r.refresh();
    i.nowMs = r.now;
    ++i.remote.sequence;
    auto d = arb.step(i);
    auto f = frame();
    f.request = d.effective;
    f.nowMs = r.now;
    auto a = allocator.allocate(f);
    CoordPoint p{1, "node", "pcs", "setP", CoordAccess::Intent, r.p};
    CoordTicket ticket{{"one", "digest", 2, 1, p, 10}, a, a.vectors.at(0), r.a, "s", "u", d.seal, {}, 1350};
    StationCoordCcuPolicy policy{[&](const auto &) { return ticket; }, [&] { return f; }, &allocator,
                                 [&] { return i; }};
    const auto challenge = r.now, coordNow = r.now + offset, remoteDeadline = coordNow + 30;
    auto request = ticket.request;
    policy.maxCommandTtlMs = 20;
    policy.ccuNow = [&] { return r.now; };
    CHECK(!makeStationCoordGatePort(*r.gate, policy)->submit(request));
    policy.authenticateBudget = [&](const CoordRequest &q) -> std::optional<CoordBudgetProof> {
        if (q.remainingTtlMs != 30)
            return {};
        return CoordBudgetProof{challenge, 2};
    };
    std::int64_t localDeadline = 0;
    r.approved = [&](const auto &auth, const auto &intent) {
        localDeadline = intent.commandDeadlineMonoMs;
        return policy.approves(auth, intent);
    };
    auto port = makeStationCoordGatePort(*r.gate, policy);
    i.nowMs = f.nowMs = r.now += delay;
    CHECK(!port->submit(request));
    request.remainingTtlMs = remoteDeadline;
    CHECK(!port->submit(request));
    request.remainingTtlMs = remoteDeadline - coordNow;
    auto tx = port->submit(request);
    if (delay >= 28)
        CHECK(!tx && r.device->writes.empty());
    else {
        CHECK(tx && r.device->writes.size() == 1 && !port->submit(request));
        CHECK(localDeadline == r.now + std::min(20, 28 - delay));
        CHECK(r.gate->reconcile(tx, {EvidenceKind::MatchedTerminalReceipt, tx, 1, TerminalResult::Executed,
                                     {}, "proof-" + std::to_string(tx)}));
        CHECK(r.gate->finish(tx, true, "stable") && !r.gate->hasExecutedReceipt(tx) &&
              port->query(tx) == CoordOutcome::Failed);
    }
}
void adjacentPoll(bool transientDenial) {
    Rig r;
    StationClusterAllocator allocator;
    CHECK(allocator.commission(topo(), *r.gate));
    auto f = frame();
    StationDispatchArbiter arb(*r.gate);
    auto i = inputs(r, false);
    if (!transientDenial) i.remote.target.q = 5;
    CHECK(arb.step(i).writable);
    f.nowMs = i.nowMs = r.now = 1100;
    r.refresh();
    ++i.remote.sequence;
    std::map<std::string, CoordTicket> tickets;
    auto issue = [&](const std::string &id, bool pair) {
        auto d = arb.step(i);
        CHECK(d.writable);
        f.request = d.effective;
        auto allocation = allocator.allocate(f);
        auto v = allocation.vectors.at(0);
        for (bool q : {false, true}) {
            if (q && !pair) break;
            CoordPoint point{q ? 2U : 1U, "node", "pcs", q ? "Q" : "P", CoordAccess::Intent, q ? r.q : r.p};
            const auto key = q ? "q" : id;
            tickets[key] = {{key, "digest", 2, 1, point, q ? v.target.q : v.target.p, 30},
                            allocation, v, r.a, "s", "u", d.seal, id, 1350};
        }
    };
    issue("p", !transientDenial);
    int checks = 0;
    StationCoordCcuPolicy policy{[&](const auto &id) { return tickets.at(id); }, [&] {
        auto live = f;
        if (transientDenial && ++checks == 4) live.pcc.dischargeKw = 5;
        return live;
    }, &allocator, [&] { return i; }};
    policy.ccuNow = [&] { return r.now; };
    policy.maxCommandTtlMs = 30;
    policy.authenticateBudget = [&](const auto &) { return CoordBudgetProof{r.now, 0}; };
    r.approved = [&](const auto &auth, const auto &intent) { return policy.approves(auth, intent); };
    auto port = makeStationCoordGatePort(*r.gate, policy);
    auto p = port->submit(tickets.at("p").request);
    CHECK(p);
    if (transientDenial) {
        CHECK(r.device->writes.empty() && r.gate->query(p)->state == "Accepted");
        i.nowMs = f.nowMs = r.now = 1131;
        CHECK(port->query(p) == CoordOutcome::Failed && r.gate->query(p)->state == "ProvenNotSent");
    } else {
        auto done = [&](CcuId tx) {
            CHECK(tx && r.gate->reconcile(tx, {EvidenceKind::MatchedTerminalReceipt, tx, 1,
                                               TerminalResult::Executed, {}, "proof-" + std::to_string(tx)}));
        };
        done(p);
        auto root = r.gate->query(p)->parentTxId;
        auto drains = r.device->drains;
        f.groups.at("pcs").actual.p = i.actual.p = 10;
        f.nowMs = i.nowMs = r.now = 1101;
        CHECK(!arb.step(i).writable && r.device->drains == drains);
        done(port->submit(tickets.at("q").request));
        CHECK(r.gate->finish(root, false, "stable"));
        f.groups.at("pcs").actual.q = i.actual.q = 5;
        f.nowMs = i.nowMs = r.now = 1111;
    }
    ++i.remote.sequence;
    i.remote.target.p = 11;
    issue("new", false);
    CHECK(port->submit(tickets.at("new").request));
    CHECK(r.device->writes.size() == (transientDenial ? 1U : 3U));
}
int main() {
    adjacentPoll(true);
    adjacentPoll(false);
    for (int sign : {-1, 1}) {
        for (int delay : {0, 13, 28, 31})
            clockOffset(sign * 100, delay);
        for (bool swap : {false, true})
            for (bool reactive : {false, true})
                lossRamp(swap, sign, reactive);
    }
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
    CoordTicket ticket{{"cmd1", c.catalogDigest, 2, r.a.term, c.points[1], 40},
                       a,
                       a.vectors[0],
                       r.a,
                       "subject",
                       "session",
                       decision.seal, {}, 1200};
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
    policy.ccuNow = mono;
    policy.maxCommandTtlMs = 50;
    policy.authenticateBudget = [&](const CoordRequest &request) -> std::optional<CoordBudgetProof> {
        if (request.remainingTtlMs != 30)
            return {};
        return CoordBudgetProof{r.now - 1, 1};
    };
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
    ticket = {{"partP", c.catalogDigest, 2, r.a.term, c.points[1], 40},
              a,
              a.vectors.front(),
              r.a,
              "subject",
              "session",
              decision.seal,
              "partP", 1200};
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
    CHECK(r.gate->hasExecutedReceipt(firstChild.txId) && port->query(firstChild.txId) == CoordOutcome::Executed);
    ticket.request.cmdId = cmd.cmdId = "partQ";
    CHECK(bus.submitControl(cmd).accepted);
    auto secondChild = r.device->writes.back();
    CHECK(r.device->writes.size() == 3 && secondChild.parentTxId == firstChild.parentTxId &&
          secondChild.command.target == 10 && confirm(secondChild.txId) &&
          r.gate->query(firstChild.parentTxId)->state == "ConfirmedUnstable");
    auto checkReceipts = [&] {
        for (auto id : {firstChild.txId, secondChild.txId, firstChild.parentTxId})
            CHECK(r.gate->hasExecutedReceipt(id) && port->query(id) == CoordOutcome::Executed);
    };
    checkReceipts();
    CHECK(r.gate->finish(firstChild.parentTxId, false, "stable"));
    checkReceipts();
    port.reset();
    r.boot(false);
    port = makeStationCoordGatePort(*r.gate, policy);
    checkReceipts();
    r.now += 500;
    CHECK(bus.readSnapshot({1}, 10000).empty() && !bus.routeByIndex(1));
}
