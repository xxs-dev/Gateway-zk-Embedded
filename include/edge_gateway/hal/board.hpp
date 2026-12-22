#pragma once

#include "edge_gateway/hal/profile.hpp"

namespace edge_gateway::hal {

// 摘要与完整性由受信加载器核实，不能从待解析的 JSON 自报。
struct ProfileRecord {
    Profile profile;
    std::string digest;
    bool integrityVerified = false;
};
// 首次启动发现位置冲突要修正配置，复核已有票据时位置变化则使票据失效。
enum class DetectionPurpose { Recheck, Startup };
struct Detection {
    std::string profileId, digest, device;
    BoardId board;
    EvidenceSource source = EvidenceSource::DeviceTree;
    Generation generation = 0;

    // 装配只用识别时冻结的副本，防止调用者原地改动端子后沿用旧摘要。
    Result<const Profile*> boundProfile(Deadline cutoff = Deadline::max()) const;
    bool strongIdentity() const { return strong_; }
    std::string controlledNode() const { return binding_ ? binding_->controlledNode() : std::string{}; }
    bool sameMapping(const Detection& other) const {
        return controlledNode() == other.controlledNode() && mapping_ == other.mapping_;
    }
    std::shared_ptr<const LiveState> state() const { return state_; }
    Deadline expires() const { return binding_ && binding_->expires ? *binding_->expires : Deadline::max(); }
private:
    bool strong_ = false;
    std::map<std::string, Keys> mapping_;
    std::shared_ptr<const LiveState> state_;
    std::shared_ptr<const Profile> snapshot_;
    std::optional<Binding> binding_;
    friend Result<Detection> detect(const BoardEvidence&, const std::vector<ProfileRecord>&,
                                    const std::optional<Binding>&, std::shared_ptr<const LiveState>, DetectionPurpose);
};
Result<Detection> detect(const BoardEvidence&, const std::vector<ProfileRecord>&,
                         const std::optional<Binding>&, std::shared_ptr<const LiveState>,
                         DetectionPurpose = DetectionPurpose::Recheck);

// 只读预检须确认原驱动已释放，预占后再查当前句柄是否确实持有该线。
enum class InputOwner { Unknown, InputDriver, Released, ThisHandle };
struct InputEvidence {
    std::optional<bool> kernelInverted;
    std::optional<unsigned> code;
    std::string driver;
    InputOwner owner = InputOwner::Unknown;
};

struct Resource {
    std::string terminal;
    BackendKind kind = BackendKind::Unknown;
    Keys physicalKeys;
    bool verified = false, reserved = false;
    Expander expander = Expander::Unspecified;
    std::optional<bool> safeValue, activeHigh;
    InputEvidence input{};
    // 后端保存本次预检冻结的设备参数，避免并发装配互相覆盖。
    std::shared_ptr<const Backend> details{};
};

struct HeldResource : Backend {
    // 最后一个在途操作退出后，在归还物理锁前恢复必要的安全值。
    virtual void beforeRelease(const LockHandle&, const Endpoint&) noexcept {}
    virtual Result<Resource> inspectHandle() const = 0;
};

struct ResourceManager;
class ResourceBackend : public Backend {
    friend class Assembler;
    virtual bool attached(const std::string&, std::weak_ptr<Ownership>) { return true; }
    const std::shared_ptr<ResourceManager> manager_;
    const std::shared_ptr<const LiveState> state_;
protected:
    using Operation = std::function<Result<void>(HeldResource&)>;
    Result<void> access(const Lease&, const Operation&) const;
    Result<void> access(const std::weak_ptr<Ownership>&, const Operation&) const;
    Result<void> change(const Lease&, const WritePermit&, Action, const Operation&) const;
    Result<void> accessOwned(std::shared_ptr<Ownership>, const Operation&) const;
    // 只在等待可读时让出占用保护。恢复后仍须检查设备是否重开。
    Deadline limitWait(Deadline) const;
    Result<void> waitReadable(const HeldResource&, Deadline&, std::weak_ptr<WaitCancellation>,
                              const std::function<Result<void>(Deadline)>&) const;
    // 在已有保护内复核读会话或写许可，不重复加锁。
    bool current(const HeldResource&) const;
    const ResourceManager& manager() const { return *manager_; }
    ResourceBackend(std::shared_ptr<ResourceManager> manager, std::shared_ptr<const LiveState> state)
        : manager_(std::move(manager)), state_(std::move(state)) {}
    Result<void> perform(const Lease& lease, const WritePermit& permit, const std::string& terminal,
                         Action action, const std::function<Result<void>()>& write) const {
        return lease.perform(permit, *this, terminal, action, write);
    }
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
    // 创龙 V1.1 必须按已解析的控制器键识别板载串口，外接端口也需明确分类。
    enum class SerialLocation { Unknown, Onboard485, External };
    virtual SerialLocation serialLocation(const BoardId&, const Keys&) const;
    virtual Result<Keys> approved(const BoardId&, const Endpoint&) const = 0;
    // 创龙板载按键改走 GPIO 需要单独批准，位置相同也不能自动切换。
    virtual bool gpioReplacementApproved(const BoardId&, const Endpoint&) const { return false; }
    // 驱动换向另核物理端口和参数。专项批准的更新必须遵守 grant 返回的读锁。
    virtual bool ioctlApproved(const BoardId&, const Endpoint&, const Rs485State&) const { return false; }
    virtual Result<Keys> resolve(const std::string& name) const = 0;
    // 装配期间跨多次解析保留同一份网口证据。没有现场网口的后端无需监测。
    using NetworkCheck = std::function<Result<void>()>;
    virtual Result<NetworkCheck> watchNetwork() const {
        return NetworkCheck([] { return Result<void>{}; });
    }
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
