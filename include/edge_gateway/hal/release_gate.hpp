#pragma once

#include "edge_gateway/hal/board.hpp"
#include <atomic>
#include <mutex>
#include <tuple>

namespace edge_gateway::hal {

enum class Stage { Unknown, FirstInstall, OtaUpdate, Downgrade, Rollback };
enum class ReleaseMode { Unknown, AllInOne, Standalone, Controlled };
enum class Role { Unknown, Legacy, Coord, Ccu, Scada };
enum class Entry { Unknown, ImageInstaller, LegacyUpdater, StandaloneManager, ProjectManager, Recovery };
enum class Program {
    Unknown, UpsGuard, HaWitness, CcuGate, CoordDaemon, Bridge, History, Telemetry, TimeWitness,
    AgcAvc, Iec104, FieldDriver, EventProjection, SystemMonitor
};

struct FileEvidence {
    std::string path, resolved, identity, digest;
    bool operator==(const FileEvidence& other) const {
        return path == other.path && resolved == other.resolved &&
               identity == other.identity && digest == other.digest;
    }
};

struct ProcessEvidence {
    Program program = Program::Unknown;
    std::string unit, instance, node, launchToken;
    FileEvidence binary, app, device;
    std::vector<std::string> arguments;
    Generation generation = 0;
    Role role = Role::Unknown;
};

// 同一次启动共享一份凭证。进程退出或换令牌时，见证方先撤销旧凭证，不得复用。
class LaunchCredential final {
    const std::string token_;
    std::atomic<bool> revoked_{false};
public:
    explicit LaunchCredential(std::string token) : token_(std::move(token)) {}
    void revoke() noexcept { revoked_.store(true); }
    bool validFor(const std::string& token) const noexcept {
        return !token.empty() && token_ == token && !revoked_.load();
    }
};
using ProcessObservation = std::shared_ptr<const LaunchCredential>;
struct ProcessWitness : Backend {
    // 仅为匹配的本次启动返回凭证。最终检查只读本地撤销标志，不再查询进程。
    virtual ProcessObservation current(const ProcessEvidence&) const = 0;
};
inline constexpr char stationStatePath[] = "/var/lib/gateway-station";
inline constexpr char stationConfigPath[] = "/etc/gateway-station";

enum class PoweroffMode { Unknown, DryRun, Approved };

struct Deployment {
    // 独立包的运行方式、关机审批和动作链核验由受保护的安装记录提供。
    PoweroffMode poweroff = PoweroffMode::Unknown;
    bool poweroffApproved = false, shutdownVerified = false;
    std::string node;
    Generation generation = 0;
    ProcessEvidence approvedUnit;
    std::shared_ptr<const ProcessWitness> witness;
    bool upsBlocked = true, ccuConfigured = false, contactsVerified = false;
    ReleaseMode mode = ReleaseMode::Unknown;
    Role role = Role::Unknown;
    bool classifiedLegacy = false, standaloneInstalled = false, projectInstalled = false;
    // 目录为空也算标记，检测失败不能返回已确认的旧节点分类。
    bool varLibStation = false, etcStation = false, residualWitness = false;
    bool standaloneUps = false, monitorUps = false;
    bool approvedImage = false, epochParentApproved = false;
    bool policy = false, upgradeGuard = false, journal = false, witnessLibrary = false;
    bool gatewayServices = false, healthWatchdog = false, systemMonitor = false, mirror = false;
    bool fieldDriver = false, agcInstance = false, history = false, projection = false;
    bool upsReady = false, haReady = false, gateReady = false, bridgeReady = false;
    bool dependenciesVerified = false, uniqueInstances = false;
};
Result<void> checkMode(const Deployment&);
struct AdmissionEvent {
    Program program = Program::Unknown;
    Generation generation = 0;
    std::optional<ErrorCode> rejection;
};
struct AdmissionJournal : Backend {
    virtual void append(const AdmissionEvent&) = 0;
};

class UpsOwner;
class Admission final {
    ProcessEvidence process_;
    ReleaseMode mode_;
    PoweroffMode poweroff_;
    std::shared_ptr<const ProcessWitness> witness_;
    Admission(const Deployment&, const ProcessEvidence&);
    friend Result<Admission> admitProgram(const Deployment&, Program, const std::optional<ProcessEvidence>&,
                                          const std::optional<ProcessEvidence>&, AdmissionJournal*);
    friend class UpsOwner;
    friend Result<UpsOwner> acquireUps(const Deployment&, const Admission&, ExclusiveLocks&);
    ProcessObservation observe() const;
    bool alive(const ProcessObservation& observed) const noexcept {
        return observed && observed->validFor(process_.launchToken);
    }
public:
    bool matches(const Deployment&) const;
    bool poweroffSuppressed() const {
        return mode_ == ReleaseMode::Standalone && poweroff_ == PoweroffMode::DryRun;
    }
    bool alive() const { return alive(observe()); }
    Program program() const { return process_.program; }
    Generation generation() const { return process_.generation; }
};
Result<Admission> admitProgram(const Deployment&, Program, const std::optional<ProcessEvidence>& approval,
                               const std::optional<ProcessEvidence>& observed, AdmissionJournal* journal = nullptr);

inline constexpr char upsOwnerPath[] = "/run/gateway-station/station-safety.owner";
struct UpsStatus {
    bool processAlive = false, ownsLock = false, protectionReady = false;
    bool poweroffSuppressed = false;
};
class UpsOwner final {
    Admission admission_;
    struct Occupation {
        explicit Occupation(Lock handle) : lock(std::move(handle)) {}
        Lock lock;
        std::mutex mutex;
        Generation revocations = 0;
        bool observing = false;
    };
    std::unique_ptr<Occupation> occupation_;
    UpsOwner(const Admission& admission, std::unique_ptr<Occupation> occupation)
        : admission_(admission), occupation_(std::move(occupation)) {}
    friend Result<UpsOwner> acquireUps(const Deployment&, const Admission&, ExclusiveLocks&);
public:
    UpsStatus status(const Deployment&, bool threadReady);
};
Result<UpsOwner> acquireUps(const Deployment&, const Admission&, ExclusiveLocks&);

struct Version {
    std::string name;
    std::uint64_t order = 0;
    bool operator==(const Version& other) const { return name == other.name && order == other.order; }
};

// 受保护的审批和实际物料分别读取。签名验证、摘要计算、任务锁由设备端可信入口提供。
struct Approval {
    std::string device, profileDigest, packageDigest, layout, approvalId;
    BoardId board;
    Stage stage = Stage::Unknown;
    ReleaseMode mode = ReleaseMode::Unknown;
    Role role = Role::Unknown;
    Version source, target;
    Generation generation = 0;
    bool trusted = false, independent = false, originalLegacyPackage = false;
    std::string originalTransaction, originalApproval, backupDigest;
    std::uint64_t monotonicFloor = 0;
    // 仅受控审批另签节点名。device 仍用于设备归属和跨节点改名后的事务去重。
    std::string controlledNode = {};
    // 发布入口与持久化层共同核验审批自身，现场签名、见证和部署另由入口复核。
    bool validFor(const std::string& transaction) const;
    bool operator==(const Approval&) const;
};
struct ProtectedMaterial : Backend {};
struct Material {
    std::string digest;
    std::shared_ptr<const ProtectedMaterial> protectedHandle;
    Version target;
    std::optional<BoardId> board;
    ReleaseMode mode = ReleaseMode::Unknown;
    Role role = Role::Unknown;
    bool signatureVerified = false, signedApplicability = false;
};
struct ReleaseRequest {
    Stage stage = Stage::Unknown;
    Entry entry = Entry::Unknown;
    Detection detected{};
    Deployment deployment;
    ReleaseMode installedMode = ReleaseMode::Unknown;
    bool emptyImageVerified = false;
    Approval approval;
    Material material;
    Version running;
    std::string task, layout;
    bool trustedEntry = false, privilegedChannelBlocked = false, legacyInventoryApproved = false;
    bool configCompatible = false, stateCompatible = false, preservesGuard = false;
    std::string transaction, originalApproval, backupDigest;
    std::optional<std::uint64_t> currentTerm, resultingTerm;
};

Result<void> checkRelease(const ReleaseRequest&);

enum class ReleaseStep { Unknown, Preflight, Recheck, FirstChange, Retry };
struct FirstChangeStamp {
    std::uint64_t eventId;
    std::chrono::system_clock::time_point occurredAt;
};
struct ReleaseEvent {
    ReleaseStep step = ReleaseStep::Unknown;
    Stage stage = Stage::Unknown;
    Generation generation = 0;
    std::string approvalId, maskedTarget, digest, transaction;
    std::optional<ErrorCode> rejection;
    std::optional<FirstChangeStamp> firstChange;
};
struct ReleaseJournal : Backend {
    // FirstChange 按事件编号原子去重，并发补写也须核对原内容和时间，冲突或未确认时抛出异常。
    // 其他事件由日志方另记可信时间，补写时间不能替代首次变更时间。
    virtual void append(const ReleaseEvent&) = 0;
};

// 采样器在锁内重读实物、绑定、审批和物料。每次采样生成递增编号，拒绝缓存重放。
struct ReleaseSample {
    ReleaseRequest request;
    BoardEvidence evidence;
    std::vector<ProfileRecord> records;
    Binding binding;
    std::uint64_t sequence = 0;
    // 审批、任期、设备证据、模式或备份变更时必须递增，撤销后恢复原值也不复用。
    Generation revision = 0;
};
enum class CommitOutcome { AppliedFirst, AlreadyApplied, Conflict };
struct CommitReceipt {
    CommitOutcome outcome;
    FirstChangeStamp first;
};

using ChangeKey = std::tuple<std::string, Stage, std::string>;
struct ChangeIdentity {
    Approval approval;
    std::string transaction;
    ChangeKey key() const { return {approval.device, approval.stage, transaction}; }
};

struct CommittedChange {
    ChangeIdentity identity;
    FirstChangeStamp first;
};

// 由受信提交方只读提供。按设备、阶段和事务取完整副本，返回前释放存储锁。
// 查不到已提交记录须返回错误，不能用当前审批或尚未提交的计划代替。
struct ChangeHistory : Backend {
    virtual Result<CommittedChange> lookup(const ChangeKey&) const = 0;
};
// 仅核对原批准内容并补写首次事件，不签发票据，也不要求设备仍处在发布前的状态。
Result<void> recoverFirstChangeAudit(const ChangeIdentity&, const ChangeHistory&, ReleaseJournal&);

// prepare 可等待。最终重采必须取得排他保护，直到提交结束或对象销毁。
// 任期、审批、模式、设备证据、绑定、备份和物料的所有更新都与此保护互斥。
class PreparedChange : public Backend {
    friend class ReleaseTicket;
    // 在原采样编号下重读实时数据，不能返回 prepare 前的缓存。
    virtual Result<ReleaseSample> resampleExclusive() = 0;
    // 同一设备、阶段和事务仅允许一种批准内容。去重记录和实际变更一起提交。
    // 同时保存完整的 CommittedChange，含原批准内容、日志内唯一的非零编号和可信时刻。
    // 变更生效后即使日志失败，查询和重试都必须返回这份记录中的原始凭据。
    virtual Result<CommitReceipt> commitOnce(const ChangeIdentity&) = 0;
};
struct ReleaseSource : ChangeHistory {
    virtual Result<ReleaseSample> sample(const LockHandle&) = 0;
    virtual Result<std::unique_ptr<PreparedChange>> prepare(const LockHandle&, const ProtectedMaterial&,
                                                           std::uint64_t sequence) = 0;
};

class ReleaseTicket {
    ReleaseRequest initial_;
    Lock lock_;
    ReleaseJournal& journal_;
    ReleaseSource& source_;
    std::uint64_t sequence_ = 0;
    Generation revision_ = 0;
    enum class State { Idle, Checking, Applying, Committed, Failed };
    std::unique_ptr<std::atomic<State>> state_ = std::make_unique<std::atomic<State>>(State::Idle);
    class Transition;
    ReleaseTicket(const ReleaseRequest& request, Lock lock, ReleaseJournal& journal, ReleaseSource& source)
        : initial_(request), lock_(std::move(lock)), journal_(journal), source_(source) {}
    Result<void> compare(const ReleaseRequest&) const;
    Result<void> validateSample(ReleaseSample&) const;
    Result<CommitReceipt> commit(const ReleaseSample&);
    Result<void> refresh(bool apply);
public:
    static Result<ReleaseTicket> begin(const ReleaseRequest&, ExclusiveLocks&, ReleaseJournal&, ReleaseSource&);
    Result<void> recheck() { return refresh(false); }
    Result<void> applyFirst() { return refresh(true); }
};

}
