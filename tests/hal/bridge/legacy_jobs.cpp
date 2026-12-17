#include "workflow.hpp"
#include "../../../src/maintenance_v2/v2_service.hpp"
#include "../../../src/maintenance_v2/v2_files.hpp"
#include "../../../src/maintenance_v2/v2_json.hpp"

namespace workflow {
namespace {
using namespace maintenance_v2;

std::string replaceOnce(std::string text, const std::string& from, const std::string& to) {
    auto at = text.find(from);
    require(at != std::string::npos, "样本缺字段 " + from);
    return text.replace(at, from.size(), to);
}

std::string payload(const OtaRequest& job) {
    Writer body;
    return body.beginObject().field("jobId", job.jobId).field("machineCode", job.machineCode)
        .field("version", job.version).field("uploadId", job.jobId).field("packageType", job.packageType)
        .fieldBool("dryRun", false).field("sha256", job.sha256).field("signature", job.signature)
        .fieldInt("size", job.size).endObject().text();
}

struct Fixture {
    Options options;
    DirectConfig direct;
    OtaConfig config;
    OtaStore store;
    std::string log;
    Request post;

    Fixture(OtaConfig ota, const OtaRequest& next) : config(ota), store(options), log(options.stateDirectory + "/audit.jsonl") {
        options.requiredHalMode = "0";
        options.helperCommand = {"/bin/sh", "/run/admit"};
        options.helperLauncher = "systemd-run";
        put("/run/admit", R"([ "$4" = ota ] && [ "$6" = 0 ] && echo "$2" >> /run/admitted)");
        direct.identityConfigFile = "/run/identity";
        direct.otaAppConfigFile = "/run/mqtt-service.json";
        put(direct.identityConfigFile, R"({"machineCode":"GW"})");
        fs::create_directories(store.uploadsDir());
        std::int64_t expires = 0;
        const auto session = SessionStore(options.stateDirectory + "/sessions.json", 60000, 90000)
            .create("test", nowMs(), &expires);
        post.method = "POST";
        post.path = "/api/v2/ota/jobs";
        post.headers["authorization"] = "Bearer " + session;
        post.headers["x-gz-field-ticket"] = get("/run/ticket");
        post.body = upload(next);
    }

    std::string upload(const OtaRequest& job) {
        fs::copy_file(job.artifactUrl, store.uploadPath(job.jobId));
        auto body = payload(job);
        put(store.uploadsDir() + "/" + job.jobId + ".json", body);
        return body;
    }

    void busy() {
        const auto response = Service(direct, options, "test").handle(post);
        require(response.status == 409 && response.body.find("ota_busy") != std::string::npos,
                "证据冲突未判忙 " + response.body);
    }

    void unchanged(const std::string& path) {
        const auto job = get(path), audit = get(log);
        busy();
        require(get(path) == job && get(log) == audit, "拒绝时改写作业或新增审计");
    }

    void admission(const std::string& id) {
        OtaJobRecord job;
        require(store.loadJob(id, &job), "缺原始作业");
        AuditEntry row;
        row.transactionId = id;
        row.operatorName = job.operatorName;
        row.ticketId = job.ticketId;
        row.action = "ota.job";
        row.result = "accepted";
        row.target = job.packageType + " " + job.version + " sha256=" + job.sha256;
        require(AuditLog(log).append(row), "未写入历史受理行");
    }

    void oneMigration(const std::string& id) {
        int count = 0;
        for (const auto& row : AuditLog(log).since(0,100)) {
            if (row.action == "ota.legacy-reconcile" && row.transactionId == id) {
                require(row.hash == AuditLog::hashOf(row), "迁移哈希不符");
                ++count;
            }
        }
        require(count == 1, "未按完整任务编号单独结案");
    }

    void query(const std::string& id, const std::string& stage) {
        Request request = post;
        request.method = "GET";
        request.path += "/" + id;
        request.body.clear();
        const auto response = Service(direct, options, "test").handle(request);
        require(response.status == 200 && str(parseJson(response.body), "stage") == stage,
                "查询状态不符 " + response.body);
    }

    void noHelper(const std::string& id) {
        for (bool watch : {false, true})
            require(runOtaHelper(direct, options, id, watch) == 2, "旧作业被拉起");
        require(!fs::exists(store.jobDirectory(id) + "/status.jsonl"), "旧作业被重新执行");
    }

