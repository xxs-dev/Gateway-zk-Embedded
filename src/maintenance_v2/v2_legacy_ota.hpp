#pragma once

#include "v2_crypto.hpp"
#include "v2_json.hpp"
#include "v2_ota.hpp"
#include "v2_state.hpp"
#include "../hal/bridge/binding.hpp"
#include "edge_gateway/hal/bridge/ota.hpp"
#include "edge_gateway/ota_service.hpp"
#include <dirent.h>
#include <memory>
#include <set>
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

    bool noPendingFiles(const std::string& id) const {
        const Staging work(openWork(id));
        return !work.folder_ || (work.absent("health_pending.txt") && work.absent("applied_state_pending.txt"));
    }

    bool matchesAsyncFiles(const OtaConfig& ota, const OtaJobRecord& job, const std::string& token) const;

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
    explicit Staging(hal::bridge::File folder) : folder_(std::move(folder)) {}

    // 只从已固定的暂存目录打开子目录。已经看到目录，随后打不开也不能按缺失处理。
    hal::bridge::File openWork(const std::string& id) const {
        using namespace hal::linux_detail;
        if (absent(id)) return File();
        File work(openat(folder_.number, id.c_str(), directoryFlags));
        hal::bridge::require(work && trusted(work.number, 0), "旧作业工作目录不可信");
        return work;
    }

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

