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
    const Profile* boundProfile() const;
private:
    std::shared_ptr<const Profile> snapshot_;
    std::optional<Binding> binding_;
    friend Result<Detection> detect(const BoardEvidence&, const std::vector<ProfileRecord>&,
                                    const std::optional<Binding>&, Deadline);
};
Result<Detection> detect(const BoardEvidence&, const std::vector<ProfileRecord>&,
                         const std::optional<Binding>&, Deadline now);

enum class BackendKind { Serial, Can, GpioChip, Pca9555, InputKeys, SysfsGpio, Network };
struct Resource {
    std::string terminal;
    BackendKind kind;
    // 后端按只读拓扑给出规范标识，如主次设备号、控制器、芯片线或底层网口。
    std::vector<std::string> physicalKeys;
    bool verified = false, reserved = false;
};
struct ResourceBackend : Backend {
    virtual Result<Resource> inspect(const Profile&, const std::string& terminal) const = 0;
    // 预占期间不得发帧、置位或更改链路。
    virtual Result<Lease> reserve(const Resource&, Generation) = 0;
};
using Registry = std::map<BackendKind, std::shared_ptr<ResourceBackend>>;
struct StartupPlan {
    Generation generation = 0;
    std::string device, profileDigest;
    std::set<std::string> required, optional, installed, authorized;
};
struct Assembly {
    std::vector<Lease> leases;
    std::vector<std::string> disabled;
};
Result<Assembly> assemble(const Detection&, const StartupPlan&, const Registry&);

}
