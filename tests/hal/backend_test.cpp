#include "test.hpp"
#include "edge_gateway/hal/clock.hpp"
#include "edge_gateway/hal/display.hpp"
#include "edge_gateway/hal/logs.hpp"
#include "edge_gateway/hal/storage.hpp"
#include "edge_gateway/hal/watchdog.hpp"

#include <type_traits>

namespace hal_test {
namespace {

struct MemoryResources : ResourceBackend {
    Locks locks;
    std::map<std::string, Resource> resources{
        {"CAN1", {"CAN1", BackendKind::Can, {"controller:can0"}, true}},
        {"S1", {"S1", BackendKind::Serial, {"dev:240:16", "controller:uart16"}, true}},
        {"DO1", {"DO1", BackendKind::Pca9555, {"gpio:4-0021:1"}, true}},
        {"DI1", {"DI1", BackendKind::InputKeys, {"input:din-keys:256"}, true}},
        {"uplink", {"uplink", BackendKind::Network, {"net:mac0"}, true}},
        {"maintenance", {"maintenance", BackendKind::Network, {"net:mac1"}, true}}
    };
    unsigned attempts = 0;
    std::string failAt;

    Result<Resource> inspect(const Profile&, const std::string& name) const override {
        return resources.at(name);
    }
    Result<Lease> reserve(const Resource& resource, Generation generation) override {
        ++attempts;
        if (resource.terminal == failAt) return Error{ErrorCode::Busy, failAt, "占用失败"};
        return locks.tryAcquire(resource.terminal, generation);
    }
};

struct Startup : Fixture {
    std::shared_ptr<MemoryResources> memory = std::make_shared<MemoryResources>();
    Registry registry;
    StartupPlan plan;
    Detection board = bound().value();

