// Maintenance v2 offline upgrade: upload / job state, status view and the job helper (see v2_ota.hpp).
#include "v2_ota.hpp"

#include "edge_gateway/config_loader.hpp"
#include "edge_gateway/ota_service.hpp"
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
#include "edge_gateway/hal/bridge/ota.hpp"
#include "v2_legacy_ota.hpp"
#include <sys/file.h>
#include <cstdlib>
#endif
#include "v2_files.hpp"
#include "v2_json.hpp"
#include "v2_state.hpp"

#include <algorithm>
#include <memory>
#include <cctype>
#include <chrono>
#include <iostream>
#include <thread>

#ifndef _WIN32
#include <sys/statvfs.h>
#endif

namespace edge_gateway {
namespace maintenance_v2 {

namespace {

bool endsWith(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string lastLine(const std::string& text) {
    std::size_t end = text.size();
    while (end > 0 && (text[end - 1] == '\n' || text[end - 1] == '\r')) --end;
    const auto start = text.rfind('\n', end == 0 ? 0 : end - 1);
    return text.substr(start == std::string::npos ? 0 : start + 1, end - (start == std::string::npos ? 0 : start + 1));
}

// Last parseable status line written by the helper (OtaService publishStatus).
bool lastStatus(const std::string& file, OtaStatus* out) {
    std::string text;
    if (!readFile(file, &text)) return false;
    std::size_t end = text.size();
    while (end > 0) {
        const auto start = text.rfind('\n', end - 1);
        const auto from = start == std::string::npos ? 0 : start + 1;
        const auto line = text.substr(from, end - from);
        end = start == std::string::npos ? 0 : start;
        if (line.empty() || line[0] != '{') continue;
        try {
            const auto v = parseJson(line, 64);
            out->stage = str(v, "stage");
            out->message = str(v, "message");
            std::int64_t n = 0;
            if (integer(v, "progress", &n)) out->progress = static_cast<int>(n);
            if (integer(v, "downloadedBytes", &n) && n >= 0) out->downloadedBytes = static_cast<std::uint64_t>(n);
            if (integer(v, "totalBytes", &n) && n >= 0) out->totalBytes = static_cast<std::uint64_t>(n);
            if (integer(v, "ts", &n)) out->ts = n;
            if (!out->stage.empty()) return true;
        } catch (...) {
        }
    }
    return false;
}

}  // namespace

bool safeOtaId(const std::string& id) {
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    if (hal::bridge::enabled() && (id.empty() || id[0] == '.' ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
        std::string::npos)) return false;
#endif
    if (id.empty() || id.size() > 128 || id == "." || id == ".." || id.find("..") != std::string::npos) return false;
    for (const char c : id) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-')) return false;
    }
    return true;
}

bool loadOtaConfig(const DirectConfig& config, OtaConfig* out, std::string* error) {
    try {
        *out = ConfigLoader::loadAppConfigFromFile(config.otaAppConfigFile).ota;
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
        if (!hal::bridge::enabled()) {
            out->stagingDir = legacy::directory(out->stagingDir);
            out->downloadDir = legacy::directory(out->downloadDir);
        }
#endif
        return true;
    } catch (const std::exception& ex) {
        *error = std::string("cannot read the OTA configuration: ") + ex.what();
        return false;
    }
}

std::uint64_t freeBytes(const std::string& path) {
#ifndef _WIN32
    struct statvfs s {};
    if (::statvfs(path.c_str(), &s) != 0) return 0;
    return static_cast<std::uint64_t>(s.f_bavail) * static_cast<std::uint64_t>(s.f_frsize);
#else
    (void)path;
    return 0;
#endif
}

OtaStore::OtaStore(const Options& options) : options_(options) {}

std::string OtaStore::uploadsDir() const { return options_.stateDirectory + "/ota/uploads"; }
std::string OtaStore::jobsDir() const { return options_.stateDirectory + "/ota/jobs"; }
std::string OtaStore::uploadPath(const std::string& uploadId) const { return uploadsDir() + "/" + uploadId + ".pkg"; }
std::string OtaStore::jobDirectory(const std::string& jobId) const { return jobsDir() + "/" + jobId; }

bool OtaStore::loadUpload(const std::string& uploadId, OtaUploadInfo* out) const {
    if (!safeOtaId(uploadId)) return false;
    std::string text;
    if (!readFile(uploadsDir() + "/" + uploadId + ".json", &text) || !isRegularFile(uploadPath(uploadId))) return false;
    try {
        const auto v = parseJson(text, 64);
        out->uploadId = str(v, "uploadId");
        out->sha256 = str(v, "sha256");
        std::int64_t n = 0;
        if (!integer(v, "size", &n) || n < 0) return false;
        out->size = static_cast<std::uint64_t>(n);
        integer(v, "createdAt", &out->createdAt);
        return out->uploadId == uploadId && out->sha256.size() == 64;
    } catch (...) {
        return false;
    }
}

void OtaStore::removeUpload(const std::string& uploadId) const {
    if (!safeOtaId(uploadId)) return;
    removeFile(uploadPath(uploadId));
    removeFile(uploadsDir() + "/" + uploadId + ".json");
}

void OtaStore::pruneUploads() const {
    std::vector<std::string> inUse;
    for (const auto& id : jobIds()) {
        OtaJobRecord job;
        if (loadJob(id, &job) && job.finalStage.empty()) inUse.push_back(job.uploadId);
    }
    for (const auto& name : listDirectory(uploadsDir())) {
        const auto path = uploadsDir() + "/" + name;
        std::string id;
        if (endsWith(name, ".pkg")) id = name.substr(0, name.size() - 4);
        else if (endsWith(name, ".json")) id = name.substr(0, name.size() - 5);
        else if (name.find(".part") != std::string::npos) {
            // Left by an interrupted upload: callers prune while holding the upload lock.
            removeFile(path);
            continue;
        } else {
            continue;
        }
        if (std::find(inUse.begin(), inUse.end(), id) == inUse.end()) removeFile(path);
    }
}

void OtaStore::pruneStalePartials() const {
    FileLock uploading(uploadsDir() + "/upload.lock", false);
    if (!uploading.locked()) return;  // an upload is writing its partial file right now
    for (const auto& name : listDirectory(uploadsDir())) {
        if (name.find(".part") != std::string::npos) removeFile(uploadsDir() + "/" + name);
    }
}

bool OtaStore::saveJob(const OtaJobRecord& job, std::string* error) const {
    Writer w;
    w.beginObject()
        .field("jobId", job.jobId)
        .field("uploadId", job.uploadId)
        .field("machineCode", job.machineCode)
        .field("packageType", job.packageType)
        .field("version", job.version)
        .field("sha256", job.sha256)
        .fieldInt("size", static_cast<std::int64_t>(job.size))
        .field("keyId", job.keyId)
        .field("signature", job.signature)
        .field("operator", job.operatorName)
        .field("ticketId", job.ticketId)
        .fieldInt("acceptedAt", job.acceptedAt)
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
        .field("halMode", job.halMode.empty() ? std::string(hal::bridge::enabled() ? "1" : "0") : job.halMode)
#endif
        .field("finalStage", job.finalStage)
        .endObject();
    try {
        makeDirectories(jobDirectory(job.jobId));
        writeFileAtomic(jobDirectory(job.jobId) + "/job.json", w.text() + "\n");
        return true;
    } catch (const std::exception& ex) {
        if (error) *error = ex.what();
        return false;
    }
}

bool OtaStore::loadJob(const std::string& jobId, OtaJobRecord* out) const {
    if (!safeOtaId(jobId)) return false;
    std::string text;
    try {
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
        if (!options_.requiredHalMode.empty() || hal::bridge::enabled())
            text = hal::bridge::contents(hal::bridge::trustedFile(jobDirectory(jobId), "job.json").number);
        else
#endif
        if (!readFile(jobDirectory(jobId) + "/job.json", &text)) return false;
        const auto v = parseJson(text, 64);
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
        // 同一任务不能出现两个相互矛盾的模式或身份。
        if (!options_.requiredHalMode.empty() || hal::bridge::enabled()) (void)canonicalJson(v);
        out->halMode = str(v, "halMode");
        if (out->halMode.empty()) {
            if (v.find("halMode")) return false;
            (void)canonicalJson(v);
        }
#endif
        out->jobId = str(v, "jobId");
        out->uploadId = str(v, "uploadId");
        out->machineCode = str(v, "machineCode");
        out->packageType = str(v, "packageType");
        out->version = str(v, "version");
        out->sha256 = str(v, "sha256");
        std::int64_t n = 0;
        if (integer(v, "size", &n) && n >= 0) out->size = static_cast<std::uint64_t>(n);
        out->keyId = str(v, "keyId");
        out->signature = str(v, "signature");
        out->operatorName = str(v, "operator");
        out->ticketId = str(v, "ticketId");
        integer(v, "acceptedAt", &out->acceptedAt);
        out->finalStage = str(v, "finalStage");
        return out->jobId == jobId;
    } catch (...) {
        return false;
    }
}

std::vector<std::string> OtaStore::jobIds() const {
    std::vector<std::string> out;
    for (const auto& name : listDirectory(jobsDir())) {
        if (safeOtaId(name) && isDirectory(jobsDir() + "/" + name)) out.push_back(name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
bool OtaStore::needsLegacyCheck(const OtaConfig& ota, const OtaJobRecord& job) const try {
    // 1.0 不写模式。早期双开版关闭时会写 0，且允许今天已不能新建的机器码。
    if (job.halMode.empty()) return job.finalStage.empty();
    if (job.halMode != "0" || hal::bridge::enabled()) return false;
    if (!safeOtaId(job.jobId)) return true;
    const auto name = "ota_job_" + job.jobId + ".json";
    const auto folder = legacy::directory(ota.stagingDir);
    // 首次运行时助手尚未创建暂存目录。只能在可信父目录内确认末级确实缺失。
    if (job.finalStage.empty() && hal::bridge::validMachineCode(job.machineCode) && hal::linux_detail::safePath(folder)) {
        const auto slash = folder.rfind('/');
        const legacy::Staging parent(folder.substr(0, slash ? slash : 1));
        if (parent.absent(folder.substr(slash + 1))) return false;
    }
    const legacy::Staging staging(folder);
    const bool haveIntent = !staging.absent(name);
    if (!hal::bridge::validMachineCode(job.machineCode))
        return haveIntent || job.finalStage.empty() || job.finalStage == "completed";
    if (!haveIntent) return false;
    // 不能只看作业里的机器码。旧作业被改成本机新值时仍须走持锁核账。
    const auto raw = staging.read(name);
    const auto intent = parseJson(raw, 64);
    (void)canonicalJson(intent);
    return raw.back() != '\n' || str(intent, "format") != "ota-job-v1" || intent.find("halMode") ||
           str(intent, "jobId") != job.jobId || str(intent, "version") != job.version ||
           str(intent, "machineCode") != job.machineCode;
} catch (const std::exception&) {
    return true;
}

// 两类旧作业都只能核账，不能下载、安装或拉起旧助手。
bool OtaStore::reconcileLegacy(const OtaConfig& config, OtaJobRecord& job) const try {
    auto ota = config;
    ota.stagingDir = legacy::directory(config.stagingDir);
    if (hal::bridge::enabled() || !safeOtaId(job.jobId) || !needsLegacyCheck(ota, job)) return false;
    const auto dir = jobDirectory(job.jobId);
    FileLock helper(dir + "/lock", false);
    if (!helper.locked()) return false;
    FileLock finishLock(dir + "/finish.lock", true);
    if (!finishLock.locked()) return false;
    OtaJobRecord current;
    const auto raw = hal::bridge::contents(hal::bridge::trustedFile(dir, "job.json").number);
    // 1.0 票据可省略操作员，作业仍会明确写出空字符串。缺字段或类型错误不能当成空串。
    const auto original = parseJson(raw, 64);
    (void)canonicalJson(original);
    const auto* author = original.find("operator");
    const auto* stage = original.find("finalStage");
    if (!author || !author->isString() || (stage && !stage->isString()) ||
        !loadJob(job.jobId, &current) || !needsLegacyCheck(ota, current) || current.halMode != job.halMode ||
        current.machineCode != job.machineCode || current.ticketId != job.ticketId || current.operatorName != job.operatorName ||
        !hal::bridge::recordedMachineCode(current.machineCode) || !safeOtaId(current.version) || current.acceptedAt <= 0 ||
        !current.size || current.sha256.size() != 64 || current.sha256.find_first_not_of("0123456789abcdef") !=
        std::string::npos || current.ticketId.empty()) return false;
    const legacy::Staging staging(ota.stagingDir);
    auto evidence = [&](const std::string& name) { return staging.read(name); };
    const auto intentName = "ota_job_" + job.jobId + ".json";
    const auto before = evidence(intentName);
    const auto intent = parseJson(before, 64);
    (void)canonicalJson(intent);
    if (intent.find("halMode") || str(intent, "jobId") != current.jobId ||
        str(intent, "version") != current.version || str(intent, "machineCode") != current.machineCode ||
        str(intent, "format") != "ota-job-v1") return false;
    OtaService service(ota);
    const auto token = str(intent, "token");
    const auto healthName = "health_" + current.jobId + ".txt";
    OtaStatus item;
    std::string rollback;
    hal::bridge::File lease;
    bool requirePackageProof = false;
    if (current.halMode == "0" || (current.packageType == "scada" && staging.absent(healthName))) {
        // 旧版模式 0 的底层意图没有 HAL 标记。持原租约只读核对，不能补写执行证据。
        const auto& type = current.packageType;
        if (type != "scada" && type != "full" && type != "config") return false;
        const bool handoff = str(intent, "lifecycle") == "systemd-handoff-v1";
        const auto lock = legacy::child(ota.stagingDir, "ota_job_" + current.jobId + ".lock");
        const auto archive = legacy::artifact(ota, current);
        lease = hal::bridge::File(open(lock.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        struct stat info{};
        if (!lease.regular() || !hal::linux_detail::trusted(lease.number, 0) ||
            fstat(lease.number, &info) || info.st_size || flock(lease.number, LOCK_EX | LOCK_NB) ||
            (!handoff && str(intent, "lifecycle") != "inherited-flock-v1") ||
            !legacy::matchesPackage(intent, ota, current)) return false;
        if (handoff && (type == "scada" || str(intent, "packageType", "full") != type ||
            str(intent, "artifactSha256") != current.sha256 || str(intent, "artifactSize") != std::to_string(current.size) ||
            str(intent, "leaseDev") != std::to_string(info.st_dev) || str(intent, "leaseInode") != std::to_string(info.st_ino)))
            return false;
        const auto name = "ota_reconcile_" + current.jobId + ".json";
        const auto bytes = evidence(name);
        const auto audit = parseJson(bytes, 64);
        (void)canonicalJson(audit);
        // 回执待投递不代表仍在安装。定点读取再核对完整审计格式、任务、版本、令牌和终态。
        const auto state = str(audit, "finalState");
        const bool synchronous = str(audit, "evidence") == "apply-returned-success";
        if (bytes.back() != '\n' || (synchronous ? handoff : str(audit, "evidence") != "verified-health") ||
            str(audit, "reason") != "ota-terminal-outbox-v1" || str(audit, "phase") != "terminal-journal" ||
            (state != "committed" && state != "delivery-pending") ||
            !service.readFinal(current.jobId, current.machineCode, token, item) ||
            bytes != evidence(name) || !staging.absent("ota-in-progress") ||
            (!handoff && !staging.absent("ota_handoff_" + current.jobId + ".json")) ||
            !hal::linux_detail::sameFile(lease.number, hal::bridge::File(open(lock.c_str(), O_PATH | O_NOFOLLOW)).number))
            return false;
        const auto folder = legacy::child(ota.stagingDir, current.jobId);
        bool pending = false, applied = false;
        if (!staging.absent(current.jobId)) {
            const legacy::Staging work(folder);
            pending = !work.absent("health_pending.txt");
            applied = !work.absent("applied_state_pending.txt");
        }
        if (synchronous) {
            if (pending || applied || !staging.absent(healthName) || item.stage != "completed") return false;
            // 同扩展名不能区分全包和配置包。审计锁内必须找到本笔受理行，缺行时再验原包签名。
            requirePackageProof = type != "scada" || ota.packageType == "kyscada";
        } else {
            // 旧的异步脚本在健康结果落盘后仍保留这两个文件。保留时核原值，不把它们当成同步成功。
            const auto prefix = "jobId=" + current.jobId + "\nversion=" + current.version + "\n";
            if (pending && hal::bridge::contents(hal::bridge::trustedFile(folder, "health_pending.txt").number, 4096)
                    != prefix + "token=" + token + "\n") return false;
            if (applied && hal::bridge::contents(hal::bridge::trustedFile(folder, "applied_state_pending.txt").number)
                    .find(prefix + "artifact=" + archive + "\n") != 0) return false;
            const auto health = parseJson(evidence(healthName), 64);
            rollback = str(health, "rollback");
            if (str(health, "token") != token || (item.stage == "completed" ? rollback != "none" :
                (rollback != "succeeded" && rollback != "unchanged"))) return false;
        }
    } else {
        service.reconcileJob(current.jobId, current.machineCode, token);
        const auto health = parseJson(evidence(healthName), 64);
        rollback = str(health, "rollback");
        if ((rollback != "none" && rollback != "succeeded" && rollback != "unchanged") ||
            !service.readFinal(current.jobId, current.machineCode, token, item) ||
            item.occurrenceId != str(health, "token")) return false;
    }
    if (item.stage == "completed" || item.stage == "failed") {
        if (raw != hal::bridge::contents(hal::bridge::trustedFile(dir, "job.json").number) ||
            before != evidence(intentName)) return false;
        const auto result = rollback == "succeeded" ? "rolled-back" : item.stage;
        if (!current.finalStage.empty() && current.finalStage != result) return false;
        current.finalStage = result;
        // 摘要使用完整字段，JSON 会转义字段内的分隔字符。不能用展示时截短的票据或人名判定身份。
        Writer identity;
        identity.beginObject().field("job", current.jobId).field("token", token).field("machine", current.machineCode)
            .field("operator", current.operatorName).field("ticket", current.ticketId).field("mode", current.halMode)
            .field("type", current.packageType).field("version", current.version).field("sha256", current.sha256)
            .fieldInt("size", current.size).fieldInt("acceptedAt", current.acceptedAt).field("upload", current.uploadId)
            .field("key", current.keyId).field("signature", current.signature).endObject();
        // 关闭标识永远不能作为 0 或 1 模式再次执行。
        current.halMode = "legacy-closed";
        AuditEntry event;
        event.operatorName = current.operatorName;
        event.ticketId = current.ticketId;
        event.action = "ota.legacy-reconcile";
        event.target = legacy::target(current, token);
        event.target += " identitySha256=" + hal::linux_detail::sha256Hex(identity.text());
        event.result = current.finalStage;
        event.transactionId = current.jobId;
        std::string error;
        AuditLog::LegacyEvidence proof{legacy::admission(current), token,
            [&] { return legacy::peers(*this, ota, staging, current.jobId); },
            [&] { return !requirePackageProof || legacy::signedPackage(ota, current); }};
        if (!AuditLog(options_.stateDirectory + "/audit.jsonl").appendLegacy(event, proof, &error) ||
            !saveJob(current, &error)) return false;
        job = current;
        return true;
    }
    return false;
} catch (const std::exception&) {
    return false;
}
#endif

bool OtaStore::helperRunning(const std::string& jobId) const {
    FileLock lock(jobDirectory(jobId) + "/lock", false);
    return !lock.locked();
}

void OtaStore::appendStatus(const std::string& jobId, const OtaStatus& status) const {
    Writer w;
    w.beginObject()
        .field("stage", status.stage)
        .fieldInt("progress", status.progress)
        .fieldInt("downloadedBytes", static_cast<std::int64_t>(status.downloadedBytes))
        .fieldInt("totalBytes", static_cast<std::int64_t>(status.totalBytes))
        .field("message", status.message.size() > 1000 ? status.message.substr(0, 1000) : status.message)
        .fieldInt("ts", status.ts > 0 ? status.ts : nowMs())
        .endObject();
    appendLineDurable(jobDirectory(jobId) + "/status.jsonl", w.text());
}

OtaJobView OtaStore::view(const OtaConfig& ota, const OtaJobRecord& job) const {
    OtaJobView v;
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    if (job.halMode == "0" && needsLegacyCheck(ota, job)) {
        v.stage = "health-check";
        v.message = "等待核对旧任务证据";
        return v;
    }
    auto staging = hal::bridge::enabled() ? ota.stagingDir : legacy::directory(ota.stagingDir);
    if (staging == "/") staging.clear();  // 下方文件名自带斜线，根目录只保留一个分隔符。
#else
    const auto staging = ota.stagingDir;
#endif
    v.intent = isRegularFile(staging + "/ota_job_" + job.jobId + ".json");
    OtaStatus last;
    const bool haveStatus = lastStatus(jobDirectory(job.jobId) + "/status.jsonl", &last);
    if (haveStatus) v.message = last.message;

    // Health evidence written by ota-apply.sh / ota-health-result.py (status healthy|failed, rollback none|succeeded|failed|unchanged|skipped).
    std::string healthStatus, rollback, healthToken;
    std::string healthText;
    if (readFile(staging + "/health_" + job.jobId + ".txt", &healthText)) {
        try {
            const auto h = parseJson(lastLine(healthText), 64);
            healthStatus = str(h, "status");
            rollback = str(h, "rollback");
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
            healthToken = str(h, "token");
#endif
        } catch (...) {
        }
    }
    std::string final;
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    const bool haveFinal = readFile(staging + "/ota_final_" + job.jobId + ".txt", &final);
    if ((hal::bridge::enabled() || job.halMode == "1") && job.halMode != (hal::bridge::enabled() ? "1" : "0")) {
        v.stage = "health-check";
        v.message = "任务运行模式已变化，需核账";
        return v;
    }
    if (hal::bridge::enabled() && healthStatus == "failed" && rollback != "unchanged") {
        if (rollback == "succeeded" && haveFinal) {
            OtaStatus item;
            if (OtaService(ota).readFinal(job.jobId, job.machineCode, healthToken, item) && item.stage == "failed") {
                v.stage = "rolled-back";
                v.healthKnown = v.rollbackPerformed = true;
                return v;
            }
        }
        v.stage = "health-check";
        v.message = "等待受限恢复核账";
        return v;
    }
    const bool success = healthStatus == "healthy" || last.stage == "completed" ||
        (haveFinal && final.find("\nstatus=completed\n") != std::string::npos);
    // 成功展示需要机器身份和已核账的旧任务，失败与下载进度继续沿用原有映射。
    if (success && (!hal::bridge::recordedMachineCode(job.machineCode) ||
                    (job.halMode.empty() && job.finalStage.empty()))) {
        v.stage = "health-check";
        v.message = "等待核对机器身份和原任务";
        return v;
    }
    const bool closedLegacy = job.halMode == "legacy-closed" || (job.halMode.empty() && !job.finalStage.empty());
    if (!hal::bridge::enabled() && (success || haveFinal) &&
        ((v.intent && closedLegacy) || (!job.machineCode.empty() && !hal::bridge::validMachineCode(job.machineCode)))) {
        // 同步旧包没有健康文件，从终态取令牌，再与意图、机器码和审计交叉核对。
        const auto prefix = "jobId=" + job.jobId + "\ntoken=";
        OtaStatus status;
        if (final.compare(0, prefix.size(), prefix) ||
            !OtaService(ota).readFinal(job.jobId, job.machineCode, final.substr(prefix.size(), 36), status) ||
            (status.stage == "completed") != (job.finalStage == "completed")) {
            v.stage = "health-check";
            v.message = "等待核对旧机器码";
            return v;
        }
    }
    if (hal::bridge::enabled() && success) {
        // 脚本可能提前写成功。维护界面只能显示业务门禁已经核准的同一任务。
        OtaStatus status;
        if (healthStatus == "healthy" && OtaService(ota).readFinal(job.jobId, job.machineCode, healthToken, status) &&
            status.stage == "completed") {
            v.stage = "completed";
            v.progress = 100;
            v.healthKnown = v.healthOk = true;
            v.message = status.message;
            return v;
        }
        v.stage = "health-check";
        v.progress = 90;
        v.message = "等待重启清单和业务就绪见证";
        return v;
    }
    if (haveFinal) {
#else
    if (readFile(staging + "/ota_final_" + job.jobId + ".txt", &final)) {
#endif
        if (final.find("\nstatus=completed\n") != std::string::npos) {
            v.stage = "completed";
            v.progress = 100;
            v.healthKnown = true;
            v.healthOk = true;
            if (v.message.empty() || last.stage != "completed") v.message = "upgrade completed; services healthy";
            return v;
        }
        if (final.find("\nstatus=failed\n") != std::string::npos) {
            v.progress = 100;
            v.healthKnown = healthStatus == "failed" || healthStatus == "healthy";
            v.healthOk = healthStatus == "healthy";
            if (rollback == "succeeded") {
                v.stage = "rolled-back";
                v.rollbackPerformed = true;
                v.message = "unhealthy after the upgrade; previous version restored";
            } else if (rollback == "failed") {
                v.stage = "failed";
                v.rollbackPerformed = true;
                v.rollbackFailed = true;
                v.message = "unhealthy after the upgrade and the rollback failed; manual recovery required";
            } else {
                v.stage = "failed";
                if (rollback == "unchanged") v.message = "upgrade failed before the runtime was changed (device unchanged)" +
                                                         (last.stage == "failed" && !last.message.empty() ? ": " + last.message : std::string());
            }
            return v;
        }
    }
    if (!healthStatus.empty() || isRegularFile(staging + "/" + job.jobId + "/health_pending.txt")) {
        v.stage = "health-check";
        v.progress = 90;
        v.healthKnown = !healthStatus.empty();
        v.healthOk = healthStatus == "healthy";
        if (v.message.empty()) v.message = "services restarted; waiting for the health result";
        return v;
    }
    if (!haveStatus) return v;
    if (last.stage == "downloading") {
        v.stage = "verifying";
        v.progress = last.totalBytes > 0 ? 10 + static_cast<int>(40 * std::min<std::uint64_t>(last.downloadedBytes, last.totalBytes) / last.totalBytes) : 10;
    } else if (last.stage == "verifying") {
        v.stage = "verifying";
        v.progress = 55;
    } else if (last.stage == "applying") {
        const bool waiting = last.message.find("waiting for restart") != std::string::npos;
        v.stage = waiting ? "health-check" : "applying";
        v.progress = waiting ? 85 : 70;
    } else if (last.stage == "completed") {
        v.stage = "completed";
        v.progress = 100;
        v.healthKnown = true;
        v.healthOk = true;
    } else if (last.stage == "failed") {
        if (v.intent) {
            // OtaService persisted its intent and has not resolved it (no final marker yet): the device may still be
            // changing, so this is not a final result. The job stays open until the OTA service decides.
            v.stage = "applying";
            v.progress = 80;
            v.message += " (the OTA service has not resolved this job yet; waiting for its result before the next upgrade)";
        } else {
            v.stage = "failed";
            v.progress = 100;
        }
        if (isRegularFile(staging + "/ota-in-progress")) v.message += " (ota-in-progress marker present)";
    }
    return v;
}

void OtaStore::finish(OtaJobRecord* job, const OtaJobView& view) const {
    if (!view.terminal() || !job->finalStage.empty()) return;
    // The helper, the status endpoint, admission and housekeeping may all see the terminal result:
    // only the first one audits it.
    FileLock lock(jobDirectory(job->jobId) + "/finish.lock", true);
    OtaJobRecord current;
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    if (!loadJob(job->jobId, &current) || current.halMode.empty() || current.halMode != job->halMode ||
        current.halMode != (hal::bridge::enabled() ? "1" : "0")) return;
    if (!current.finalStage.empty()) {
#else
    if (loadJob(job->jobId, &current) && !current.finalStage.empty()) {
#endif
        *job = current;
        return;
    }
    AuditEntry e;
    e.operatorName = job->operatorName;
    e.ticketId = job->ticketId;
    e.action = "ota.job";
    e.target = job->packageType + " " + job->version + " sha256=" + job->sha256;
    e.result = view.stage;
    e.transactionId = job->jobId;
    std::string error;
    if (!AuditLog(options_.stateDirectory + "/audit.jsonl").append(e, &error)) std::cerr << "maintenance v2 audit: " << error << std::endl;
    job->finalStage = view.stage;
    if (!saveJob(*job, &error)) std::cerr << "maintenance v2 ota: " << error << std::endl;
    removeUpload(job->uploadId);
}

int runOtaHelper(const DirectConfig& config, const Options& options, const std::string& jobId, bool watchOnly) {
    OtaStore store(options);
    OtaJobRecord job;
    if (!store.loadJob(jobId, &job)) {
        std::cerr << "ota helper: unknown job " << jobId << std::endl;
        return 2;
    }
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    const auto* actual = std::getenv("EDGE_GATEWAY_HAL");
    if (job.halMode != (hal::bridge::enabled() ? "1" : "0") ||
        (job.halMode == "0" && !hal::bridge::validMachineCode(job.machineCode))) return 2;
    if (!options.requiredHalMode.empty() || job.halMode == "1") {
        if (!actual || job.halMode != actual || options.requiredHalMode != job.halMode) return 2;
    }
#endif
    // Status probes (GET /ota/jobs/{id}, housekeeping) take the job lock for an instant: wait a little before
    // concluding that another helper owns the job.
    std::unique_ptr<FileLock> lock;
    for (int attempt = 0; attempt < 50; ++attempt) {
        lock.reset(new FileLock(store.jobDirectory(jobId) + "/lock", false));
        if (lock->locked()) break;
        lock.reset();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!lock) return 0;  // another helper owns the job
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    OtaJobRecord locked;
    if (!store.loadJob(jobId, &locked) || locked.halMode != job.halMode ||
        locked.machineCode != job.machineCode || locked.sha256 != job.sha256 ||
        locked.size != job.size || locked.signature != job.signature || locked.packageType != job.packageType ||
        locked.version != job.version || locked.uploadId != job.uploadId) return 2;
#endif
    OtaConfig ota;
    std::string error;
    if (!loadOtaConfig(config, &ota, &error)) {
        OtaStatus failed;
        failed.stage = "failed";
        failed.message = error;
        store.appendStatus(jobId, failed);
        store.finish(&job, store.view(ota, job));
        return 1;
    }
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    if (store.needsLegacyCheck(ota, job)) return 2;
#endif
    OtaService service(ota);
    if (!watchOnly) {
        OtaRequest request;
        request.jobId = job.jobId;
        request.machineCode = job.machineCode;
        request.packageType = job.packageType;
        request.artifactUrl = store.uploadPath(job.uploadId);
        request.version = job.version;
        request.sha256 = job.sha256;
        request.size = job.size;
        request.upgradeMode = "download_install_reboot";
        request.signature = job.signature;
        request.ts = nowMs();
        OtaReply reply;
        OtaStatus status;
        try {
            service.execute(request, job.machineCode, nowMs(), &reply, &status,
                            [&](const OtaStatus& s) { store.appendStatus(jobId, s); });
        } catch (const OtaRequestRejected& ex) {
            // Refused before the OTA service accepted it (nothing changed).
            OtaStatus failed;
            failed.stage = "failed";
            failed.message = std::string("not admitted: ") + ex.what();
            store.appendStatus(jobId, failed);
        } catch (const std::exception& ex) {
            // execute reports its own failure stage; keep the reason when it did not.
            OtaStatus last;
            if (!lastStatus(store.jobDirectory(jobId) + "/status.jsonl", &last) || last.stage != "failed") {
                OtaStatus failed;
                failed.stage = "failed";
                failed.message = ex.what();
                store.appendStatus(jobId, failed);
            }
        }
    }
    // The restart and health check run in their own unit; wait for the evidence and finalize it.
    const std::int64_t deadline = job.acceptedAt + (static_cast<std::int64_t>(std::max(60, ota.upgradeTimeoutSec)) + 300) * 1000;
    while (true) {
        auto view = store.view(ota, job);
        if (view.terminal()) {
            store.finish(&job, view);
            return view.stage == "completed" ? 0 : 1;
        }
        if (nowMs() > deadline) {
            std::cerr << "ota helper: no result for " << jobId << " before the deadline" << std::endl;
            return 1;
        }
        try {
            service.reconcilePendingJobs();
        } catch (const std::exception& ex) {
            std::cerr << "ota helper: reconcile: " << ex.what() << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}

}  // namespace maintenance_v2
}  // namespace edge_gateway
