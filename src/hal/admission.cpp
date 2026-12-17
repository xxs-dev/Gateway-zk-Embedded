#include "edge_gateway/hal/release_gate.hpp"

namespace edge_gateway::hal {
namespace {

Error denied(const std::string& reason) {
    return {ErrorCode::PermissionDenied, "release", reason};
}

Error conflict(const std::string& reason) {
    return {ErrorCode::ModeConflict, "deployment", reason};
}

bool approvedPoweroff(const Deployment& deployment) {
    return deployment.poweroff == PoweroffMode::Approved && deployment.poweroffApproved &&
           deployment.shutdownVerified;
}

bool policyId(const std::string& name) {
    return !name.empty() && name.size() <= 63 &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
               std::string::npos;
}

bool standaloneReady(const Deployment& deployment, Program program) {
    if (program != Program::UpsGuard && program != Program::TimeWitness && !approvedPoweroff(deployment))
        return false;
    switch (program) {
    case Program::UpsGuard:
        return deployment.contactsVerified &&
               (deployment.poweroff == PoweroffMode::DryRun || approvedPoweroff(deployment));
    case Program::HaWitness: return deployment.ccuConfigured && (deployment.role == Role::Ccu || deployment.role == Role::Coord) && deployment.upsReady;
    case Program::CcuGate: return deployment.ccuConfigured && (deployment.role == Role::Ccu || deployment.role == Role::Coord) && deployment.upsReady && deployment.haReady;
    case Program::CoordDaemon: return deployment.role == Role::Coord && deployment.upsReady && deployment.haReady && deployment.gateReady;
    case Program::Bridge: return deployment.role == Role::Scada && deployment.upsReady;
    case Program::History:
    case Program::Telemetry: return deployment.role == Role::Scada && deployment.upsReady && deployment.bridgeReady;
    case Program::TimeWitness: return deployment.epochParentApproved && deployment.approvedImage;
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


bool fileMatches(const FileEvidence& file, const std::string& path) {
    if (path.empty()) return file == FileEvidence{};
    return file.path == path && file.resolved == path && !file.identity.empty() && !file.digest.empty();
}

bool sameProcess(const ProcessEvidence& expected, const ProcessEvidence& observed) {
    return expected.program == observed.program && expected.unit == observed.unit &&
           expected.instance == observed.instance && expected.node == observed.node &&
           expected.launchToken == observed.launchToken && expected.arguments == observed.arguments &&
           expected.generation == observed.generation && expected.role == observed.role &&
           expected.binary == observed.binary && expected.app == observed.app && expected.device == observed.device;
}

bool processMatches(const Deployment& deployment, Program program, const ProcessEvidence& process) {
    if (process.node != deployment.node || process.role != deployment.role || process.program != program ||
        process.generation != deployment.generation || process.launchToken.empty() ||
        !sameProcess(deployment.approvedUnit, process)) return false;
    const auto& instance = process.instance;
    if (!policyId(instance)) return false;
    std::string unit, binary, app, device;
    std::vector<std::string> arguments;
    const std::string root = "/opt/modbus-gateway/";
    const auto runtime = root + "config/runtime/";
    if (program == Program::UpsGuard) {
        if (instance != "station-ups-guard") return false;
        unit = instance + ".service";
        binary = "/opt/gateway-2.0/bin/StationUpsGuard";
        app = "/etc/gateway-2.0/ups.json";
        arguments = {"--config", app};
        if (deployment.poweroff == PoweroffMode::DryRun) arguments.push_back("--dry-run-poweroff");
    } else if (program == Program::History || program == Program::EventProjection) {
        if (instance != (program == Program::History ? "station-history" : "station-event-projection"))
            return false;
        unit = instance + ".service";
        binary = root + "bin/" + instance;
    } else {
        std::string family;
        switch (program) {
        case Program::Iec104:
            if (instance != "iec104-server") return false;
            family = instance;
            binary = "Iec104Server";
            break;
        case Program::AgcAvc: family = "agc-avc@"; binary = "AgcAvcController"; break;
        case Program::SystemMonitor: family = "system-monitor@"; binary = "SystemMonitor"; break;
        case Program::FieldDriver: {
            static const std::map<std::string, std::string> drivers{
                {"modbus-rtu@", "ModbusRtu"}, {"dlt645-driver@", "Dlt645Driver"}, {"iec-driver@", "IecDriver"},
                {"can-driver@", "CanDriver"}, {"dio-driver@", "DioDriver"}};
            family = process.unit.substr(0, process.unit.find('@') + 1);
            const auto driver = drivers.find(family);
            if (driver == drivers.end()) return false;
            binary = driver->second;
            device = runtime + "devices/" + instance + ".json";
            arguments = {"--config", device};
            break;
        }
        default: return false;
        }
        unit = family + (family.back() == '@' ? instance : "") + ".service";
        app = runtime + "apps/" + instance + ".json";
        arguments.insert(arguments.end(), {"--app-config", app});
        binary = root + "bin/" + binary;
    }
    if (process.unit != unit || process.arguments != arguments || !fileMatches(process.binary, binary) ||
        !fileMatches(process.app, app) || !fileMatches(process.device, device) || !deployment.witness) return false;
    const auto observed = deployment.witness->current(process);
    return observed && observed->validFor(process.launchToken);
}
}

bool validControlledNode(const std::string& name) { return policyId(name); }

Result<void> checkMode(const Deployment& deployment) {
    if ((deployment.standaloneInstalled && deployment.projectInstalled) || (deployment.standaloneUps && deployment.monitorUps))
        return conflict("两条站控链或电源保护所有者混装");
    if (deployment.mode == ReleaseMode::AllInOne) {
        if (!deployment.classifiedLegacy || deployment.role != Role::Legacy || deployment.varLibStation || deployment.etcStation ||
            deployment.residualWitness || deployment.standaloneInstalled || deployment.projectInstalled || deployment.standaloneUps ||
            deployment.monitorUps || deployment.epochParentApproved)
            return conflict("旧节点分类不明确或存在站点标记");
        return {};
    }
    if (deployment.classifiedLegacy || !deployment.approvedImage ||
        (deployment.role != Role::Coord && deployment.role != Role::Ccu && deployment.role != Role::Scada))
        return conflict("未批准站点镜像或角色");
    if (deployment.mode == ReleaseMode::Standalone) {
        if (!deployment.standaloneInstalled || !deployment.standaloneUps || deployment.projectInstalled || deployment.monitorUps ||
            deployment.residualWitness || deployment.etcStation || (deployment.varLibStation && !deployment.epochParentApproved))
            return conflict("独立包与受控站点痕迹冲突");
        return {};
    }
    if (deployment.mode != ReleaseMode::Controlled || !deployment.projectInstalled || !deployment.monitorUps ||
        deployment.standaloneInstalled || deployment.standaloneUps || deployment.epochParentApproved)
        return conflict("受控发布链不完整或混装");
    if (!policyId(deployment.node) || !deployment.generation || deployment.generation >= (Generation{1} << 53))
        return denied("受控节点名或代次超出站点策略范围");
    if (!deployment.policy || !deployment.upgradeGuard || !deployment.journal || !deployment.witnessLibrary ||
        !deployment.gatewayServices || !deployment.healthWatchdog || !deployment.systemMonitor || !deployment.mirror)
        return denied("缺受控守卫、见证库或公共组");
    if ((deployment.role == Role::Coord && !deployment.agcInstance) || (deployment.role == Role::Ccu && !deployment.fieldDriver) ||
        (deployment.role == Role::Scada && (!deployment.history || !deployment.projection)))
        return denied("缺角色必需实例");
    return {};
}

Admission::Admission(const Deployment& deployment, const ProcessEvidence& process)
    : process_(process), mode_(deployment.mode), poweroff_(deployment.poweroff),
      witness_(deployment.witness) {}

ProcessObservation Admission::observe() const {
    return witness_ ? witness_->current(process_) : nullptr;
}

bool Admission::matches(const Deployment& deployment) const {
    if (mode_ == ReleaseMode::Standalone && (poweroff_ != deployment.poweroff ||
        !standaloneReady(deployment, Program::UpsGuard))) return false;
    return mode_ == deployment.mode && witness_ == deployment.witness &&
           sameProcess(process_, deployment.approvedUnit) && deployment.node == process_.node &&
           deployment.role == process_.role && deployment.generation == process_.generation;
}

namespace {
Result<ProcessEvidence> checkAdmission(const Deployment& deployment, Program program,
                                       const std::optional<ProcessEvidence>& approval,
                                       const std::optional<ProcessEvidence>& observed) {
    if (auto checked = checkMode(deployment); !checked) return checked.error();
    if (!deployment.generation || deployment.node.empty() || !deployment.dependenciesVerified ||
        !deployment.uniqueInstances) return denied("缺配置、依赖或实例冲突");
    if (deployment.mode == ReleaseMode::Standalone) {
        if (!standaloneReady(deployment, program)) return denied("独立包缺单元、角色或依赖");
        if (program != Program::UpsGuard) {
            // 普通独立单元只判依赖，不签发可用于电源保护的进程身份。
            ProcessEvidence unit;
            unit.program = program;
            unit.role = deployment.role;
            unit.node = deployment.node;
            unit.generation = deployment.generation;
            return unit;
        }
    } else if (deployment.mode != ReleaseMode::Controlled || !controlledRole(deployment.role, program) ||
               (program != Program::SystemMonitor && deployment.upsBlocked)) {
        return denied("受控角色或电源联锁不允许启动");
    }
    if (!approval || !observed || !sameProcess(*approval, *observed) ||
        !processMatches(deployment, program, *observed))
        return denied("实际进程、批准单元或本次启动见证不符");
    return *observed;
}
}

Result<Admission> admitProgram(const Deployment& deployment, Program program,
                               const std::optional<ProcessEvidence>& approval,
                               const std::optional<ProcessEvidence>& observed, AdmissionJournal* journal) {
    const auto result = checkAdmission(deployment, program, approval, observed);
    if (journal) {
        AdmissionEvent event{program, deployment.generation, {}};
        if (!result) event.rejection = result.error().code;
        journal->append(event);
    }
    if (!result) return result.error();
    return Admission(deployment, result.value());
}

namespace {
bool eligible(const Deployment& deployment, const Admission& admission) {
    const auto expected = deployment.mode == ReleaseMode::Controlled ? Program::SystemMonitor : Program::UpsGuard;
    return deployment.dependenciesVerified && deployment.uniqueInstances && deployment.contactsVerified &&
           admission.program() == expected && admission.matches(deployment) && checkMode(deployment);
}
}

Result<UpsOwner> acquireUps(const Deployment& deployment, const Admission& admission, ExclusiveLocks& locks) {
    if (!eligible(deployment, admission) || !admission.alive()) return denied("电源保护进程未获准或已失效");
    auto lock = locks.tryAcquire({upsOwnerPath}, admission.generation());
    if (!lock) {
        if (lock.error().code == ErrorCode::Busy && deployment.mode == ReleaseMode::Controlled)
            return Error{ErrorCode::UpsUnavailable, upsOwnerPath, "监控可存活，电源保护线程不得启动"};
        return lock.error();
    }
    // 先分配占用并复制准入材料，保证异常退出时先解除保护，再析构锁句柄。
    auto occupation = std::make_unique<UpsOwner::Occupation>(std::move(lock.value()));
    UpsOwner owner(admission, std::move(occupation));
    const auto& admitted = owner.admission_;
    const auto observed = admitted.observe();
    const auto& handle = owner.occupation_->lock;
    auto held = handle ? handle->protect({upsOwnerPath}, admitted.generation()) : nullptr;
    if (!held || !eligible(deployment, admitted) || !admitted.alive(observed))
        return Error{ErrorCode::StaleManifest, upsOwnerPath, "抢锁期间进程见证或本次占用失效"};
    return owner;
}

UpsStatus UpsOwner::status(const Deployment& deployment, bool threadReady) {
    if (!occupation_) return {};
    auto& owner = *occupation_;
    const bool suppressed = admission_.poweroffSuppressed();
    Generation before;
    bool interrupted;
    {
        std::lock_guard guard(owner.mutex);
        before = owner.revocations;
        interrupted = !before && owner.observing;
        if (interrupted) ++owner.revocations;
        else if (!before) owner.observing = true;
    }
    // 查询重叠时先撤销原占用。释放尚未完成也不能重新取得旧占用的就绪状态。
    if (interrupted) owner.lock->release();
    // 见证可能仍在处理本次通知。重叠或已撤销时不再进入见证，保守报告未存活。
    if (before || interrupted) return {false, false, false, suppressed};

    // 见证或锁查询异常同样撤销。释放时不持本地互斥量，以免阻塞竞争方。
    struct Observation {
        Occupation& owner;
        bool confirmed = false;
        ~Observation() {
            if (confirmed) return;
            {
                std::lock_guard guard(owner.mutex);
                owner.observing = false;
                ++owner.revocations;
            }
            owner.lock->release();
        }
    } observation{owner};
    const auto observed = admission_.observe();
    auto held = owner.lock->protect({upsOwnerPath}, admission_.generation());
    std::lock_guard guard(owner.mutex);
    const bool eligibleNow = held && before == owner.revocations && eligible(deployment, admission_);
    // 锁和本地占用仍受保护，查锁期间撤销的启动凭证不能用于本次交付。
    const bool alive = admission_.alive(observed);
    if (!eligibleNow || !alive)
        return {alive, false, false, suppressed};
    observation.confirmed = true;
    owner.observing = false;
    return {alive, true, threadReady && !suppressed, suppressed};
}
}
