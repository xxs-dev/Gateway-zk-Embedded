#include "edge_gateway/hal/bridge/ota.hpp"
#include "edge_gateway/hal/linux/locks.hpp"
#include "ota_records.hpp"
#include "live_services.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>

namespace edge_gateway::hal::bridge {
namespace {

using records::witnesses;
using records::staging;

LinuxLedger ledger() {
    return {"/var/lib/edge-gateway-hal", []() -> std::optional<std::chrono::system_clock::time_point> {
        // 见证方在本次开机的 /run 下发短期有效的单调时间上限。
        Fields clock(contents(trustedFile(witnesses, "time.conf").number, 1024));
        clock.exact({"validUntilMs"});
        auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto until = clock.number("validUntilMs");
        if (now < 0 || until <= static_cast<Generation>(now) || until - now > 60000) return {};
        return std::chrono::system_clock::now();
    }};
}

// 把文件拷入无目录项、只保留只读描述符的快照。后续重命名和原地覆写都不影响消费端。
std::string descriptor(int fd) {
    return "/proc/" + std::to_string(getpid()) + "/fd/" + std::to_string(fd);
}

File snapshot(int source, const std::string& directory) {
    auto dir = linux_detail::directoryAt(directory, false, 0);
    File output(openat(dir.number, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0400));
    require(output && !lseek(source, 0, SEEK_SET), "无法创建只读快照");
    char buffer[65536];
    ssize_t count;
    while ((count = ::read(source, buffer, sizeof buffer)) > 0)
        require(write(output.number, buffer, count) == count, "写入快照失败");
    File pinned(open(descriptor(output.number).c_str(), O_RDONLY | O_CLOEXEC));
    require(count == 0 && pinned && linux_detail::sameFile(pinned.number, output.number), "固定物料失败");
    return pinned;
}

struct ReleaseLocks final : ExclusiveLocks {
    struct Borrowed final : LockHandle {
        std::shared_ptr<LockHandle> held;
        Protection protect(const Keys& keys, Generation current) const override {
            return held ? held->protect(keys, current) : nullptr;
        }
        void release() noexcept override { held.reset(); }
    };
    std::shared_ptr<LockHandle> held;
    Result<Lock> tryAcquire(const Keys& keys, Generation current) override {
        held = checked(LinuxFlockLocks().tryAcquire(keys, current));
        auto borrowed = std::make_unique<Borrowed>();
        borrowed->held = held;
        return Lock(std::move(borrowed));
    }
};

struct Artifact final : Dispatch {
    File file, approvalFile, publicKey, script, rollback, helper, guard, classification;
    std::shared_ptr<const LiveState> state;
    mutable ReleaseLocks release;
    File installer;
    std::vector<File> inherited;
    std::string id, original, classificationName;
    Artifact(const std::string& path, const std::string& name, const OtaConfig& config,
             const std::string& token) : approvalFile(trustedFile(installation, name)) {
        original = contents(approvalFile.number);
        const Fields fields(original);
        id = records::key(fields.at("job"), token);
        transaction = id;
        services = fields.at("services");
        classificationName = "package-" + fields.at("sha256") + ".conf";
        classification = trustedFile(installation, classificationName);
        // 解包可能耗时较长，脚本在首次改动前还要核对这两份独立记录。
        auto remember = [&](const std::string& entry, const File& record) {
            struct stat info{};
            require(linux_detail::component(entry) && !fstat(record.number, &info), "无法固定发布记录");
            installationFiles += "," + entry + ":" + std::to_string(info.st_dev) + ":" +
                std::to_string(info.st_ino) + ":" + linux_detail::sha256Hex(contents(record.number));
        };
        remember(name, approvalFile);
        remember(classificationName, classification);
        auto parent = std::filesystem::path(path).parent_path().string();
        file = snapshot(pin(path).number, parent);
        publicKey = snapshot(pin(config.signaturePublicKeyPath).number, parent);
        script = snapshot(pin(config.applyScript).number, parent);
        rollback = pin("/opt/modbus-gateway/bin/ota-rollback.sh");
        guard = pin("/opt/modbus-gateway/bin/runtime-upgrade-guard.py");
        helper = pin("/opt/modbus-gateway/bin/ota-health-result.py");
        installer = snapshot(pin("/opt/modbus-gateway/bin/ota-hal-install.py").number, parent);
        require(linux_detail::sha256Hex(contents(installer.number)) == fields.at("installerSha256"),
                "安装者与审批不符");
        // 在父进程中预留高位描述符，只有执行安装入口的子进程才取消自动关闭。
        for (int fd : {file.number, script.number, installer.number}) {
            inherited.emplace_back(fcntl(fd, F_DUPFD_CLOEXEC, 40));
            require(inherited.back().number >= 40, "无法交接安装快照");
            pass.push_back(inherited.back().number);
        }
        artifactPath = descriptor(file.number);
        scriptPath = descriptor(script.number);
        publicKeyPath = descriptor(publicKey.number);
        struct stat info{};
        require(!fstat(file.number, &info) && info.st_size > 0 &&
                static_cast<uint64_t>(info.st_size) == fields.number("size") &&
                linux_detail::sha256Hex(contents(publicKey.number)) == fields.at("publicKeySha256") &&
                linux_detail::sha256Hex(contents(script.number)) == fields.at("applySha256") &&
                contents(script.number).find("OTA_HAL_SNAPSHOT") != std::string::npos,
                "安装入口或签名物料与审批不符");
        check();
    }
    static File pin(const std::filesystem::path& path) {
        return trustedFile(path.parent_path().string(), path.filename().string());
    }
    void check() const {
        Fields fields(original);
        auto checkFile = [&](const File& fd, const std::string& name, const std::string& digest) {
            auto current = pin("/opt/modbus-gateway/bin/" + name);
            require(linux_detail::sameFile(current.number, fd.number) &&
                    linux_detail::sha256Hex(contents(current.number)) == fields.at(digest), "安装助手已变更");
        };
        checkFile(rollback, "ota-rollback.sh", "rollbackSha256");
        checkFile(guard, "runtime-upgrade-guard.py", "guardSha256");
        checkFile(helper, "ota-health-result.py", "healthSha256");
        require(contents(rollback.number).find("hal-upgrade.guard") != std::string::npos, "缺少开机恢复保护");
        auto record = trustedFile(installation, classificationName);
        Fields scope(contents(record.number));
        scope.exact({"sha256","package"});
        require(linux_detail::sameFile(record.number, classification.number) &&
                scope.at("sha256") == fields.at("sha256") && scope.at("package") == fields.at("package"),
                "包摘要与独立分类冲突");
    }
    void beforeExecute() const override {
        Fields fields(original);
        records::verifyBaseline(Fields(records::read("prepared-" + id)),
                                std::chrono::steady_clock::now() + std::chrono::seconds(5));
        auto now = trustedFile(installation, "approval-" + fields.at("job") + ".conf");
        check();
        auto site = inspectInstallation().detectBoard();
        require(linux_detail::sameFile(now.number, approvalFile.number) && contents(now.number) == original &&
                site.device == fields.at("device") && state->generation(site.device) == site.generation &&
                release.held->holds("gateway-release", site.generation), "下发前审批、绑定或发布锁已失效");
        records::save("handoff-" + id, records::read("consumed-" + id) + installationFiles + "\n" +
                      linux_detail::sha256Hex(records::read("confirmed.conf")) + "\n");
        records::save("executing-" + id, records::read("consumed-" + id));
        // 安装者自行重新取得两把发布锁，锁内重采并核对交接记录。
        release.held.reset();
    }
};

struct Source final : ReleaseSource {
    OtaHalBridge::Resample read;
    LinuxReleaseStore store;
    std::uint64_t sequence = 0;
    bool dispatched = false;

