#include "test.hpp"
#include "edge_gateway/hal/release_gate.hpp"
#include <array>

namespace hal_test {
namespace {

constexpr auto allStages = std::array{Stage::FirstInstall, Stage::OtaUpdate, Stage::Downgrade, Stage::Rollback};
constexpr auto modes = std::array{ReleaseMode::AllInOne, ReleaseMode::Standalone, ReleaseMode::Controlled};

Deployment deployment(ReleaseMode mode, Role role = Role::Coord) {
    Deployment d;
    d.mode = mode;
    d.role = role;
    d.dependenciesVerified = d.uniqueInstances = true;
    if (mode == ReleaseMode::AllInOne) {
        d.classifiedLegacy = true;
        d.role = Role::Legacy;
    } else if (mode == ReleaseMode::Standalone) {
        d.approvedImage = d.standaloneInstalled = d.standaloneUps = true;
        d.upsReady = d.haReady = d.gateReady = d.bridgeReady = true;
        d.epochParentApproved = d.varLibStation = true;
    } else {
        d.approvedImage = d.projectInstalled = d.monitorUps = true;
        d.policy = d.upgradeGuard = d.journal = d.witnessLibrary = true;
        d.gatewayServices = d.healthWatchdog = d.systemMonitor = d.mirror = true;
        d.fieldDriver = d.agcInstance = d.history = d.projection = true;
    }
    return d;
}

ReleaseRequest request(Stage stage, ReleaseMode mode = ReleaseMode::AllInOne) {
    ReleaseRequest r;
    r.detected = Fixture{}.bound().value();
    r.deployment = deployment(mode);
    r.trustedEntry = r.privilegedChannelBlocked = r.preservesGuard = true;
    r.configCompatible = r.stateCompatible = true;
    r.currentTerm = r.resultingTerm = 20;
    r.task = "task-1";
    auto& a = r.approval;
    auto& p = r.material;
    r.stage = a.stage = stage;
    a.trusted = true;
    a.approvalId = "approval-1";
    a.board = r.detected.board;
    a.profileDigest = r.detected.digest;
    a.device = r.detected.device;
    a.generation = r.detected.generation;
    a.layout = r.layout = "layout-1";
    a.mode = p.mode = mode;
    a.role = p.role = r.deployment.role;
    a.packageDigest = p.digest = "package-digest";
    a.target = p.target = {"2.0.2", 2};
    p.board = a.board;
    p.protectedHandle = "staging-1";
    p.signatureVerified = p.signedApplicability = true;
    r.entry = mode == ReleaseMode::AllInOne ? Entry::LegacyUpdater :
              mode == ReleaseMode::Standalone ? Entry::StandaloneManager : Entry::ProjectManager;
    if (stage == Stage::FirstInstall) {
        r.entry = Entry::ImageInstaller;
    } else {
        r.running = a.source = stage == Stage::OtaUpdate ? Version{"2.0.1", 1} : Version{"2.0.3", 3};
    }
    if (stage == Stage::Rollback) {
        r.entry = Entry::Recovery;
        a.originalTransaction = r.transaction = "txn";
        a.originalApproval = r.originalApproval = "previous";
        a.backupDigest = r.backupDigest = "saved";
    }
    return r;
}

struct Journal : ReleaseJournal {
    std::vector<ReleaseEvent> events;
    void append(const ReleaseEvent& event) override { events.push_back(event); }
};

void firstReject() {
    for (auto mode : modes) {
        auto r = request(Stage::FirstInstall, mode);
        Locks locks;
        Journal journal;
        r.material.board.reset();
        fails(ReleaseTicket::begin(r, locks, journal), ErrorCode::PermissionDenied);
        r.material.board = r.detected.board;
        r.privilegedChannelBlocked = false;
        fails(ReleaseTicket::begin(r, locks, journal), ErrorCode::Untrusted);
        r.privilegedChannelBlocked = true;
        r.entry = Entry::LegacyUpdater;
        CHECK(!ReleaseTicket::begin(r, locks, journal));
        CHECK(locks.active->empty());
        CHECK(journal.events.size() == 3);
        for (const auto& event : journal.events) {
            CHECK(event.rejection && event.step == ReleaseStep::Preflight);
            CHECK(event.maskedTarget != r.detected.device);
        }
    }
}

void recheck() {
    Locks locks;
    Journal journal;
    auto r = request(Stage::FirstInstall);
    auto reject = [&](auto replace) {
        auto ticket = ReleaseTicket::begin(r, locks, journal);
        CHECK(ticket && !ticket.value().recordFirstChange());
        fails(ReleaseTicket::begin(r, locks, journal), ErrorCode::Busy);
        auto swapped = r;
        replace(swapped);
        CHECK(!ticket.value().recheck(swapped));
        CHECK(locks.active->empty() && journal.events.back().rejection);
        CHECK(!ticket.value().recheck(r) && !ticket.value().recordFirstChange());
    };
    reject([](auto& x) { x.material.protectedHandle = "new"; });
    reject([](auto& x) { x.task = "new"; });
    reject([](auto& x) { x.detected.board.wiringRevision = "new"; });
    reject([](auto& x) { x.deployment = deployment(ReleaseMode::Controlled); });
    reject([](auto& x) { x.approval.packageDigest = x.material.digest = "new"; });
    reject([](auto& x) { ++x.detected.generation; ++x.approval.generation; });
    reject([](auto& x) { x.material.signatureVerified = false; });
    reject([](auto& x) { x.approval.approvalId = "new"; });
    auto ticket = ReleaseTicket::begin(r, locks, journal);
    CHECK(ticket.value().recheck(r));
    CHECK(ticket.value().recordFirstChange());
    CHECK(!ticket.value().recordFirstChange());
    CHECK(journal.events.back().step == ReleaseStep::FirstChange);
}

void legacy() {
    for (auto stage : allStages) {
        for (auto mode : modes) {
            auto r = request(stage, mode);
            r.material.board.reset();
            r.material.mode = ReleaseMode::Unknown;
            r.material.role = Role::Unknown;
            r.material.signedApplicability = false;
            r.approval.independent = r.approval.originalLegacyPackage = r.legacyInventoryApproved = true;
            CHECK(!checkRelease(r));
            Fixture old;
            old.record.profile.board.vendor = old.binding.board.vendor = "Zhongke";
            old.evidence.manufacturer = old.binding.board;
            r.approval.board = old.binding.board;
            r.detected = old.bound().value();
            if (mode != ReleaseMode::AllInOne) {
                CHECK(!checkRelease(r));
                continue;
            }
            for (auto device : {"old-6", "old-7"}) {
                old.binding.device = old.evidence.device = r.approval.device = device;
                r.detected = old.bound().value();
                CHECK(checkRelease(r));
            }
            r.legacyInventoryApproved = false;
            CHECK(!checkRelease(r));
            r.legacyInventoryApproved = true;
            r.approval.originalLegacyPackage = false;
            CHECK(!checkRelease(r));
            r.approval.originalLegacyPackage = true;
            r.material.digest += "x";
            fails(checkRelease(r), ErrorCode::DigestMismatch);
            r.material.digest = r.approval.packageDigest;
            r.approval.independent = false;
            CHECK(!checkRelease(r));
        }
    }
}

void wrongBoard() {
    for (auto mode : modes) {
        for (auto stage : allStages) {
            auto r = request(stage, mode);
            CHECK(checkRelease(r));
            auto reject = [&](auto mutate) {
                auto modified = r;
                mutate(modified);
                CHECK(!checkRelease(modified));
            };
            reject([](auto& x) { x.detected.board.carrierRevision = "B"; });
            reject([](auto& x) { x.material.board->vendor = "other"; });
            reject([](auto& x) { x.detected.source = EvidenceSource::Manufacturer; });
            reject([](auto& x) { x.detected.device.clear(); });
            reject([](auto& x) { x.material.digest.clear(); });
            reject([](auto& x) { x.material.signatureVerified = false; });
            reject([](auto& x) { x.material.signedApplicability = false; });
            reject([](auto& x) { x.approval.trusted = false; });
            reject([](auto& x) { x.approval.mode = ReleaseMode::Unknown; });
            reject([](auto& x) { x.approval.role = Role::Unknown; });
            reject([](auto& x) { x.approval.target.name = "other"; });
            reject([](auto& x) { ++x.approval.generation; });
            reject([](auto& x) { x.approval.profileDigest.clear(); });
            reject([](auto& x) { x.approval.stage = x.stage == Stage::FirstInstall ?
                                                  Stage::OtaUpdate : Stage::FirstInstall; });
            reject([](auto& x) { x.layout = "other"; });
            reject([](auto& x) { x.preservesGuard = false; });
            reject([](auto& x) { x.entry = Entry::Unknown; });
            reject([](auto& x) { --*x.resultingTerm; });
            reject([](auto& x) { x.currentTerm.reset(); });
            if (mode != ReleaseMode::AllInOne)
                reject([](auto& x) { x.currentTerm.reset(); x.resultingTerm.reset(); });
            if (mode != ReleaseMode::AllInOne) reject([](auto& x) { x.entry = Entry::LegacyUpdater; });
        }
    }
}

void downgrade() {
    auto r = request(Stage::Downgrade);
    r.stateCompatible = false;
    fails(checkRelease(r), ErrorCode::Incompatible);
    r.stateCompatible = true;
    r.configCompatible = false;
    fails(checkRelease(r), ErrorCode::Incompatible);
    r.configCompatible = true;
    r.running.name = "wrong";
    CHECK(!checkRelease(r));
    r.running = r.approval.source;
    r.stage = r.approval.stage = Stage::OtaUpdate;
    CHECK(!checkRelease(r));
}

void rollback() {
    for (auto field : {&ReleaseRequest::transaction, &ReleaseRequest::backupDigest,
                       &ReleaseRequest::originalApproval}) {
        auto r = request(Stage::Rollback);
        r.*field = "wrong";
        fails(checkRelease(r), ErrorCode::RestrictedRecovery);
        (r.*field).clear();
        fails(checkRelease(r), ErrorCode::RestrictedRecovery);
    }
    auto r = request(Stage::Rollback);
    r.approval.monotonicFloor = 21;
    fails(checkRelease(r), ErrorCode::Incompatible);
}

void standalone() {
    for (auto program : {Program::UpsGuard, Program::HaWitness, Program::CcuGate, Program::CoordDaemon,
                         Program::Bridge, Program::History, Program::Telemetry, Program::TimeWitness}) {
        auto d = deployment(ReleaseMode::Standalone, program == Program::Bridge || program == Program::History ||
                            program == Program::Telemetry ? Role::Scada : Role::Coord);
        CHECK(admitProgram(d, program, {}, {}, 3));
        d.dependenciesVerified = false;
        CHECK(!admitProgram(d, program, {}, {}, 3));
    }
    auto d = deployment(ReleaseMode::Standalone);
    CHECK(!admitProgram(d, Program::AgcAvc, {}, {}, 3));
    d.gateReady = false;
    CHECK(!admitProgram(d, Program::CoordDaemon, {}, {}, 3));
    d.role = Role::Ccu;
    CHECK(!admitProgram(d, Program::Iec104, {}, {}, 3));
    d.epochParentApproved = false;
    CHECK(!admitProgram(d, Program::TimeWitness, {}, {}, 3));
}

void controlled() {
    for (auto role : {Role::Coord, Role::Ccu, Role::Scada}) {
        auto d = deployment(ReleaseMode::Controlled, role);
        const auto program = role == Role::Coord ? Program::AgcAvc :
                             role == Role::Ccu ? Program::Iec104 : Program::History;
        ProcessEvidence expected{program, "instance-1", "node-1",
            role == Role::Ccu ? "/opt/modbus-gateway/config/runtime/apps/iec104-server.json" :
                                "/opt/modbus-gateway/config/runtime/test.json",
            "/opt/modbus-gateway/bin/test", "image-digest", {"--config", "test"}, 3, role};
        CHECK(admitProgram(d, program, expected, expected, 3));
        CHECK(!admitProgram(d, program, expected, {}, 3));
        for (auto field : {&ProcessEvidence::instance, &ProcessEvidence::node, &ProcessEvidence::configPath,
                           &ProcessEvidence::executable, &ProcessEvidence::digest}) {
            auto actual = expected;
            actual.*field += "x";
            CHECK(!admitProgram(d, program, expected, actual, 3));
        }
        auto actual = expected;
        actual.arguments.push_back("other");
        CHECK(!admitProgram(d, program, expected, actual, 3));
        CHECK(!admitProgram(d, program, expected, expected, 4));
        auto missing = role == Role::Coord ? &Deployment::agcInstance :
                       role == Role::Ccu ? &Deployment::fieldDriver : &Deployment::projection;
        for (auto flag : {missing, &Deployment::policy, &Deployment::upgradeGuard, &Deployment::journal,
                          &Deployment::witnessLibrary, &Deployment::gatewayServices, &Deployment::healthWatchdog,
                          &Deployment::systemMonitor, &Deployment::mirror, &Deployment::uniqueInstances}) {
            d.*flag = false;
            CHECK(!admitProgram(d, program, expected, expected, 3));
            d.*flag = true;
        }
        expected.executable = "/opt/gateway-2.0/bin/test";
        CHECK(!admitProgram(d, program, expected, expected, 3));
    }
}

void markers() {
    for (auto stage : allStages) {
        auto r = request(stage);
        CHECK(checkRelease(r));
        for (auto marker : {&Deployment::varLibStation, &Deployment::etcStation, &Deployment::residualWitness,
                            &Deployment::standaloneInstalled, &Deployment::projectInstalled,
                            &Deployment::epochParentApproved}) {
            r.deployment.*marker = true;
            fails(checkRelease(r), ErrorCode::ModeConflict);
            CHECK(r.deployment.*marker);
            r.deployment.*marker = false;
        }
        r.deployment.classifiedLegacy = false;
        fails(checkRelease(r), ErrorCode::ModeConflict);
    }
}

void ups() {
    auto independent = deployment(ReleaseMode::Standalone);
    auto controlled = deployment(ReleaseMode::Controlled);
    auto mixed = independent;
    mixed.monitorUps = true;
    fails(checkMode(mixed), ErrorCode::ModeConflict);
    mixed = controlled;
    mixed.standaloneInstalled = true;
    fails(checkMode(mixed), ErrorCode::ModeConflict);
    Locks locks;
    for (bool standaloneFirst : {true, false}) {
        auto first = standaloneFirst ? independent : controlled;
        auto second = standaloneFirst ? controlled : independent;
        {
            auto owner = acquireUps(first, 3, locks);
            CHECK(owner && owner.value().holds("/run/gateway-station/station-safety.owner", 3));
            fails(acquireUps(second, 4, locks), standaloneFirst ? ErrorCode::UpsUnavailable : ErrorCode::Busy);
            CHECK(locks.active->size() == 1 && owner.value().holds(upsOwnerPath, 3));
        }
        CHECK(locks.active->empty());
        CHECK(acquireUps(second, 4, locks));
    }
}
}

Cases releaseTests() {
    return {{"T02a_first_reject", firstReject}, {"T02b_recheck", recheck}, {"T12a_legacy", legacy},
            {"T12b_board", wrongBoard}, {"T12b_downgrade", downgrade}, {"T12b_rollback", rollback},
            {"T13a_standalone", standalone}, {"T13b_controlled", controlled}, {"T13c_markers", markers},
            {"T15b_ups", ups}};
}
}
