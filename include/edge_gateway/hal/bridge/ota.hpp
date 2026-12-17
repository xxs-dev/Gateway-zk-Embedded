#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include "edge_gateway/hal/linux/persistence.hpp"
#include "edge_gateway/hal/linux/system.hpp"
#include "edge_gateway/models.hpp"

namespace edge_gateway::hal::bridge {

struct Dispatch : ProtectedMaterial {
    std::string scriptPath, artifactPath, publicKeyPath, services, installationFiles;
    virtual void beforeExecute() const = 0;
};

class OtaHalBridge final {
public:
    using Resample = std::function<ReleaseSample()>;
    using Verify = std::function<void(const Dispatch&)>;

    static void validateEntry(const OtaConfig&, const OtaRequest&);
    static Version confirmed();
    static std::string reserveDownload(const std::string&, const std::string&);
    static std::shared_ptr<const Dispatch> authorize(const OtaConfig&, const OtaRequest&,
                          const std::string& machine, const std::string& artifact, const std::string& token, const Verify&);
    static void commitDispatch(const Resample&, ExclusiveLocks&, const LinuxLedger&);
    static void recover(const ChangeIdentity&, const LinuxLedger&);
    static void confirm(const std::string& job, const std::string& token, const std::string& version,
                        const std::string& machine, const std::string& health = {});
    static void witness(const std::string& job, const std::string& token, const std::string& version,
                        const std::string& machine, const std::string& health);
    static bool hasDispatch(const std::string& job, const std::string& token);
    static bool notStarted(const std::string& job, const std::string& token);
    static void checkServices(const std::string& manifest, const Keys& expected, Generation,
                              const LinuxSystemdProbe&);
};

}
