#include "legacy_fixture.hpp"
#include <cstdlib>
#include "../../../src/maintenance_v2/v2_legacy_ota.hpp"

namespace workflow::legacy_tests {
namespace {
// 普通用户创建的命名空间只能映射一个用户，无法把临时文件交给第二个用户。
// 仅在显式要求且内核拒绝这个编号时，给指定文件的状态查询注入非受信属主。
struct ForeignOwner {
    struct stat original{};
    bool observed = false;
};
thread_local ForeignOwner* foreignOwner = nullptr;

int inspectOwner(int result, struct stat* info) {
    if (!result && foreignOwner && info->st_dev == foreignOwner->original.st_dev &&
        info->st_ino == foreignOwner->original.st_ino) {
        info->st_uid = 1001;
        foreignOwner->observed = true;
    }
    return result;
}

extern "C" int __real_fstat(int, struct stat*);
extern "C" int __wrap_fstat(int fd, struct stat* info) {
    return inspectOwner(__real_fstat(fd, info), info);
}
#ifdef _STAT_VER
extern "C" int __real___fxstat(int, int, struct stat*);
extern "C" int __wrap___fxstat(int version, int fd, struct stat* info) {
    return inspectOwner(__real___fxstat(version, fd, info), info);
}
#endif

void checkForeignOwner(const fs::path& path, const std::function<void()>& verify) {
    if (!chown(path.c_str(), 1001, -1)) {
        verify();
        require(!chown(path.c_str(), 0, -1), "无法恢复测试属主");
        return;
    }
    const auto unavailable = errno == EINVAL;
    const auto singleUser = std::getenv("HAL_TEST_SINGLE_UID");
    require(unavailable && singleUser && std::string(singleUser) == "1", "无法变更测试属主");
    ForeignOwner owner;
    require(!lstat(path.c_str(), &owner.original) && owner.original.st_uid == 0, "测试文件初始属主不符");
    struct Reset { ~Reset() { foreignOwner = nullptr; } } reset;
    foreignOwner = &owner;
    verify();
    require(owner.observed, "未核对指定文件的模拟属主");
    std::cerr << "单用户夹具已核对模拟非受信属主" << std::endl;
}

enum class Fault { openJobs, readJobs, inspect, readPending };
struct ReadError {
    Fault fault;
    std::string name;
    struct stat target{};
    bool hit = false;
    bool skipped = false;

    bool matches(int fd) const {
        struct stat actual{};
        return !hit && !fstat(fd, &actual) && actual.st_dev == target.st_dev && actual.st_ino == target.st_ino;
    }

