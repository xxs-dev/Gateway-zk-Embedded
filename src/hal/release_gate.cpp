#include "edge_gateway/hal/release_gate.hpp"

namespace edge_gateway::hal {
namespace {

Error denied(const std::string& reason) {
    return {ErrorCode::PermissionDenied, "release", reason};
}

Error conflict(const std::string& reason) {
    return {ErrorCode::ModeConflict, "deployment", reason};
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

Result<void> checkRelease(const ReleaseRequest& request) {
    const auto& approval = request.approval;
    const auto& material = request.material;
    const auto& board = request.detected;
    const auto& deployment = request.deployment;
    if (auto live = board.boundProfile(); !live) return live.error();
    if (board.device != deployment.node || !board.board.complete() || board.device.empty() ||
        board.device != approval.device || !(board.board == approval.board) || (material.board && !(*material.board == board.board)))
        return Error{ErrorCode::WrongBoard, "device", "实物、绑定或目标板不符"};
    if (!board.generation || board.generation != approval.generation || board.generation != deployment.generation)
        return Error{ErrorCode::StaleManifest, "approval", "审批代次不符"};
    if (!request.trustedEntry || !request.privilegedChannelBlocked || !request.preservesGuard ||
        !approval.trusted || approval.approvalId.empty() || !material.signatureVerified || request.task.empty() ||
        !material.protectedHandle || (!material.signedApplicability && !approval.independent))
        return Error{ErrorCode::Untrusted, "package", "入口、保护策略、签名或适用性不可信"};
    if (material.digest.empty() || material.digest != approval.packageDigest || board.digest.empty() ||
        board.digest != approval.profileDigest)
        return Error{ErrorCode::DigestMismatch, "package", "包或板卡描述摘要不符"};
    if (approval.stage != request.stage || !validVersion(approval.target) || !(material.target == approval.target) ||
        request.layout.empty() || request.layout != approval.layout)
        return denied("动作、版本或布局未经批准");
    if (approval.mode != deployment.mode || approval.role != deployment.role || (material.mode != ReleaseMode::Unknown && material.mode != approval.mode) ||
        (material.role != Role::Unknown && material.role != approval.role))
        return conflict("当前发布模式或角色与审批不符");
    if (!material.board) {
        // 无板型原包只能由独立台账对同一设备、摘要和动作逐项授权。
        if (!board.strongIdentity() || board.board.vendor != "Zhongke" || !request.legacyInventoryApproved ||
            !approval.independent || !approval.originalLegacyPackage || deployment.mode != ReleaseMode::AllInOne ||
            deployment.role != Role::Legacy || !deployment.classifiedLegacy)
            return denied("原包例外不适用");
    } else if (!approval.independent && (material.mode == ReleaseMode::Unknown || material.role == Role::Unknown)) {
        return denied("缺签名覆盖的发布模式或角色");
    }
    if (request.currentTerm.has_value() != request.resultingTerm.has_value() ||
        (!request.currentTerm && (deployment.mode != ReleaseMode::AllInOne || approval.monotonicFloor ||
                                  request.stage == Stage::Rollback)) ||
        (request.currentTerm && (*request.resultingTerm < *request.currentTerm ||
                                 *request.currentTerm < approval.monotonicFloor)))
        return Error{ErrorCode::Incompatible, "term", "禁止倒退单调状态"};
    if (request.stage != Stage::FirstInstall && request.installedMode != deployment.mode)
        return conflict("安装模式与发布链不一致");
    if (request.stage != Stage::FirstInstall &&
        (!validVersion(request.running) || !(approval.source == request.running)))
        return denied("源版本不符");
    switch (request.stage) {
    case Stage::FirstInstall:
        if (!request.emptyImageVerified || request.installedMode != ReleaseMode::Unknown ||
            request.entry != Entry::ImageInstaller || !request.running.name.empty() ||
            request.running.order || !approval.source.name.empty() || approval.source.order)
            return denied("只能由出厂镜像对未安装设备首装");
        break;
    case Stage::OtaUpdate:
        if (request.entry != manager(deployment.mode) || approval.target.order <= approval.source.order)
            return denied("更新入口不符或试图绕过降级审批");
        break;
    case Stage::Downgrade:
        if (request.entry != manager(deployment.mode) || approval.target.order >= approval.source.order ||
            !request.configCompatible || !request.stateCompatible)
            return Error{ErrorCode::Incompatible, "downgrade", "降级入口、版本或向后兼容性不符"};
        break;
    case Stage::Rollback:
        if (request.entry != Entry::Recovery || request.transaction.empty() ||
            request.transaction != approval.originalTransaction || request.originalApproval.empty() ||
            request.originalApproval != approval.originalApproval || request.backupDigest.empty() ||
            request.backupDigest != approval.backupDigest || !request.configCompatible || !request.stateCompatible)
            return Error{ErrorCode::RestrictedRecovery, "rollback", "原事务、审批、备份或状态未核实"};
        break;
    default: return denied("未知发布动作");
    }
    return checkMode(deployment);
}

Result<ReleaseTicket> ReleaseTicket::begin(const ReleaseRequest& request, ExclusiveLocks& locks,
                                           ReleaseJournal& journal, ReleaseSource& source) {
    auto reject = [&](const Error& error) -> Result<ReleaseTicket> {
        audit(journal, request, ReleaseStep::Preflight, error.code);
        return error;
    };
    if (auto checked = checkRelease(request); !checked) return reject(checked.error());
    auto lock = locks.tryAcquire("gateway-release", request.detected.generation);
    if (!lock) return reject(lock.error());
    if (!lock.value() || !lock.value()->holds("gateway-release", request.detected.generation))
        return reject({ErrorCode::StaleManifest, "release", "任务锁不符"});
    ReleaseTicket ticket(request, std::move(lock.value()), journal, source);
    audit(journal, request, ReleaseStep::Preflight);
    if (auto checked = ticket.recheck(); !checked) return checked.error();
    return ticket;
}

Result<void> ReleaseTicket::compare(const ReleaseRequest& current) const {
    if (auto checked = checkRelease(current); !checked) return checked;
    const auto& original = initial_.approval;
    const auto& approval = current.approval;
    if (!lock_ || !lock_->holds("gateway-release", current.detected.generation) ||
        current.detected.state() != initial_.detected.state() ||
        current.detected.expires() != initial_.detected.expires() || current.task != initial_.task || current.stage != initial_.stage ||
        current.material.protectedHandle != initial_.material.protectedHandle ||
        current.material.board.has_value() != initial_.material.board.has_value() ||
        current.material.signedApplicability != initial_.material.signedApplicability ||
        current.material.mode != initial_.material.mode || current.material.role != initial_.material.role ||
        original.independent != approval.independent || original.originalLegacyPackage != approval.originalLegacyPackage ||
        current.detected.profileId != initial_.detected.profileId ||
        current.currentTerm < initial_.currentTerm || current.resultingTerm < initial_.resultingTerm ||
        original.approvalId != approval.approvalId ||
        original.device != approval.device || !(original.board == approval.board) || original.profileDigest != approval.profileDigest ||
        original.packageDigest != approval.packageDigest || original.mode != approval.mode || original.role != approval.role ||
        !(original.source == approval.source) || !(original.target == approval.target) || original.layout != approval.layout ||
        original.originalTransaction != approval.originalTransaction || original.originalApproval != approval.originalApproval ||
        original.backupDigest != approval.backupDigest || original.monotonicFloor != approval.monotonicFloor)
        return Error{ErrorCode::StaleManifest, "release", "切换前任务、物料或审批变化"};
    return {};
}

Result<void> PreparedChange::execute(const LockHandle& lock, const Detection& detected) {
    if (!lock.holds("gateway-release", detected.generation))
        return Error{ErrorCode::StaleManifest, "release", "执行前任务锁失效"};
    if (auto live = detected.boundProfile(); !live) return live.error();
    return commitOnce();
}

// 仅取得票据的调用负责结束本轮。异常退出也要终止票据，避免再次提交。
class ReleaseTicket::Transition {
    ReleaseTicket& ticket_;
    State next_ = State::Failed;
public:
    explicit Transition(ReleaseTicket& ticket) : ticket_(ticket) {}
    void finish(State next) { next_ = next; }
    ~Transition() {
        if (next_ != State::Idle) ticket_.lock_.reset();
        ticket_.state_->store(next_);
    }
};

Result<void> ReleaseTicket::refresh(bool apply) {
    auto expected = State::Idle;
    if (!state_ || !state_->compare_exchange_strong(expected, apply ? State::Applying : State::Checking))
        return Error{ErrorCode::Busy, "release", "票据正在使用或已终止"};
    Transition transition(*this);
    auto reject = [&](const Error& error) -> Result<void> {
        audit(journal_, initial_, ReleaseStep::Recheck, error.code);
        return error;
    };
    if (!lock_->holds("gateway-release", initial_.detected.generation))
        return reject({ErrorCode::StaleManifest, "release", "任务锁失效"});
    if (auto live = initial_.detected.boundProfile(); !live) return reject(live.error());
    auto sample = source_.sample(*lock_);
    if (!sample) return reject(sample.error());
    if (sample.value().sequence <= sequence_)
        return reject({ErrorCode::StaleManifest, "release", "重复使用旧采样"});
    // 锁内仅采信刚读取的实物和装机记录，不沿用请求中的冻结识别结果。
    auto& observation = sample.value();
    auto detected = detect(observation.evidence, observation.records, observation.binding, initial_.detected.state());
    if (!detected) return reject(detected.error());
    auto& current = observation.request;
    current.detected = std::move(detected.value());
    if (auto checked = compare(current); !checked) return reject(checked.error());
    if (auto live = current.detected.boundProfile(); !live) return reject(live.error());
    sequence_ = sample.value().sequence;
    // 更新已见任期，不能把首次检查当作永久下限。
    initial_.currentTerm = current.currentTerm;
    initial_.resultingTerm = current.resultingTerm;
    if (apply) {
        const auto& transaction = current.stage == Stage::Rollback ? current.transaction : current.task;
        auto prepared = source_.prepare(*lock_, *initial_.material.protectedHandle, sequence_, transaction);
        if (!prepared) return reject(prepared.error());
        if (!prepared.value()) return reject(denied("缺首次变更执行器"));
        auto result = prepared.value()->execute(*lock_, current.detected);
        if (!result) return reject(result.error());
        transition.finish(State::Committed);
        audit(journal_, current, ReleaseStep::FirstChange);
    } else {
        audit(journal_, current, ReleaseStep::Recheck);
        transition.finish(State::Idle);
    }
    return {};
}
}