    void closed(const std::string& id) {
        query(id, "completed");
        const auto before = get(log);
        query(id, "completed");
        OtaJobRecord job;
        require(store.loadJob(id, &job) && job.halMode == "legacy-closed" && job.finalStage == "completed" &&
                get(log) == before, "重复查询改动审计或未完成核账");
        noHelper(id);
    }

    // 双开旧版只在维护作业写模式 0。底层仍是 1.0 的意图、终态和审计。
    std::string sample(const std::string& id, const std::string& token, bool mode, bool finished, bool healthy = false,
                       const std::string& type = "scada") {
        OtaJobRecord job;
        job.jobId = job.uploadId = id;
        job.version = "v0";
        job.machineCode = mode ? "GW/01" : "GW";
        job.packageType = healthy ? "full" : type;
        job.sha256 = std::string(64, 'a');
        job.signature = "old";
        job.size = 123;
        job.acceptedAt = 1;
        job.operatorName = std::string(200, 'p') + "甲";
        job.ticketId = std::string(200, 't') + "乙";
        job.halMode = "0";
        if (finished) job.finalStage = "completed";
        std::string error;
        require(store.saveJob(job, &error), "生成旧作业失败 " + error);
        const auto path = store.jobDirectory(id) + "/job.json";
        if (!mode) put(path, replaceOnce(get(path), R"("halMode":"0",)", ""));
        const auto key = R"("jobId":")" + id + R"(","token":")" + token + R"(","version":"v0")";
        put(staging / ("ota_job_" + id + ".lock"), "");
        put(staging / ("ota_job_" + id + ".json"), "{" + key + R"(,"format":"ota-job-v1","machineCode":")" +
            job.machineCode + R"(","previousVersion":"old","lifecycle":"inherited-flock-v1","artifactPath":")" +
            config.downloadDir + "/v0." + (job.packageType == "scada" ? "kyscada" : config.packageType) + "\"}\n");
        put(staging / ("ota_final_" + id + ".txt"), "jobId=" + id + "\ntoken=" + token + "\nstatus=completed\n");
        put(staging / ("ota_reconcile_" + id + ".json"), "{" + key +
            R"(,"format":"ota-reconcile-v1","reason":"ota-terminal-outbox-v1","finalState":"committed",)"
            R"("phase":"terminal-journal","ts":"1","evidence":")" +
            (healthy ? "verified-health" : "apply-returned-success") + "\"}\n");
        if (healthy) put(staging / ("health_" + id + ".txt"), "{" + key +
            R"(,"format":"ota-health-v1","status":"healthy","ts":"1","rollback":"none"})" "\n");
        return path;
    }
};

void ticketCase(Fixture& f, OtaRequest job) {
    job.jobId = "source";
    job.packageType = "scada";
    job.version = "v1";
    put("/run/descriptor", OtaService::signatureDescriptor(job, "GW"));
    command("openssl dgst -sha256 -sign /run/sign.key /run/descriptor | openssl base64 -A >/run/signature");
    job.signature = get("/run/signature");
    Request original = f.post;
    original.headers["x-gz-field-ticket"] = get("/run/ticket-old");
    original.body = f.upload(job);
    auto response = Service(f.direct, f.options, "test").handle(original);
    require(response.status == 202 && get("/run/admitted") == "source\n", "原票据未受理 " + response.body);
    const auto path = f.store.jobDirectory("source") + "/job.json";
    // 走真实票据验签和作业写入，仅去掉 1.0 尚无的模式字段。在同步成功后保留未结案作业。
    const auto bytes = replaceOnce(get(path), R"("halMode":"0",)", "");
    require(bytes.find(R"("operator":"","ticketId":"source")") != std::string::npos, "票据没有产生显式空串");
    put(path, bytes);
    job.artifactUrl = f.store.uploadPath("source");
    f.config.applyScript = "/run/apply";
    put("/run/apply", "echo installed >>/run/installs\n");
    OtaReply reply;
    OtaStatus status;
    OtaService(f.config).execute(job, "GW", nowMs(), &reply, &status, {});
    require(status.stage == "completed" && get("/run/installs") == "installed\n" && get(path) == bytes,
            "未到同步成功窗口");
    f.noHelper("source");
    for (const auto& bad : {replaceOnce(bytes, R"("operator":"",)", ""),
                            replaceOnce(bytes, R"("operator":"")", R"("operator":42)"),
                            replaceOnce(bytes, R"("ticketId":"source")", R"("ticketId":"other")")}) {
        put(path, bad);
        f.busy();
        require(get(path) == bad, "错误身份仍被结案");
    }
    put(path, bytes);
    auto refuse = [&] {
        f.query("source", "health-check");
        require(get(path) == bytes, "同步失败后仍改写作业");
    };
    failSync(f.log, refuse);
    const auto visible = get(f.log);
    failSync(f.log, refuse);
    failSync(fs::path(f.log).parent_path(), refuse);
    require(get(f.log) == visible, "重入重复追加");
    put(f.log, replaceOnce(visible, "identitySha256=", "identitySha256=x"));
    f.busy();
    put(f.log, visible);
    f.closed("source");
    int count = 0;
    for (const auto& row : AuditLog(f.log).since(0,100)) if (row.action == "ota.legacy-reconcile") {
        ++count;
        require(row.operatorName.empty() && row.ticketId == "source" && row.transactionId == "source" &&
                row.hash == AuditLog::hashOf(row), "迁移审计改写了原身份");
    }
    require(count == 1 && get(f.log) == visible && get("/run/installs") == "installed\n", "重复审计或重装");
}