    Startup() {
        plan.generation = binding.generation;
        plan.device = binding.device;
        plan.profileDigest = binding.profileDigest;
        for (const auto& entry : memory->resources) {
            registry.emplace(entry.second.kind, memory);
            plan.required.insert(entry.first);
        }
        plan.authorized = plan.installed = plan.required;
        plan.optional.insert("cluster");
    }
    Result<Assembly> start() { return assemble(board, plan, registry); }
};

void snapshot() {
    Startup f;
    f.record.profile.digital.back().offset = 13;
    CHECK(f.board.boundProfile()->digital.back().offset == 1);
    CHECK(!f.bound());
    f.plan.device = "other";
    fails(f.start(), ErrorCode::WrongBoard);
    f.plan.device = f.board.device;
    f.plan.profileDigest = f.board.digest = "swapped";
    fails(f.start(), ErrorCode::WrongBoard);
    CHECK(!f.memory->attempts);
}

void assembly() {
    Startup f;
    auto& memory = *f.memory;
    f.plan.required.insert("cluster");
    f.plan.authorized.insert("cluster");
    f.plan.installed.insert("cluster");
    fails(f.start(), ErrorCode::MissingCapability);
    f.plan.required.erase("cluster");
    f.plan.authorized.erase("S1");
    fails(f.start(), ErrorCode::PermissionDenied);
    f.plan.authorized.insert("S1");
    ++f.plan.generation;
    fails(f.start(), ErrorCode::StaleManifest);
    --f.plan.generation;
    memory.resources.at("S1").physicalKeys.push_back("controller:can0");
    fails(f.start(), ErrorCode::Busy);
    memory.resources.at("S1").physicalKeys.pop_back();
    auto& output = memory.resources.at("DO1");
    output.reserved = true;
    fails(f.start(), ErrorCode::Reserved);
    output.reserved = false;
    output.verified = false;
    fails(f.start(), ErrorCode::MissingCapability);
    CHECK(!memory.attempts);
    output.verified = true;
    auto result = f.start();
    CHECK(result && result.value().disabled == std::vector<std::string>{"cluster"});
    CHECK(result.value().leases.size() == 6);
    fails(f.start(), ErrorCode::Busy);
    CHECK(memory.locks.active->size() == 6);
}

void rollback() {
    static_assert(!std::is_copy_constructible_v<Lease>);
    Startup f;
    f.memory->failAt = "S1";
    fails(f.start(), ErrorCode::Busy);
    CHECK(f.memory->attempts > 1 && f.memory->locks.active->empty());
    f.memory->failAt.clear();
    {
        auto result = f.start();
        CHECK(result);
        auto moved = std::move(result.value());
        CHECK(moved.leases.size() == f.memory->locks.active->size());
    }
    CHECK(f.memory->locks.active->empty());
}

struct Authority : PermitIssuer { using PermitIssuer::issue; };

struct Outputs : DigitalIo {
    Locks locks;
    Deadline now = Deadline{} + 1s;
    Generation generation = 3;
    unsigned writes = 0;
    Result<InputSample> read(LineId name) override {
        return InputSample{false, Quality::Unknown, now, name};
    }
    Result<Lease> reserveOutput(LineId name, const WritePermit& permit) override {
        if (name != "DO1") return Error{ErrorCode::Reserved, name, "未批准的线"};
        if (auto check = permit.check(name, generation, now, Action::Output); !check) return check.error();
        return locks.tryAcquire(name, generation);
    }
    Result<Feedback> set(Lease& lease, bool logicalValue, const WritePermit& permit) override {
        if (!lease.holds("DO1", generation))
            return Error{ErrorCode::StaleManifest, "DO1", "代次不符"};
        if (auto check = lease.authorize(permit, generation, now, Action::Output); !check) return check.error();
        ++writes;
        return Feedback{true, !logicalValue, std::nullopt};
    }
};

void permissions() {
    Outputs outputs;
    const auto until = outputs.now + 5s;
    auto permit = Authority::issue("DO1", 3, until, Action::Output);
    auto other = Authority::issue("DO2", 3, until, Action::Output);
    auto wrong = Authority::issue("DO1", 3, until, Action::Configure);
    fails(outputs.reserveOutput("DO1", other), ErrorCode::PermissionDenied);
    fails(outputs.reserveOutput("DO2", other), ErrorCode::Reserved);
    auto lease = outputs.reserveOutput("DO1", permit);
    CHECK(lease && !outputs.writes);
    fails(outputs.reserveOutput("DO1", permit), ErrorCode::Busy);
    fails(outputs.set(lease.value(), true, wrong), ErrorCode::PermissionDenied);
    fails(outputs.set(lease.value(), true, other), ErrorCode::PermissionDenied);
    auto feedback = outputs.set(lease.value(), true, permit);
    CHECK(feedback.value().accepted && feedback.value().driverLevel == false && !feedback.value().externalContact);
    outputs.now = until;
    fails(outputs.set(lease.value(), false, permit), ErrorCode::StaleManifest);
    ++outputs.generation;
    fails(outputs.set(lease.value(), false, Authority::issue("DO1", 4, until + 1s, Action::Output)),
          ErrorCode::StaleManifest);
    CHECK(outputs.writes == 1);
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
        if (!plan.target.directory || plan.target.volume != "data")
            return Error{ErrorCode::WrongVolume, "data", "错卷"};
        SpaceReport space{600, 8, 40};
        if (plan.reserved > space.freeBytes || plan.cost > space.freeBytes - plan.reserved ||
            space.used > plan.quota || plan.cost > plan.quota - space.used)
            return Error{ErrorCode::InsufficientSpace, "data", "预留或预算不足"};
        return space;
    }
    Result<void> sync(const VerifiedPath&) override { return {}; }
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
    Readiness status{ServiceState::Unknown, 4};
    CHECK(!status.ready(4));
    status.state = ServiceState::Ready;
    CHECK(!status.ready(3) && status.ready(4));
}
}

Cases backendTests() {
    return {{"T01_assembly", assembly}, {"T01_snapshot", snapshot}, {"lease_rollback", rollback}, {"lease_permissions", permissions},
            {"T09a_time", timeEvidence}, {"system_contracts", systemContracts}};
}
}