inline bool Staging::matchesAsyncFiles(const OtaConfig& ota, const OtaJobRecord& job, const std::string& token) const {
    // 异步脚本可留下任一文件。查状态和读取都用同一目录，逐件核对，不能用一件代替另一件。
    const Staging work(openWork(job.jobId));
    if (!work.folder_) return true;
    if (!work.absent("health_pending.txt") && work.read("health_pending.txt") !=
        "jobId=" + job.jobId + "\nversion=" + job.version + "\ntoken=" + token + "\n") return false;
    return work.absent("applied_state_pending.txt") ||
        matchesPending(hal::bridge::contents(work.openTrusted("applied_state_pending.txt").number), ota, job);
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

// 旧短号必须核全候选。保留目录描述符到所有作业读完，目录被替换或成员变化都放弃这次核账。
class JobSnapshot {
public:
    JobSnapshot(const std::string& path, const std::string& current)
        : folder_(hal::linux_detail::directoryAt(path, false, 0)) {
        using hal::bridge::require;
        require(folder_ && !fstat(folder_.number, &before_), "无法固定旧作业目录");
        hal::bridge::File copy(fcntl(folder_.number, F_DUPFD_CLOEXEC, 0));
        require(bool(copy), "无法复制旧作业目录描述符");
        auto close = [](DIR* stream) { closedir(stream); };
        std::unique_ptr<DIR, decltype(close)> stream(fdopendir(copy.number), close);
        require(bool(stream), "无法打开旧作业目录");
        copy.number = -1;  // 成功后由目录流负责关闭。
        for (;;) {
            errno = 0;
            const auto* entry = readdir(stream.get());
            if (!entry) {
                require(errno == 0, "旧作业目录没有读完");
                break;
            }
            const std::string id(entry->d_name);
            if (id.compare(0, 100, current, 0, 100) || !safeOtaId(id)) continue;
            struct stat info{};
            require(!fstatat(folder_.number, id.c_str(), &info, AT_SYMLINK_NOFOLLOW) &&
                    S_ISDIR(info.st_mode) && info.st_uid == 0 && !(info.st_mode & (S_IWGRP | S_IWOTH)) &&
                    ids.insert(id).second, "同前缀作业目录异常");
        }
        require(!closedir(stream.release()) && ids.erase(current) == 1, "旧作业目录不完整");
    }

    void verify(const std::string& path) const {
        const auto folder = hal::linux_detail::directoryAt(path, false, 0);
        struct stat after{};
        hal::bridge::require(folder && !fstat(folder.number, &after) &&
            before_.st_dev == after.st_dev && before_.st_ino == after.st_ino &&
            before_.st_ctim.tv_sec == after.st_ctim.tv_sec && before_.st_ctim.tv_nsec == after.st_ctim.tv_nsec,
            "核账期间旧作业目录已变动");
    }

    std::set<std::string> ids;

private:
    hal::bridge::File folder_;
    struct stat before_{};
};

inline std::vector<AuditLog::LegacyPeer> peers(const OtaStore& store, const OtaConfig& ota,
                                               const Staging& staging, const std::string& current,
                                               std::vector<hal::bridge::File>& locks) {
    std::vector<AuditLog::LegacyPeer> result;
    const JobSnapshot snapshot(store.jobsDir(), current);
    for (const auto& id : snapshot.ids) {
        OtaJobRecord job;
        const auto raw = hal::bridge::contents(hal::bridge::trustedFile(store.jobDirectory(id), "job.json").number);
        const auto original = parseJson(raw, 64);
        (void)canonicalJson(original);
        // 先核对分拣用的字段。缺包型或摘要不能当成包不匹配，否则共票时会把受理行让给另一笔。
        const auto matchesString = [&](const char* name, const std::string& value) {
            const auto* field = original.find(name);
            return field && field->isString() && field->asString() == value;
        };
        const auto* stage = original.find("finalStage");
        std::int64_t size = 0;
        // 旧版可明确写出空操作员和空版本，也可省略尚未产生的终态。
        hal::bridge::require(store.loadJob(id, &job) && matchesString("jobId", id) &&
            matchesString("ticketId", job.ticketId) && !job.ticketId.empty() &&
            matchesString("operator", job.operatorName) && matchesString("version", job.version) &&
            (job.version.empty() || safeOtaId(job.version)) &&
            matchesString("machineCode", job.machineCode) && hal::bridge::recordedMachineCode(job.machineCode) &&
            (stage ? matchesString("finalStage", job.finalStage) : job.finalStage.empty()) &&
            matchesString("packageType", job.packageType) &&
            (job.packageType == "scada" || job.packageType == "full" || job.packageType == "config") &&
            matchesString("sha256", job.sha256) && job.sha256.size() == 64 &&
            job.sha256.find_first_not_of("0123456789abcdef") == std::string::npos &&
            // 旧意图可能没记包大小。不能让作业缺值或类型错误时读出的零参与核对。
            integer(original, "size", &size) && size > 0 && static_cast<std::uint64_t>(size) == job.size &&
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
                raw == hal::bridge::contents(hal::bridge::trustedFile(store.jobDirectory(job.jobId), "job.json").number) &&
                staging.absent("ota_final_" + job.jobId + ".txt") &&
                staging.absent("ota_reconcile_" + job.jobId + ".json") &&
                staging.absent("ota_handoff_" + job.jobId + ".json") &&
                staging.absent("health_" + job.jobId + ".txt") && staging.noPendingFiles(job.jobId) &&
                signedPackage(ota, job),
                "无法核实同前缀作业在写意图前失败");
            return true;
        };
        auto confirmedMigration = [&staging, &ota, job](AuditLog::LegacyCheck check) -> AuditLog::LegacyMigration {
            if (!safeOtaId(job.version)) return {};
            const auto intent = parseJson(staging.read("ota_job_" + job.jobId + ".json"), 64);
            (void)canonicalJson(intent);
            const auto token = str(intent, "token");
            OtaStatus status;
            if (str(intent, "version") != job.version || !matchesPackage(intent, ota, job) ||
                !OtaService(ota).readFinal(job.jobId, job.machineCode, token, status)) return {};
            // 受理行只辨认作业。迁移行还须核实实际结案结果，不能把回退成功记成普通失败。
            AuditLog::LegacyMigration proof{target(job, token), {}};
            if (check == AuditLog::LegacyCheck::admission) return proof;
            const auto healthName = "health_" + job.jobId + ".txt";
            const auto receipt = "ota_reconcile_" + job.jobId + ".json";
            std::string evidence;
            if (!staging.absent(receipt)) {
                const auto audit = parseJson(staging.read(receipt), 64);
                (void)canonicalJson(audit);
                evidence = str(audit, "evidence");
            }
            if (staging.absent(healthName)) {
                // 只有同步安装成功可以不留健康文件。不能把异步作业的缺证当成成功。
                if (status.stage != "completed" || evidence != "apply-returned-success" ||
                    !staging.noPendingFiles(job.jobId)) return proof;
            } else {
                if ((!evidence.empty() && evidence != "verified-health") ||
                    !staging.matchesAsyncFiles(ota, job, token)) return proof;
                const auto health = parseJson(staging.read(healthName), 64);
                (void)canonicalJson(health);
                const auto rollback = str(health, "rollback");
                if (str(health, "token") != token || (status.stage == "completed" ? rollback != "none" :
                    (status.stage != "failed" || (rollback != "succeeded" && rollback != "unchanged")))) return proof;
                if (rollback == "succeeded") status.stage = "rolled-back";
            }
            if (job.finalStage.empty() || job.finalStage == status.stage) proof.result = status.stage;
            return proof;
        };
        result.push_back({id, job.ticketId, job.operatorName, admission(job), failedBeforeIntent, confirmedMigration});
    }
    snapshot.verify(store.jobsDir());
    return result;
}

}
