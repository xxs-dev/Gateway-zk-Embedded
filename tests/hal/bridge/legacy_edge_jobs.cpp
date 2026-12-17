#include "legacy_fixture.hpp"
#include "../../../src/maintenance_v2/v2_legacy_ota.hpp"

namespace workflow::legacy_tests {
void keyCases(Fixture& f, const std::string& name) {
    const bool atRoot = name.find("_root_") != std::string::npos;
    const bool plus = name.find("_plus_") != std::string::npos;
    const auto file = f.direct.otaAppConfigFile;
    const std::string directory = atRoot ? "/" : "/etc/modbus-gateway/";
    const auto key = directory + (plus ? "ota+prod.pub" : "ota.pub");
    if (plus) {
        fs::copy_file(directory + "ota.pub", key);
        const legacy::Staging parent(atRoot ? "/" : "/etc/modbus-gateway");
        for (const std::string bad : {"", ".", "..", "a/b", "a\\b", "a\nb", "a\x7f"})
            denied([&] { parent.openLegacyKey(bad); }, "旧公钥文件名无效");
        denied([&] { parent.openLegacyKey(std::string("ota.pub\0x", 9)); }, "旧公钥文件名无效");
        denied([&] { parent.read("ota+prod.pub"); }, "受信文件名无效");
    }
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
        const auto migrated = get(f.log);
        put(path, bytes);
        f.closed(id);
        f.oneMigration(id);
        require(get(f.log) == migrated && migrated.compare(0, before.size(), before) == 0 &&
                migrated.size() > before.size() &&
                migrated.substr(before.size()).find('\n') == migrated.size() - before.size() - 1,
                "公钥核账重入时旧行变化或重复审计");
    }
}

// 丙在旧版已凭健康结果结案。按当年的格式保留短号、版本、令牌和摘要。
void shortMigration(Fixture& f, const std::string& id, const std::string& digest) {
    const auto path = f.sample(id, occurrence(3), false, false, true);
    OtaJobRecord job;
    require(f.store.loadJob(id, &job), "缺丙作业");
    job.ticketId = "shared";
    job.operatorName = "same-user";
    job.sha256 = digest;
    std::string error;
    require(f.store.saveJob(job, &error), error);
    put(path, replaceOnce(get(path), R"("halMode":"0",)", ""));
    f.closed(id);
    auto row = AuditLog(f.log).since(0, 100).back();
    row.transactionId = id.substr(0, 100);
    row.target.resize(row.target.find(" identitySha256="));
    require(row.target == "v0 token=" + occurrence(3) + " sha256=" + digest, "丙的原包不符");
    put(f.log, audited(row));
}

void failedPeer(Fixture& f, OtaRequest job, const std::string& name) {
    const bool both = name.find("_both_") != std::string::npos;
    const bool empty = name.find("_empty_") != std::string::npos;
    const bool overlap = name.find("_overlap_") != std::string::npos;
    const bool shared = overlap || name.find("_shared_") != std::string::npos;
    const std::string prefix(100, 'a');
    const auto first = prefix + "1", second = prefix + "2";
    job.jobId = first;
    const auto third = prefix + "3";
    job.version = empty ? "" : (overlap ? "v0" : "v1");
    if (overlap) job.packageType = "config";
    if (shared) shortMigration(f, third, overlap ? job.sha256 : std::string(64, 'c'));
    const auto pathC = f.store.jobDirectory(third) + "/job.json";
    const auto originalC = get(pathC);
    put("/run/descriptor", OtaService::signatureDescriptor(job, "GW"));
    command("openssl dgst -sha256 -sign /run/sign.key /run/descriptor | openssl base64 -A >/run/signature");
    job.signature = get("/run/signature");
    Request request = f.post;
    request.headers["x-gz-field-ticket"] = get(shared ? "/run/ticket-shared" : "/run/ticket-old");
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
    require(a.version == job.version && (!shared || (a.ticketId == "shared" && a.operatorName == "same-user")),
            "甲版本或共用身份不符");
    const auto path = f.sample(second, occurrence(2), true, false, false, "full");
    require(f.store.loadJob(second, &b), "缺乙作业");
    b.ticketId = "ticket2";
    b.operatorName = "operator2";
    signOld(b);
    require(f.store.saveJob(b, &error), error);
    if (both) f.admission(second);
    // 两种日志顺序都要能辨认丙。重排行时按新顺序重算审计链。
    if (shared && !both) {
        const auto prior = AuditLog(f.log).since(0, 100);
        require(prior.size() == 3, "丙旧行或甲审计缺失");
        put(f.log, "");
        for (auto index : {1, 2, 0}) require(AuditLog(f.log).append(prior[index]), "无法重排旧行");
    }
    const auto raw = get(path), log = get(f.log);
    const auto rows = AuditLog(f.log).since(0, 100);
    const size_t start = shared && both ? 1 : 0;
    require(rows.size() == 2u + both + shared && rows[start].transactionId == prefix &&
            rows[start].result == "accepted" && rows[start].target == job.packageType + " " + job.version +
            " sha256=" + job.sha256 && rows[start+1].result == "failed" &&
            rows[start+1].transactionId == prefix, "甲缺少短号受理或失败审计");
    if (empty) {
        for (const auto& changed : {replaceOnce(original, R"("version":"",)", ""),
                                   replaceOnce(original, R"("version":"")", R"("version":null)"),
                                   replaceOnce(original, R"("version":"")", R"("version":42)")}) {
            put(pathA, changed);
            f.unchanged(path);
        }
        put(pathA, original);
    }
    if (shared) {
        const auto old = rows[both ? 0 : 2];
        require(old.transactionId == prefix && old.action == "ota.legacy-reconcile" &&
                old.target.find(" identitySha256=") == std::string::npos, "未留下丙的旧短行");
        auto wrong = old;
        wrong.target = replaceOnce(old.target, occurrence(3), occurrence(7));
        put(f.log, replaceOnce(log, audited(old), audited(wrong)));
        f.unchanged(path);
        put(f.log, log);
        const auto intentC = staging / ("ota_job_" + third + ".json");
        const auto bytes = get(intentC);
        fs::remove(intentC);
        f.unchanged(path);
        put(intentC, bytes);
    }
    auto failure = rows[start+1];
    for (auto bad : {std::string(), audited(failure) + audited(failure)}) {
        put(f.log, replaceOnce(log, audited(failure), bad));
        f.unchanged(path);
    }
    failure.ticketId = b.ticketId;
    put(f.log, replaceOnce(log, audited(rows[start+1]), audited(failure)));
    f.unchanged(path);
    put(f.log, log);
    put(pathA, replaceOnce(original, a.signature, b.signature));
    f.unchanged(path);
    put(pathA, original);
    // 另一笔与甲具有相同票据、操作员和包，短号行不再能唯一归属。
    auto duplicate = a;
    duplicate.jobId = duplicate.uploadId = prefix + "4";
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
    const auto migrated = get(f.log);
    put(path, raw);
    f.closed(second);
    f.oneMigration(second);
    f.query(first, "failed");
    require(get(f.log) == migrated && migrated.compare(0, log.size(), log) == 0 &&
            (!shared || get(pathC) == originalC), "丙旧行、旧作业变化或乙重复审计");
    require(get(pathA) == original && get(status) == stopped && !fs::exists(intent) &&
            AuditLog(f.log).since(0, 100).size() == rows.size() + 1, "甲被重装或重复迁移");
}
}
