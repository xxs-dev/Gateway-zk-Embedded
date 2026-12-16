#pragma once

#include "edge_gateway/hal/board.hpp"

namespace edge_gateway::hal {

enum class Stage { FirstInstall, OtaUpdate, Downgrade, Rollback };
enum class ReleaseMode { Unknown, AllInOne, Standalone, Controlled };
enum class Role { Unknown, Legacy, Coord, Ccu, Scada };
enum class Entry { Unknown, ImageInstaller, LegacyUpdater, StandaloneManager, ProjectManager, Recovery };
enum class Program {
    UpsGuard, HaWitness, CcuGate, CoordDaemon, Bridge, History, Telemetry, TimeWitness,
    AgcAvc, Iec104, FieldDriver, EventProjection, SystemMonitor
};

struct ProcessEvidence {
    Program program;
    std::string instance, node, configPath, executable, digest;
    std::vector<std::string> arguments;
    Generation generation;
    Role role;
};
inline constexpr char stationStatePath[] = "/var/lib/gateway-station";
inline constexpr char stationConfigPath[] = "/etc/gateway-station";

struct Deployment {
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
Result<void> admitProgram(const Deployment&, Program, const std::optional<ProcessEvidence>& approval,
                          const std::optional<ProcessEvidence>& observed, Generation current);

inline constexpr char upsOwnerPath[] = "/run/gateway-station/station-safety.owner";
Result<Lease> acquireUps(const Deployment&, Generation, ExclusiveLocks&);

struct Version {
    std::string name;
    std::uint64_t order = 0;
    bool operator==(const Version& other) const { return name == other.name && order == other.order; }
};

// 受保护的审批和实际物料分别读取。签名验证、摘要计算、任务锁由设备端可信入口提供。
struct Approval {
    std::string device, profileDigest, packageDigest, layout, approvalId;
    BoardId board;
    Stage stage = Stage::FirstInstall;
    ReleaseMode mode = ReleaseMode::Unknown;
    Role role = Role::Unknown;
    Version source, target;
    Generation generation = 0;
    bool trusted = false, independent = false, originalLegacyPackage = false;
    std::string originalTransaction, originalApproval, backupDigest;
    std::uint64_t monotonicFloor = 0;
};
struct Material {
    std::string digest, protectedHandle;
    Version target;
    std::optional<BoardId> board;
    ReleaseMode mode = ReleaseMode::Unknown;
    Role role = Role::Unknown;
    bool signatureVerified = false, signedApplicability = false;
};
struct ReleaseRequest {
    Stage stage = Stage::FirstInstall;
    Entry entry = Entry::Unknown;
    Detection detected{};
    Deployment deployment;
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

enum class ReleaseStep { Preflight, Recheck, FirstChange };
struct ReleaseEvent {
    ReleaseStep step;
    Stage stage;
    Generation generation;
    std::string approvalId, maskedTarget, digest;
    std::optional<ErrorCode> rejection;
};
struct ReleaseJournal : Backend {
    // 记录方为每条事件添加可信时间。首次变更只在执行方确认后记录。
    virtual void append(const ReleaseEvent&) = 0;
};

// 由同一个对象持锁到切换结束，重试和开机恢复都重新申请并校验。
class ReleaseTicket {
    ReleaseRequest initial_;
    std::optional<Lease> lock_;
    ReleaseJournal& journal_;
    bool checked_ = false, changed_ = false;
    ReleaseTicket(const ReleaseRequest& request, Lease lock, ReleaseJournal& journal)
        : initial_(request), lock_(std::move(lock)), journal_(journal) {}
    Result<void> compare(const ReleaseRequest& current) const;
public:
    static Result<ReleaseTicket> begin(const ReleaseRequest&, ExclusiveLocks&, ReleaseJournal&);
    Result<void> recheck(const ReleaseRequest& current);
    Result<void> recordFirstChange();
};

}
