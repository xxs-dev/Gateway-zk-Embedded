#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include "edge_gateway/hal/linux/persistence.hpp"
#include "edge_gateway/hal/linux/system.hpp"
#include "edge_gateway/models.hpp"

namespace edge_gateway::hal::bridge {

class OtaHalBridge final {
public:
    using Resample = std::function<ReleaseSample()>;
    using Verify = std::function<std::string()>;

    static void validateEntry(const OtaConfig&, const OtaRequest&);
    static std::shared_ptr<const ProtectedMaterial> authorize(const OtaConfig&, const OtaRequest&,
                          const std::string& machine, const std::string& artifact, const Verify&);
    static void commitDispatch(const Resample&, ExclusiveLocks&, const LinuxLedger&);
    static void recover(const ChangeIdentity&, const LinuxLedger&);
    static void confirm(const std::string& job, const std::string& token, const std::string& version);
    static void checkServices(const std::string& manifest, const Keys& expected, Generation,
                              const LinuxSystemdProbe&);
};

}
