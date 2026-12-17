#pragma once

#include "v2_crypto.hpp"
#include "v2_json.hpp"
#include "v2_ota.hpp"
#include "v2_state.hpp"
#include "../hal/bridge/binding.hpp"
#include "edge_gateway/ota_service.hpp"
#include <sys/file.h>

namespace edge_gateway::maintenance_v2::legacy {

inline std::string directory(std::string path) {
    // 只去掉多余的尾斜线，不折叠目录分量，也不解析软链。
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}

inline std::string child(const std::string& folder, const std::string& name) {
    return folder + (folder == "/" ? "" : "/") + name;
}

// 按目录描述符区分确实缺失和读取失败。根目录单独打开，其余目录逐级禁止跟随软链。
class Staging {
public:
    explicit Staging(const std::string& path)
        : folder_(path == "/" ? hal::bridge::File(open("/", hal::linux_detail::directoryFlags))
                              : hal::linux_detail::directoryAt(path, false, 0)) {
        hal::bridge::require(folder_ && hal::linux_detail::trusted(folder_.number, 0), "暂存目录不可信");
    }

    bool absent(const std::string& name) const {
        struct stat info{};
        if (!fstatat(folder_.number, name.c_str(), &info, AT_SYMLINK_NOFOLLOW)) return false;
        hal::bridge::require(errno == ENOENT, "无法核对暂存文件");
        return true;
    }

    std::string read(const std::string& name) const {
        using namespace hal::linux_detail;
        File pinned(openat(folder_.number, name.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
        hal::bridge::require(pinned.regular() && trusted(pinned.number, 0), "暂存文件不可信");
        File file(openat(folder_.number, name.c_str(), fileFlags | O_RDONLY));
        hal::bridge::require(sameFile(file.number, pinned.number) && !flock(file.number, LOCK_SH | LOCK_NB),
                             "暂存文件被替换或正在更新");
        return hal::bridge::contents(file.number, 4096);
    }

private:
    hal::bridge::File folder_;
};

inline std::string artifact(const OtaConfig& ota, const OtaJobRecord& job) {
    return child(directory(ota.downloadDir), job.version + "." + (job.packageType == "scada" ? "kyscada" : ota.packageType));
}

inline bool matchesPackage(const JsonValue& intent, const OtaConfig& ota, const OtaJobRecord& job) {
    return str(intent, "artifactPath") == artifact(ota, job) &&
        (!intent.find("packageType") || str(intent, "packageType") == job.packageType) &&
        (!intent.find("artifactSha256") || str(intent, "artifactSha256") == job.sha256) &&
        (!intent.find("artifactSize") || str(intent, "artifactSize") == std::to_string(job.size));
}

inline bool signedPackage(const OtaConfig& ota, const OtaJobRecord& job) {
    // 旧版允许的机器码可能含斜线。仅还原当时签名覆盖的原文，不能把它传给新任务入口。
    const auto& path = ota.signaturePublicKeyPath;
    const auto slash = path.rfind('/');
    std::string signature;
    if (slash == std::string::npos || !base64Decode(job.signature, &signature)) return false;
    const auto key = hal::bridge::trustedFile(path.substr(0, slash), path.substr(slash + 1));
    const auto descriptor = "edge-ota-v1\njobId=" + job.jobId + "\nmachineCode=" + job.machineCode +
        "\npackageType=" + job.packageType + "\nversion=" + job.version + "\nsha256=" + job.sha256 +
        "\nsize=" + std::to_string(job.size) + "\n";
    return Crypto::instance().verifyLegacyPackage(hal::bridge::contents(key.number, 65536), descriptor, signature);
}

inline std::string admission(const OtaJobRecord& job) {
    return job.packageType + " " + job.version + " sha256=" + job.sha256;
}

inline std::string target(const OtaJobRecord& job, const std::string& token) {
    auto text = job.version + " token=" + token + " sha256=" + job.sha256;
    if (!hal::bridge::validMachineCode(job.machineCode))
        text += " machineSha256=" + hal::linux_detail::sha256Hex(job.machineCode);
    return text;
}

inline std::vector<AuditLog::LegacyPeer> peers(const OtaStore& store, const OtaConfig& ota,
                                               const Staging& staging, const std::string& current) {
    std::vector<AuditLog::LegacyPeer> result;
    for (const auto& id : store.jobIds()) {
        if (id == current || id.compare(0, 100, current, 0, 100)) continue;
        OtaJobRecord job;
        const auto raw = hal::bridge::contents(hal::bridge::trustedFile(store.jobDirectory(id), "job.json").number);
        const auto original = parseJson(raw, 64);
        (void)canonicalJson(original);
        const auto* author = original.find("operator");
        hal::bridge::require(author && author->isString() && store.loadJob(id, &job) && !job.ticketId.empty() &&
            raw == hal::bridge::contents(hal::bridge::trustedFile(store.jobDirectory(id), "job.json").number),
            "同前缀作业身份不完整");
        // 只为可能归属的行取证。无关的同前缀作业可能还没启动助手，不能要求它已有终态。
        result.push_back({id, job.ticketId, job.operatorName, admission(job), [&staging, &ota, job] {
            const auto intent = parseJson(staging.read("ota_job_" + job.jobId + ".json"), 64);
            (void)canonicalJson(intent);
            const auto token = str(intent, "token");
            OtaStatus status;
            if (str(intent, "version") != job.version || !matchesPackage(intent, ota, job) ||
                !OtaService(ota).readFinal(job.jobId, job.machineCode, token, status)) return std::string();
            return target(job, token);
        }});
    }
    return result;
}

}
