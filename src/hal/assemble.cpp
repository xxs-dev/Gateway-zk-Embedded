#include "edge_gateway/hal/board.hpp"

namespace edge_gateway::hal {
namespace {

std::map<std::string, BackendKind> capabilities(const Profile& profile) {
    std::map<std::string, BackendKind> result;
    for (const auto& port : profile.serial) result.emplace(port.terminal, BackendKind::Serial);
    for (const auto& port : profile.can) result.emplace(port.terminal, BackendKind::Can);
    for (const auto& line : profile.digital) {
        if (!line.writable && line.terminal.compare(0, 2, "DO") == 0) continue;
        switch (line.backend) {
        case DigitalBackend::GpioChip: result.emplace(line.terminal, BackendKind::GpioChip); break;
        case DigitalBackend::Pca9555: result.emplace(line.terminal, BackendKind::Pca9555); break;
        case DigitalBackend::InputKeys: result.emplace(line.terminal, BackendKind::InputKeys); break;
        case DigitalBackend::SysfsGpio: result.emplace(line.terminal, BackendKind::SysfsGpio); break;
        case DigitalBackend::Unknown: break;
        }
    }
    for (const auto& role : profile.network.roles) {
        if (!role.second.empty())
            result.emplace(role.first == NetworkRole::Uplink ? "uplink" :
                           role.first == NetworkRole::Cluster ? "cluster" : "maintenance", BackendKind::Network);
    }
    return result;
}
}

Result<Assembly> assemble(const Detection& detection, const StartupPlan& plan, const Registry& registry) {
    const auto* snapshot = detection.boundProfile();
    if (!snapshot || plan.device != detection.device || plan.profileDigest != detection.digest)
        return Error{ErrorCode::WrongBoard, detection.profileId, "启动计划与实物绑定不符"};
    const auto& p = *snapshot;
    if (!plan.generation || plan.generation != detection.generation)
        return Error{ErrorCode::StaleManifest, p.profileId, "启动需要同代次的装机绑定"};

    const auto available = capabilities(p);
    auto requested = plan.required;
    requested.insert(plan.optional.begin(), plan.optional.end());
    std::set<std::string> physical;
    std::vector<Resource> resources;
    Assembly result;
    for (const auto& name : requested) {
        const auto entry = available.find(name);
        const auto backend = entry == available.end() ? registry.end() : registry.find(entry->second);
        if (!plan.authorized.count(name) || !plan.installed.count(name) ||
            backend == registry.end() || !backend->second) {
            if (plan.required.count(name))
                return Error{!plan.authorized.count(name) ? ErrorCode::PermissionDenied :
                             ErrorCode::MissingCapability, name, "必需端子缺能力、绑定或授权"};
            result.disabled.push_back(name);
            continue;
        }
        auto inspection = backend->second->inspect(p, name);
        if (!inspection) {
            if (plan.required.count(name) || inspection.error().code != ErrorCode::MissingCapability)
                return inspection.error();
            result.disabled.push_back(name);
            continue;
        }
        const auto& resource = inspection.value();
        if (resource.reserved) return Error{ErrorCode::Reserved, name, "实际资源已保留"};
        if (resource.terminal != name || resource.kind != entry->second || resource.physicalKeys.empty())
            return Error{ErrorCode::WrongBoard, name, "端子解析不一致"};
        if (!resource.verified) {
            if (plan.required.count(name)) return Error{ErrorCode::MissingCapability, name, "现场未验证"};
            result.disabled.push_back(name);
            continue;
        }
        for (const auto& key : resource.physicalKeys)
            if (key.empty() || !physical.insert(key).second)
                return Error{ErrorCode::Busy, name, "物理资源重复或缺少标识"};
        resources.push_back(resource);
    }
    // 全部只读检查结束再申请。中途失败时局部租约随返回自动释放。
    for (const auto& resource : resources) {
        auto lease = registry.at(resource.kind)->reserve(resource, plan.generation);
        if (!lease) return lease.error();
        if (!lease.value().holds(resource.terminal, plan.generation))
            return Error{ErrorCode::StaleManifest, resource.terminal, "后端租约与启动计划不符"};
        result.leases.push_back(std::move(lease.value()));
    }
    return result;
}
}
