#include "station_p12_support.hpp"
#include "edge_gateway/agc_avc_controller.hpp"
using namespace p12;
using S = StationDispatchSourceState;
void duplicatePoll(int fault) {
    Rig r;
    StationDispatchArbiter arb(*r.gate);
    StationDispatchInputs i;
    i.protectionClear = i.terminalKnown = i.qualityGood = i.interlocksAllow = i.exclusiveHolder = true;
    i.isolated = i.conflict = false;
    i.position = StationHardSwitch::Remote;
    i.nowMs = r.now;
    i.actual = {11, 0};
    i.ratePerSecond = {100, 100};
    i.feedbackUntilMs = 1500;
    i.grant = {r.a, "subject", "session", 1, StationSoftMode::Dispatch};
    i.remote = {"subject", "session", 1, 9, r.a.term, r.a.leaseEpoch, r.now, 1030, {11, 0}};
    auto execute = [&] {
        auto d = arb.step(i);
        CHECK(d.writable && d.seal && d.seal->deadline() == 1030);
        auto cmd = r.intent(r.p);
        cmd.commandDeadlineMonoMs = d.seal->deadline();
        auto tx = r.gate->execute(r.gate->select(r.a, cmd, 10), r.a, cmd);
        CHECK(tx && r.gate->dispatch(tx, r.a));
        CHECK(r.gate->reconcile(tx, {EvidenceKind::MatchedTerminalReceipt, tx, 1, TerminalResult::Executed,
                                     {}, "proof-" + std::to_string(tx)}) && r.gate->finish(tx, false, "stable"));
    };
    execute();
    int drains = r.device->drains;
    i.nowMs = ++r.now;
    switch (fault) {
    case 1: i.remote.target.p = 12; break;
    case 2: i.nowMs = r.now = 1030; break;
    case 3: i.exclusiveHolder = false; break;
    case 4: ++i.remote.deadlineMs; break;
    case 5: i.position = StationHardSwitch::Local; break;
    case 6: i.protectionClear = false; break;
    case 7: i.grant.subject = "other"; break;
    case 8: i.isolated = true; break;
    case 9: i.nowMs = r.now = r.a.leaseUntilMonoMs; break;
    }
    auto repeat = arb.step(i);
    CHECK(!repeat.writable && !repeat.seal && r.device->writes.size() == 1);
    if (fault) {
        CHECK(!r.gate->isOpen() && r.device->drains > drains);
        return;
    }
    CHECK(r.gate->isOpen() && drains == r.device->drains);
    i.nowMs = ++r.now;
    ++i.remote.sequence;
    execute();
    CHECK(r.device->writes.size() == 2);
}
int main() {
    for (int fault = 0; fault <= 9; ++fault)
        duplicatePoll(fault);
    static_assert(int(AgcAvcRuntimeState::Disabled) == 0 && int(AgcAvcRuntimeState::Standby) == 1 &&
                  int(AgcAvcRuntimeState::Active) == 2 && int(AgcAvcRuntimeState::Degraded) == 3 &&
                  int(AgcAvcRuntimeState::PausedByPriority) == 4 &&
                  int(AgcAvcRuntimeState::RampToZero) == 5 && int(AgcAvcRuntimeState::Failsafe) == 6);
    Rig r;
    StationClockGuard clock(5, [&] { return r.now; });
    recover(clock, r.now);
    auto permit = clock.grant(clock.challenge());
    r.a.clockEpoch = permit.epoch();
    r.refresh();
    StationDispatchArbiter arb(*r.gate);
    StationDispatchInputs i;
    i.protectionClear = i.terminalKnown = i.qualityGood = i.safeStandby = i.interlocksAllow =
        i.exclusiveHolder = true;
    i.isolated = i.conflict = false;
    i.position = StationHardSwitch::Remote;
    i.nowMs = r.now;
    i.wallMs = 10000;
    i.actual = {20, 3};
    i.proportional = {2, -1};
    i.ratePerSecond = {100, 100};
    i.feedbackUntilMs = 1600;
    i.clock = &clock;
    i.clockPermit = permit;
    i.local = {1, 9990, 12000, "kW", "kvar", {88, 2}, {}};
    i.local.digest = stationScheduleDigest(i.local);
    i.approvedScheduleDigests.insert(i.local.digest);
    i.grant = {r.a, "dispatch", "one", 1, StationSoftMode::Dispatch};
    i.remote = {"dispatch", "one", 1, 1, r.a.term, r.a.leaseEpoch, r.now, r.now + 100, {80, 10}};
    auto d = arb.step(i);
    CHECK(d.row == 2 && d.writable && d.effective.p == 20 && d.effective.q == 3);
    CHECK(d.integralTrackingBias.p == 18 && d.integralTrackingBias.q == 4);
    i.nowMs = ++r.now;
    ++i.remote.sequence;
    d = arb.step(i);
    CHECK(d.effective.p > 20 && d.effective.p < 21);
    auto sel = r.gate->select(r.a, r.intent(r.other), 30);
    CHECK(sel);
    auto ticket = r.intent(r.p);
    auto tx = r.gate->execute(r.gate->select(r.a, ticket, 30), r.a, ticket);
    CHECK(tx && r.gate->dispatch(tx, r.a));
    auto old = r.a;
    i.remoteRevoked = true;
    i.remoteSourceLost = true;
    d = arb.step(i);
    CHECK(d.row == 3 && d.state == S::StandbyNoWrite && !r.gate->isOpen());
    CHECK(r.gate->query(tx)->state == "Unknown" && !r.gate->dispatch(tx, old));
    i.safeStandby = false;
    CHECK(arb.step(i).state == S::Failsafe);
    i.safeStandby = true;
    r.next();
    i.grant = {r.a, "ramp", "two", 2, StationSoftMode::LossRamp};
    i.lossRampCcuApproved = true;
    i.rampUntilMs = r.now + 10;
    d = arb.step(i);
    CHECK(d.row == 4 && d.effective.p == i.actual.p && d.target.p == 0 &&
          !r.gate->execute(sel, r.a, r.intent(r.other)) && !r.gate->select(r.a, ticket, 30));
    i.nowMs = ++r.now;
    d = arb.step(i);
    CHECK(d.effective.p < 20 && d.effective.p > 0);
    i.rampUntilMs += 1000;
    i.nowMs = r.now += 10;
    CHECK(!arb.step(i).writable);
    r.next();
    i.grant.authority = r.a;
    CHECK(arb.step(i).writable);
    i.conflict = true;
    CHECK(!arb.step(i).writable);
    i.conflict = false;
    i.position = StationHardSwitch::Local;
    r.next();
    i.grant = {r.a, "schedule", "three", 3, StationSoftMode::Schedule};
    i.actual = {4, -2};
    d = arb.step(i);
    CHECK(d.row == 5 && d.target.p == 88 && d.effective.q == -2 && d.effective.p == 4);
    i.local.target.p = 70;
    CHECK(arb.step(i).row == 6);
    i.local.target.p = 88;
    i.local.version = 0;
    CHECK(!arb.step(i).writable);
    i.local.version = 1;
    i.wallMs = 12000;
    CHECK(!arb.step(i).writable);
    i.wallMs = 10000;
    i.local.qUnit = "MW";
    CHECK(!arb.step(i).writable);
    i.local.qUnit = "kvar";
    clock.collectorStopped();
    r.next();
    i.grant.authority = r.a;
    CHECK(arb.step(i).row == 6);
    for (auto sw : {StationHardSwitch::Invalid, static_cast<StationHardSwitch>(17)}) {
        i.position = sw;
        CHECK(arb.step(i).state == S::Failsafe);
    }
    i.position = StationHardSwitch::Remote;
    i.remoteRevoked = i.remoteSourceLost = false;
    i.grant = {r.a, "dispatch", "one", 1, StationSoftMode::Dispatch};
    i.remote.term = r.a.term;
    i.remote.leaseEpoch = r.a.leaseEpoch;
    CHECK(arb.step(i).row == 6);
    ++i.remote.sequence;
    i.protectionClear = false;
    CHECK(arb.step(i).row == 1);
    i.protectionClear = true;
    i.isolated = true;
    CHECK(!arb.step(i).writable);
    i.isolated = false;
    i.qualityGood = false;
    CHECK(!arb.step(i).writable);
    i.qualityGood = true;
    r.device->joined = false;
    CHECK(!arb.step(i).writable && !r.gate->isOpen() && r.gate->query(tx)->state == "Unknown");
    CHECK(r.device->writes.size() == 1);
}