std::string occurrence(int number) {
    return std::to_string(number) + "2345678-abcd-1234-1234-123456789abc";
}

void modeCase(Fixture& f) {
    for (int index : {1, 2, 3}) {
        const auto id = "old" + std::to_string(index);
        const auto token = occurrence(index);
        const auto path = f.sample(id, token, true, index == 2, index == 3);
        const auto bytes = get(path);
        const auto intent = staging / ("ota_job_" + id + ".json");
        const auto audit = staging / ("ota_reconcile_" + id + ".json");
        const auto original = get(intent), receipt = get(audit);
        f.noHelper(id);
        put(intent, replaceOnce(original, "GW/01", "GW/02"));
        f.busy();
        f.query(id, "health-check");
        put(intent, original);
        put(path, replaceOnce(bytes, "GW/01", "GW"));
        f.busy();
        f.query(id, "health-check");
        f.noHelper(id);
        put(path, bytes);
        put(audit, replaceOnce(receipt, token, occurrence(9)));
        f.busy();
        put(audit, receipt);
        put(path, replaceOnce(bytes, index == 2 ? R"("finalStage":"completed")" : R"("finalStage":"")",
                              R"("finalStage":"failed")"));
        f.busy();
        put(path, bytes);
        if (index == 3) {
            auto file = staging / ("health_" + id + ".txt");
            auto health = get(file);
            put(file, replaceOnce(health, token, occurrence(9)));
            f.busy();
            put(file, health);
            fs::create_directories(staging / id);
            const auto prefix = "jobId=" + id + "\nversion=v0\n";
            put(staging / id / "applied_state_pending.txt", prefix + "artifact=" + f.config.downloadDir + "/v0.tar.gz\n");
            put(staging / id / "health_pending.txt", prefix + "token=" + occurrence(9) + "\n");
            f.busy();
            put(staging / id / "health_pending.txt", prefix + "token=" + token + "\n");
        }
        f.closed(id);
        require(get(intent) == original && get(audit) == receipt, "旧执行证据被覆盖");
        const auto before = get(f.log);
        put(path, bytes);
        f.closed(id);
        require(get(f.log) == before && before.find("machineSha256=" + sha256Hex("GW/01")) != std::string::npos,
                "重复迁移未按原机器核对");
    }
}

std::string audited(AuditEntry row) {
    row.hash = AuditLog::hashOf(row);
    return AuditLog::toJson(row, true) + "\n";
}

void signOld(OtaJobRecord& job) {
    // 按旧版机器码原值签名。新任务的签名入口会拒绝这个历史值。
    put("/run/old-descriptor", "edge-ota-v1\njobId=" + job.jobId + "\nmachineCode=" + job.machineCode +
        "\npackageType=" + job.packageType + "\nversion=" + job.version + "\nsha256=" + job.sha256 +
        "\nsize=" + std::to_string(job.size) + "\n");
    command("openssl dgst -sha256 -sign /run/sign.key /run/old-descriptor | openssl base64 -A >/run/old-signature");
    job.signature = get("/run/old-signature");
}

