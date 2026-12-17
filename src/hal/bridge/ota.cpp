#include "edge_gateway/hal/bridge/ota.hpp"
#include "edge_gateway/hal/linux/locks.hpp"
#include "binding.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>

namespace edge_gateway::hal::bridge {
namespace {

constexpr char witnesses[] = "/run/gateway-station";
constexpr char staging[] = "/opt/modbus-gateway/ota/staging";

LinuxLedger ledger() {
    return {"/var/lib/edge-gateway-hal", []() -> std::optional<std::chrono::system_clock::time_point> {
        // 见证方在本次开机的 /run 下发短期有效的单调时间上限。
        Fields clock(contents(trustedFile(witnesses, "time.conf").number, 1024));
        auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto until = clock.number("validUntilMs");
        if (now < 0 || until <= static_cast<Generation>(now) || until - now > 60000) return {};
        return std::chrono::system_clock::now();
    }};
}

bool marker(const char* path) {
    struct stat info{};
    return !lstat(path, &info) || errno != ENOENT;
}

struct Artifact final : ProtectedMaterial {
    File file;
    File approvalFile, publicKey, script;
    std::shared_ptr<const LiveState> state;
    Lock dispatch;
    Artifact(const std::string& path, const std::string& name, const OtaConfig& config)
        : file(pin(path)), approvalFile(trustedFile(installation, name)),
          publicKey(pin(config.signaturePublicKeyPath)), script(pin(config.applyScript)) {}
    static File pin(const std::filesystem::path& path) {
        return trustedFile(path.parent_path().string(), path.filename().string());
    }
    void check(const std::string& path, std::uint64_t size) const {
        struct stat info{};
        require(linux_detail::sameFile(file.number, pin(path).number) && !fstat(file.number, &info) &&
                info.st_size > 0 && static_cast<std::uint64_t>(info.st_size) == size,
                "签名物料被替换或大小不符");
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
    static const Keys standalone{"gateway-services.service", "gateway-health-watchdog.service", "ky-ems.service"};
    static const Keys templates{"modbus-rtu", "dlt645-driver", "dio-driver", "can-driver", "compute-engine",
                                "ems-cluster", "agc-avc", "event-engine", "local-display", "local-kiosk",
                                "camera-service", "mqtt-driver", "mqtt-forwarder", "system-monitor", "mqtt-tls-tunnel"};
    require(!services.empty() && services.size() <= 64, "审批的重启集合为空或过大");
    for (const auto& unit : services) {
        if (standalone.count(unit)) continue;
        auto split = unit.find('@');
        require(linux_detail::component(unit) && split != std::string::npos &&
                templates.count(unit.substr(0, split)) && unit.find('@', split + 1) == std::string::npos &&
                unit.size() > split + 9 && unit.substr(unit.size() - 8) == ".service",
                "升级脚本不会重启该服务 " + unit);
    }
}

void requireEntry(const Fields& fields, const OtaRequest& job, const std::string& machine) {
    requireServices(fields.list("services"));
    require(fields.at("job") == job.jobId && fields.at("machine") == machine &&
            fields.at("packageType") == job.packageType && fields.number("size") == job.size &&
            fields.at("target") == job.version && fields.at("layout") == "/opt/modbus-gateway" &&
            fields.at("preservesGuard") == "yes" && fields.at("privilegedChannelBlocked") == "yes",
            "任务、业务身份、版本、布局或入口保护与独立审批不符");
}

std::string restartFile(const std::string& job) {
    return contents(trustedFile(std::string(staging) + "/" + job, "restart_services.txt").number, 65536);
}
}

void OtaHalBridge::validateEntry(const OtaConfig& config, const OtaRequest& job) {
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
    require(approved.validFor(job.jobId) && approved.board == site.board && approved.independent &&
            approved.packageDigest == digest && fields.at("classifiedLegacy") == "yes" &&
            (!approved.originalLegacyPackage || fields.at("legacyInventory") == "yes") &&
            !marker(stationStatePath) && !marker(stationConfigPath) && !marker(upsOwnerPath) &&
            approved.generation == site.generation && approved.profileDigest == site.digest &&
            approved.device == site.device && (!approved.originalLegacyPackage || site.strongIdentity()),
            "升级包未获本机、本板型和本代次的独立批准");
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

std::shared_ptr<const ProtectedMaterial> OtaHalBridge::authorize(
                             const OtaConfig& config, const OtaRequest& job, const std::string& machine,
                             const std::string& path, const Verify& verify) {
    validateEntry(config, job);
    const auto name = approvalName(job.jobId);
    auto material = std::make_shared<Artifact>(path, name, config);
    auto& pinned = material->approvalFile;
    const auto original = contents(pinned.number);
    auto installationState = inspectInstallation();
    material->state = installationState.state;
    LinuxFlockLocks locks;
    // 票据在提交后释放发布锁，另持有脚本下发锁直到旧入口返回。
    material->dispatch = checked(locks.tryAcquire({"ota-legacy-dispatch"}, installationState.binding.generation));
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
        auto& deployment = request.deployment;
        deployment.node = request.detected.device;
        deployment.generation = request.detected.generation;
        deployment.mode = request.installedMode = ReleaseMode::AllInOne;
        deployment.role = Role::Legacy;
        deployment.classifiedLegacy = fields.at("classifiedLegacy") == "yes";
        deployment.varLibStation = marker(stationStatePath);
        deployment.etcStation = marker(stationConfigPath);
        deployment.residualWitness = marker(upsOwnerPath);
        auto& package = request.material;
        package.target = {job.version, request.approval.target.order};
        package.digest = job.sha256;
        std::transform(package.digest.begin(), package.digest.end(), package.digest.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        package.protectedHandle = material;
        // 适用范围由独立的原包摘要审批给出，旧签名没有覆盖板型字段。
        if (!request.approval.originalLegacyPackage) package.board = request.approval.board;
        material->check(path, job.size);
        request.running = {verify(), request.approval.source.order};
        material->check(path, job.size);
        require(linux_detail::sameFile(material->publicKey.number, Artifact::pin(config.signaturePublicKeyPath).number) &&
                linux_detail::sameFile(material->script.number, Artifact::pin(config.applyScript).number) &&
                material->dispatch->holds("ota-legacy-dispatch", site.binding.generation),
                "公钥、脚本或下发锁已变化");
        package.signatureVerified = true;
        return sample;
    }, locks, ledger());
    return material;
}

void OtaHalBridge::checkServices(const std::string& manifest, const Keys& expected, Generation generation,
                                 const LinuxSystemdProbe& probe) {
    requireServices(expected);
    Keys actual;
    std::istringstream lines(manifest);
    for (std::string unit; std::getline(lines, unit);) {
        if (unit.empty()) continue;
        require(actual.insert(unit).second, "服务重启清单有重复项");
    }
    require(actual == expected, "重启集合为空或与独立审批不符");
    std::vector<ServiceStatus> states;
    for (const auto& unit : actual) states.push_back(checked(probe.query(unit, generation)));
    for (const auto& status : states)
        require(status.readiness().ready(generation), "缺少本次 systemd 启动的业务就绪见证");
}

void OtaHalBridge::confirm(const std::string& job, const std::string& token, const std::string& version) {
    auto record = trustedFile(installation, approvalName(job));
    Fields fields(contents(record.number));
    auto approved = approval(fields);
    auto site = inspectInstallation().detectBoard();
    require(!token.empty() && fields.at("job") == job && (version.empty() || approved.target.name == version) &&
            approved.generation == site.generation && approved.device == site.device &&
            approved.board == site.board && approved.profileDigest == site.digest, "健康确认与本次发布不符");
    const auto committed = checked(LinuxReleaseStore(ledger()).lookup({site.device, Stage::OtaUpdate, job}));
    require(committed.identity.approval == approved, "健康确认缺原审批记录");
    LinuxSystemdProbe probe({}, [&](const ServiceId& unit) {
        Fields ready(contents(trustedFile(witnesses, "ready-" + unit).number, 4096));
        auto invocation = ready.at("invocation");
        const auto& previous = ready.at("previousInvocation");
        require(ready.at("job") == job && ready.at("token") == token && ready.at("unit") == unit &&
                ready.at("version") == approved.target.name && previous != invocation &&
                previous.size() == 32 && previous.find_first_not_of("0123456789abcdef") == std::string::npos &&
                previous.find_first_not_of('0') != std::string::npos &&
                ready.at("ready") == "yes", "业务见证未证明本次重启成功");
        return ServiceWitness{unit, invocation, ready.number("generation"),
                              std::make_shared<LaunchCredential>(invocation)};
    });
    auto manifest = restartFile(job);
    checkServices(manifest, fields.list("services"), site.generation, probe);
    require(manifest == restartFile(job), "核验期间重启清单发生变化");
    checked(site.boundProfile());
}

}
