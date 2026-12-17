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

const std::string& transactionId(const ReleaseRequest& request) {
    return request.stage == Stage::Rollback ? request.transaction : request.task;
}

bool sameEvidence(const BoardEvidence& first, const BoardEvidence& last) {
    return first.device == last.device && first.model == last.model && first.topology == last.topology &&
           first.compatible == last.compatible && first.manufacturer == last.manufacturer &&
           first.eeprom == last.eeprom && first.eepromSource == last.eepromSource;
}

std::string maskedTarget(const std::string& device) {
    return device.size() > 4 ? "***" + device.substr(device.size() - 2) : "***";
}

void audit(ReleaseJournal& journal, const ReleaseRequest& request, ReleaseStep step,
           std::optional<ErrorCode> rejection = {}, std::optional<FirstChangeStamp> first = {}) {
    journal.append({step, request.stage, request.approval.generation, request.approval.approvalId,
                    maskedTarget(request.detected.device), request.material.digest, transactionId(request),
                    rejection, first});
}
}

bool Approval::validFor(const std::string& transaction) const {
    if (!trusted || transaction.empty() || device.empty() || approvalId.empty() || packageDigest.empty() ||
        !generation || layout.empty() || profileDigest.empty() || !board.complete() || !validVersion(target) ||
        mode < ReleaseMode::AllInOne || mode > ReleaseMode::Controlled || role < Role::Legacy || role > Role::Scada ||
        (mode == ReleaseMode::AllInOne) != (role == Role::Legacy) ||
        (mode == ReleaseMode::Controlled ? (!validControlledNode(controlledNode) ||
            generation >= (Generation{1} << 53)) : !controlledNode.empty()) ||
        (originalLegacyPackage && (!independent || role != Role::Legacy || board.vendor != "Zhongke"))) return false;
    if (stage == Stage::FirstInstall) return source.name.empty() && !source.order;
    if (!validVersion(source)) return false;
    if (stage == Stage::OtaUpdate) return target.order > source.order;
    if (stage == Stage::Downgrade) return target.order < source.order;
    return stage == Stage::Rollback && originalTransaction == transaction &&
           !originalApproval.empty() && !backupDigest.empty();
}

// 票据复核和跨票据去重使用同一份批准内容，包含物料摘要、板号、版本、模式和备份。
bool Approval::operator==(const Approval& other) const {
    return device == other.device && controlledNode == other.controlledNode &&
           profileDigest == other.profileDigest && packageDigest == other.packageDigest &&
           layout == other.layout && approvalId == other.approvalId && board == other.board &&
           stage == other.stage && mode == other.mode && role == other.role &&
           source == other.source && target == other.target && generation == other.generation &&
           trusted == other.trusted && independent == other.independent &&
           originalLegacyPackage == other.originalLegacyPackage && originalTransaction == other.originalTransaction &&
           originalApproval == other.originalApproval && backupDigest == other.backupDigest &&
           monotonicFloor == other.monotonicFloor;
}

Result<void> recoverFirstChangeAudit(const ChangeIdentity& expected, const ChangeHistory& history,
                                     ReleaseJournal& journal) {
    const auto record = history.lookup(expected.key());
    if (!record) return record.error();
    const auto& saved = record.value();
    const auto& approval = saved.identity.approval;
    if (approval.device != expected.approval.device)
        return Error{ErrorCode::WrongBoard, "audit", "提交记录的设备不符"};
    if (saved.identity.transaction != expected.transaction || !(approval == expected.approval))
        return Error{ErrorCode::TransactionConflict, "audit", "事务或原批准内容不符"};
    if (!saved.first.eventId || !approval.validFor(saved.identity.transaction))
        return Error{ErrorCode::Untrusted, "audit", "已提交记录缺少可信审计凭据"};

    // 调用者只提供查找和比对条件。历史事件中的每个字段都来自已提交记录。
    try {
        journal.append({ReleaseStep::FirstChange, approval.stage, approval.generation, approval.approvalId,
                        maskedTarget(approval.device), approval.packageDigest, saved.identity.transaction,
                        {}, saved.first});
    } catch (...) {
        return Error{ErrorCode::AppliedAuditPending, "audit", "已变更，首次事件补写未确认"};
    }
    return {};
}

