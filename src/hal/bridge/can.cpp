#include "edge_gateway/hal/bridge/can.hpp"
#include <algorithm>
#include "../linux/digest.hpp"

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
    const auto& board = site.detected.board;
    const bool onboard = board.vendor == "Tronlong" && board.carrierRevision == "V1.1";
    require(!onboard || port_.terminal == "CAN0_H-L", "V1.1 仅允许已核准的板载端子 17/18");
    bus_ = std::make_shared<LinuxCanBackend>(site.manager, site.detected.state(), std::move(operations),
                                             std::chrono::seconds(1), onboard);
    assembly_ = site.acquire({port_.terminal}, {{BackendKind::Can, bus_}});
    std::string identity;
    auto append = [&](const std::string& value) { identity += std::to_string(value.size()) + ":" + value; };
    for (const auto& value : {site.detected.device, board.vendor, board.product, board.carrierRevision,
                              board.wiringRevision, port_.terminal, site.detected.digest,
                              std::to_string(site.detected.generation)}) append(value);
    for (const auto& key : lease().physicalKeys()) append(key);
    partition_ = "hal-v1-" + linux_detail::sha256Hex(identity);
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

BusState CanHalBridge::state() const { return checked(bus_->liveState(port_.terminal)); }

std::optional<Frame> CanHalBridge::receive(int timeoutMs) {
    auto result = bus_->receive(lease(), std::chrono::steady_clock::now() +
                                        std::chrono::milliseconds(std::max(1, timeoutMs)));
    if (!result && result.error().code == ErrorCode::Timeout) return {};
    auto frame = checked(std::move(result));
    // 普通帧不能证明总线已经恢复，也不能让速率或物理位置不符的接口重新上线。
    if (!frame.error && state() != BusState::Active) return {};
    return frame;
}

void CanHalBridge::send(const Frame& frame, bool remote) {
    require(!remote && !listenOnly_, "不允许远程请求帧或只听模式发送");
    checked(bus_->send(lease(), frame, permit(lease(), Action::Transmit)));
}

}
