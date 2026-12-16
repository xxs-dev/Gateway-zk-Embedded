#include "ownership.hpp"
#include "edge_gateway/hal/can.hpp"
#include "edge_gateway/hal/storage.hpp"

namespace edge_gateway::hal {
Result<void> checkDeadline(const LiveState& state, Deadline deadline) {
    if (state.now() >= deadline) return Error{ErrorCode::Timeout, "deadline", "已到截止时间"};
    return {};
}

Result<void> verifyReadback(const Rs485State& expected, const Result<Rs485State>& observed) {
    if (!observed) return observed.error();
    const auto& actual = observed.value();
    if (expected.direction == Rs485Mode::Unknown || expected.direction != actual.direction ||
        expected.rtsOnSend != actual.rtsOnSend || expected.rtsAfterSend != actual.rtsAfterSend ||
        expected.beforeMs != actual.beforeMs || expected.afterMs != actual.afterMs ||
        expected.receiveDuringSend != actual.receiveDuringSend)
        return Error{ErrorCode::ReadbackFailed, "serial", "串口方向、极性、延时或回显与要求不符"};
    return {};
}

Result<void> Serial::open(Lease& lease, SerialSettings settings, const WritePermit& permit) {
    const auto owner = lease.owner_;
    if (!owner || !owner->serialDirection || dynamic_cast<Serial*>(owner->backend.get()) != this)
        return Error{ErrorCode::PermissionDenied, "serial", "没有本次串口的独占租约"};
    // 每次尝试都撤销上次就绪状态，配置失败后不能继续用旧许可发送。
    owner->serialReady = false;
    const auto& frozen = *owner->serialDirection;
    if (!verifyReadback(frozen, settings.requested))
        return Error{ErrorCode::PermissionDenied, owner->endpoint.terminal, "打开参数与批准的换向配置不符"};
    auto result = lease.perform(permit, *owner->backend, owner->endpoint.terminal, Action::Configure, [&] {
        if (auto configured = configure(*owner->handle, settings); !configured) return configured;
        return verifyReadback(frozen, readback(lease));
    });
    if (!result) return result;
    if (!owner->active() || lease.owner_ != owner)
        return Error{ErrorCode::StaleManifest, owner->endpoint.terminal, "回读期间串口租约失效"};
    owner->serialReady = true;
    return {};
}

Result<void> checkCanFrame(const CanSettings& settings, const Frame& frame) {
    if ((frame.fd && !settings.fdEnabled) || frame.bytes.size() > (frame.fd ? 64u : 8u) ||
        frame.error || frame.id > (frame.extended ? 0x1fffffffu : 0x7ffu))
        return Error{ErrorCode::MissingCapability, "can", "帧类型、标识或长度不符"};
    return {};
}

Result<void> checkCanConfiguration(const CanSettings& settings) {
    if (!settings.manageInterface)
        return Error{ErrorCode::PermissionDenied, "can", "禁止重配非托管接口"};
    return {};
}

Result<void> verifyPath(const VerifiedPath& path, const std::string& expectedVolume) {
    if (!path.directory || expectedVolume.empty() || path.volume != expectedVolume ||
        path.filesystem.empty() || path.kind == DataKind::Unknown)
        return Error{ErrorCode::WrongVolume, "storage", "目录、文件系统或卷身份不符"};
    if (!path.writable || path.instance.empty())
        return Error{ErrorCode::PermissionDenied, "storage", "只读或未指定实例"};
    return {};
}

Result<SpaceReport> checkSpace(const StoragePlan& plan, const std::string& expectedVolume, SpaceReport space) {
    if (auto valid = verifyPath(plan.target, expectedVolume); !valid) return valid.error();
    if (!space.freeInodes || plan.reserved > space.freeBytes || plan.cost > space.freeBytes - plan.reserved ||
        space.used > plan.quota || plan.cost > plan.quota - space.used)
        return Error{ErrorCode::InsufficientSpace, "storage", "预留、索引节点或额度不足"};
    return space;
}
}
