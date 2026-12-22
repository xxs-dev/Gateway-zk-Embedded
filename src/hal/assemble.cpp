#include "ownership.hpp"

namespace edge_gateway::hal {

ResourceManager::SerialLocation ResourceManager::serialLocation(const BoardId& board, const Keys& keys) const {
    if (board.vendor == "Tronlong" && board.carrierRevision == "V1.1") {
        for (auto uart : {16, 7, 3, 8, 2, 11})
            if (keys.count("controller:uart" + std::to_string(uart))) return SerialLocation::Onboard485;
    }
    return SerialLocation::Unknown;
}

namespace {

struct Mapping {
    BackendKind kind = BackendKind::Unknown;
    Keys names, fixed;
    std::set<Action> actions;
    const DigitalLine* digital = nullptr;
    const SerialPort* serial = nullptr;
};

std::string gpio(const std::string& chip, unsigned offset) {
    return "gpio:" + chip + ":" + std::to_string(offset);
}

std::map<std::string, Mapping> mappings(const Profile& profile, const StartupPlan& plan) {
    std::map<std::string, Mapping> result;
    for (const auto& port : profile.serial) {
        auto& mapping = result[port.terminal];
        mapping.kind = BackendKind::Serial;
        mapping.serial = &port;
        mapping.actions.insert(Action::Configure);
        mapping.names.insert(port.candidate);
        mapping.names.insert(port.aliases.begin(), port.aliases.end());
        mapping.actions.insert(Action::Transmit);
    }
    for (const auto& bus : profile.can) {
        auto& mapping = result[bus.terminal];
        mapping.kind = BackendKind::Can;
        mapping.names.insert(bus.candidate);
        mapping.actions.insert(Action::Transmit);
        if (bus.settings.manageInterface) mapping.actions.insert(Action::Configure);
    }
    for (const auto& line : profile.digital) {
        auto& mapping = result[line.terminal];
        mapping.digital = &line;
        switch (line.backend) {
        case DigitalBackend::GpioChip: mapping.kind = BackendKind::GpioChip; break;
        case DigitalBackend::Pca9555: mapping.kind = BackendKind::Pca9555; break;
        case DigitalBackend::InputKeys: mapping.kind = BackendKind::InputKeys; break;
        case DigitalBackend::SysfsGpio: mapping.kind = BackendKind::SysfsGpio; break;
        default: break;
        }
        if (line.offset) mapping.fixed.insert(gpio(line.chipLabel, *line.offset));
        if (line.code) mapping.fixed.insert("input:" + line.deviceName + ":" + std::to_string(*line.code));
        if (!line.pin.empty()) mapping.fixed.insert("gpio:PA:" + line.pin.substr(2));
        if (line.writable) mapping.actions.insert(Action::Output);
    }
    for (const auto& role : profile.network.roles) {
        if (role.second.empty()) continue;
        const auto name = role.first == NetworkRole::Uplink ? "uplink" :
                          role.first == NetworkRole::Cluster ? "cluster" : "maintenance";
        auto& mapping = result[name];
        mapping.kind = BackendKind::Network;
        mapping.names.insert(role.second);
        mapping.fixed.insert("net:" + profile.network.physical.at(role.second));
        mapping.actions.insert(Action::Configure);
    }
    if (!profile.rtc.empty())
        result.emplace("clock", Mapping{BackendKind::Clock, {profile.rtc}, {}, {Action::RestoreClock}});
    if (!profile.backlight.empty())
        result.emplace("backlight", Mapping{BackendKind::Display, {profile.backlight}, {}, {Action::Backlight}});
    if (profile.watchdogOwner == "gateway") {
        for (const auto& name : profile.watchdogCandidates)
            result.emplace("watchdog." + name, Mapping{BackendKind::Watchdog, {name}, {}, {Action::FeedWatchdog}});
    }
    for (const auto& service : plan.services) {
        if (service.empty() || result.count(service)) continue;
        auto& mapping = result[service];
        mapping.kind = BackendKind::Service;
        mapping.fixed.insert("service:" + service);
        mapping.actions = {Action::Start, Action::Stop, Action::Restart};
    }
    return result;
}

Result<Keys> exclusions(const Profile& profile, const ResourceManager& manager) {
    auto names = profile.reservedSerial;
    names.insert("/dev/ttyAS0");
    if (!profile.network.atPort.empty()) names.insert(profile.network.atPort);
    if (!profile.network.modem.empty()) names.insert(profile.network.modem);
    for (const auto& position : profile.reservedGpio)
        names.insert(gpio(position.first, position.second));
    Keys result;
    for (const auto& name : names) {
        auto keys = manager.resolve(name);
        if (!keys) return keys.error();
        if (keys.value().empty() || keys.value().count(""))
            return Error{ErrorCode::MissingCapability, name, "保留资源无法解析"};
        result.insert(keys.value().begin(), keys.value().end());
    }
    return result;
}

Result<void> verify(const Mapping& mapping, const Endpoint& expected, const Resource& actual,
                    const Keys& excluded, const ResourceManager& manager, const BoardId& board, bool held) {
    const auto& name = expected.terminal;
    if (actual.reserved) return Error{ErrorCode::Reserved, name, "实际资源已保留"};
    if (!actual.verified) return Error{ErrorCode::MissingCapability, name, "现场未验证"};
    for (const auto& key : actual.physicalKeys)
        if (excluded.count(key)) return Error{ErrorCode::Reserved, name, "别名指向保留资源"};
    if (actual.terminal != name || actual.kind != expected.kind || expected.keys.empty() ||
        expected.keys.count("") || actual.physicalKeys != expected.keys ||
        (!mapping.fixed.empty() && mapping.fixed != expected.keys))
        return Error{ErrorCode::WrongBoard, name, "实际资源、板卡位置与批准物理键不一致"};
    for (const auto& alias : mapping.names) {
        const auto resolved = manager.resolve(alias);
        if (!resolved) return resolved.error();
        if (resolved.value() != expected.keys)
            return Error{ErrorCode::WrongBoard, alias, "统一解析后与批准物理位置不符"};
    }
    if (mapping.serial && board.vendor == "Tronlong" && board.carrierRevision == "V1.1") {
        const auto location = manager.serialLocation(board, actual.physicalKeys);
        if (location != ResourceManager::SerialLocation::External &&
            (location != ResourceManager::SerialLocation::Onboard485 ||
             mapping.serial->rs485.direction != Rs485Mode::HardwareAuto))
            return Error{ErrorCode::PermissionDenied, name, "串口物理位置未知或板载端口未用硬件自换向"};
    }
    if (mapping.serial && mapping.serial->rs485.direction == Rs485Mode::Ioctl &&
        !manager.ioctlApproved(board, expected, mapping.serial->rs485))
        return Error{ErrorCode::PermissionDenied, name, "该物理串口未批准驱动换向"};
    const auto* line = mapping.digital;
    if (line && (line->expander != actual.expander || line->safeValue != actual.safeValue ||
                 line->activeHigh != actual.activeHigh))
        return Error{ErrorCode::ReadbackFailed, name, "芯片、极性或安全态不符"};
    if (line && line->terminal.compare(0, 2, "DI") == 0) {
        const auto& input = actual.input;
        if (input.code != line->code || input.kernelInverted != line->kernelInverted ||
            input.driver != line->deviceName)
            return Error{ErrorCode::ReadbackFailed, name, "输入驱动、键码或内核反相与冻结配置不符"};
        if (line->backend == DigitalBackend::InputKeys) {
            if (input.owner != InputOwner::InputDriver)
                return Error{ErrorCode::Busy, name, "按键驱动未持有该输入线"};
        } else {
            if (board.vendor == "Tronlong" && board.carrierRevision == "V1.1" &&
                !manager.gpioReplacementApproved(board, expected))
                return Error{ErrorCode::PermissionDenied, name, "板载按键改用 GPIO 未获批准"};
            if (input.owner != (held ? InputOwner::ThisHandle : InputOwner::Released))
                return Error{ErrorCode::Busy, name, "输入线仍被占用或句柄归属不明"};
        }
    }
    return {};
}
}

class Assembler final {
public:
    static Result<void> publish(const Assembly& assembly, const ResourceManager::NetworkCheck& checkNetwork) {
        // 这次检查覆盖所有已持锁端子，必须在第一个后端登记之前完成。
        if (checkNetwork) {
            if (auto check = checkNetwork(); !check) return check.error();
        }
        for (const auto& item : assembly.leases) {
            const auto& owner = item.second.owner_;
            if (!owner->backend->attached(item.first, owner))
                return Error{ErrorCode::Ambiguous, item.first, "该后端已登记同名端子"};
        }
        // 所有同名冲突均排除后才允许按端子查询。
        for (const auto& item : assembly.leases) item.second.owner_->published.store(true);
        return {};
    }
    static Result<Lease> acquire(std::shared_ptr<Ownership> owner, const Resource& resource,
                                 const Mapping& mapping, const Profile& profile) {
        const auto& endpoint = owner->endpoint;
        if (auto live = owner->detection.boundProfile(); !live) return live.error();
        // 先建作用域，保证正常返回、核验失败和异常退栈时都先销毁整组保护。
        LockTableScope scope;
        if (!scope.entered()) return Error{ErrorCode::Busy, endpoint.terminal, "锁表正在使用"};
        auto lock = owner->manager->tryAcquire(endpoint.keys, endpoint.generation);
        if (!lock) return lock.error();
        owner->lock = std::move(lock.value());
        if (!owner->lock || !owner->lock->protect(endpoint.keys, endpoint.generation))
            return Error{ErrorCode::Busy, endpoint.terminal, "未获得完整物理资源锁"};
        if (auto live = owner->detection.boundProfile(); !live) return live.error();
        auto handle = owner->backend->reserve(resource, endpoint.generation);
        if (!handle) return handle.error();
        owner->handle = std::move(handle.value());
        if (!owner->handle) return Error{ErrorCode::MissingCapability, endpoint.terminal, "缺少独占句柄"};
        auto actual = owner->handle->inspectHandle();
        if (!actual) return actual.error();
        auto blocked = exclusions(profile, *owner->manager);
        if (!blocked) return blocked.error();
        auto checked = verify(mapping, endpoint, actual.value(), blocked.value(), *owner->manager, profile.board, true);
        if (!checked) return checked.error();
        auto protectedKeys = owner->protect();
        if (!protectedKeys) return Error{ErrorCode::StaleManifest, endpoint.terminal, "占用期间锁或代次变化"};
        return Lease(std::move(owner));
    }
};

Result<Assembly> assemble(const Detection& detection, const StartupPlan& plan, const Registry& registry,
                          std::shared_ptr<ResourceManager> manager) {
    if (LockTableScope::busy()) return Error{ErrorCode::Busy, detection.profileId, "锁表正在使用"};
    auto snapshot = detection.boundProfile();
    if (!snapshot) return snapshot.error();
    if (!manager || plan.device != detection.device || plan.profileDigest != detection.digest)
        return Error{ErrorCode::WrongBoard, detection.profileId, "启动计划与实物绑定不符"};
    const auto& profile = *snapshot.value();
    if (!plan.generation || plan.generation != detection.generation)
        return Error{ErrorCode::StaleManifest, profile.profileId, "启动需要同代次的装机绑定"};
    const auto available = mappings(profile, plan);
    auto requested = plan.required;
    requested.insert(plan.optional.begin(), plan.optional.end());
    // 蜂窝保留口和 CAN 可能在不同时间解析。锁前和交付前都要与同一份现场记录核对。
    bool needsNetwork = !profile.network.modem.empty();
    for (const auto& name : requested) {
        auto entry = available.find(name);
        if (entry != available.end() && (entry->second.kind == BackendKind::Can ||
            entry->second.kind == BackendKind::Network)) needsNetwork = true;
    }
    ResourceManager::NetworkCheck checkNetwork;
    if (needsNetwork) {
        auto watch = manager->watchNetwork();
        if (!watch) return watch.error();
        checkNetwork = std::move(watch.value());
    }
    auto failure = [&](const Error& error) -> Error {
        // 扫描本身的错误保留原始错误号。只有稳定缺失或位置不符才能判为配置故障。
        if (checkNetwork && (error.code == ErrorCode::MissingCapability || error.code == ErrorCode::WrongBoard)) {
            if (auto check = checkNetwork(); !check) return check.error();
        }
        return error;
    };
    auto blocked = exclusions(profile, *manager);
    if (!blocked) return failure(blocked.error());
    Keys physical;
    std::vector<std::pair<std::shared_ptr<Ownership>, Resource>> pending;
    Assembly result;
    for (const auto& name : requested) {
        const auto entry = available.find(name);
        const auto backend = entry == available.end() ? registry.end() : registry.find(entry->second.kind);
        const bool required = plan.required.count(name);
        if (!plan.authorized.count(name) || !plan.installed.count(name) ||
            backend == registry.end() || !backend->second) {
            if (required)
                return Error{!plan.authorized.count(name) ? ErrorCode::PermissionDenied :
                             ErrorCode::MissingCapability, name, "必需端子缺能力、绑定或授权"};
            result.disabled.push_back(name);
            continue;
        }
        if (!backend->second->belongsTo(*manager, *detection.state()))
            return Error{ErrorCode::Untrusted, name, "后端与当前授权域不一致"};
        const auto& mapping = entry->second;
        std::shared_ptr<Ownership> owner(new Ownership, Ownership::release);
        owner->detection = detection;
        owner->backend = backend->second;
        owner->manager = manager;
        owner->allowed = mapping.actions;
        if (mapping.serial) owner->serialDirection = mapping.serial->rs485;
        owner->endpoint = {plan.device, name, mapping.kind, {}, plan.generation};
        auto expected = manager->approved(profile.board, owner->endpoint);
        if (!expected) return expected.error();
        owner->endpoint.keys = expected.value();
        auto inspected = owner->backend->inspect(profile, name);
        auto checked = inspected ? verify(mapping, owner->endpoint, inspected.value(), blocked.value(),
                                          *manager, profile.board, false)
                                 : Result<void>(inspected.error());
        if (!checked) {
            if (required || checked.error().code != ErrorCode::MissingCapability) return failure(checked.error());
            result.disabled.push_back(name);
            continue;
        }
        for (const auto& key : expected.value())
            if (!physical.insert(key).second) return Error{ErrorCode::Busy, name, "物理资源重复"};
        pending.emplace_back(std::move(owner), inspected.value());
    }
    // 所有端子通过只读核验才申请。失败时归还当前和此前取得的所有句柄。
    for (auto& item : pending) {
        if (checkNetwork) {
            if (auto check = checkNetwork(); !check) return check.error();
        }
        const auto& name = item.second.terminal;
        auto lease = Assembler::acquire(std::move(item.first), item.second, available.at(name), profile);
        if (!lease) return failure(lease.error());
        result.leases.emplace(name, std::move(lease.value()));
    }
    if (auto live = detection.boundProfile(); !live) return live.error();
    if (auto published = Assembler::publish(result, checkNetwork); !published) return published.error();
    return result;
}
}
