#include "deployment_fixture.hpp"
#include <type_traits>
#include <future>

namespace hal_test {
void failNextAllocation();
namespace {

struct Witness : ProcessWitness {
    std::shared_ptr<LaunchCredential> launch = std::make_shared<LaunchCredential>("boot-A:42");
    mutable std::atomic_flag inside = ATOMIC_FLAG_INIT;
    mutable unsigned calls = 0;
    std::function<void()> duringWitness;
    unsigned revokeAt = 0;
    ProcessObservation current(const ProcessEvidence& evidence) const override {
        CHECK(!inside.test_and_set());
        ++calls;
        if (duringWitness) duringWitness();
        if (revokeAt && calls >= revokeAt) launch->revoke();
        inside.clear();
        return launch->validFor(evidence.launchToken) ? launch : nullptr;
    }
};

FileEvidence file(const std::string& path) {
    return {path, path, "verified-inode:" + path, "digest:" + path};
}

Deployment provision(Program program, Role role) {
    const bool standalone = program == Program::UpsGuard;
    auto target = deployment(standalone ? ReleaseMode::Standalone : ReleaseMode::Controlled, role);
    target.witness = std::make_shared<Witness>();
    auto& unit = target.approvedUnit;
    unit.node = target.node;
    unit.program = program;
    unit.role = role;
    unit.launchToken = "boot-A:42";
    unit.generation = target.generation;
    const std::string root = "/opt/modbus-gateway/";
    if (standalone) {
        target.poweroff = PoweroffMode::Approved;
        target.poweroffApproved = target.shutdownVerified = true;
        unit.instance = "station-ups-guard";
        unit.unit = "station-ups-guard.service";
        unit.binary = file("/opt/gateway-2.0/bin/StationUpsGuard");
        unit.app = file("/etc/gateway-2.0/ups.json");
        unit.arguments = {"--config", unit.app.path};
        return target;
    }
    switch (program) {
    case Program::SystemMonitor:
        unit.instance = "system";
        unit.unit = "system-monitor@system.service";
        unit.binary = file(root + "bin/SystemMonitor");
        break;
    case Program::AgcAvc:
        unit.instance = "control";
        unit.unit = "agc-avc@control.service";
        unit.binary = file(root + "bin/AgcAvcController");
        break;
    case Program::FieldDriver:
        unit.instance = "can1";
        unit.unit = "can-driver@can1.service";
        unit.binary = file(root + "bin/CanDriver");
        unit.device = file(root + "config/runtime/devices/can1.json");
        unit.arguments = {"--config", unit.device.path};
        break;
    case Program::Iec104:
        unit.instance = "iec104-server";
        unit.unit = "iec104-server.service";
        unit.binary = file(root + "bin/Iec104Server");
        break;
    case Program::EventProjection:
    case Program::History:
        unit.instance = program == Program::History ? "station-history" : "station-event-projection";
        unit.unit = unit.instance + ".service";
        unit.binary = file(root + "bin/" + unit.instance);
        return target;
    default: throw std::runtime_error("未配置测试单元");
    }
    unit.app = file(root + "config/runtime/apps/" + unit.instance + ".json");
    unit.arguments.insert(unit.arguments.end(), {"--app-config", unit.app.path});
    return target;
}

Result<Admission> admit(const Deployment& target) {
    const auto& unit = target.approvedUnit;
    return admitProgram(target, unit.program, unit, unit);
}

struct Decisions : AdmissionJournal {
    std::vector<AdmissionEvent> events;
    void append(const AdmissionEvent& event) override { events.push_back(event); }
};

void standalone() {
    using Dependency = bool Deployment::*;
    const std::map<Program, std::vector<Dependency>> dependencies{
        {Program::UpsGuard, {&Deployment::contactsVerified}},
        {Program::HaWitness, {&Deployment::upsReady, &Deployment::ccuConfigured}},
        {Program::CcuGate, {&Deployment::upsReady, &Deployment::haReady, &Deployment::ccuConfigured}},
        {Program::CoordDaemon, {&Deployment::upsReady, &Deployment::haReady, &Deployment::gateReady}},
        {Program::Bridge, {&Deployment::upsReady}},
        {Program::History, {&Deployment::upsReady, &Deployment::bridgeReady}},
        {Program::Telemetry, {&Deployment::upsReady, &Deployment::bridgeReady}},
        {Program::TimeWitness, {&Deployment::epochParentApproved, &Deployment::approvedImage}}
    };
    for (const auto& pair : dependencies) {
        const auto program = pair.first;
        const bool scada = program == Program::Bridge || program == Program::History ||
                           program == Program::Telemetry;
        auto target = provision(Program::UpsGuard, scada ? Role::Scada : Role::Coord);
        Decisions journal;
        unsigned starts = 0;
        auto start = [&] {
            auto result = admitProgram(target, program, target.approvedUnit, target.approvedUnit, &journal);
            if (result) ++starts;
            return result;
        };
        auto required = pair.second;
        required.push_back(&Deployment::dependenciesVerified);
        required.push_back(&Deployment::uniqueInstances);
        for (auto flag : required) {
            target.*flag = false;
            const bool mode = flag == &Deployment::approvedImage || flag == &Deployment::epochParentApproved;
            const auto reason = mode ? ErrorCode::ModeConflict : ErrorCode::PermissionDenied;
            const auto before = journal.events.size();
            fails(start(), reason);
            CHECK(!starts && journal.events.size() == before + 1);
            CHECK(journal.events.back().program == program && journal.events.back().rejection == reason);
            target.*flag = true;
        }
        CHECK(start() && starts == 1 && !journal.events.back().rejection);
    }
    for (auto program : {Program::AgcAvc, Program::Iec104}) {
        auto target = deployment(ReleaseMode::Standalone, program == Program::AgcAvc ? Role::Coord : Role::Ccu);
        fails(admitProgram(target, program, {}, {}), ErrorCode::PermissionDenied);
    }
}

void controlled() {
    for (auto program : {Program::AgcAvc, Program::SystemMonitor, Program::Iec104,
                         Program::FieldDriver, Program::History, Program::EventProjection}) {
        const bool plain = program == Program::History || program == Program::EventProjection;
        const auto role = program == Program::AgcAvc ? Role::Coord :
                          plain ? Role::Scada : Role::Ccu;
        auto target = provision(program, role);
        const auto expected = target.approvedUnit;
        CHECK(admit(target));
        CHECK(!admitProgram(target, program, expected, {}));
        for (auto field : {&ProcessEvidence::instance, &ProcessEvidence::node,
                           &ProcessEvidence::launchToken, &ProcessEvidence::unit}) {
            auto actual = expected;
            actual.*field += "x";
            fails(admitProgram(target, program, expected, actual), ErrorCode::PermissionDenied);
            fails(admitProgram(target, program, actual, actual), ErrorCode::PermissionDenied);
        }
        for (auto member : {&ProcessEvidence::binary, &ProcessEvidence::app, &ProcessEvidence::device}) {
            for (auto field : {&FileEvidence::identity, &FileEvidence::digest, &FileEvidence::resolved}) {
                auto actual = expected;
                (actual.*member).*field = "/opt/gateway-2.0/foreign";
                CHECK(!admitProgram(target, program, actual, actual));
            }
        }
        auto invalid = [&](auto alter) {
            auto wrong = target;
            alter(wrong.approvedUnit);
            fails(admit(wrong), ErrorCode::PermissionDenied);
        };
        invalid([](auto& unit) { unit.node = "other"; });
        invalid([](auto& unit) { unit.binary.resolved = "/opt/gateway-2.0/bin/test"; });
        invalid([](auto& unit) { unit.launchToken = "boot-previous"; });
        invalid([](auto& unit) { unit.arguments.push_back("--extra"); });
        invalid([](auto& unit) { ++unit.generation; });
        if (!plain) invalid([](auto& unit) { unit.arguments.clear(); });
        if (program == Program::Iec104) {
            invalid([](auto& unit) { unit.instance = "instance-1"; });
            invalid([](auto& unit) { unit.arguments = {"--config", "test"}; });
        }
        auto required = role == Role::Coord ? &Deployment::agcInstance :
                        role == Role::Ccu ? &Deployment::fieldDriver : &Deployment::projection;
        for (auto flag : {required, &Deployment::policy, &Deployment::upgradeGuard, &Deployment::journal,
                          &Deployment::witnessLibrary, &Deployment::gatewayServices, &Deployment::healthWatchdog,
                          &Deployment::systemMonitor, &Deployment::mirror, &Deployment::uniqueInstances}) {
            target.*flag = false;
            CHECK(!admit(target));
            target.*flag = true;
        }
        target.upsBlocked = true;
        CHECK(bool(admit(target)) == (program == Program::SystemMonitor));
    }
}

void policyLimits() {
    for (const auto& name : std::vector<std::string>{"a_9-Z", "control+1", "a.b", "", std::string(63, 'A'),
                                                      std::string(64, 'A')}) {
        const bool valid = name == "a_9-Z" || name.size() == 63;
        auto target = provision(Program::AgcAvc, Role::Coord);
        auto& unit = target.approvedUnit;
        unit.instance = name;
        unit.unit = "agc-avc@" + name + ".service";
        unit.app = file("/opt/modbus-gateway/config/runtime/apps/" + name + ".json");
        unit.arguments = {"--app-config", unit.app.path};
        CHECK(bool(admit(target)) == valid);
        target = provision(Program::EventProjection, Role::Scada);
        target.node = target.approvedUnit.node = name;
        CHECK(bool(admit(target)) == valid);
    }
    const auto limit = Generation{1} << 53;
    for (auto generation : {Generation{0}, limit - 1, limit}) {
        auto target = provision(Program::EventProjection, Role::Scada);
        target.generation = target.approvedUnit.generation = generation;
        CHECK(bool(admit(target)) == (generation == limit - 1));
    }
}

void poweroffModes() {
    auto target = provision(Program::UpsGuard, Role::Coord);
    Locks locks;
    auto owner = acquireUps(target, admit(target).value(), locks);
    auto status = owner.value().status(target, true);
    CHECK(status.protectionReady && !status.poweroffSuppressed);
    target.poweroffApproved = false;
    CHECK(!admit(target) && !owner.value().status(target, true).ownsLock && locks.active->empty());
    target.poweroffApproved = true;
    target.shutdownVerified = false;
    CHECK(!admit(target));
    target.shutdownVerified = true;
    target.approvedUnit.arguments.push_back("--dry-run-poweroff");
    CHECK(!admit(target));
    target.poweroff = PoweroffMode::DryRun;
    target.poweroffApproved = target.shutdownVerified = false;
    auto dry = acquireUps(target, admit(target).value(), locks);
    status = dry.value().status(target, true);
    CHECK(status.processAlive && status.ownsLock && status.poweroffSuppressed && !status.protectionReady);
    CHECK(!admitProgram(target, Program::HaWitness, {}, {}));
    target.approvedUnit.arguments.pop_back();
    CHECK(!admit(target) && !dry.value().status(target, true).ownsLock);
    target.poweroff = PoweroffMode::Unknown;
    CHECK(!admit(target));
}

void witnessExpiry() {
    for (bool independent : {false, true}) {
        auto first = provision(independent ? Program::UpsGuard : Program::SystemMonitor, Role::Coord);
        auto next = provision(independent ? Program::SystemMonitor : Program::UpsGuard, Role::Coord);
        auto witness = std::make_shared<Witness>();
        first.witness = witness;
        Locks locks;
        auto owner = acquireUps(first, admit(first).value(), locks);
        const auto before = witness->calls;
        witness->revokeAt = before + 2;
        auto status = owner.value().status(first, true);
        CHECK(witness->calls == before + 1 && status.processAlive && status.ownsLock && status.protectionReady);
        status = owner.value().status(first, true);
        CHECK(witness->calls == before + 2 && !status.processAlive && !status.ownsLock && !status.protectionReady);
        CHECK(locks.active->empty());
        auto takeover = acquireUps(next, admit(next).value(), locks);
        CHECK(takeover.value().status(next, true).protectionReady);
        CHECK(!owner.value().status(first, true).protectionReady && locks.active->count(upsOwnerPath));
    }
}

void upsReentry() {
    for (bool independent : {false, true}) {
        for (const std::string event : {"nested", "lost", "delivery"}) {
            auto first = provision(independent ? Program::UpsGuard : Program::SystemMonitor, Role::Coord);
            auto second = provision(independent ? Program::SystemMonitor : Program::UpsGuard, Role::Coord);
            auto witness = std::make_shared<Witness>();
            first.witness = witness;
            Locks locks;
            auto admission = admit(first).value();
            auto contender = admit(second).value();
            std::optional<UpsOwner> replacement;
            auto takeover = [&] {
                auto next = acquireUps(second, contender, locks);
                CHECK(next);
                replacement.emplace(std::move(next.value()));
            };
            if (event == "delivery") {
                witness->duringWitness = [&] {
                    if (locks.active->count(upsOwnerPath)) {
                        locks.active->revoke(upsOwnerPath);
                        takeover();
                    }
                };
                fails(acquireUps(first, admission, locks), ErrorCode::StaleManifest);
            } else {
                auto original = acquireUps(first, admission, locks);
                const auto before = witness->calls;
                bool entered = false;
                witness->duringWitness = [&] {
                    CHECK(!std::exchange(entered, true));
                    if (event == "nested") {
                        auto invalid = first;
                        invalid.contactsVerified = false;
                        const auto inner = original.value().status(invalid, true);
                        CHECK(!inner.processAlive && !inner.ownsLock && !inner.protectionReady);
                    } else {
                        locks.active->revoke(upsOwnerPath);
                    }
                    takeover();
                };
                auto outer = original.value().status(first, true);
                CHECK(entered && outer.processAlive && !outer.ownsLock && !outer.protectionReady);
                CHECK(witness->calls == before + 1);
                witness->duringWitness = {};
                CHECK(!original.value().status(first, true).ownsLock);
            }
            CHECK(replacement && replacement->status(second, true).protectionReady);
            CHECK(locks.active->count(upsOwnerPath));
        }
    }
}

void upsToken() {
    for (auto program : {Program::UpsGuard, Program::SystemMonitor}) {
        for (bool onAcquire : {true, false}) {
            auto first = provision(program, Role::Coord);
            auto witness = std::make_shared<Witness>();
            first.witness = witness;
            auto admission = admit(first).value();
            Locks locks;
            std::optional<UpsOwner> owner;
            if (!onAcquire) owner.emplace(std::move(acquireUps(first, admission, locks).value()));
            const auto before = witness->calls;
            unsigned checked = 0;
            locks.duringCheck = [&] {
                ++checked;
                witness->launch->revoke();
            };
            if (onAcquire) {
                fails(acquireUps(first, admission, locks), ErrorCode::StaleManifest);
            } else {
                const auto state = owner->status(first, true);
                CHECK(!state.processAlive && !state.ownsLock && !state.protectionReady);
                CHECK(witness->calls == before + 1);
            }
            CHECK(checked == 1 && locks.active->empty() && !admit(first));
            locks.duringCheck = {};
            auto next = provision(program, Role::Coord);
            next.approvedUnit.launchToken = "boot-B:43";
            auto fresh = std::make_shared<Witness>();
            fresh->launch = std::make_shared<LaunchCredential>(next.approvedUnit.launchToken);
            next.witness = fresh;
            auto replacement = acquireUps(next, admit(next).value(), locks);
            owner.reset();
            CHECK(replacement.value().status(next, true).protectionReady);
        }
    }
}

void upsOverlap() {
    for (auto program : {Program::UpsGuard, Program::SystemMonitor}) {
        auto first = provision(program, Role::Coord);
        auto witness = std::make_shared<Witness>();
        first.witness = witness;
        auto next = provision(program == Program::UpsGuard ? Program::SystemMonitor : Program::UpsGuard, Role::Coord);
        Locks locks;
        auto original = acquireUps(first, admit(first).value(), locks);
        const auto before = witness->calls;
        std::promise<void> entered, resume;
        auto resumeSignal = resume.get_future();
        witness->duringWitness = [&] {
            entered.set_value();
            CHECK(resumeSignal.wait_for(3s) == std::future_status::ready);
        };
        auto pending = std::async(std::launch::async, [&] { return original.value().status(first, true); });
        CHECK(entered.get_future().wait_for(2s) == std::future_status::ready);
        const auto inner = original.value().status(first, true);
        CHECK(!inner.processAlive && !inner.ownsLock && !inner.protectionReady && locks.active->empty());
        auto replacement = acquireUps(next, admit(next).value(), locks);
        resume.set_value();
        const auto outer = pending.get();
        CHECK(!outer.ownsLock && !outer.protectionReady && witness->calls == before + 1);
        CHECK(!original.value().status(first, true).ownsLock && witness->calls == before + 1);
        CHECK(replacement.value().status(next, true).protectionReady);
    }
}

void upsMove() {
    for (auto program : {Program::UpsGuard, Program::SystemMonitor}) {
        auto target = provision(program, Role::Coord);
        auto admission = admit(target).value();
        Locks locks, other;
        auto destination = acquireUps(target, admission, other);
        auto checkEmpty = [&](UpsOwner& owner) {
            const auto state = owner.status(target, true);
            CHECK(!state.processAlive && !state.ownsLock && !state.protectionReady);
        };
        {
            auto original = acquireUps(target, admission, locks);
            UpsOwner moved(std::move(original.value()));
            checkEmpty(original.value());
            CHECK(moved.status(target, true).protectionReady);
            destination.value() = std::move(moved);
            CHECK(other.active->empty());
            checkEmpty(moved);
        }
        CHECK(locks.active->size() == 1 && destination.value().status(target, true).protectionReady);
    }
}

void allocationFailure() {
    struct FailingLocks : Locks {
        bool failOccupation = false;
        Result<Lock> tryAcquire(const Keys& keys, Generation generation) override {
            auto result = Locks::tryAcquire(keys, generation);
            // 返回锁句柄后，下一次分配正是创建 UPS 占用。查锁保护尚未开始。
            if (result && failOccupation) failNextAllocation();
            return result;
        }
    } locks;
    auto expectFailure = [](auto call) {
        try {
            call();
        } catch (const std::bad_alloc&) {
            return;
        }
        CHECK(false);
    };
    const Keys group{"controller:uart16", "dev:240:16"};
    auto unrelated = locks.tryAcquire({"other"}, 3);
    locks.failInsertAt = 2;
    expectFailure([&] { (void)locks.tryAcquire(group, 3); });
    CHECK(locks.active->size() == 1 && unrelated.value()->holds("other", 3));
    locks.failInsertAt = 0;
    CHECK(locks.tryAcquire(group, 3));
    unrelated.value().reset();
    auto target = provision(Program::UpsGuard, Role::Coord);
    const auto admission = admit(target).value();
    unsigned checks = 0;
    locks.duringCheck = [&] { ++checks; };
    locks.failOccupation = true;
    expectFailure([&] { (void)acquireUps(target, admission, locks); });
    CHECK(!checks && locks.active->empty());
    locks.failOccupation = false;
    auto next = acquireUps(target, admission, locks);
    CHECK(next.value().status(target, true).protectionReady);
}

void ups() {
    static_assert(!std::is_default_constructible_v<Admission>);
    static_assert(!std::is_constructible_v<Admission, Deployment, ProcessEvidence>);
    auto independent = provision(Program::UpsGuard, Role::Coord);
    auto controlled = provision(Program::SystemMonitor, Role::Coord);
    auto mixed = independent;
    mixed.monitorUps = true;
    fails(checkMode(mixed), ErrorCode::ModeConflict);
    mixed = controlled;
    mixed.standaloneInstalled = true;
    fails(checkMode(mixed), ErrorCode::ModeConflict);
    Locks locks;
    for (auto target : {controlled, independent}) {
        auto witness = std::make_shared<Witness>();
        target.witness = witness;
        CHECK(!admitProgram(target, target.approvedUnit.program, {}, {}));
        auto admission = admit(target).value();
        auto other = provision(Program::AgcAvc, Role::Coord);
        fails(acquireUps(target, admit(other).value(), locks), ErrorCode::PermissionDenied);
        ++target.generation;
        fails(acquireUps(target, admission, locks), ErrorCode::PermissionDenied);
        --target.generation;
        target.node = "other";
        fails(acquireUps(target, admission, locks), ErrorCode::PermissionDenied);
        target.node = "device1";
        witness->launch->revoke();
        fails(acquireUps(target, admission, locks), ErrorCode::PermissionDenied);
        CHECK(locks.calls == 0);
    }
    for (bool standaloneFirst : {true, false}) {
        auto first = standaloneFirst ? independent : controlled;
        auto second = standaloneFirst ? controlled : independent;
        auto witness = std::make_shared<Witness>();
        first.witness = witness;
        auto admission = admit(first).value();
        auto owner = acquireUps(first, admission, locks);
        auto status = owner.value().status(first, false);
        CHECK(status.processAlive && status.ownsLock && !status.protectionReady);
        CHECK(owner.value().status(first, true).protectionReady);
        auto contender = admit(second).value();
        fails(acquireUps(second, contender, locks), standaloneFirst ? ErrorCode::UpsUnavailable : ErrorCode::Busy);
        CHECK(locks.active->size() == 1 && locks.active->count("/run/gateway-station/station-safety.owner"));
        CHECK(contender.alive() && owner.value().status(first, true).ownsLock);
        witness->launch->revoke();
        witness->launch = std::make_shared<LaunchCredential>("next");
        status = owner.value().status(first, true);
        CHECK(!status.ownsLock && !status.protectionReady && locks.active->empty());
        const auto calls = locks.calls;
        CHECK(!acquireUps(first, admission, locks) && calls == locks.calls);
        CHECK(acquireUps(second, contender, locks));
    }
}
}

Cases admissionTests() {
    return {{"ups_token", upsToken}, {"ups_overlap", upsOverlap}, {"ups_move", upsMove},
            {"allocation_failure", allocationFailure}, {"ups_reentry", upsReentry}, {"policy_limits", policyLimits}, {"poweroff_modes", poweroffModes}, {"witness_expiry", witnessExpiry},
            {"T13a_standalone", standalone}, {"T13b_controlled", controlled}, {"T15b_ups", ups}};
}
}
