#pragma once

#include "test.hpp"
#include <shared_mutex>

namespace hal_test {

struct Manager : ResourceManager {
    Locks locks;
    BoardId board;
    Generation revision = 0;
    mutable unsigned locationChecks = 0;
    SerialLocation serialLocation(const BoardId& id, const Keys& keys) const override {
        ++locationChecks;
        if (!(id == board)) return SerialLocation::Unknown;
        if (keys == Keys{"dev:188:3"}) return SerialLocation::External;
        return ResourceManager::serialLocation(id, keys);
    }
    mutable std::shared_mutex policyMutex;
    std::optional<Rs485State> approvedIoctl;
    void changeIoctl(std::optional<Rs485State> approval) {
        std::unique_lock guard(policyMutex);
        approvedIoctl = approval;
        ++revision;
    }
    bool ioctlApproved(const BoardId& id, const Endpoint& endpoint, const Rs485State& direction) const override {
        std::shared_lock guard(policyMutex);
        return matchesIoctl(id, endpoint, direction);
    }
    bool matchesIoctl(const BoardId& id, const Endpoint& endpoint, const Rs485State& direction) const {
        return id == board && endpoint.keys == Keys{"dev:188:3"} && approvedIoctl &&
               verifyReadback(*approvedIoctl, direction);
    }
    BackendKind approvedReplacement = BackendKind::Unknown;
    bool gpioReplacementApproved(const BoardId& id, const Endpoint& endpoint) const override {
        return id == board && endpoint.kind == approvedReplacement && positions.at(endpoint.terminal) == endpoint.keys;
    }
    std::set<Action> actions;
    std::map<std::string, Keys> positions{
        {"CAN1", {"controller:can0"}}, {"S1", {"dev:240:16", "controller:uart16"}},
        {"DO1", {"gpio:mock-chip:4"}}, {"DI1", {"input:mock-keys:256"}},
        {"uplink", {"net:mac0"}}, {"maintenance", {"net:mac1"}}, {"monitor", {"service:monitor"}}
    };
    std::map<std::string, Keys> aliases{
        {"/dev/ttyAS0", {"dev:240:0"}}, {"/dev/ttyAS16", positions.at("S1")},
        {"/dev/ttySP1", positions.at("S1")}, {"can0", positions.at("CAN1")},
        {"eth0", {"net:mac0"}}, {"eth1", {"net:mac1"}}, {"usb0", {"net:usb0"}},
        {"/dev/ttyUSB1", {"dev:188:1"}}
    };
    Result<Keys> approved(const BoardId& detected, const Endpoint& endpoint) const override {
        if (!(detected == board) || !positions.count(endpoint.terminal))
            return Error{ErrorCode::WrongBoard, endpoint.terminal, "无该成品和线束的批准位置"};
        return positions.at(endpoint.terminal);
    }
    Result<Keys> resolve(const std::string& name) const override {
        if (!aliases.count(name)) return Error{ErrorCode::MissingCapability, name, "未解析"};
        return aliases.at(name);
    }
    struct Guard final : AccessGuard {
        const Manager& manager;
        std::shared_lock<std::shared_mutex> policy;
        Guard(const Manager& source, std::shared_lock<std::shared_mutex> held)
            : AccessGuard(source.revision), manager(source), policy(std::move(held)) {}
        bool current() const noexcept override { return revision == manager.revision; }
        bool allowsIoctl(const BoardId& id, const Endpoint& endpoint, const Rs485State& direction) const override {
            return current() && policy.owns_lock() && manager.matchesIoctl(id, endpoint, direction);
        }
    };
    std::function<void()> duringGrant;
    Result<std::unique_ptr<AccessGuard>> grant(const Endpoint& endpoint, Action action) const override {
        if (duringGrant) duringGrant();
        std::shared_lock held(policyMutex);
        if (endpoint.device != "device1" || endpoint.generation != 3 || !actions.count(action) ||
            positions.at(endpoint.terminal) != endpoint.keys)
            return Error{ErrorCode::PermissionDenied, endpoint.terminal, "未授权"};
        return std::unique_ptr<AccessGuard>(new Guard(*this, std::move(held)));
    }
    Result<Lock> tryAcquire(const Keys& key, Generation generation) override {
        return locks.tryAcquire(key, generation);
    }
};

struct Held : HeldResource {
    Resource resource;
    std::shared_ptr<unsigned> count;
    Held(Resource actual, std::shared_ptr<unsigned> held) : resource(std::move(actual)), count(held) { ++*count; }
    ~Held() override { --*count; }
    Result<Resource> inspectHandle() const override { return resource; }
};

struct MemoryResources : ResourceBackend {
    std::map<std::string, Resource> resources;
    unsigned attempts = 0, writes = 0;
    std::shared_ptr<unsigned> held = std::make_shared<unsigned>(0);
    std::string failAt, replaceAt;
    std::function<void(Resource&)> afterReserve;
    std::function<void()> duringWrite;

