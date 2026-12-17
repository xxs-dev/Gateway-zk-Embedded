#pragma once

#include "workflow.hpp"
#include "../../../src/maintenance_v2/v2_service.hpp"
#include "../../../src/maintenance_v2/v2_files.hpp"
#include "../../../src/maintenance_v2/v2_json.hpp"

namespace workflow::legacy_tests {
using namespace maintenance_v2;

inline std::string replaceOnce(std::string text, const std::string& from, const std::string& to) {
    auto at = text.find(from);
    require(at != std::string::npos, "样本缺字段 " + from);
    return text.replace(at, from.size(), to);
}

inline std::string payload(const OtaRequest& job) {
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

inline std::string occurrence(int number) {
    return std::to_string(number) + "2345678-abcd-1234-1234-123456789abc";
}

inline std::string audited(AuditEntry row) {
    row.hash = AuditLog::hashOf(row);
    return AuditLog::toJson(row, true) + "\n";
}

inline void signOld(OtaJobRecord& job) {
    // 按旧版机器码原值签名。新任务的签名入口会拒绝这个历史值。
    put("/run/old-descriptor", "edge-ota-v1\njobId=" + job.jobId + "\nmachineCode=" + job.machineCode +
        "\npackageType=" + job.packageType + "\nversion=" + job.version + "\nsha256=" + job.sha256 +
        "\nsize=" + std::to_string(job.size) + "\n");
    command("openssl dgst -sha256 -sign /run/sign.key /run/old-descriptor | openssl base64 -A >/run/old-signature");
    job.signature = get("/run/old-signature");
}

void keyCases(Fixture&, const std::string& name);
void failedPeer(Fixture&, OtaRequest, const std::string& name);
}
