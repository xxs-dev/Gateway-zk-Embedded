#include "edge_gateway/hal/release_gate.hpp"

namespace edge_gateway::hal {
namespace {

Error denied(const std::string& reason) {
    return {ErrorCode::PermissionDenied, "release", reason};
}

Error conflict(const std::string& reason) {
    return {ErrorCode::ModeConflict, "deployment", reason};
}

bool controlledProcess(const ProcessEvidence& expected, const ProcessEvidence& actual,
                       Program program, Role role, Generation generation) {
    const std::string root = "/opt/modbus-gateway/";
    auto under = [](const std::string& path, const std::string& prefix) {
        return path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0 &&
               path.find("..") == std::string::npos && path.find("//") == std::string::npos &&
               path.find("/./") == std::string::npos && path.find('\0') == std::string::npos;
    };
    return generation && expected.generation == generation && actual.generation == generation &&
           expected.role == role && actual.role == role && actual.program == program &&
           expected.program == program && !actual.instance.empty() && expected.instance == actual.instance &&
           !actual.node.empty() && expected.node == actual.node && expected.arguments == actual.arguments &&
           !actual.digest.empty() && expected.digest == actual.digest &&
           under(actual.executable, root) && expected.executable == actual.executable &&
           under(actual.configPath, root + "config/runtime/") && expected.configPath == actual.configPath &&
           (program != Program::Iec104 || actual.configPath == root + "config/runtime/apps/iec104-server.json");
}

bool standaloneReady(const Deployment& d, Program program) {
    switch (program) {
    case Program::UpsGuard: return true;
    case Program::HaWitness: return (d.role == Role::Ccu || d.role == Role::Coord) && d.upsReady;
    case Program::CcuGate: return (d.role == Role::Ccu || d.role == Role::Coord) && d.upsReady && d.haReady;
    case Program::CoordDaemon: return d.role == Role::Coord && d.upsReady && d.haReady && d.gateReady;
    case Program::Bridge: return d.role == Role::Scada && d.upsReady;
    case Program::History:
    case Program::Telemetry: return d.role == Role::Scada && d.upsReady && d.bridgeReady;
    case Program::TimeWitness: return d.epochParentApproved && d.approvedImage;
    default: return false;
    }
}

bool controlledRole(Role role, Program program) {
    switch (program) {
    case Program::SystemMonitor: return true;
    case Program::AgcAvc: return role == Role::Coord;
    case Program::FieldDriver:
    case Program::Iec104: return role == Role::Ccu;
    case Program::History:
    case Program::EventProjection: return role == Role::Scada;
    default: return false;
    }
}

Entry manager(ReleaseMode mode) {
    switch (mode) {
    case ReleaseMode::AllInOne: return Entry::LegacyUpdater;
    case ReleaseMode::Standalone: return Entry::StandaloneManager;
    case ReleaseMode::Controlled: return Entry::ProjectManager;
    default: return Entry::Unknown;
    }
}

bool validVersion(const Version& version) {
    return !version.name.empty() && version.order != 0;
}

void audit(ReleaseJournal& journal, const ReleaseRequest& request, ReleaseStep step,
           std::optional<ErrorCode> rejection = {}) {
    const auto& device = request.detected.device;
    const auto masked = device.size() > 4 ? "***" + device.substr(device.size() - 2) : "***";
    journal.append({step, request.stage, request.approval.generation, request.approval.approvalId,
                    masked, request.material.digest, rejection});
}
}

Result<void> checkMode(const Deployment& d) {
    if ((d.standaloneInstalled && d.projectInstalled) || (d.standaloneUps && d.monitorUps))
        return conflict("两条站控链或电源保护所有者混装");
    if (d.mode == ReleaseMode::AllInOne) {
        if (!d.classifiedLegacy || d.role != Role::Legacy || d.varLibStation || d.etcStation ||
            d.residualWitness || d.standaloneInstalled || d.projectInstalled || d.standaloneUps ||
            d.monitorUps || d.epochParentApproved)
            return conflict("旧节点分类不明确或存在站点标记");
        return {};
    }
    if (d.classifiedLegacy || !d.approvedImage ||
        (d.role != Role::Coord && d.role != Role::Ccu && d.role != Role::Scada))
        return conflict("未批准站点镜像或角色");
    if (d.mode == ReleaseMode::Standalone) {
        if (!d.standaloneInstalled || !d.standaloneUps || d.projectInstalled || d.monitorUps ||
            d.residualWitness || d.etcStation || (d.varLibStation && !d.epochParentApproved))
            return conflict("独立包与受控站点痕迹冲突");
        return {};
    }
    if (d.mode != ReleaseMode::Controlled || !d.projectInstalled || !d.monitorUps ||
        d.standaloneInstalled || d.standaloneUps || d.epochParentApproved)
        return conflict("受控发布链不完整或混装");
    if (!d.policy || !d.upgradeGuard || !d.journal || !d.witnessLibrary ||
        !d.gatewayServices || !d.healthWatchdog || !d.systemMonitor || !d.mirror)
        return denied("缺受控守卫、见证库或公共组");
    if ((d.role == Role::Coord && !d.agcInstance) || (d.role == Role::Ccu && !d.fieldDriver) ||
        (d.role == Role::Scada && (!d.history || !d.projection)))
        return denied("缺角色必需实例");
    return {};
}

Result<void> admitProgram(const Deployment& d, Program program, const std::optional<ProcessEvidence>& approval,
                          const std::optional<ProcessEvidence>& observed, Generation current) {
    if (auto checked = checkMode(d); !checked) return checked;
    if (!current || !d.dependenciesVerified || !d.uniqueInstances) return denied("缺配置、依赖或实例冲突");
    if (d.mode == ReleaseMode::Standalone) {
        if (!standaloneReady(d, program)) return denied("独立包缺单元、角色或依赖");
        return {};
    }
    if (d.mode != ReleaseMode::Controlled || !controlledRole(d.role, program) ||
        !approval || !observed || !controlledProcess(*approval, *observed, program, d.role, current))
        return denied("受控角色或进程见证不符");
    return {};
}

Result<Lease> acquireUps(const Deployment& d, Generation generation, ExclusiveLocks& locks) {
    if (auto checked = checkMode(d); !checked) return checked.error();
    if (!generation || d.mode == ReleaseMode::AllInOne || !d.dependenciesVerified || !d.uniqueInstances)
        return denied("无站点电源保护资格");
    auto lease = locks.tryAcquire(upsOwnerPath, generation);
    if (!lease) {
        if (lease.error().code == ErrorCode::Busy && d.mode == ReleaseMode::Controlled)
            return Error{ErrorCode::UpsUnavailable, upsOwnerPath, "监控可存活，电源保护线程不得启动"};
        return lease.error();
    }
    if (!lease.value().holds(upsOwnerPath, generation))
        return Error{ErrorCode::StaleManifest, upsOwnerPath, "所有者锁与当前代次不符"};
    return lease;
}

Result<void> checkRelease(const ReleaseRequest& request) {
    const auto& a = request.approval;
    const auto& p = request.material;
    const auto& board = request.detected;
    const auto& d = request.deployment;
    if (!board.boundProfile() || !board.board.complete() || board.device.empty() ||
        board.device != a.device || !(board.board == a.board) || (p.board && !(*p.board == board.board)))
        return Error{ErrorCode::WrongBoard, "device", "实物、绑定或目标板不符"};
    if (!board.generation || board.generation != a.generation)
        return Error{ErrorCode::StaleManifest, "approval", "审批代次不符"};
    if (!request.trustedEntry || !request.privilegedChannelBlocked || !request.preservesGuard ||
        !a.trusted || a.approvalId.empty() || !p.signatureVerified || request.task.empty() ||
        p.protectedHandle.empty() || (!p.signedApplicability && !a.independent))
        return Error{ErrorCode::Untrusted, "package", "入口、保护策略、签名或适用性不可信"};
    if (p.digest.empty() || p.digest != a.packageDigest || board.digest.empty() ||
        board.digest != a.profileDigest)
        return Error{ErrorCode::DigestMismatch, "package", "包或板卡描述摘要不符"};
    if (a.stage != request.stage || !validVersion(a.target) || !(p.target == a.target) ||
        request.layout.empty() || request.layout != a.layout)
        return denied("动作、版本或布局未经批准");
    if (a.mode != d.mode || a.role != d.role || (p.mode != ReleaseMode::Unknown && p.mode != a.mode) ||
        (p.role != Role::Unknown && p.role != a.role))
        return conflict("当前发布模式或角色与审批不符");
    if (!p.board) {
        // 无板型原包只能由独立台账对同一设备、摘要和动作逐项授权。
        if (board.board.vendor != "Zhongke" || !request.legacyInventoryApproved ||
            !a.independent || !a.originalLegacyPackage || d.mode != ReleaseMode::AllInOne ||
            d.role != Role::Legacy || !d.classifiedLegacy)
            return denied("原包例外不适用");
    } else if (!a.independent && (p.mode == ReleaseMode::Unknown || p.role == Role::Unknown)) {
        return denied("缺签名覆盖的发布模式或角色");
    }
    if (request.currentTerm.has_value() != request.resultingTerm.has_value() ||
        (!request.currentTerm && (d.mode != ReleaseMode::AllInOne || a.monotonicFloor ||
                                  request.stage == Stage::Rollback)) ||
        (request.currentTerm && (*request.resultingTerm < *request.currentTerm ||
                                 *request.currentTerm < a.monotonicFloor)))
        return Error{ErrorCode::Incompatible, "term", "禁止倒退单调状态"};
    if (request.stage != Stage::FirstInstall &&
        (!validVersion(request.running) || !(a.source == request.running)))
        return denied("源版本不符");
    switch (request.stage) {
    case Stage::FirstInstall:
        if (request.entry != Entry::ImageInstaller || !request.running.name.empty() ||
            request.running.order || !a.source.name.empty() || a.source.order)
            return denied("只能由出厂镜像对未安装设备首装");
        break;
    case Stage::OtaUpdate:
        if (request.entry != manager(d.mode) || a.target.order <= a.source.order)
            return denied("更新入口不符或试图绕过降级审批");
        break;
    case Stage::Downgrade:
        if (request.entry != manager(d.mode) || a.target.order >= a.source.order ||
            !request.configCompatible || !request.stateCompatible)
            return Error{ErrorCode::Incompatible, "downgrade", "降级入口、版本或向后兼容性不符"};
        break;
    case Stage::Rollback:
        if (request.entry != Entry::Recovery || request.transaction.empty() ||
            request.transaction != a.originalTransaction || request.originalApproval.empty() ||
            request.originalApproval != a.originalApproval || request.backupDigest.empty() ||
            request.backupDigest != a.backupDigest || !request.configCompatible || !request.stateCompatible)
            return Error{ErrorCode::RestrictedRecovery, "rollback", "原事务、审批、备份或状态未核实"};
        break;
    default: return denied("未知发布动作");
    }
    return checkMode(d);
}

Result<ReleaseTicket> ReleaseTicket::begin(const ReleaseRequest& request, ExclusiveLocks& locks,
                                           ReleaseJournal& journal) {
    auto reject = [&](const Error& error) -> Result<ReleaseTicket> {
        audit(journal, request, ReleaseStep::Preflight, error.code);
        return error;
    };
    if (auto checked = checkRelease(request); !checked) return reject(checked.error());
    auto lock = locks.tryAcquire("gateway-release", request.detected.generation);
    if (!lock) return reject(lock.error());
    if (!lock.value().holds("gateway-release", request.detected.generation))
        return reject({ErrorCode::StaleManifest, "release", "任务锁不符"});
    audit(journal, request, ReleaseStep::Preflight);
    return ReleaseTicket(request, std::move(lock.value()), journal);
}

Result<void> ReleaseTicket::compare(const ReleaseRequest& current) const {
    if (auto checked = checkRelease(current); !checked) return checked;
    const auto& a = initial_.approval;
    const auto& b = current.approval;
    if (!lock_ || !lock_->holds("gateway-release", current.detected.generation) ||
        current.task != initial_.task || current.stage != initial_.stage ||
        current.material.protectedHandle != initial_.material.protectedHandle ||
        current.material.board.has_value() != initial_.material.board.has_value() ||
        current.material.signedApplicability != initial_.material.signedApplicability ||
        current.material.mode != initial_.material.mode || current.material.role != initial_.material.role ||
        a.independent != b.independent || a.originalLegacyPackage != b.originalLegacyPackage ||
        current.detected.profileId != initial_.detected.profileId ||
        current.currentTerm < initial_.currentTerm || current.resultingTerm < initial_.resultingTerm ||
        a.approvalId != b.approvalId ||
        a.device != b.device || !(a.board == b.board) || a.profileDigest != b.profileDigest ||
        a.packageDigest != b.packageDigest || a.mode != b.mode || a.role != b.role ||
        !(a.source == b.source) || !(a.target == b.target) || a.layout != b.layout ||
        a.originalTransaction != b.originalTransaction || a.originalApproval != b.originalApproval ||
        a.backupDigest != b.backupDigest || a.monotonicFloor != b.monotonicFloor)
        return Error{ErrorCode::StaleManifest, "release", "切换前任务、物料或审批变化"};
    return {};
}

Result<void> ReleaseTicket::recheck(const ReleaseRequest& current) {
    if (changed_) return denied("已经开始变更");
    auto result = compare(current);
    checked_ = static_cast<bool>(result);
    if (!checked_) {
        lock_.reset();
        audit(journal_, current, ReleaseStep::Recheck, result.error().code);
    } else {
        audit(journal_, current, ReleaseStep::Recheck);
    }
    return result;
}

Result<void> ReleaseTicket::recordFirstChange() {
    if (!checked_ || changed_ || !lock_ || !lock_->holds("gateway-release", initial_.detected.generation))
        return denied("未完成切换前复核或已记录首次变更");
    changed_ = true;
    audit(journal_, initial_, ReleaseStep::FirstChange);
    return {};
}
}