    Source(OtaHalBridge::Resample read, LinuxLedger ledger) : read(std::move(read)), store(std::move(ledger)) {}

    Result<CommittedChange> lookup(const ChangeKey& key) const override { return store.lookup(key); }

    Result<ReleaseSample> sample(const LockHandle&) override {
        auto latest = read();
        latest.sequence = ++sequence;
        return latest;
    }

    struct Prepared final : PreparedChange {
        Source& owner;
        explicit Prepared(Source& owner) : owner(owner) {}
        Result<ReleaseSample> resampleExclusive() override {
            auto latest = owner.read();
            latest.sequence = owner.sequence;
            return latest;
        }
        Result<CommitReceipt> commitOnce(const ChangeIdentity& identity) override {
            // 首次持久变更是消费本次下发资格。中断后只能对账，不能再次执行脚本。
            auto receipt = owner.store.commitOnce(identity);
            owner.dispatched = receipt && receipt.value().outcome == CommitOutcome::AppliedFirst;
            return receipt;
        }
    };

    Result<std::unique_ptr<PreparedChange>> prepare(const LockHandle&, const ProtectedMaterial&,
                                                    std::uint64_t number) override {
        if (number != sequence) return Error{ErrorCode::StaleManifest, "OTA", "复采编号已变化"};
        return std::unique_ptr<PreparedChange>(new Prepared(*this));
    }
};

std::string approvalName(const std::string& job) {
    require(linux_detail::component(job), "升级任务编号无效");
    return "approval-" + job + ".conf";
}

Approval approval(const Fields& fields) {
    fields.exact({"job","machine","device","vendor","product","carrierRevision","wiringRevision",
                  "generation","profileSha256","sha256","source","sourceOrder","target","targetOrder","layout",
                  "approvalId","approved","stage","mode","role","independent","package","revision","services",
                  "packageType","size","preservesGuard","privilegedChannelBlocked","legacyInventory",
                  "classifiedLegacy","publicKeySha256","applySha256","rollbackSha256","healthSha256","guardSha256","installerSha256","ownerSha256"});
    require(fields.number("size") > 0 && fields.number("revision") > 0 && fields.flag("classifiedLegacy") && fields.flag("approved") &&
            fields.flag("independent"), "缺少独立审批或版本号");
    fields.flag("legacyInventory");
    Approval result;
    result.stage = Stage::OtaUpdate;
    result.mode = ReleaseMode::AllInOne;
    result.role = Role::Legacy;
    result.device = fields.at("device");
    result.board = fields.board();
    result.generation = fields.number("generation");
    result.profileDigest = fields.at("profileSha256");
    result.packageDigest = fields.at("sha256");
    result.source = {fields.at("source"), fields.number("sourceOrder")};
    result.target = {fields.at("target"), fields.number("targetOrder")};
    result.layout = fields.at("layout");
    result.approvalId = fields.at("approvalId");
    result.trusted = fields.at("approved") == "yes" && fields.at("stage") == "ota" &&
                     fields.at("mode") == "all-in-one" && fields.at("role") == "legacy";
    result.independent = fields.at("independent") == "yes";
    result.originalLegacyPackage = fields.at("package") == "original-legacy";
    require(result.originalLegacyPackage || fields.at("package") == "board-bound", "未知的适用范围");
    return result;
}

// 旧脚本会跳过不认识的名字。审批和验收都只接受脚本实际会重启的单元。
void requireServices(const Keys& services) {
    static const Keys standalone{"ky-ems.service"};
    static const Keys templates{"modbus-rtu", "dlt645-driver", "dio-driver", "can-driver", "compute-engine",
                                "ems-cluster", "agc-avc", "event-engine", "local-display", "local-kiosk",
                                "camera-service", "mqtt-driver", "mqtt-forwarder", "system-monitor", "mqtt-tls-tunnel"};
    require(!services.empty() && services.size() <= 64, "审批的重启集合为空或过大");
    for (const auto& unit : services) {
        if (standalone.count(unit)) continue;
        auto split = unit.find('@');
        require(unit.size() <= 128 && linux_detail::component(unit) && split != std::string::npos &&
                templates.count(unit.substr(0, split)) && unit.find('@', split + 1) == std::string::npos &&
                unit.size() > split + 9 && unit.substr(unit.size() - 8) == ".service",
                "升级脚本不会重启该服务 " + unit);
    }
}

void requireEntry(const Fields& fields, const OtaRequest& job, const std::string& machine) {
    require(job.packageType == "full" || job.packageType == "config", "包型尚无专用生效证明");
    requireServices(fields.list("services"));
    require(validMachineCode(machine) && fields.at("job") == job.jobId && fields.at("machine") == machine &&
            fields.at("packageType") == job.packageType && fields.number("size") == job.size &&
            fields.at("target") == job.version && fields.at("layout") == "/opt/modbus-gateway" &&
            fields.at("preservesGuard") == "yes" && fields.at("privilegedChannelBlocked") == "yes",
            "任务、业务身份、版本、布局或入口保护与独立审批不符");
}

std::string restartFile(const std::string& id) {
    return contents(trustedFile(records::root, id + "-restart_services.txt").number, 65536);
}
}

void records::validateFrozen(const std::string& frozen) {
    const auto split = frozen.find("\ntoken=");
    require(split != std::string::npos, "冻结记录缺少任务标识");
    Fields baseline(frozen);
    const auto original = frozen.substr(0, split + 1);
    Fields fields(original);
    auto approved = approval(fields);
    require(approved.validFor(fields.at("job")) && fields.at("mode") == "all-in-one" &&
            fields.at("role") == "legacy" && recordedMachineCode(fields.at("machine")), "冻结审批不完整");
    const auto services = fields.list("services");
    requireServices(services);
    std::string expected = original + "token=" + baseline.at("token") + "\napprovalSha256=" +
        linux_detail::sha256Hex(original) + "\n";
    for (const auto& unit : services)
        expected += "previous." + unit + "=" + baseline.at("previous." + unit) + "\n";
    require(expected == frozen, "冻结启动依据已损坏");
}

void OtaHalBridge::validateEntry(const OtaConfig& config, const OtaRequest& job) {
    require(validMachineCode(job.machineCode), "机器码格式无效");
    for (const auto& value : {job.jobId, job.version})
        require(!value.empty() && value.size() <= 128 && value.front() != '.' && value.find("..") == std::string::npos &&
                value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
                    std::string::npos, "任务编号或版本格式无效");
    for (auto directory : {config.stagingDir, config.downloadDir, config.backupDir})
        require(bool(linux_detail::directoryAt(directory, false, 0)), "安装根目录不可信 " + directory);
    require(!records::exists("hal-pending"), "上次安装仍受限");
    if (records::exists("hal-upgrade.guard"))
        require(records::read("hal-upgrade.guard") == "restricted\n", "常驻保护异常");
    require(config.packageType == "tar.gz" || config.packageType == "zip" || config.packageType == "tgz",
            "安装包扩展名不可验收");
    require(config.requireSignature && config.checksumRequired && !job.signature.empty() &&
            job.sha256.size() == 64 && job.size && config.stagingDir == staging &&
            config.downloadDir == "/opt/modbus-gateway/ota/downloads" &&
            config.backupDir == "/opt/modbus-gateway/ota/backup" &&
            config.signaturePublicKeyPath == "/etc/modbus-gateway/ota.pub" &&
            config.applyScript == "/opt/modbus-gateway/bin/ota-apply.sh",
            "仅允许签名、摘要、大小和旧式受信入口完整的升级");
    auto site = inspectInstallation().detectBoard();
    Fields fields(contents(trustedFile(installation, approvalName(job.jobId)).number));
    auto approved = approval(fields);
    auto digest = job.sha256;
    std::transform(digest.begin(), digest.end(), digest.begin(), [](unsigned char c) { return std::tolower(c); });
    requireEntry(fields, job, job.machineCode);
    require(digest.find_first_not_of("0123456789abcdef") == std::string::npos, "摘要格式不正确");
    Fields classification(contents(trustedFile(installation, "package-" + digest + ".conf").number));
    classification.exact({"sha256","package"});
    require(classification.at("sha256") == digest && classification.at("package") == fields.at("package"),
            "包摘要与独立分类冲突");
    require(approved.validFor(job.jobId) && approved.board == site.board && approved.independent &&
            approved.packageDigest == digest && fields.at("classifiedLegacy") == "yes" &&
            (!approved.originalLegacyPackage || fields.at("legacyInventory") == "yes") &&
            approved.generation == site.generation && approved.profileDigest == site.digest &&
            approved.device == site.device && (!approved.originalLegacyPackage || site.strongIdentity()),
            "升级包未获本机、本板型和本代次的独立批准");
    require(confirmed() == approved.source, "来源版本或顺序与已确认记录不符");
}

void OtaHalBridge::checkOwner(const std::string& job, const std::string& token) {
    const auto id = records::key(job, token);
    auto site = inspectInstallation();
    auto live = site.detectBoard();
    auto original = contents(trustedFile(installation, approvalName(job)).number);
    Fields fields(original);
    auto approved = approval(fields);
    auto frozen = records::read("prepared-" + id);
    Fields baseline(frozen);
    require(approved.validFor(job) && approved.device == live.device && approved.board == live.board &&
            approved.generation == live.generation && approved.profileDigest == live.digest &&
            fields.at("job") == job && baseline.at("token") == token &&
            baseline.at("approvalSha256") == linux_detail::sha256Hex(original) &&
            frozen.compare(0, original.size(), original) == 0 && confirmed() == approved.source &&
            records::read("executing-" + id) == linux_detail::sha256Hex(frozen) + "\n" &&
            checked(LinuxReleaseStore(ledger()).lookup({live.device, Stage::OtaUpdate, job})).identity.approval == approved,
            "执行者复核审批、设备或代次失败");
    checked(live.boundProfile());
}

void OtaHalBridge::commitDispatch(const Resample& read, ExclusiveLocks& locks, const LinuxLedger& book) {
    LinuxAuditJournal journal(book);
    Source source(read, book);
    auto initial = read();
    auto ticket = checked(ReleaseTicket::begin(initial.request, locks, journal, source));
    checked(ticket.applyFirst());
    require(source.dispatched, "该事务已下发，禁止重复执行");
}

void OtaHalBridge::recover(const ChangeIdentity& expected, const LinuxLedger& book) {
    LinuxAuditJournal journal(book);
    checked(recoverFirstChangeAudit(expected, LinuxReleaseStore(book), journal));
}

std::shared_ptr<const Dispatch> OtaHalBridge::authorize(
                             const OtaConfig& config, const OtaRequest& job, const std::string& machine,
                             const std::string& path, const std::string& token, const Verify& verify) {
    validateEntry(config, job);
    const auto name = approvalName(job.jobId);
    auto material = std::make_shared<Artifact>(path, name, config, token);
    auto& pinned = material->approvalFile;
    const auto& original = material->original;
    require(contents(pinned.number) == original, "固定物料时审批已变更");
    auto installationState = inspectInstallation();
    material->state = installationState.state;
    material->installationFiles = installationState.installationFiles() + material->installationFiles;
    Fields prepared(original);
    requireEntry(prepared, job, machine);
    require(confirmed() == approval(prepared).source, "来源版本或顺序与已确认记录不符");
    verify(*material);
    records::freeze(prepared, original, token);
    commitDispatch([&] {
        auto site = inspectInstallation();
        auto current = trustedFile(installation, name);
        require(linux_detail::sameFile(current.number, pinned.number) && contents(current.number) == original,
                "升级审批已变更");
        Fields fields(original);
        requireEntry(fields, job, machine);
        ReleaseSample sample;
        auto& request = sample.request;
        request.approval = approval(fields);
        sample.revision = fields.number("revision");
        request.detected = checked(detect(site.evidence, {site.record}, site.binding, material->state));
        sample.binding = site.binding;
        sample.records = {site.record};
        sample.evidence = site.evidence;
        request.task = job.jobId;
        request.stage = Stage::OtaUpdate;
        request.entry = Entry::LegacyUpdater;
        request.layout = fields.at("layout");
        request.trustedEntry = request.privilegedChannelBlocked = request.preservesGuard = true;
        request.legacyInventoryApproved = fields.at("legacyInventory") == "yes";
        request.deployment = site.deployment;
        request.installedMode = site.deployment.mode;
        auto& package = request.material;
        package.target = {job.version, request.approval.target.order};
        package.digest = job.sha256;
        std::transform(package.digest.begin(), package.digest.end(), package.digest.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        package.protectedHandle = material;
        // 适用范围由独立的原包摘要审批给出，旧签名没有覆盖板型字段。
        if (!request.approval.originalLegacyPackage) package.board = request.approval.board;
        material->check();
        request.running = confirmed();
        package.signatureVerified = true;
        return sample;
    }, material->release, ledger());
    records::save("consumed-" + material->id, linux_detail::sha256Hex(records::read("prepared-" + material->id)) + "\n");
    if (!records::exists("hal-upgrade.guard")) records::save("hal-upgrade.guard", "restricted\n");
    return material;
}

void OtaHalBridge::checkServices(const std::string& manifest, const Keys& expected, Generation generation,
                                 const LinuxSystemdProbe& probe) {
    requireServices(expected);
    require(!manifest.empty() && manifest.back() == '\n', "重启清单为空或末行截断");
    Keys actual;
    std::istringstream lines(manifest);
    for (std::string unit; std::getline(lines, unit);) {
        require(!unit.empty(), "重启清单含空行");
        require(actual.insert(unit).second, "服务重启清单有重复项");
    }
    require(actual == expected, "重启集合为空或与独立审批不符");
    std::vector<ServiceStatus> states;
    for (const auto& unit : actual) states.push_back(checked(probe.query(unit, generation)));
    for (const auto& status : states)
        require(status.readiness().ready(generation), "缺少本次 systemd 启动的业务就绪见证");
}

void OtaHalBridge::witness(const std::string& job, const std::string& token, const std::string& version,
                           const std::string& machine, const std::string& health,
                           const std::function<void()>& syncVersions, bool settleOnly) {
    const auto id = records::key(job, token);
    auto frozen = records::read("prepared-" + id);
    Fields baseline(frozen);
    auto record = trustedFile(installation, approvalName(job));
    auto original = contents(record.number);
    Fields fields(original);
    auto approved = approval(fields);
    auto site = inspectInstallation().detectBoard();
    auto release = checked(LinuxFlockLocks().tryAcquire({"gateway-release"}, site.generation));
    require(baseline.at("approvalSha256") == linux_detail::sha256Hex(original) &&
            baseline.at("revision") == fields.at("revision") && baseline.at("token") == token &&
            recordedMachineCode(machine) && fields.at("job") == job && fields.at("machine") == machine &&
            baseline.at("machine") == machine && approved.target.name == version &&
            approved.generation == site.generation && approved.device == site.device &&
            approved.board == site.board && approved.profileDigest == site.digest &&
            records::read("executing-" + id) == linux_detail::sha256Hex(frozen) + "\n",
            "健康确认与冻结审批不符");
    const auto committed = checked(LinuxReleaseStore(ledger()).lookup({site.device, Stage::OtaUpdate, job}));
    require(committed.identity.approval == approved, "健康确认缺原审批记录");
    auto active = [&] {
        require(contents(trustedFile(staging, "ota_active_job.txt").number) == "jobId=" + job + "\ntoken=" + token + "\n" &&
                contents(trustedFile(staging, "health_" + job + ".txt").number) == health &&
                contents(trustedFile(installation, approvalName(job)).number) == original &&
                release->holds("gateway-release", site.generation), "任务、健康记录、审批或发布锁已变化");
        checked(site.boundProfile());
    };
    active();
    const auto next = records::body(approved.target, site.device, id);
    const auto healthHash = linux_detail::sha256Hex(health);
    std::string proof = next + "job=" + job + "\ntoken=" + token + "\nmachine=" + machine +
        "\nfrozen=" + linux_detail::sha256Hex(frozen) + "\nhealth=" + healthHash +
        "\nsequence=" + std::to_string(committed.first.eventId) + "\nlaunches=";
    auto current = confirmed();
    const bool finishing = records::exists("promoted-" + id) || records::exists("completed-" + id);
    require(records::read("hal-upgrade.guard") == "restricted\n" &&
            (records::exists("hal-pending") ? records::read("hal-pending") ==
                "transaction=" + id + "\nfrozen=" + linux_detail::sha256Hex(frozen) + "\n" : finishing),
            "验收缺少受限事务");
    // 限制已解除时只能补完成记录。限制仍在且尚未完成时，保留指针替换前的恢复路径。
    if (records::exists("completed-" + id) || !records::exists("hal-pending"))
        require(records::read("confirmed.conf") == next, "已完成事务不得再次替换版本指针");
    const auto healthy = "healthy-" + id;
    if (!records::exists(healthy)) {
        require(validMachineCode(machine) && !settleOnly && !records::exists("accepted-" + id) && current == approved.source,
                "缺少已提交见证或验收时源版本已变化");
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        LiveServices live;
        std::map<ServiceId, std::string> launches;
        auto probe = LinuxSystemdProbe::until(deadline, [&](const ServiceId& unit) {
            Fields ready(contents(trustedFile(witnesses, "ready-" + unit).number, 4096));
            ready.exact({"job","token","unit","machine","version","generation","previousInvocation","invocation","ready"});
            const auto& invocation = ready.at("invocation");
            const auto& previous = ready.at("previousInvocation");
            require(ready.at("job") == job && ready.at("token") == token && ready.at("unit") == unit &&
                    ready.at("machine") == machine && ready.at("version") == version && previous != invocation &&
                    previous == baseline.at("previous." + unit) && ready.flag("ready") &&
                    launches.emplace(unit, invocation).first->second == invocation, "业务见证未证明本次重启成功");
            return ServiceWitness{unit, invocation, ready.number("generation"),
                                  std::make_shared<LaunchCredential>(invocation)};
        });
        auto manifest = restartFile(id);
        checkServices(manifest, baseline.list("services"), site.generation, probe);
        live.bind(launches, deadline);
        checkServices(manifest, baseline.list("services"), site.generation, probe);
        require(manifest == restartFile(id) && std::chrono::steady_clock::now() < deadline, "清单变化或验收超时");
        active();
        std::string results;
        for (const auto& item : launches) results += item.first + "=" + item.second + "\n";
        proof += linux_detail::sha256Hex(results) + "\n";
        live.check();
        if (!records::exists("launches-" + id)) records::save("launches-" + id, results);
        require(records::read("launches-" + id) == results, "原启动证据已变化");
        // 以暂存证明的原子链接为见证时点。整个集合的退出与撤销事件直到链接后仍保留在句柄上。
        records::save(healthy, proof, false, [&] { live.check(); });
        live.check();
        require(records::read(healthy) == proof, "健康证明回读失败");
        active();
        const auto receipt = "transaction=" + id + "\nevent=" + std::to_string(committed.first.eventId) +
            "\nproof=" + linux_detail::sha256Hex(proof) + "\n";
        records::save("accepted-" + id, receipt, false, [&] { live.check(); });
    } else {
        // 重入只能使用已有回执的证明。中断遗留的暂存文件不能补签。
        auto saved = records::validateProof(id, false);
        require(saved == proof + linux_detail::sha256Hex(records::read("launches-" + id)) + "\n", "原健康证明不符");
        proof = saved;
    }
    require(records::validateProof(id, false) == proof, "提交证明回读不符");
    active();
    if (current == approved.source) records::save("confirmed.conf", next, true);
    require(records::read("confirmed.conf") == next, "版本已被其他事务晋升");
    syncVersions();
    records::finishPending(id);
}

}
