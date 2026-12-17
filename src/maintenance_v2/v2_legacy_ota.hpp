#pragma once

#include "v2_crypto.hpp"
#include "v2_json.hpp"
#include "v2_ota.hpp"
#include "v2_state.hpp"
#include "../hal/bridge/binding.hpp"
#include "edge_gateway/hal/bridge/ota.hpp"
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

    hal::bridge::File openLegacyKey(const std::string& name) const {
        // 旧公钥名可以含加号。只接收一个文件名，不能借此切换目录或截断路径。
        hal::bridge::require(!name.empty() && name != "." && name != ".." && name.size() <= 255,
                             "旧公钥文件名无效");
        for (unsigned char c : name)
            hal::bridge::require(c >= 32 && c != 127 && c != '/' && c != '\\', "旧公钥文件名无效");
        return openTrusted(name);
    }

    std::string read(const std::string& name) const {
        hal::bridge::require(hal::linux_detail::component(name), "受信文件名无效");
        return hal::bridge::contents(openTrusted(name).number, 4096);
    }

    // 已持有审计锁，不能阻塞等待正在写审计的助手。
    hal::bridge::File lock(const std::string& name) const {
        using namespace hal::linux_detail;
        File file(openat(folder_.number, name.c_str(), fileFlags | O_RDWR | O_CREAT, 0600));
        hal::bridge::require(file.regular() && trusted(file.number, 0) && !flock(file.number, LOCK_EX | LOCK_NB) &&
            sameFile(file.number, File(openat(folder_.number, name.c_str(), O_PATH | O_NOFOLLOW)).number),
            "同前缀作业锁不可信或正在使用");
        return file;
    }