void synchronousPackages(Fixture& f) {
    int index = 0;
    for (const std::string type : {"full", "config"}) for (bool finished : {false, true}) {
        const auto id = type + (finished ? "done" : "open");
        const auto path = f.sample(id, occurrence(++index), true, finished, false, type);
        const auto intent = staging / ("ota_job_" + id + ".json");
        const auto audit = staging / ("ota_reconcile_" + id + ".json");
        const auto original = get(intent), receipt = get(audit);
        f.unchanged(path);
        OtaJobRecord job;
        require(f.store.loadJob(id, &job), "缺同步作业");
        signOld(job);
        std::string error;
        require(f.store.saveJob(job, &error), error);
        if (finished) {
            const auto before = get(f.log);
            f.admission(id);
            const auto accepted = get(f.log);
            auto wrong = AuditLog(f.log).since(0,100).back();
            wrong.target = replaceOnce(wrong.target, type, type == "full" ? "config" : "full");
            put(f.log, before + audited(wrong));
            f.unchanged(path);
            put(f.log, accepted);
        }
        const auto bytes = get(path);
        put(path, replaceOnce(bytes, "\"packageType\":\"" + type + "\"",
                              type == "full" ? R"("packageType":"config")" : R"("packageType":"full")"));
        f.unchanged(path);
        put(path, bytes);
        struct stat info{};
        require(!stat((staging / ("ota_job_" + id + ".lock")).c_str(), &info), "缺少交接租约");
        const auto handoff = replaceOnce(original, "inherited-flock-v1", "systemd-handoff-v1");
        const auto binding = R"({"leaseDev":")" + std::to_string(info.st_dev) + R"(","leaseInode":")" +
            std::to_string(info.st_ino) + R"(","artifactSize":"123","artifactSha256":")" + job.sha256 +
            R"(","packageType":")" + type + "\",";
        for (const auto& bad : {binding + handoff.substr(1),
                                replaceOnce(original, "v0.tar.gz", "v0.kyscada"),
                                "{" + std::string(R"("artifactSha256":"wrong",)") + original.substr(1),
                                "{" + std::string(R"("packageType":"scada",)") + original.substr(1)}) {
            put(intent, bad);
            f.unchanged(path);
        }
        put(intent, original);
        put(audit, replaceOnce(receipt, "apply-returned-success", "verified-health"));
        f.unchanged(path);
        put(audit, receipt);
        fs::create_directory(staging / id);
        for (const auto& file : {staging / "ota-in-progress", staging / ("ota_handoff_" + id + ".json"),
                                staging / id / "health_pending.txt", staging / id / "applied_state_pending.txt",
                                staging / ("health_" + id + ".txt")}) {
            put(file, "pending");
            f.unchanged(path);
            fs::remove(file);
        }
        File lease(open((staging / ("ota_job_" + id + ".lock")).c_str(), O_RDWR));
        require(lease && !flock(lease.number, LOCK_EX | LOCK_NB), "无法占用旧租约");
        f.unchanged(path);
        lease = File();
        f.closed(id);
        put(path, bytes);
        f.closed(id);
        f.oneMigration(id);
        require(get(intent) == original && get(audit) == receipt, "同步作业被重新执行");
    }
}

void keyCases(Fixture& f, bool atRoot) {
    const auto file = f.direct.otaAppConfigFile;
    const std::string key = atRoot ? "/ota.pub" : "/etc/modbus-gateway/ota.pub";
    put(file, replaceOnce(get(file), R"("ota": {)", R"("ota": {"signaturePublicKeyPath":")" + key + "\","));
    const auto pem = get(key);
    require(!pem.empty() && !get("/run/other.pub").empty(), "缺少公钥样本");
    int index = 0;
    for (const std::string type : {"full", "config"}) for (bool finished : {false, true}) {
        const auto id = type + (finished ? "done" : "open");
        const auto path = f.sample(id, occurrence(++index), true, finished, false, type);
        f.unchanged(path);
        OtaJobRecord job;
        require(f.store.loadJob(id, &job), "缺原作业");
        signOld(job);
        std::string error;
        require(f.store.saveJob(job, &error), error);
        const auto bytes = get(path), before = get(f.log);
        f.admission(id);
        auto wrong = AuditLog(f.log).since(0,100).back();
        wrong.ticketId = "other";
        put(f.log, before + audited(wrong));
        f.unchanged(path);
        put(f.log, before);
        put(key, get("/run/other.pub"));
        f.unchanged(path);
        put(key, pem + std::string(65536, ' '));
        f.unchanged(path);
        put(key, pem);
        fs::rename(key, key + ".saved");
        fs::create_symlink(key + ".saved", key);
        f.unchanged(path);
        fs::remove(key);
        fs::rename(key + ".saved", key);
        fs::create_hard_link(key, key + ".alias");
        f.unchanged(path);
        fs::remove(key + ".alias");
        fs::permissions(key, fs::perms::group_write, fs::perm_options::add);
        f.unchanged(path);
        fs::permissions(key, fs::perms::group_write, fs::perm_options::remove);
        require(!chown(key.c_str(), 1001, -1), "无法设置非受信属主");
        f.unchanged(path);
        require(!chown(key.c_str(), 0, -1), "无法恢复公钥属主");
        File writer(open(key.c_str(), O_RDWR));
        require(writer && !flock(writer.number, LOCK_EX | LOCK_NB), "无法占用公钥");
        f.unchanged(path);
        writer = File();
        f.closed(id);
        put(path, bytes);
        f.closed(id);
        f.oneMigration(id);
    }
}

