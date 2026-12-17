#include "edge_gateway/hal/bridge/can.hpp"
#include <algorithm>

namespace edge_gateway::hal::bridge {

CanHalBridge::CanHalBridge(const StartupHalBridge& site, const CanProtocolConfig& config,
                           std::shared_ptr<CanOps> operations) : listenOnly_(config.listenOnly) {
    require(config.transportMode == "socketcan", "只接受已绑定的 SocketCAN 总线");
    for (const auto& port : site.profile().can) {
        if (config.interfaceName != port.candidate && config.interfaceName != port.terminal) continue;
        require(port_.terminal.empty(), "CAN 端子映射不唯一");
        port_ = port;
    }
    require(!port_.terminal.empty(), "未批准该 CAN 接口 " + config.interfaceName);
    const auto& settings = port_.settings;
    require(!settings.manageInterface, "当前后端未授权管理总线配速");
    require(config.fdEnabled == settings.fdEnabled && config.bitrate > 0 &&
            static_cast<unsigned>(config.bitrate) == settings.bitrate &&
            (!config.fdEnabled || (config.dataBitrate > 0 &&
             static_cast<unsigned>(config.dataBitrate) == settings.dataBitrate)), "CAN 参数与批准值不同");
    bus_ = std::make_shared<LinuxCanBackend>(site.manager, site.detected.state(), std::move(operations));
    assembly_ = site.acquire({port_.terminal}, {{BackendKind::Can, bus_}});
}

void CanHalBridge::bind() {
    // 链路断开时后端会关闭套接字。恢复后仍用原租约重绑，不能借重绑清掉总线故障。
    if (bound_) {
        auto state = bus_->inspect(port_.terminal);
        if (state && state.value() != BusState::Down) return;
        bound_ = false;
    }
    checked(bus_->bind(lease(), port_.settings));
    bound_ = true;
}

BusState CanHalBridge::state() const { return checked(bus_->inspect(port_.terminal)); }

std::optional<Frame> CanHalBridge::receive(int timeoutMs) {
    auto result = bus_->receive(lease(), std::chrono::steady_clock::now() +
                                        std::chrono::milliseconds(std::max(1, timeoutMs)));
    if (!result && result.error().code == ErrorCode::Timeout) return {};
    auto frame = checked(std::move(result));
    // 普通帧不能证明控制器已经退出总线关闭状态。
    if (!frame.error && state() == BusState::BusOff) return {};
    return frame;
}

void CanHalBridge::send(const Frame& frame, bool remote) {
    require(!remote && !listenOnly_, "不允许远程请求帧或只听模式发送");
    checked(bus_->send(lease(), frame, permit(lease(), Action::Transmit)));
}

}