    MemoryResources(const std::shared_ptr<Manager>& manager, const std::shared_ptr<State>& state)
        : ResourceBackend(manager, state) {
        for (const auto& pair : std::map<std::string, BackendKind>{
            {"CAN1", BackendKind::Can}, {"S1", BackendKind::Serial}, {"DO1", BackendKind::Pca9555},
            {"DI1", BackendKind::InputKeys}, {"uplink", BackendKind::Network},
            {"maintenance", BackendKind::Network}, {"monitor", BackendKind::Service}}) {
            auto& item = resources[pair.first];
            item.terminal = pair.first;
            item.kind = pair.second;
            item.physicalKeys = manager->positions.at(pair.first);
            item.verified = true;
        }
        resources.at("DI1").input = {false, 256, "mock-keys", InputOwner::InputDriver};
        auto& output = resources.at("DO1");
        output.expander = Expander::Nca9555;
        output.activeHigh = output.safeValue = false;
    }
    Result<Resource> inspect(const Profile&, const std::string& name) const override {
        return resources.at(name);
    }
    Result<std::unique_ptr<HeldResource>> reserve(const Resource& resource, Generation) override {
        ++attempts;
        if (resource.terminal == failAt) return Error{ErrorCode::Busy, failAt, "占用失败"};
        auto actual = resource;
        if (afterReserve) afterReserve(actual);
        if (resource.terminal == replaceAt) actual.physicalKeys = {"dev:188:1"};
        return std::unique_ptr<HeldResource>(new Held(actual, held));
    }
    Result<void> write(Lease& lease, const WritePermit& permit, const std::string& target, Action action) {
        return perform(lease, permit, target, action, [&] {
            if (duringWrite) duringWrite();
            ++writes;
            return Result<void>{};
        });
    }
};

struct Startup : Fixture {
    std::shared_ptr<Manager> manager = std::make_shared<Manager>();
    std::shared_ptr<MemoryResources> memory = std::make_shared<MemoryResources>(manager, state);
    Registry registry;
    StartupPlan plan;
    Detection board = bound().value();

    Startup() {
        manager->board = binding.board;
        for (const auto& line : record.profile.reservedGpio) {
            const auto key = "gpio:" + line.first + ":" + std::to_string(line.second);
            manager->aliases[key] = {key};
        }
        plan.generation = binding.generation;
        plan.device = binding.device;
        plan.profileDigest = binding.profileDigest;
        for (const auto& entry : memory->resources) {
            registry.emplace(entry.second.kind, memory);
            plan.required.insert(entry.first);
        }
        plan.services.insert("monitor");
        plan.authorized = plan.installed = plan.required;
        plan.optional.insert("cluster");
    }
    Result<Assembly> start() { return assemble(board, plan, registry, manager); }
    Result<Assembly> reload() {
        auto detected = bound();
        if (!detected) return detected.error();
        board = detected.value();
        return start();
    }
};
}