void failedPeer(Fixture& f, OtaRequest job, bool both) {
    const std::string prefix(100, 'a');
    const auto first = prefix + "1", second = prefix + "2";
    job.jobId = first;
    job.version = "v1";
    put("/run/descriptor", OtaService::signatureDescriptor(job, "GW"));
    command("openssl dgst -sha256 -sign /run/sign.key /run/descriptor | openssl base64 -A >/run/signature");
    job.signature = get("/run/signature");
    Request request = f.post;
    request.headers["x-gz-field-ticket"] = get("/run/ticket-old");
    request.body = f.upload(job);
    auto response = Service(f.direct, f.options, "test").handle(request);
    require(response.status == 202 && get("/run/admitted") == first + "\n", "甲未受理 " + response.body);
    // 助手只记下启动便退出。把受理时间拨到宽限期前，由实际巡检流程写失败状态和审计。
    OtaJobRecord a, b;
    std::string error;
    require(f.store.loadJob(first, &a), "缺甲作业");
    a.acceptedAt -= 20000;
    require(f.store.saveJob(a, &error), error);
    Service(f.direct, f.options, "test").housekeeping();
    const auto folder = f.store.jobDirectory(first);
    const auto pathA = folder + "/job.json", status = folder + "/status.jsonl";
    const auto original = get(pathA), stopped = get(status);
    const auto intent = staging / ("ota_job_" + first + ".json");
    require(f.store.loadJob(first, &a) && a.finalStage == "failed" && !fs::exists(intent) &&
            stopped.find("helper stopped") != std::string::npos, "甲未在写意图前失败");
    const auto path = f.sample(second, occurrence(2), true, false, false, "full");
    require(f.store.loadJob(second, &b), "缺乙作业");
    b.ticketId = "ticket2";
    b.operatorName = "operator2";
    signOld(b);
    require(f.store.saveJob(b, &error), error);
    if (both) f.admission(second);
    const auto raw = get(path), log = get(f.log);
    const auto rows = AuditLog(f.log).since(0, 100);
    require(rows.size() == (both ? 3u : 2u) && rows[0].transactionId == prefix && rows[0].result == "accepted" &&
            rows[1].result == "failed" && rows[1].transactionId == prefix, "甲缺少短号受理或失败审计");
    auto failure = rows[1];
    for (auto bad : {std::string(), audited(failure) + audited(failure)}) {
        put(f.log, replaceOnce(log, audited(failure), bad));
        f.unchanged(path);
    }
    failure.ticketId = b.ticketId;
    put(f.log, replaceOnce(log, audited(rows[1]), audited(failure)));
    f.unchanged(path);
    put(f.log, log);
    put(pathA, replaceOnce(original, a.signature, b.signature));
    f.unchanged(path);
    put(pathA, original);
    // 第三笔与甲具有相同票据、操作员和包，短号行不再能唯一归属。
    auto duplicate = a;
    duplicate.jobId = duplicate.uploadId = prefix + "3";
    signOld(duplicate);
    require(f.store.saveJob(duplicate, &error), error);
    f.unchanged(path);
    fs::remove(f.store.jobDirectory(duplicate.jobId) + "/job.json");
    fs::remove(f.store.jobDirectory(duplicate.jobId));
    for (const auto& name : {"/lock", "/finish.lock"}) {
        FileLock held(folder + name, false);
        require(held.locked(), "无法占用甲锁");
        f.unchanged(path);
    }
    fs::create_symlink("/run/absent", intent);
    f.query(second, "health-check");
    f.unchanged(path);
    fs::remove(intent);
    if (!both) {
        put(path, replaceOnce(raw, b.signature, a.signature));
        f.unchanged(path);
        put(path, raw);
    }
    f.closed(second);
    put(path, raw);
    f.closed(second);
    f.oneMigration(second);
    f.query(first, "failed");
    require(get(pathA) == original && get(status) == stopped && !fs::exists(intent) &&
            AuditLog(f.log).since(0, 100).size() == rows.size() + 1, "甲被重装或重复迁移");
}

