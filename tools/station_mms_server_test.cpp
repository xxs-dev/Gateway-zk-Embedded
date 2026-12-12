#include "edge_gateway/station_mms_server.hpp"
#include "station_sample_test_support.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <limits>

namespace {
using namespace edge_gateway;
using namespace edge_gateway::mms;
using namespace station_test;
const std::string standard = "IEC:project-edition", owner = "urn:site:storage:1";
const std::string power = "Grid/MMXU1.TotW.mag", command = "Grid/GGIO1.Set.Oper";
const PhysicalResourceKey resource{"site", "device", ControlDimension::ActivePower};
struct Project {
    Scl s{"SCD", "Station", "Ed2", "r1", 2, {}, {{"Total", {power}}}, {{"Changes", "Total"}}};
    Catalog c{"Station", "Ed2", "r1", standard, 2, {"LLN0", "LPHD", "MMXU", "GGIO"},
              {{"DSTO", owner}, {"ZBAT", owner}, {"ZINV", owner}}, {}, {}};
    Project() {
        Attribute value{"mag", "FLOAT32", "MX", "W", "inverter-a", "P", "", 3, false};
        Attribute control{"Oper", "FLOAT32", "CO", "W", "inverter-a", "cmd", "setP", 0, true};
        s.devices.push_back({"Grid", {{"LLN0", "", standard, {}}, {"LPHD", "1", standard, {}},
                                      {"MMXU", "1", standard, {{"TotW", "MV", {value}, true, true}}},
                                      {"GGIO", "1", standard, {{"Set", "APC", {control}, false, false}}},
                                      {"DSTO", "1", owner, {}}, {"ZBAT", "1", owner, {}}, {"ZINV", "1", owner, {}}}});
        c.points = {{"node-a", "inverter-a", "P", power, "MV", "FLOAT32", "MX", "W", 3, 50, "", 78},
                    {"node-a", "inverter-a", "cmd", command, "APC", "FLOAT32", "CO", "W", 0, 0, "setP"}};
        c.commands["setP"] = {resource, -100, 100, 2, 20, 70};
    }
    std::vector<Node> &nodes() { return s.devices.at(0).nodes; }
    Object &object() { return nodes().at(2).objects.at(0); }
    Attribute &attribute() { return object().values.at(0); }
    Attribute &write() { return nodes().at(3).objects.at(0).values.at(0); }
    Artifacts compile() const { return Model::compile(s, c); }
    Model load() const {
        auto a = compile();
        return Model::load(s, c, a, a.signingDigest);
    }
};
template <class F> void denied(F f) {
    try {
        f();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("unexpected MMS admission");
}
void model() {
    Project p;
    auto a = p.compile();
    CHECK(a.signingDigest.size() == 64 && a.mappingSha256.size() == 64 && a.cidSha256.size() == 64);
    CHECK(a.cid.find("<ReportControl") != a.cid.npos && a.cid.find("<DataSet") != a.cid.npos);
    std::reverse(p.c.points.begin(), p.c.points.end());
    std::reverse(p.nodes().begin(), p.nodes().end());
    for (auto format : {"ICD", "CID"}) {
        p.s.format = format;
        CHECK(a.cid == p.compile().cid && a.mapping == p.compile().mapping);
        CHECK(p.load().digest() == a.signingDigest);
    }
    Project other;
    other.c.points[0].logicalDevice = other.attribute().logicalDevice = "project-meter";
    CHECK(other.load().digest() != a.signingDigest);
    other.nodes()[4].nameSpace = standard;
    other.c.standardClasses.insert("DSTO");
    CHECK(other.load().directory().size() == 2);
}
void invalid() {
    auto reject = [](auto change) {
        Project p;
        change(p);
        denied([&] { p.compile(); });
    };
    reject([](Project &p) { p.s.devices.push_back(p.s.devices.front()); });
    reject([](Project &p) { p.nodes().push_back(p.nodes()[2]); });
    reject([](Project &p) { p.nodes()[2].objects.push_back(p.object()); });
    reject([](Project &p) { p.object().values.push_back(p.attribute()); });
    reject([](Project &p) { p.nodes().erase(p.nodes().begin()); });
    reject([](Project &p) { p.nodes()[4].nameSpace = standard; });
    reject([](Project &p) { p.nodes()[5].nameSpace = "urn:foreign"; });
    reject([](Project &p) { p.c.extensions.erase("ZINV"); });
    reject([](Project &p) { p.attribute().pointCode.clear(); });
    reject([](Project &p) { p.attribute().logicalDevice = "other"; });
    reject([](Project &p) { p.c.points.push_back(p.c.points[0]); });
    reject([](Project &p) { p.attribute().unit = "V"; });
    reject([](Project &p) { p.attribute().multiplier = 1; });
    reject([](Project &p) { p.attribute().type = "INT32"; });
    reject([](Project &p) { p.object().cdc = "SPS"; });
    reject([](Project &p) { p.attribute().fc = "CO"; });
    reject([](Project &p) { p.object().quality = false; });
    reject([](Project &p) { p.object().timestamp = false; });
    reject([](Project &p) { p.s.edition = "Ed1"; });
    reject([](Project &p) { ++p.c.generation; });
    reject([](Project &p) { p.c.revision = "r2"; });
    reject([](Project &p) { p.write().sbo = false; });
    reject([](Project &p) { p.write().pointCode = "P"; });
    reject([](Project &p) { p.c.points[1].commandId.clear(); });
    reject([](Project &p) { p.c.commands.clear(); });
    reject([](Project &p) { p.c.commands.at("setP").min = 101; });
    reject([](Project &p) { p.s.dataSets[0].members.push_back(command); });
    reject([](Project &p) { p.s.dataSets[0].members.push_back(power); });
    reject([](Project &p) { p.s.reports[0].dataSet = "absent"; });
    reject([](Project &p) { p.s.reports.push_back(p.s.reports.front()); });
}
void digest() {
    Project p;
    auto original = p.compile();
    for (auto field : {&Artifacts::cid, &Artifacts::mapping, &Artifacts::cidSha256,
                       &Artifacts::mappingSha256, &Artifacts::signingDigest}) {
        auto a = original;
        (a.*field)[0] ^= 1;
        denied([&] { Model::load(p.s, p.c, a, original.signingDigest); });
    }
    p.c.commands["setP"].max = 200;
    auto forged = p.compile();
    CHECK(forged.cid == original.cid && forged.signingDigest != original.signingDigest);
    denied([&] { Model::load(p.s, p.c, forged, original.signingDigest); });
    denied([&] { Model::load(p.s, p.c, original, original.signingDigest); });
}
struct Feed {
    Ledger ledger;
    StationAtomicSampleRing ring{8, source(), ledger.path};
    std::int64_t now = 1000;
    std::uint64_t epoch = ring.beginSnapshot(2, 1), seq = 0;
    StationPermitClient clock{1, [this] { return now; }};
    ClockUsagePermit permit = clock.acquire(1, 0, [](auto req) { return StationPermitReply{req, 1000}; });
    Server server{Project().load(), [this] { return now; }};
    StationAtomicSampleRecord next() {
        auto r = sample(epoch, ++seq);
        r.receivedMonotonicMs = now;
        r.value = 15000;
        return r;
    }
    Value publish(StationAtomicSampleRecord r) {
        CHECK(ring.publish(r) == StationRingResult::Ok);
        CHECK(server.consume(ring) == StationRingResult::Ok);
        return server.read(power, permit);
    }
};
void quality() {
    Feed f;
    CHECK(!f.server.read(power, f.permit).value);
    auto good = f.publish(f.next());
    CHECK(good.validity == Validity::Good && *good.value == 15 && *good.deviceTsMs == 10000);
    CHECK(!good.failure && !good.oldData && !good.clockNotSynchronized && !good.clockFailure);
    auto r = f.next();
    r.timeQuality = ValueValid | TimeInvalid;
    auto bad = f.publish(r);
    CHECK(bad.clockFailure && bad.clockNotSynchronized && bad.validity == Validity::Invalid);
    r = f.next();
    r.authorityId = 99;
    bad = f.publish(r);
    CHECK(bad.clockFailure && bad.clockNotSynchronized && bad.validity == Validity::Invalid);
    r = f.next();
    r.quality = 0;
    bad = f.publish(r);
    CHECK(bad.failure && !bad.value && bad.validity == Validity::Invalid);
    r = f.next();
    r.hasDeviceTs = 0;
    bad = f.publish(r);
    CHECK(!bad.deviceTsMs && bad.clockFailure && bad.clockNotSynchronized);
    r = f.next();
    r.value = std::numeric_limits<double>::infinity();
    CHECK(f.publish(r).outOfRange);
    r = f.next();
    r.errorBoundUs = 1;
    r.deviceTsMs -= 10;
    CHECK(f.publish(r).validity == Validity::Good);
    f.now += 38;
    CHECK(f.server.read(power, f.permit).validity == Validity::Good);
    ++f.now;
    bad = f.server.read(power, f.permit);
    CHECK(bad.oldData && bad.clockNotSynchronized && bad.validity == Validity::Invalid);
    f.publish(f.next());
    f.ring.readerRestart();
    CHECK(!f.server.read(power, f.permit).value);
    Server restarted(Project().load());
    CHECK(restarted.read(power, f.permit).validity == Validity::Invalid);
    f.epoch = f.ring.beginSnapshot(3, 1);
    r = f.next();
    r.mappingEpoch = 3;
    CHECK(f.ring.publish(r) == StationRingResult::Ok && f.server.consume(f.ring) == StationRingResult::Invalid);
}
void report() {
    Feed f;
    CHECK(f.server.model().reports().at("Changes") == "Total");
    CHECK(f.server.model().directory().at(power).unit == "W");
    denied([&] { f.server.read(command, f.permit); });
    denied([&] { f.server.readSet("absent", f.permit); });
    denied([&] { f.server.subscribe("absent", {}); });
    std::vector<Value> sent;
    f.server.subscribe("Changes", [&](const auto &rcb, const Values &v) {
        CHECK(rcb == "Changes" && v == f.server.readSet("Total", f.permit));
        sent.push_back(v.at(0));
    });
    auto poll = [&] { f.server.pollReports(f.permit); };
    f.publish(f.next());
    poll();
    poll();
    CHECK(sent.size() == 1 && sent.back().validity == Validity::Good);
    f.clock.invalidate();
    poll();
    CHECK(sent.size() == 2 && sent.back().validity == Validity::Questionable && sent.back().clockNotSynchronized);
    f.now += 50;
    poll();
    CHECK(sent.size() == 3 && sent.back().oldData && sent.back().validity == Validity::Invalid);
    f.server.subscribe("Changes", {});
    f.publish(f.next());
    poll();
    CHECK(sent.size() == 3);
}
struct Adapter final : IPhysicalWriteAdapter {
    unsigned calls = 0;
    bool controlledCancellation() const override { return true; }
    bool hiddenQueueOrRetry() const override { return false; }
    void dispatch(const PhysicalAttempt &attempt) override {
        CHECK(attempt.command.target == 12 && attempt.command.qualifier == 2 && attempt.attemptNo == 1);
        ++calls;
    }
    CcuDrainReport cancelUndeliveredAndJoin() override { return {true, 1, 1, 1}; }
    bool verifyTerminalAndDrain(const PhysicalAttempt &a, const ReconciliationEvidence &e) override {
        return a.txId == e.txId && e.proof == "matched";
    }
    bool verifyClosedLoop(CcuId, bool, const std::string &) override { return false; }
};
struct Temp {
    std::string path = "/var/tmp/mms-XXXXXX";
    Temp() { CHECK(mkdtemp(path.data())); }
    ~Temp() { std::filesystem::remove_all(path); }
};
void control() {
    Temp dir;
    Feed f;
    auto &server = f.server;
    Control request{"operator", "session", command, 12};
    CHECK(!server.select(request) && !server.operate(1, request));
    CcuAuthority a{1, 1, 2, 1, "CCU", "test-lease", server.model().digest(), 2000};
    ConflictGraph graph(a.mappingEpoch, a.mappingDigest);
    graph.add(resource);
    CcuPermit permit;
    permit.exclusiveLease = a;
    permit.fencingEffective = permit.protectionAllows = true;
    permit.clock = f.permit;
    permit.safetyUntilMonoMs = 2000;
    permit.safety.network.allowNewCommands = permit.safety.ups.allowNewDispatch = true;
    permit.safety.network.dataStale = false;
    CcuChecks checks{[&] { return f.now; }, [&](const auto &) { return permit; },
                     [](const auto &, const CcuIntent &i) { return i.subjectId == "operator"; }};
    StationCcuEgressGate gate(dir.path, "site", graph, checks, makeMemoryCcuAnchorForTesting(), true);
    auto port = std::make_shared<Adapter>();
    CHECK(gate.registerAdapter(port) && gate.open(a));
    server.enableControls(gate, [&] { return a; });
    CHECK(!server.select({"stranger", "session", command, 12}));
    CHECK(!server.select({"operator", "session", command, 101}));
    CHECK(!server.select({"operator", "session", power, 12}));
    auto id = server.select(request);
    CHECK(id && !port->calls && !gate.select(a, {"operator", "other", "104", {resource, 12, 2}, {}, 1070}, 5));
    server.disconnect(request.session);
    CHECK(!server.operate(id, request));
    id = server.select(request);
    CHECK(id);
    f.now += 20;
    CHECK(!server.operate(id, request));
    id = server.select(request);
    CHECK(id && !server.operate(id, {"operator", "other", command, 12}));
    CHECK(!server.operate(id, {"operator", "session", command, 13}));
    ++a.mappingEpoch;
    CHECK(!server.operate(id, request));
    --a.mappingEpoch;
    auto tx = server.operate(id, request);
    CHECK(tx && port->calls == 1 && server.outcome(tx) == Outcome::Pending);
    CHECK(!server.operate(id, request) && port->calls == 1);
    ReconciliationEvidence e{EvidenceKind::SameValueTelemetry, tx, 1, TerminalResult::Executed, "", "matched"};
    CHECK(!gate.reconcile(tx, e));
    CHECK(gate.markUnknown(tx, "timeout") && server.outcome(tx) == Outcome::Unknown);
    e.kind = EvidenceKind::MatchedTerminalReceipt;
    CHECK(gate.reconcile(tx, e) && server.outcome(tx) == Outcome::Executed);
    CHECK(gate.revoke() && !server.select(request));
}
} // namespace
int main(int argc, char **argv) {
    try {
        CHECK(argc == 2);
        const std::map<std::string, void (*)()> cases{{"model", model}, {"invalid", invalid}, {"digest", digest},
                                                    {"quality", quality}, {"report", report}, {"control", control}};
        cases.at(argv[1])();
        std::cout << "PASS " << argv[1] << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
