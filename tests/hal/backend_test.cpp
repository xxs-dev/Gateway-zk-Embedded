#include "resources_fixture.hpp"
#include "edge_gateway/hal/clock.hpp"
#include "edge_gateway/hal/display.hpp"
#include "edge_gateway/hal/logs.hpp"
#include "edge_gateway/hal/storage.hpp"
#include "edge_gateway/hal/watchdog.hpp"

#include <type_traits>

namespace hal_test {
namespace {

void snapshot() {
    Startup fixture;
    fixture.record.profile.digital.back().chipLabel = "4-0021";
    fixture.record.profile.digital.back().offset = 13;
    CHECK(fixture.board.boundProfile().value()->digital.back().offset == 4);
    CHECK(!fixture.bound());
    fixture.plan.device = "other";
    fails(fixture.start(), ErrorCode::WrongBoard);
    fixture.plan.device = fixture.board.device;
    fixture.plan.profileDigest = fixture.board.digest = "swapped";
    fails(fixture.start(), ErrorCode::WrongBoard);
    CHECK(!fixture.memory->attempts);
}

void assembly() {
    Startup fixture;
    auto& memory = *fixture.memory;
    fixture.plan.required.insert("cluster");
    fixture.plan.authorized.insert("cluster");
    fixture.plan.installed.insert("cluster");
    fails(fixture.start(), ErrorCode::MissingCapability);
    fixture.plan.required.erase("cluster");
    fixture.plan.authorized.erase("S1");
    fails(fixture.start(), ErrorCode::PermissionDenied);
    fixture.plan.authorized.insert("S1");
    ++fixture.plan.generation;
    fails(fixture.start(), ErrorCode::StaleManifest);
    --fixture.plan.generation;
    memory.resources.at("S1").physicalKeys.insert("controller:can0");
    fails(fixture.start(), ErrorCode::WrongBoard);
    memory.resources.at("S1").physicalKeys.erase("controller:can0");
    auto& output = memory.resources.at("DO1");
    output.reserved = true;
    fails(fixture.start(), ErrorCode::Reserved);
    output.reserved = false;
    output.verified = false;
    fails(fixture.start(), ErrorCode::MissingCapability);
    CHECK(!memory.attempts);
    output.verified = true;
    auto result = fixture.start();
    CHECK(result && result.value().disabled == std::vector<std::string>{"cluster"});
    CHECK(result.value().leases.size() == 7);
    fails(fixture.start(), ErrorCode::Busy);
    CHECK(fixture.manager->locks.active->size() == 8);
}

void rollback() {
    static_assert(!std::is_copy_constructible_v<Lease>);
    Startup fixture;
    fixture.memory->failAt = "S1";
    fails(fixture.start(), ErrorCode::Busy);
    CHECK(fixture.memory->attempts > 1 && fixture.manager->locks.active->empty());
    fixture.memory->failAt.clear();
    {
        auto result = fixture.start();
        CHECK(result);
        auto moved = std::move(result.value());
        CHECK(moved.leases.size() == *fixture.memory->held);
    }
    CHECK(fixture.manager->locks.active->empty());
}

void permissions() {
    static_assert(!std::is_constructible_v<Lease, std::string, Generation, void(*)()>);
    static_assert(!std::is_default_constructible_v<WritePermit>);
    static_assert(std::is_final_v<Lease> && std::is_final_v<WritePermit>);
    Startup fixture;
    auto& backend = *fixture.memory;
    auto& policy = *fixture.manager;
    const auto end = fixture.state->time + 1s;
    auto open = fixture.start();
    auto& leases = open.value().leases;
    auto& output = leases.at("DO1");
    fails(output.request(Action::Output, end), ErrorCode::PermissionDenied);
    policy.actions = {Action::Output, Action::Start, Action::Stop, Action::Restart};
    policy.revision = 1;
    fails(leases.at("DI1").request(Action::Output, end), ErrorCode::PermissionDenied);
    auto permit = output.request(Action::Output, end).value();
    fails(backend.write(output, permit, "DO2", Action::Output), ErrorCode::PermissionDenied);
    MemoryResources other(fixture.manager, fixture.state);
    fails(other.write(output, permit, "DO1", Action::Output), ErrorCode::PermissionDenied);
    fails(backend.write(leases.at("DI1"), permit, "DO1", Action::Output), ErrorCode::PermissionDenied);
    auto& service = leases.at("monitor");
    for (auto allowed : {Action::Start, Action::Stop, Action::Restart}) {
        auto approval = service.request(allowed, end).value();
        fails(backend.write(service, approval, "other", allowed), ErrorCode::PermissionDenied);
        for (auto attempted : {Action::Start, Action::Stop, Action::Restart})
            if (allowed != attempted)
                fails(backend.write(service, approval, "monitor", attempted), ErrorCode::PermissionDenied);
    }
    policy.revision = 0;
    fails(backend.write(output, permit, "DO1", Action::Output), ErrorCode::PermissionDenied);
    policy.revision = 2;
    fails(backend.write(output, permit, "DO1", Action::Output), ErrorCode::PermissionDenied);
    auto previous = output.request(Action::Output, end).value();
    leases.clear();
    auto reopened = fixture.start();
    auto& next = reopened.value().leases.at("DO1");
    fails(backend.write(next, previous, "DO1", Action::Output), ErrorCode::PermissionDenied);
    CHECK(!other.writes && !backend.writes);
    auto valid = next.request(Action::Output, end).value();
    CHECK(backend.write(next, valid, "DO1", Action::Output));
    fixture.state->time = end;
    fails(backend.write(next, valid, "DO1", Action::Output), ErrorCode::StaleManifest);
    auto fresh = next.request(Action::Output, end + 1s).value();
    ++fixture.state->current;
    fails(backend.write(next, fresh, "DO1", Action::Output), ErrorCode::StaleManifest);
    CHECK(backend.writes == 1);
}

void pendingGrant() {
    for (bool issuing : {false, true}) {
        for (auto interruption : {"deadline", "binding", "generation", "lock", "revision", "late-revision", "session"}) {
            Startup fixture;
            fixture.plan.required = {"DO1"};
            auto& manager = *fixture.manager;
            auto& clock = *fixture.state;
            manager.revision = 1;
            manager.actions = {Action::Output};
            const auto end = clock.time + 1s;
            const std::string reason = interruption;
            fixture.binding.manual = true;
            fixture.binding.expires = reason == "binding" ? end : end + 1s;
            auto opened = fixture.reload();
            auto& lease = opened.value().leases.at("DO1");
            auto permit = lease.request(Action::Output, end).value();
            std::optional<Lease> moved;
            manager.duringGrant = [&] {
                if (reason == "session") moved.emplace(std::move(lease));
                else if (reason == "late-revision") manager.locks.duringCheck = [&] { ++manager.revision; };
                else if (reason == "generation") ++clock.current;
                else if (reason == "lock") manager.locks.active->revoke("gpio:mock-chip:4");
                else if (reason == "revision") manager.revision = issuing ? 0 : 2;
                else clock.time = end;
            };
            const bool revoked = reason == "revision" || reason == "late-revision";
            const auto expected = revoked ? ErrorCode::PermissionDenied : ErrorCode::StaleManifest;
            if (issuing) fails(lease.request(Action::Output, end), expected);
            else fails(fixture.memory->write(lease, permit, "DO1", Action::Output), expected);
            CHECK(!fixture.memory->writes);
        }
    }
}

void expiration() {
    Startup fixture;
    fixture.binding.manual = true;
    const auto end = fixture.state->time + 1s;
    fixture.binding.expires = end;
    fixture.manager->actions = {Action::Output};
    fixture.manager->revision = 1;
    {
        auto open = fixture.reload();
        auto& output = open.value().leases.at("DO1");
        fails(output.request(Action::Output, end + 1s), ErrorCode::StaleManifest);
        auto permit = output.request(Action::Output, end).value();
        fixture.state->time = end;
        fails(fixture.memory->write(output, permit, "DO1", Action::Output), ErrorCode::StaleManifest);
        CHECK(!fixture.memory->writes && !output.holds("DO1"));
    }
    fixture.memory->attempts = 0;
    fails(fixture.start(), ErrorCode::StaleManifest);
    fixture.state->time += 1s;
    fails(fixture.start(), ErrorCode::StaleManifest);
    CHECK(!fixture.memory->attempts && !*fixture.memory->held && fixture.manager->locks.active->empty());
    Startup changed;
    ++changed.state->current;
    fails(changed.start(), ErrorCode::StaleManifest);
    CHECK(!changed.memory->attempts);
}

void physical() {
    Startup fixture;
    auto& backend = *fixture.memory;
    auto& manager = *fixture.manager;
    auto& profile = fixture.record.profile;
    backend.resources.at("uplink").physicalKeys = {"net:mac9"};
    fails(fixture.start(), ErrorCode::WrongBoard);
    backend.resources.at("uplink").physicalKeys = {"net:mac0"};
    auto& output = backend.resources.at("DO1");
    output.physicalKeys = {"gpio:mock-chip:5"};
    fails(fixture.start(), ErrorCode::WrongBoard);
    output.physicalKeys = {"gpio:mock-chip:4"};
    output.expander = Expander::Pca9555;
    fails(fixture.start(), ErrorCode::ReadbackFailed);
    output.expander = Expander::Nca9555;
    output.safeValue.reset();
    fails(fixture.start(), ErrorCode::ReadbackFailed);
    output.safeValue = false;
    manager.aliases["gpio:alternate:4"] = manager.positions.at("DO1");
    profile.reservedGpio.emplace("alternate", 4);
    fails(fixture.reload(), ErrorCode::Reserved);
    profile.reservedGpio.erase({"alternate", 4});
    fixture.plan.required = {"S1"};
    profile.network.modem = "usb0";
    profile.network.atPort = "/dev/ttyUSB1";
    for (auto name : {"/dev/ttyAS0", "/dev/ttyUSB1", "usb0"}) {
        manager.aliases["/dev/ttySP1"] = manager.aliases.at(name);
        fails(fixture.reload(), ErrorCode::WrongBoard);
    }
    manager.aliases["/dev/ttySP1"] = manager.positions.at("S1");
    manager.aliases["/dev/ttyUSB1"] = manager.positions.at("S1");
    fails(fixture.reload(), ErrorCode::Reserved);
    manager.aliases["/dev/ttyUSB1"] = {"dev:188:1"};
    CHECK(!backend.attempts);
    backend.replaceAt = "S1";
    fails(fixture.start(), ErrorCode::Reserved);
    CHECK(backend.attempts == 1 && !*backend.held && manager.locks.active->empty());
    backend.replaceAt.clear();
    auto first = fixture.start();
    CHECK(first);
    profile.serial.front().terminal = "S2";
    manager.positions["S2"] = manager.positions.at("S1");
    backend.resources["S2"] = backend.resources.at("S1");
    backend.resources.at("S2").terminal = "S2";
    fixture.plan.required = fixture.plan.authorized = fixture.plan.installed = {"S2"};
    fails(fixture.reload(), ErrorCode::Busy);
    CHECK(*backend.held == 1 && backend.attempts == 2);
    first.value().leases.clear();
    CHECK(fixture.start());
}

struct Outputs : DigitalIo, MemoryResources {
    using MemoryResources::MemoryResources;
    Result<InputSample> read(LineId name) override {
        return InputSample{false, Quality::Unknown, {}, name};
    }
    Result<Feedback> set(Lease& lease, bool logical, const WritePermit& permit) override {
        if (auto allowed = write(lease, permit, "DO1", Action::Output); !allowed) return allowed.error();
        return Feedback{true, logical == resources.at("DO1").activeHigh.value(), {}};
    }
};

void targets() {
    Startup fixture;
    auto output = std::make_shared<Outputs>(fixture.manager, fixture.state);
    fixture.registry[BackendKind::Pca9555] = output;
    auto& manager = *fixture.manager;
    const auto end = fixture.state->time + 2s;
    fixture.plan.required = {"DO1"};
    manager.revision = 1;
    manager.actions = {Action::Output, Action::RestoreClock, Action::Backlight, Action::FeedWatchdog};
    {
        auto open = fixture.start();
        auto& line = open.value().leases.at("DO1");
        auto permit = line.request(Action::Output, end).value();
        auto reply = output->set(line, true, permit);
        CHECK(reply.value().accepted && reply.value().driverLevel == false && !reply.value().externalContact);
        manager.actions.erase(Action::Output);
        fails(output->set(line, false, permit), ErrorCode::PermissionDenied);
        CHECK(output->writes == 1);
    }
    auto check = [&](const std::string& terminal, const std::string& device, BackendKind kind, Action action) {
        const Keys keys{"device:" + device};
        manager.aliases[device] = manager.positions[terminal] = keys;
        fixture.registry[kind] = fixture.memory;
        auto& resource = fixture.memory->resources[terminal];
        resource.terminal = terminal;
        resource.kind = kind;
        resource.physicalKeys = keys;
        resource.verified = true;
        fixture.plan.required = fixture.plan.authorized = fixture.plan.installed = {terminal};
        auto opened = fixture.reload();
        auto& lease = opened.value().leases.at(terminal);
        auto permit = lease.request(action, end).value();
        fails(fixture.memory->write(lease, permit, "other", action), ErrorCode::PermissionDenied);
        CHECK(fixture.memory->write(lease, permit, terminal, action));
    };
    check("clock", "rtc0", BackendKind::Clock, Action::RestoreClock);
    check("backlight", "light1", BackendKind::Display, Action::Backlight);
    fixture.record.profile.watchdogOwner = "gateway";
    check("watchdog.gpio-wdt", "gpio-wdt", BackendKind::Watchdog, Action::FeedWatchdog);
    fixture.record.profile.watchdogOwner = "init";
    fails(fixture.reload(), ErrorCode::MissingCapability);
}

void timeEvidence() {
    const auto now = Deadline{} + 20s;
    for (bool flag : {false, true}) {
        for (bool socket : {false, true}) {
            TimeEvidence sample{flag, socket, {}};
            CHECK(sample.ntpChrony() == (flag ? TimePrecheck::Pass : TimePrecheck::Warn));
            CHECK(sample.chronydSocket == socket && !sample.witnessed(now));
            sample.witnessUntil = now + 1s;
            CHECK(sample.witnessed(now));
            CHECK(!sample.witnessed(now + 1s));
        }
    }
}

struct MemoryStorage : Storage {
    Result<VerifiedPath> resolve(DataKind kind, InstanceId instance) const override {
        if (instance != "approved") return Error{ErrorCode::PermissionDenied, instance, "未批准该实例"};
        return VerifiedPath{std::make_shared<DirectoryHandle>(), "data", "ext4", kind, instance, true};
    }
    Result<SpaceReport> check(const StoragePlan& plan) const override {
        return checkSpace(plan, "data", {600, 8, 40});
    }
    Result<void> sync(const VerifiedPath& path) override { return verifyPath(path, "data"); }
};

void systemContracts() {
    static_assert(std::is_abstract_v<Serial> && std::is_abstract_v<CanBus> && std::is_abstract_v<Display>);
    static_assert(std::is_abstract_v<Clock> && std::is_abstract_v<Watchdog> && std::is_abstract_v<Logs>);
    static_assert(std::is_abstract_v<Identity> && std::is_abstract_v<Services> && std::is_abstract_v<Network>);
    MemoryStorage storage;
    fails(storage.resolve(DataKind::History, "../other"), ErrorCode::PermissionDenied);
    StoragePlan plan{storage.resolve(DataKind::History, "approved").value(), 56, 544, 128};
    CHECK(storage.check(plan));
    ++plan.cost;
    fails(storage.check(plan), ErrorCode::InsufficientSpace);
    plan.target.volume = "root";
    fails(storage.check(plan), ErrorCode::WrongVolume);
    fails(storage.sync(plan.target), ErrorCode::WrongVolume);
    plan.target.volume = "data";
    plan.target.writable = false;
    fails(storage.sync(plan.target), ErrorCode::PermissionDenied);
    plan.target.writable = true;
    CHECK(storage.sync(plan.target));
    plan.cost = 1;
    plan.quota = 40;
    fails(storage.check(plan), ErrorCode::InsufficientSpace);
    Readiness status{ServiceState::Unknown, 4};
    CHECK(!status.ready(4));
    status.state = ServiceState::Ready;
    CHECK(!status.ready(3) && status.ready(4));
}
}

Cases backendTests() {
    return {{"pending_grant", pendingGrant}, {"binding_expiration", expiration}, {"physical", physical}, {"T01_assembly", assembly},
            {"T01_snapshot", snapshot}, {"lease_rollback", rollback}, {"lease_permissions", permissions},
            {"lease_targets", targets},
            {"T09a_time", timeEvidence}, {"system_contracts", systemContracts}};
}
}