void downloads(Fixture& f, int current) {
    const auto file = f.direct.otaAppConfigFile;
    const auto dir = f.config.downloadDir;
    put(file, replaceOnce(get(file), dir, dir + std::string(current, '/')));
    int index = 0;
    for (int old : {0, 1, 2}) for (bool async : {false, true}) {
        const auto id = "download" + std::to_string(++index);
        const auto path = f.sample(id, occurrence(index), true, false, async);
        const auto raw = get(path);
        const auto intent = staging / ("ota_job_" + id + ".json");
        const auto audit = staging / ("ota_reconcile_" + id + ".json");
        const auto receipt = get(audit);
        const auto pending = staging / id / "applied_state_pending.txt";
        const auto folder = dir + std::string(old, '/');
        const std::string name = async ? "v0.tar.gz" : "v0.kyscada";
        // 复现旧 joinPath。目录末尾已有斜线时直接拼文件名。
        const auto artifact = folder + (folder.back() == '/' ? "" : "/") + name;
        const auto bytes = replaceOnce(get(intent), dir + "/" + name, artifact);
        put(intent, bytes);
        const auto applied = "jobId=" + id + "\nversion=v0\nartifact=" + artifact + "\n";
        if (async) {
            fs::create_directory(staging / id);
            put(pending, applied);
        }
        for (const auto& bad : {dir + "2/" + name, dir + "/v1.tar.gz", artifact + ".bad",
                                replaceOnce(artifact, "/ota/", "//ota/")}) {
            put(intent, replaceOnce(bytes, artifact, bad));
            f.unchanged(path);
            put(intent, bytes);
            if (async) {
                put(pending, replaceOnce(applied, artifact, bad));
                f.unchanged(path);
                put(pending, applied);
            }
        }
        f.closed(id);
        put(path, raw);
        f.closed(id);
        f.oneMigration(id);
        require(get(intent) == bytes && get(audit) == receipt && (!async || get(pending) == applied),
                "路径核对改写了旧证据");
    }
    const auto configured = get(file);
    put(file, replaceOnce(configured, dir + std::string(current, '/'), "/"));
    f.sample("root", occurrence(7), true, false);
    const auto intent = staging / "ota_job_root.json";
    const auto bytes = replaceOnce(get(intent), dir + "/", "//");
    put(intent, bytes);
    f.closed("root");
    f.oneMigration("root");
    require(get(intent) == bytes, "根目录的原始斜线被改写");
    put(file, configured);
}

void admissions(Fixture& f, bool swap) {
    const std::string prefix(100, 'a');
    const auto first = prefix + "1", second = prefix + "2";
    std::string path, original, firstBytes;
    for (int i : {1, 2}) {
        const auto id = i == 1 ? first : second;
        path = f.sample(id, occurrence(i), true, i == 1, false, "full");
        OtaJobRecord job;
        require(f.store.loadJob(id, &job), "同前缀作业丢失");
        job.ticketId = "ticket" + std::to_string(i);
        job.operatorName = "operator" + std::to_string(i);
        signOld(job);
        std::string error;
        require(f.store.saveJob(job, &error), error);
        original = get(path);
        if (i == 1) firstBytes = original;
        if (i == 1 || swap) f.admission(id);
    }
    auto rows = AuditLog(f.log).since(0,100);
    require(rows.size() == (swap ? 2u : 1u) && rows.back().transactionId == prefix, "未复现受理号截断");
    const auto peer = staging / ("ota_job_" + first + ".json");
    const auto doubleSlash = replaceOnce(get(peer), "/downloads/", "/downloads//");
    put(peer, doubleSlash);
    f.closed(first);
    put(peer, replaceOnce(doubleSlash, "/downloads//", "/other/"));
    f.unchanged(path);
    put(peer, doubleSlash);
    if (swap) {
        put(path, replaceOnce(replaceOnce(original, "ticket2", "ticket1"), "operator2", "operator1"));
        f.unchanged(path);
        f.query(second, "health-check");
        put(path, original);
    }
    f.closed(second);
    put(f.store.jobDirectory(first) + "/job.json", firstBytes);
    f.closed(first);
    put(path, original);
    f.closed(second);
    f.oneMigration(first);
    f.oneMigration(second);
    require(get(peer) == doubleSlash, "同前缀取证改写了原路径");
}

