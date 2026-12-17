#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include "edge_gateway/hal/linux/persistence.hpp"
#include "edge_gateway/hal/linux/system.hpp"
#include "edge_gateway/models.hpp"

namespace edge_gateway::hal::bridge {

// 机器码写入签名描述和逐行审批记录，允许冒号，禁止路径分隔符、换行和字段分隔符。
inline bool validMachineCode(const std::string& value) {
    return !value.empty() && value.size() <= 128 && value != "." && value != ".." &&
           value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._:@+-") ==
               std::string::npos;
}

// 仅供核验已落盘的原值。旧机器码可能含斜线，不能拿它拼路径、签名或发起新任务。
inline bool recordedMachineCode(const std::string& value) {
    if (value.empty()) return false;
    for (unsigned char c : value) if (c < 32 || c == 127) return false;
    return true;
}

struct Dispatch : ProtectedMaterial {
    std::string scriptPath, artifactPath, publicKeyPath, services, installationFiles;
    std::vector<int> pass;
    std::string transaction;
    virtual void beforeExecute() const = 0;
};

class OtaHalBridge final {
public:
    using Resample = std::function<ReleaseSample()>;
    using Verify = std::function<void(const Dispatch&)>;

    static void validateEntry(const OtaConfig&, const OtaRequest&);
    static Version confirmed();
    static std::shared_ptr<void> reserveDownload(std::string&, const std::string&, std::uint64_t, std::uint64_t,
                                                 int* lease = nullptr);
    static void collectDownloads();
    static void checkOwner(const std::string&, const std::string&);
    static std::shared_ptr<const Dispatch> authorize(const OtaConfig&, const OtaRequest&,
                          const std::string& machine, const std::string& artifact, const std::string& token, const Verify&);
    static void commitDispatch(const Resample&, ExclusiveLocks&, const LinuxLedger&);
    static void recover(const ChangeIdentity&, const LinuxLedger&);
    static void confirm(const std::string& job, const std::string& token, const std::string& version,
                        const std::string& machine, const std::string& health = {});
    static void witness(const std::string& job, const std::string& token, const std::string& version,
                        const std::string& machine, const std::string& health,
                        const std::function<void()>& syncVersions, bool settleOnly = false);
    static bool hasDispatch(const std::string& job, const std::string& token);
    static bool restored(const std::string&, const std::string&, const std::string&);
    static bool notStarted(const std::string& job, const std::string& token);
    static void checkServices(const std::string& manifest, const Keys& expected, Generation,
                              const LinuxSystemdProbe&);
};

}