private:
    hal::bridge::File openTrusted(const std::string& name) const {
        using namespace hal::linux_detail;
        File pinned(openat(folder_.number, name.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
        hal::bridge::require(pinned.regular() && trusted(pinned.number, 0), "暂存文件不可信");
        File file(openat(folder_.number, name.c_str(), fileFlags | O_RDONLY));
        hal::bridge::require(sameFile(file.number, pinned.number) && !flock(file.number, LOCK_SH | LOCK_NB),
                             "暂存文件被替换或正在更新");
        return file;
    }

    hal::bridge::File folder_;
};

inline bool matchesArtifact(const std::string& path, const OtaConfig& ota, const OtaJobRecord& job) {
    // 旧版拼接时会保留目录末尾已有的所有斜线。只比较目录和末级文件名，不改写证据原文。
    const auto slash = path.rfind('/');
    const auto name = job.version + "." + (job.packageType == "scada" ? "kyscada" : ota.packageType);
    return slash != std::string::npos && path.substr(slash + 1) == name &&
        directory(path.substr(0, slash + 1)) == directory(ota.downloadDir);
}

inline bool matchesPending(const std::string& bytes, const OtaConfig& ota, const OtaJobRecord& job) {
    const auto prefix = "jobId=" + job.jobId + "\nversion=" + job.version + "\nartifact=";
    if (bytes.compare(0, prefix.size(), prefix)) return false;
    const auto end = bytes.find('\n', prefix.size());
    return end != std::string::npos && matchesArtifact(bytes.substr(prefix.size(), end - prefix.size()), ota, job);
}

inline bool matchesPackage(const JsonValue& intent, const OtaConfig& ota, const OtaJobRecord& job) {
    return matchesArtifact(str(intent, "artifactPath"), ota, job) &&
        (!intent.find("packageType") || str(intent, "packageType") == job.packageType) &&
        (!intent.find("artifactSha256") || str(intent, "artifactSha256") == job.sha256) &&
        (!intent.find("artifactSize") || str(intent, "artifactSize") == std::to_string(job.size));
}

inline bool signedPackage(const OtaConfig& ota, const OtaJobRecord& job) {
    // 旧版允许的机器码可能含斜线。仅还原当时签名覆盖的原文，不能把它传给新任务入口。
    const auto& path = ota.signaturePublicKeyPath;
    const auto slash = path.rfind('/');
    std::string signature;
    if (!hal::linux_detail::safePath(path) || !base64Decode(job.signature, &signature)) return false;
    const Staging parent(path.substr(0, slash ? slash : 1));
    const auto key = parent.openLegacyKey(path.substr(slash + 1));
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
                                               const Staging& staging, const std::string& current,
                                               std::vector<hal::bridge::File>& locks) {
    std::vector<AuditLog::LegacyPeer> result;
    for (const auto& id : store.jobIds()) {
        if (id == current || id.compare(0, 100, current, 0, 100)) continue;
        OtaJobRecord job;
        const auto raw = hal::bridge::contents(hal::bridge::trustedFile(store.jobDirectory(id), "job.json").number);
        const auto original = parseJson(raw, 64);
        (void)canonicalJson(original);
        const auto* author = original.find("operator");
        const auto* version = original.find("version");
        hal::bridge::require(author && author->isString() && version && version->isString() &&
            store.loadJob(id, &job) && !job.ticketId.empty() &&
            raw == hal::bridge::contents(hal::bridge::trustedFile(store.jobDirectory(id), "job.json").number),
            "同前缀作业身份不完整");
        // 只有受理行匹配才取锁。失败作业只能解释自己的受理行，不能替任何作业证明执行结果。
        auto failedBeforeIntent = [&store, &staging, &ota, &locks, job, raw] {
            if (job.finalStage != "failed") return false;
            const Staging folder(store.jobDirectory(job.jobId));
            locks.push_back(folder.lock("lock"));
            locks.push_back(folder.lock("finish.lock"));
            if (!staging.absent("ota_job_" + job.jobId + ".json")) return false;
            // 只有写意图前失败的旧作业能用显式空版本，验签仍须包含空的 version= 行。
            hal::bridge::require((job.halMode.empty() || job.halMode == "0") && job.acceptedAt > 0 &&
                hal::bridge::recordedMachineCode(job.machineCode) && (job.version.empty() || safeOtaId(job.version)) && job.size &&
                (job.packageType == "scada" || job.packageType == "full" || job.packageType == "config") &&
                job.sha256.size() == 64 && job.sha256.find_first_not_of("0123456789abcdef") == std::string::npos &&
                raw == hal::bridge::contents(hal::bridge::trustedFile(store.jobDirectory(job.jobId), "job.json").number) &&
                staging.absent("ota_final_" + job.jobId + ".txt") &&
                staging.absent("ota_reconcile_" + job.jobId + ".json") &&
                staging.absent("ota_handoff_" + job.jobId + ".json") &&
                staging.absent("health_" + job.jobId + ".txt") && signedPackage(ota, job),
                "无法核实同前缀作业在写意图前失败");
            return true;
        };
        auto confirmedTarget = [&staging, &ota, job] {
            if (!safeOtaId(job.version)) return std::string();
            const auto intent = parseJson(staging.read("ota_job_" + job.jobId + ".json"), 64);
            (void)canonicalJson(intent);
            const auto token = str(intent, "token");
            OtaStatus status;
            if (str(intent, "version") != job.version || !matchesPackage(intent, ota, job) ||
                !OtaService(ota).readFinal(job.jobId, job.machineCode, token, status)) return std::string();
            if (!staging.absent(job.jobId)) {
                const auto folder = child(ota.stagingDir, job.jobId);
                if (!Staging(folder).absent("applied_state_pending.txt") &&
                    !matchesPending(hal::bridge::contents(hal::bridge::trustedFile(
                        folder, "applied_state_pending.txt").number), ota, job)) return std::string();
            }
            return target(job, token);
        };
        result.push_back({id, job.ticketId, job.operatorName, admission(job), failedBeforeIntent, confirmedTarget});
    }
    return result;
}

}