void renamed(Fixture& f) {
    const auto id = std::string(100, 'a') + "1";
    const auto path = f.sample(id, occurrence(1), true, false);
    const auto original = get(path);
    f.closed(id);
    const auto line = get(f.log);
    const auto row = AuditLog(f.log).since(0,100).back();
    put(path, original);
    for (int change : {0, 1, 2, 3}) {
        auto wrong = row;
        wrong.transactionId[0] = 'b';
        if (change == 1) wrong.target = replaceOnce(row.target, occurrence(1), occurrence(9));
        if (change == 2) wrong.target.back() = row.target.back() == '0' ? '1' : '0';
        if (change == 3) wrong.transactionId = id.substr(0, 100);
        put(f.log, audited(wrong));
        f.unchanged(path);
        wrong.prevHash = row.hash;
        ++wrong.seq;
        put(f.log, line + audited(wrong));
        f.unchanged(path);
    }
    put(f.log, line);
    f.closed(id);
    f.oneMigration(id);
}

void ordinary(Fixture& f, bool slash) {
    const auto file = f.direct.otaAppConfigFile;
    const auto config = get(file);
    OtaConfig loaded;
    std::string error;
    put(file, replaceOnce(config, f.config.stagingDir, "/"));
    require(loadOtaConfig(f.direct, &loaded, &error) && loaded.stagingDir == "/", "根目录被截断");
    put(file, slash ? replaceOnce(config, f.config.stagingDir, f.config.stagingDir + "/") : config);
    require(loadOtaConfig(f.direct, &loaded, &error) && loaded.stagingDir == f.config.stagingDir, "目录尾斜线未处理");
    // 首次启动前末级暂存目录可以尚未创建，软链和不可信父目录不能冒充缺失。
    auto first = loaded;
    first.stagingDir += slash ? "/fresh/" : "/fresh";
    OtaJobRecord fresh;
    fresh.jobId = "fresh";
    fresh.halMode = "0";
    fresh.machineCode = "GW";
    require(!f.store.needsLegacyCheck(first, fresh), "首次启动误拦截");
    fs::create_symlink("/run/nonexistent", staging / "fresh");
    require(f.store.needsLegacyCheck(first, fresh), "末级软链冒充缺失");
    fs::remove(staging / "fresh");
    fs::permissions(staging, fs::perms::group_write, fs::perm_options::add);
    require(f.store.needsLegacyCheck(first, fresh), "不可信父目录冒充缺失");
    fs::permissions(staging, fs::perms::group_write, fs::perm_options::remove);
    const std::string id = "ordinary";
    const auto path = f.sample(id, occurrence(1), true, true);
    const auto intent = staging / "ota_job_ordinary.json";
    put(path, replaceOnce(get(path), "GW/01", "GW"));
    const auto record = get(path);
    const auto original = replaceOnce(get(intent), "GW/01", "GW");
    put(intent, original);
    f.admission(id);
    const auto before = get(f.log);
    f.query(id, "completed");
    put(intent, replaceOnce(original, "\"GW\"", "\"OTHER\""));
    f.unchanged(path);
    f.query(id, "health-check");
    put(intent, original.substr(0, original.size() - 1));
    f.unchanged(path);
    fs::remove(intent);
    fs::create_symlink("/run/absent", intent);
    f.unchanged(path);
    fs::remove(intent);
    put(intent, original);
    fs::permissions(intent, fs::perms::group_write, fs::perm_options::add);
    f.unchanged(path);
    fs::permissions(intent, fs::perms::group_write, fs::perm_options::remove);
    f.query(id, "completed");
    require(get(path) == record && get(f.log) == before, "普通作业被迁移");
}