Result<void> checkRelease(const ReleaseRequest& request) {
    const auto& approval = request.approval;
    const auto& material = request.material;
    const auto& board = request.detected;
    const auto& deployment = request.deployment;
    if (auto live = board.boundProfile(); !live) return live.error();
    const bool controlled = deployment.mode == ReleaseMode::Controlled;
    // 预检和每次锁内复采都按本机查同代台账。即使没有站点文件，旧包也不能绕过受控登记。
    const auto node = board.controlledNode();
    if (!controlled && !node.empty()) return conflict("本机受控登记与非受控发布冲突");
    if ((controlled ? (node.empty() || deployment.node != node ||
                       deployment.node != approval.controlledNode) : board.device != deployment.node) ||
        !board.board.complete() || board.device.empty() ||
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
    if (auto mode = checkMode(deployment); !mode) return mode;
    if (!approval.validFor(transactionId(request))) return denied("审批记录不完整或内部矛盾");
    return {};
}

Result<ReleaseTicket> ReleaseTicket::begin(const ReleaseRequest& request, ExclusiveLocks& locks,
                                           ReleaseJournal& journal, ReleaseSource& source) {
    auto reject = [&](const Error& error) -> Result<ReleaseTicket> {
        audit(journal, request, ReleaseStep::Preflight, error.code);
        return error;
    };
    if (auto checked = checkRelease(request); !checked) return reject(checked.error());
    auto lock = locks.tryAcquire({"gateway-release"}, request.detected.generation);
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
    if (!(current.approval == initial_.approval) ||
        !current.detected.sameMapping(initial_.detected) ||
        current.detected.state() != initial_.detected.state() ||
        current.detected.expires() != initial_.detected.expires() || current.task != initial_.task || current.stage != initial_.stage ||
        current.material.protectedHandle != initial_.material.protectedHandle ||
        current.material.board.has_value() != initial_.material.board.has_value() ||
        current.material.signedApplicability != initial_.material.signedApplicability ||
        current.material.mode != initial_.material.mode || current.material.role != initial_.material.role ||
        current.detected.profileId != initial_.detected.profileId ||
        current.currentTerm < initial_.currentTerm || current.resultingTerm < initial_.resultingTerm)
        return Error{ErrorCode::StaleManifest, "release", "切换前任务、物料或审批变化"};
    return {};
}

Result<void> ReleaseTicket::validateSample(ReleaseSample& sample) const {
    auto detected = detect(sample.evidence, sample.records, sample.binding, initial_.detected.state());
    if (!detected) return detected.error();
    sample.request.detected = std::move(detected.value());
    return compare(sample.request);
}

Result<CommitReceipt> ReleaseTicket::commit(const ReleaseSample& before) {
    auto prepared = source_.prepare(*lock_, *initial_.material.protectedHandle, sequence_);
    if (!prepared) return prepared.error();
    if (!prepared.value()) return denied("缺首次变更执行器");
    auto held = lock_->protect({"gateway-release"}, initial_.detected.generation);
    if (!held) return Error{ErrorCode::StaleManifest, "release", "提交前任务锁失效"};
    auto latest = prepared.value()->resampleExclusive();
    if (!latest) return latest.error();
    auto& final = latest.value();
    if (auto checked = validateSample(final); !checked) return checked.error();
    const auto& current = final.request;
    // 即使实时任期同步前进后仍合法，也要废弃按旧任期准备的操作。
    if (final.sequence != sequence_ || final.revision != before.revision ||
        !sameEvidence(before.evidence, final.evidence) ||
        before.binding.manual != final.binding.manual ||
        before.request.currentTerm != current.currentTerm || before.request.resultingTerm != current.resultingTerm ||
        before.request.transaction != current.transaction || before.request.backupDigest != current.backupDigest ||
        before.request.originalApproval != current.originalApproval)
        return Error{ErrorCode::StaleManifest, "release", "准备期间证据、事务或任期变化"};
    const ChangeIdentity identity{current.approval, transactionId(current)};
    if (auto live = current.detected.boundProfile(); !live) return live.error();
    return prepared.value()->commitOnce(identity);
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
    if (sample.value().sequence <= sequence_ || !sample.value().revision || sample.value().revision < revision_)
        return reject({ErrorCode::StaleManifest, "release", "重复使用旧采样"});
    // 锁内仅采信刚读取的实物和装机记录，不沿用请求中的冻结识别结果。
    auto& observation = sample.value();
    if (auto checked = validateSample(observation); !checked) return reject(checked.error());
    auto& current = observation.request;
    if (!apply && !lock_->holds("gateway-release", current.detected.generation))
        return reject({ErrorCode::StaleManifest, "release", "复核期间任务锁失效"});
    if (auto live = current.detected.boundProfile(); !live) return reject(live.error());
    sequence_ = sample.value().sequence;
    revision_ = sample.value().revision;
    // 更新已见任期，不能把首次检查当作永久下限。
    initial_.currentTerm = current.currentTerm;
    initial_.resultingTerm = current.resultingTerm;
    if (apply) {
        auto result = commit(observation);
        if (!result) return reject(result.error());
        const auto& receipt = result.value();
        if (receipt.outcome == CommitOutcome::Conflict)
            return reject({ErrorCode::TransactionConflict, "release", "同一事务的批准内容冲突"});
        transition.finish(State::Committed);
        // 业务变更已经完成。重试先补原事件，日志按原编号去重，不能把回执丢失当作未执行。
        if (!receipt.first.eventId)
            return Error{ErrorCode::AppliedAuditPending, "release", "已变更，缺首次事件编号"};
        try {
            audit(journal_, current, ReleaseStep::FirstChange, {}, receipt.first);
            if (receipt.outcome == CommitOutcome::AlreadyApplied)
                audit(journal_, current, ReleaseStep::Retry);
        } catch (...) {
            return Error{ErrorCode::AppliedAuditPending, "release", "已变更，审计待补，请按原事务重试"};
        }
    } else {
        audit(journal_, current, ReleaseStep::Recheck);
        transition.finish(State::Idle);
    }
    return {};
}
}