    void fail() {
        hit = true;
        errno = EIO;
    }
};
thread_local ReadError* injecting = nullptr;

// 只让指定待验收文件的实际读取失败，状态查询和打开仍成功。
extern "C" ssize_t __real_read(int, void*, size_t);
extern "C" ssize_t __wrap_read(int fd, void* data, size_t size) {
    if (injecting && injecting->fault == Fault::readPending && injecting->matches(fd)) {
        injecting->fail();
        return -1;
    }
    return __real_read(fd, data, size);
}

extern "C" DIR* __real_fdopendir(int);
extern "C" DIR* __wrap_fdopendir(int fd) {
    if (injecting && injecting->fault == Fault::openJobs && injecting->matches(fd)) {
        injecting->fail();
        return nullptr;
    }
    return __real_fdopendir(fd);
}

extern "C" dirent* __real_readdir(DIR*);
extern "C" dirent* __wrap_readdir(DIR* stream) {
    if (!injecting || injecting->fault != Fault::readJobs || !injecting->matches(dirfd(stream)))
        return __real_readdir(stream);
    // 让除甲以外的目录项都先返回，再模拟读取最后一项失败，不依赖文件系统的排列顺序。
    while (auto* entry = __real_readdir(stream)) {
        if (entry->d_name != injecting->name) return entry;
        injecting->skipped = true;
    }
    if (injecting->skipped) injecting->fail();
    return nullptr;
}

bool failStat(int fd, const char* name, int flags) {
    if (!injecting || injecting->fault != Fault::inspect || !(flags & AT_SYMLINK_NOFOLLOW) ||
        injecting->name != name || !injecting->matches(fd)) return false;
    injecting->fail();
    return true;
}

extern "C" int __real_fstatat(int, const char*, struct stat*, int);
extern "C" int __wrap_fstatat(int fd, const char* name, struct stat* info, int flags) {
    return failStat(fd, name, flags) ? -1 : __real_fstatat(fd, name, info, flags);
}

#ifdef _STAT_VER
// 旧版 glibc 在开启优化时会将 fstatat 内联为带版本参数的入口。
extern "C" int __real___fxstatat(int, int, const char*, struct stat*, int);
extern "C" int __wrap___fxstatat(int version, int fd, const char* name, struct stat* info, int flags) {
    return failStat(fd, name, flags) ? -1 : __real___fxstatat(version, fd, name, info, flags);
}
#endif

void blocked(Fixture& f, const std::string& id, ReadError* fault = nullptr) {
    const auto path = f.store.jobDirectory(id) + "/job.json";
    const auto job = get(path), log = get(f.log);
    injecting = fault;
    f.query(id, "health-check");
    injecting = nullptr;
    require(!fault || fault->hit, "未触发指定读取故障");
    require(get(path) == job && get(f.log) == log, "查询时改写乙或审计");
}

void readError(Fixture& f, const std::string& id, const fs::path& target, const std::string& name, Fault fault) {
    ReadError error{fault, name};
    require(!stat(target.c_str(), &error.target), "缺少要注入故障的目录或文件");
    blocked(f, id, &error);
}

void ambiguous(Fixture& f, const OtaJobRecord& a, OtaJobRecord b) {
    // 乙缺受理行，调整成与甲共用票据、操作员和包。即使乙的签名不对也不能借甲的行结案。
    const auto path = f.store.jobDirectory(b.jobId) + "/job.json";
    const auto intent = staging / ("ota_job_" + b.jobId + ".json");
    const auto audit = staging / ("ota_reconcile_" + b.jobId + ".json");
    const auto raw = get(path), bytes = get(intent), receipt = get(audit);
    b.ticketId = a.ticketId;
    b.operatorName = a.operatorName;
    b.sha256 = a.sha256;
    b.size = a.size;
    b.version = a.version;
    require(a.ticketId == "shared" && a.packageType == b.packageType && b.version == "v1", "共票包不一致");
    put(intent, replaceOnce(replaceOnce(bytes, R"("version":"v0")", R"("version":"v1")"), "/v0.", "/v1."));
    put(audit, replaceOnce(receipt, R"("version":"v0")", R"("version":"v1")"));
    OtaStatus status;
    require(OtaService(f.config).readFinal(b.jobId, b.machineCode, occurrence(2), status) &&
            status.stage == "completed", "共票乙缺同步终态");
    signOld(b);
    const auto peer = f.store.jobDirectory(a.jobId) + "/job.json";
    const auto saved = get(peer);
    std::string error;
    for (const auto& signature : {b.signature, a.signature}) {
        b.signature = signature;
        require(f.store.saveJob(b, &error), error);
        for (auto fault : {Fault::openJobs, Fault::readJobs, Fault::inspect}) {
            readError(f, b.jobId, f.store.jobsDir(), a.jobId, fault);
            blocked(f, b.jobId);
        }
        // 每次只改甲的一个字段。即使改成另一个合法值，甲原来的失败行也不能由同步成功的乙解释。
        auto corrupt = [&](const std::string& key, const std::string& value, const std::vector<std::string>& changes) {
            const auto field = quote(key) + ":" + quote(value);
            put(peer, replaceOnce(saved, field + ",", ""));
            blocked(f, b.jobId);
            for (const auto& bad : changes) {
                put(peer, replaceOnce(saved, field, quote(key) + ":" + bad));
                blocked(f, b.jobId);
            }
            put(peer, saved);
            blocked(f, b.jobId);  // 还原后仍有两个可能的归属。
        };
        auto digest = a.sha256;
        digest.front() = digest.front() == '0' ? '1' : '0';
        corrupt("packageType", a.packageType, {"null", "42", "false", "[]", "{}", quote(""), quote("FULL"),
                                               quote("other"), quote("config")});
        corrupt("sha256", a.sha256, {"null", "42", "false", "[]", "{}", quote(""), quote(std::string(63, '0')),
            quote(std::string(65, 'a')), quote(std::string(64, 'A')), quote(std::string(63, '0') + "g"), quote(digest)});
        corrupt("ticketId", a.ticketId, {"null", "42", quote(""), quote("other-ticket")});
        corrupt("operator", a.operatorName, {"null", "42", quote("other-user")});
        corrupt("version", a.version, {"null", "42", quote("v2")});
        corrupt("jobId", a.jobId, {"null", "42", quote(b.jobId)});
        corrupt("machineCode", a.machineCode, {"null", "42", quote("")});
    }
    put(path, raw);
    put(intent, bytes);
    put(audit, receipt);
}

// 丙的短迁移行、终态和令牌均正确。只改变工作目录，检查乙不能借矛盾的旧证据结案。
void migrationFiles(Fixture& f, const std::string& third, const std::string& second, bool synchronous) {
    const auto work = staging / third;
    const auto health = work / "health_pending.txt", applied = work / "applied_state_pending.txt";
    const auto prefix = "jobId=" + third + "\nversion=v0\n";
    const auto pending = prefix + "token=" + occurrence(3) + "\n";
    const auto artifact = prefix + "artifact=" + f.config.downloadDir + "/v0." +
        (synchronous ? "kyscada" : f.config.packageType) + "\n";
    // 每种合法现场都从同一份旧账开始，确认只追加一条，再还原乙和审计供下一个反例使用。
    const auto path = f.store.jobDirectory(second) + "/job.json";
    const auto job = get(path), log = get(f.log);
    auto accepted = [&] {
        const auto before = get(f.log);
        f.closed(second);
        f.oneMigration(second);
        const auto after = get(f.log);
        require(after.compare(0, before.size(), before) == 0 && after.size() > before.size() &&
                after.find('\n', before.size()) == after.size() - 1, "乙未按原文追加单行");
        put(path, job);
        put(f.log, log);
    };
    accepted();
    // 丙的旧意图未记包大小，不能用它掩盖作业中损坏的大小字段。
    const auto peer = f.store.jobDirectory(third) + "/job.json";
    const auto saved = get(peer);
    for (const auto& bad : {"", R"("size":null,)", R"("size":"123",)", R"("size":0,)"}) {
        put(peer, replaceOnce(saved, R"("size":123,)", bad));
        blocked(f, second);
    }
    // 旧票据可以不指定操作员，作业和对应的末行同时记为空字符串时仍能唯一归属。
    auto row = AuditLog(f.log).since(0, 100).back();
    const auto last = audited(row);
    put(peer, replaceOnce(saved, R"("operator":"same-user")", R"("operator":"")"));
    row.operatorName.clear();
    put(f.log, replaceOnce(log, last, audited(row)));
    accepted();
    put(peer, saved);
    readError(f, second, staging, third, Fault::inspect);
    fs::create_symlink("/run", work);
    blocked(f, second);
    fs::remove(work);
    fs::create_directory(work);
    fs::permissions(work, fs::perms::others_write, fs::perm_options::add);
    blocked(f, second);
    fs::permissions(work, fs::perms::others_write, fs::perm_options::remove);
    checkForeignOwner(work, [&] { blocked(f, second); });
    for (const auto& file : {health, applied}) {
        readError(f, second, work, file.filename().string(), Fault::inspect);
        fs::create_symlink("/run/missing-pending", file);
        blocked(f, second);
        fs::remove(file);
        put(file, file == health ? pending : artifact);
        if (synchronous) {
            // 即使编号、令牌和路径都匹配，单独残留任意一种也与同步成功矛盾。
            blocked(f, second);
        } else {
            accepted();
            readError(f, second, file, "", Fault::readPending);
            fs::rename(file, work / "original");
            fs::create_symlink("original", file);
            blocked(f, second);
            fs::remove(file);
            fs::rename(work / "original", file);
            fs::create_hard_link(file, work / "alias");
            blocked(f, second);
            fs::remove(work / "alias");
            fs::permissions(file, fs::perms::group_write, fs::perm_options::add);
            blocked(f, second);
            fs::permissions(file, fs::perms::group_write, fs::perm_options::remove);
            checkForeignOwner(file, [&] { blocked(f, second); });
        }
        fs::remove(file);
    }
    if (synchronous) {
        // 去掉丙末尾的迁移行，仅保留它的受理行。这时无需证明同步成功，残留不应阻碍乙结案。
        put(f.log, replaceOnce(log, last, ""));
        f.admission(third);
        put(health, pending);
        accepted();
        blocked(f, second);
        fs::remove(health);
        return;  // 留下可信空目录，后面核对乙只结案一次。
    }
    put(applied, artifact);
    for (const auto& bad : {replaceOnce(pending, occurrence(3), occurrence(9)), replaceOnce(pending, third, second),
                            replaceOnce(pending, "version=v0", "version=v1"), pending + "extra\n"}) {
        put(health, bad);
        blocked(f, second);
    }
    put(health, pending);
    put(applied, replaceOnce(artifact, "/v0.", "/other."));
    blocked(f, second);
    put(applied, artifact);  // 异步保留两份正确原文，后续重入也应通过。
}

void pendingFiles(Fixture& f, const std::string& first, const std::string& second) {
    const auto work = staging / first;
    const auto health = work / "health_pending.txt", applied = work / "applied_state_pending.txt";
    fs::create_symlink("/run/missing-work", work);
    blocked(f, second);
    fs::remove(work);
    fs::create_directory(work);
    fs::permissions(work, fs::perms::group_write, fs::perm_options::add);
    blocked(f, second);
    fs::permissions(work, fs::perms::group_write, fs::perm_options::remove);
    for (const auto& file : {health, applied}) {
        put(file, "pending");
        blocked(f, second);
        fs::remove(file);
        fs::create_symlink("/run/missing-pending", file);
        blocked(f, second);
        fs::remove(file);
        readError(f, second, work, file.filename().string(), Fault::inspect);
    }
    put(health, "pending");
    put(applied, "pending");
    blocked(f, second);
    f.unchanged(f.store.jobDirectory(second) + "/job.json");
    fs::remove(health);
    fs::remove(applied);
}
}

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
        checkForeignOwner(key, [&] { f.unchanged(path); });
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

// 丙在旧版已凭健康结果或同步成功回执结案。按当年的格式保留短号、版本、令牌和摘要。
void shortMigration(Fixture& f, const std::string& id, const std::string& digest, const std::string& name) {
    const auto path = f.sample(id, occurrence(3), false, false, name.find("_sync_") == std::string::npos);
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
    const bool rolled = name.find("_rolled_") != std::string::npos;
    if (rolled || name.find("_unchanged_") != std::string::npos) {
        const auto health = staging / ("health_" + id + ".txt");
        const auto final = staging / ("ota_final_" + id + ".txt");
        put(health, replaceOnce(replaceOnce(get(health), "healthy", "failed"), "none",
                                rolled ? "succeeded" : "unchanged"));
        put(final, replaceOnce(get(final), "status=completed", "status=failed"));
        row.result = rolled ? "rolled-back" : "failed";
        put(path, replaceOnce(get(path), "completed", row.result));
    }
    put(f.log, audited(row));
}

// 乙始终用自己的有效签名。每个反例都核查查询和下一笔申请，不能靠验签失败挡住冲突。
void missingAdmission(Fixture& f, const OtaJobRecord& b, const AuditEntry& firstFailure, const std::string& third,
                      const AuditEntry* migration) {
    const auto path = f.store.jobDirectory(b.jobId) + "/job.json";
    const auto raw = get(path), log = get(f.log);
    auto append = [&](const AuditEntry& row) {
        require(AuditLog(f.log).append(row), "未能正常追加短号审计");
    };
    auto reject = [&] {
        blocked(f, b.jobId);
        f.unchanged(path);
        put(f.log, log);
    };
    auto accept = [&] {
        const auto before = get(f.log);
        f.closed(b.jobId);
        const auto after = get(f.log);
        require(after.compare(0, before.size(), before) == 0 && after.find('\n', before.size()) == after.size() - 1,
                "乙未按原文追加单行");
        put(path, raw);
        f.closed(b.jobId);
        f.oneMigration(b.jobId);
        require(get(f.log) == after, "重入时重复记账");
        put(path, raw);
    };
    OtaJobRecord owner = b;
    if (migration) require(f.store.loadJob(third, &owner), "缺丙原作业");
    AuditEntry failure;
    failure.action = "ota.job";
    failure.result = "failed";
    failure.transactionId = owner.jobId;
    failure.ticketId = owner.ticketId;
    failure.operatorName = owner.operatorName;
    failure.target = owner.packageType + " " + owner.version + " sha256=" + owner.sha256;
    append(failure);
    if (!migration || migration->result != "failed") {
        reject();
    } else {
        // 丙确实失败，短迁移和失败行可以相互印证，但任意一行重复都必须拒绝。
        const auto once = get(f.log);
        accept();
        put(f.log, once);
        append(failure);
        reject();
        append(failure);
        append(*migration);
        reject();
        auto conflict = *migration;
        conflict.result = "completed";
        put(f.log, replaceOnce(log, audited(*migration), audited(conflict)));
        append(failure);
        reject();
        failure.clientIp = "127.0.0.1";
        append(failure);
        reject();
    }
    if (migration) return;
    // 先留下乙的完整迁移行，恢复乙的待核状态，再追加同一条冲突失败行。
    accept();
    auto event = AuditLog(f.log).since(0, 100).back();
    append(failure);
    reject();
    // 单测审计入口。即使乙终态也是失败，只有失败行仍须单独核包，重入也一样。
    put(f.log, "");
    append(failure);
    event.result = "failed";
    bool proven = false, checked = false;
    AuditLog::LegacyEvidence evidence{failure.target, occurrence(2),
        [] { return std::vector<AuditLog::LegacyPeer>{}; }, [&] { checked = true; return proven; }};
    std::string error;
    for (bool reenter : {false, true}) {
        const auto before = get(f.log);
        checked = false;
        proven = false;
        require(!AuditLog(f.log).appendLegacy(event, evidence, &error) && checked && get(f.log) == before,
                "乙失败行代替了受理证明");
        proven = true;
        require(AuditLog(f.log).appendLegacy(event, evidence, &error) && (!reenter || get(f.log) == before),
                "乙真实失败未能单次结案");
        f.oneMigration(b.jobId);
    }
    put(f.log, log);
    // 保留甲原有的两行，只新增一条找不到作业的失败记录。
    auto orphan = firstFailure;
    orphan.ticketId = "unowned";
    append(orphan);
    reject();
    // 单独保留甲的失败行，仍能核实意图前失败。
    put(f.log, "");
    append(firstFailure);
    accept();
    put(f.log, log);
}

void failedPeer(Fixture& f, OtaRequest job, const std::string& name) {
    const bool both = name.find("_both_") != std::string::npos;
    const bool empty = name.find("_empty_") != std::string::npos;
    const bool overlap = name.find("_overlap_") != std::string::npos;
    const bool shared = overlap || name.find("_shared_") != std::string::npos;
    const bool synchronous = name.find("_sync_") != std::string::npos;
    const std::string prefix(100, 'a');
    const auto first = prefix + "1", second = prefix + "2";
    job.jobId = first;
    const auto third = prefix + "3";
    job.version = empty ? "" : (overlap ? "v0" : "v1");
    if (overlap) job.packageType = "config";
    if (shared) shortMigration(f, third, overlap ? job.sha256 : std::string(64, 'c'), name);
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
    if (name.find("scada_failed_missing_") == 0 || (shared && !both))
        missingAdmission(f, b, rows[start+1], third, shared ? &rows.back() : nullptr);
    if (name.find("scada_failed_shared_missing_") == 0) ambiguous(f, a, b);
    if (overlap) pendingFiles(f, first, second);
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
        if (!both) {
            // 丙的受理和失败行也用短号。只有确实失败的异步作业能解释一行，成功或已回退都不能解释。
            f.admission(third);
            auto failed = AuditLog(f.log).since(0, 100).back();
            failed.result = "failed";
            require(AuditLog(f.log).append(failed), "缺丙失败行");
            if (old.result == "failed") {
                const auto once = get(f.log);
                f.closed(second);
                f.oneMigration(second);
                put(path, raw);
                put(f.log, once);
                require(AuditLog(f.log).append(failed), "缺丙重复失败行");
            }
            blocked(f, second);
            put(f.log, log);
            // 丙是末行，只重算它的哈希，确保反例不会先被后续审计链拦下。
            wrong.result = old.result == "failed" ? "rolled-back" : "failed";
            put(f.log, replaceOnce(log, audited(old), audited(wrong)));
            blocked(f, second);
            put(f.log, log);
            put(pathC, replaceOnce(originalC, R"("finalStage":")" + old.result,
                                   R"("finalStage":")" + wrong.result));
            blocked(f, second);
            // 显式的错误类型不能退化成尚未记录的终态。
            put(pathC, replaceOnce(originalC, R"("finalStage":)" + quote(old.result), R"("finalStage":null)"));
            blocked(f, second);
            put(pathC, originalC);
            wrong = old;
            wrong.clientIp = "127.0.0.1";
            put(f.log, replaceOnce(log, audited(old), audited(wrong)));
            blocked(f, second);
            put(f.log, log);
            if (!synchronous) {
                const auto health = staging / ("health_" + third + ".txt");
                const auto saved = get(health);
                fs::remove(health);
                blocked(f, second);
                put(health, saved);
            }
            wrong = old;
        }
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
    // 通过正常追加生成完整审计链，带客户端地址的多余失败行也不能被忽略。
    for (const auto& address : {"", "127.0.0.1"}) {
        failure.clientIp = address;
        require(AuditLog(f.log).append(failure), "缺甲重复失败行");
        blocked(f, second);
        put(f.log, log);
    }
    failure.clientIp.clear();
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
    readError(f, second, f.store.jobsDir(), duplicate.jobId, Fault::inspect);
    blocked(f, second);
    f.unchanged(path);
    if (name.find("scada_failed_missing_") == 0) {
        // 没有甲的受理行时，单独一条失败行也不能在两笔同票同包的作业间任选归属。
        put(f.log, "");
        require(AuditLog(f.log).append(rows[start+1]), "缺甲单独失败行");
        blocked(f, second);
        f.unchanged(path);
        put(f.log, log);
    }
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
    if (shared && !overlap && !both) migrationFiles(f, third, second, synchronous);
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