void identifiers(Fixture& f) {
    const std::string prefix(100, 'a');
    const std::vector<std::string> names{prefix + "1", prefix + "2", prefix, prefix + std::string(28,'3')};
    // 先放入两笔真实旧作业的 100 字节短行，第二笔重入必须越过第一笔。
    std::string old;
    for (int i : {0, 1}) {
        const auto path = f.sample(names[i], occurrence(i+1), false, false);
        const auto initial = get(path);
        f.closed(names[i]);
        auto rows = AuditLog(f.log).since(0,100);
        auto row = rows.back();
        require(rows.size() == size_t(i+1) && row.transactionId == names[i] &&
                row.target.find(" identitySha256=") != std::string::npos, "未保留完整长编号");
        row.transactionId = prefix;
        row.target.resize(row.target.find(" identitySha256="));
        old += audited(row);
        put(f.log, old);
        put(path, initial);
        f.closed(names[i]);
        require(get(f.log) == old, "重复写入既有短行");
        put(path, initial);
        auto wrong = row;
        const auto previous = old.substr(0, old.size() - audited(row).size());
        wrong.ticketId = "wrong";
        put(f.log, previous + audited(wrong));
        f.busy();
        wrong = row;
        wrong.target = replaceOnce(row.target, occurrence(i+1), occurrence(9));
        put(f.log, previous + audited(wrong));
        f.busy();
        put(f.log, old);
        f.closed(names[i]);
    }
    // 保持旧行在前，继续追加长度刚好 100 和 128 的两笔。只改展示范围以外的原值也必须拒绝。
    for (int i : {2, 3}) {
        const auto path = f.sample(names[i], occurrence(i+1), false, false);
        const auto initial = get(path);
        f.closed(names[i]);
        const auto correct = get(f.log);
        const auto rows = AuditLog(f.log).since(0,100);
        const auto& last = rows.back();
        require(rows.size() == size_t(i+1) && last.transactionId == names[i] && last.hash == AuditLog::hashOf(last) &&
                last.operatorName.size() == 200 && last.ticketId.size() == 200, "完整任务号或审计摘要异常");
        for (auto original : {"甲","乙"}) {
            put(path, replaceOnce(initial, original, "丙"));
            f.busy();
            require(get(f.log) == correct, "同前缀身份篡改后仍追加审计");
        }
        put(path, initial);
        auto wrong = last;
        wrong.target = replaceOnce(last.target, occurrence(i+1), occurrence(9));
        put(f.log, correct + audited(wrong));
        f.busy();
        wrong = last;
        wrong.transactionId = prefix + "9";
        put(f.log, correct.substr(0, correct.size() - audited(last).size()) + audited(wrong));
        f.busy();
        put(f.log, correct);
        f.closed(names[i]);
        require(get(f.log) == correct, "重复核账改写了原审计");
    }
    // 再用新格式从头验证两个不同的 101 字节编号，保留完整身份。
    put(f.log, "");
    for (int i : {0, 1, 2, 3}) {
        const auto path = f.sample(names[i], occurrence(i+1), false, false);
        auto initial = get(path);
        f.closed(names[i]);
        put(path, initial);
        f.closed(names[i]);
        auto rows = AuditLog(f.log).since(0,100);
        require(rows.size() == size_t(i+1) && rows.back().transactionId == names[i] &&
                rows.back().target.find(" token=" + occurrence(i+1)) != std::string::npos, "同前缀任务被混淆");
    }
}
}

void legacyJobs(const std::string& name, OtaConfig config, OtaRequest next) {
    if (name.find("_unset") != std::string::npos) unsetenv("EDGE_GATEWAY_HAL");
    else setenv("EDGE_GATEWAY_HAL","0",1);
    Fixture f(config, next);
    const bool ticket = name.find("scada_ticket_") == 0;
    const bool failed = name.find("scada_failed_") == 0;
    if (failed) failedPeer(f, next, name.find("_both_") != std::string::npos);
    else if (name.find("scada_key_") == 0) keyCases(f, name.find("_root_") != std::string::npos);
    else if (name.find("scada_download_") == 0) downloads(f, name.at(std::string("scada_download_").size()) - '0');
    else if (ticket) ticketCase(f, next);
    else if (name == "scada_ids") identifiers(f);
    else if (name.find("scada_sync_") == 0) synchronousPackages(f);
    else if (name == "scada_admissions" || name == "scada_swap") admissions(f, name == "scada_swap");
    else if (name == "scada_renamed") renamed(f);
    else if (name.find("scada_path_") == 0) ordinary(f, name.find("_slash_") != std::string::npos);
    else modeCase(f);
    auto response = maintenance_v2::Service(f.direct, f.options, "test").handle(f.post);
    const std::string previous = failed ? std::string(100, 'a') + "1\n" : (ticket ? "source\n" : "");
    require(response.status == 202 && get("/run/admitted") == previous + "recovered\n",
            "下一合规任务未受理 " + response.body);
    if (name.find("scada_path_") == 0) {
        f.query("ordinary", "completed");
        f.query("recovered", "accepted");
        require(get(f.log).find("ota.legacy-reconcile") == std::string::npos, "普通任务误写迁移行");
    }
    require(!fs::exists("/run/restarts") && !fs::exists("/run/launch") &&
            (ticket ? get("/run/installs") == "installed\n" : fs::is_empty(config.downloadDir)), "核账触发额外执行");
}
}
