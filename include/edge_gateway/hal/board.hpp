#pragma once

#include "edge_gateway/hal/profile.hpp"

namespace edge_gateway::hal {

// 摘要与完整性由受信加载器核实，不能从待解析的 JSON 自报。
struct ProfileRecord {
    Profile profile;
    std::string digest;
    bool integrityVerified = false;
};
struct Detection {
    std::string profileId, digest, device;
    BoardId board;
    EvidenceSource source = EvidenceSource::DeviceTree;
    Generation generation = 0;

    // 装配只用识别时冻结的副本，防止调用者原地改动端子后沿用旧摘要。
    Result<const Profile*> boundProfile() const;
    bool strongIdentity() const { return strong_; }
    std::shared_ptr<const LiveState> state() const { return state_; }
    Deadline expires() const { return binding_ && binding_->expires ? *binding_->expires : Deadline::max(); }
private:
    bool strong_ = false;
    std::shared_ptr<const LiveState> state_;
    std::shared_ptr<const Profile> snapshot_;
    std::optional<Binding> binding_;
    friend Result<Detection> detect(const BoardEvidence&, const std::vector<ProfileRecord>&,
                                    const std::optional<Binding>&, std::shared_ptr<const LiveState>);
};
Result<Detection> detect(const BoardEvidence&, const std::vector<ProfileRecord>&,
                         const std::optional<Binding>&, std::shared_ptr<const LiveState>);

using Keys = std::set<std::string>;

struct Resource {
    std::string terminal;
    BackendKind kind = BackendKind::Unknown;
    Keys physicalKeys;
    bool verified = false, reserved = false;
    Expander expander = Expander::Unspecified;
    std::optional<bool> safeValue, activeHigh;
};

struct HeldResource : Backend {
    virtual Result<Resource> inspectHandle() const = 0;
};

struct ResourceManager;
class ResourceBackend : public Backend {
    const std::shared_ptr<ResourceManager> manager_;
    const std::shared_ptr<const LiveState> state_;
protected:
    ResourceBackend(std::shared_ptr<ResourceManager> manager, std::shared_ptr<const LiveState> state)
        : manager_(std::move(manager)), state_(std::move(state)) {}
public:
    bool belongsTo(const ResourceManager& manager, const LiveState& state) const {
        return manager_.get() == &manager && state_.get() == &state;
    }
    virtual Result<Resource> inspect(const Profile&, const std::string& terminal) const = 0;
    // 预占只读，返回的独占句柄负责释放。
    virtual Result<std::unique_ptr<HeldResource>> reserve(const Resource&, Generation) = 0;
};

// 由同一受信资源管理器提供批准位置、现场解析和系统级独占锁。
struct ResourceManager : AccessPolicy, ExclusiveLocks {
    virtual Result<Keys> approved(const BoardId&, const Endpoint&) const = 0;
    virtual Result<Keys> resolve(const std::string& name) const = 0;
};

using Registry = std::map<BackendKind, std::shared_ptr<ResourceBackend>>;
struct StartupPlan {
    Generation generation = 0;
    std::string device, profileDigest;
    std::set<std::string> required, optional, installed, authorized;
    std::set<std::string> services;
};
struct Assembly {
    std::map<std::string, Lease> leases;
    std::vector<std::string> disabled;
};
Result<Assembly> assemble(const Detection&, const StartupPlan&, const Registry&,
                          std::shared_ptr<ResourceManager>);

}
