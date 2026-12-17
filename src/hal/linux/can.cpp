#include "edge_gateway/hal/linux/can.hpp"
#include "device.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <linux/can.h>
#include <linux/can/netlink.h>
#include <linux/can/error.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

namespace edge_gateway::hal {

int CanOps::create() const { return socket(PF_CAN, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, CAN_RAW); }
int CanOps::option(int descriptor, int name, const void* value, unsigned size) const {
    return setsockopt(descriptor, SOL_CAN_RAW, name, value, size);
}
int CanOps::bindIndex(int descriptor, int index) const {
    sockaddr_can address{};
    address.can_family = AF_CAN;
    address.can_ifindex = index;
    return ::bind(descriptor, reinterpret_cast<sockaddr*>(&address), sizeof(address));
}

namespace {
using namespace linux_detail;
struct Channel final : DeviceHandle {
    CanPort port;
    BusState state = BusState::Unknown;
    int boundIndex = 0, boundMtu = 0;
    Generation revision = 0;
    bool replaced = false;
    std::shared_ptr<ReadWait> readers;

    void closeChannel() {
        if (readers) readers->cancel();
        readers.reset();
        device = File();
        ++revision;
    }
    Channel(const Resource& resource, const CanPort& bus) : DeviceHandle(resource), port(bus) {}

    int index(const CanOps& ops, int descriptor, int& mtu) {
        ifreq request{};
        const auto& name = port.candidate;
        if (!component(name) || name.size() >= IFNAMSIZ) return -1;
        std::memcpy(request.ifr_name, name.data(), name.size());
        if (ops.control(descriptor, SIOCGIFINDEX, &request)) return -1;
        const auto index = request.ifr_ifindex;
        // 首绑后，收发、查询和重绑始终对照同一基线。查询失败不能证明设备被替换。
        if (boundIndex && index != boundIndex) replaced = true;
        if (replaced || index <= 0 || !resource.physicalKeys.count("ifindex:" + std::to_string(index)) ||
            ops.control(descriptor, SIOCGIFMTU, &request)) return -1;
        if (boundIndex && request.ifr_mtu != boundMtu) replaced = true;
        if (replaced ||
            request.ifr_mtu < static_cast<int>(port.settings.fdEnabled ? CANFD_MTU : CAN_MTU) ||
            (request.ifr_mtu != CAN_MTU && request.ifr_mtu != CANFD_MTU)) return -1;
        mtu = request.ifr_mtu;
        if (ops.control(descriptor, SIOCGIFFLAGS, &request)) return -1;
        const bool up = request.ifr_flags & IFF_UP;
        if (ops.control(descriptor, SIOCGIFINDEX, &request)) return -1;
        if (boundIndex && request.ifr_ifindex != boundIndex) replaced = true;
        if (replaced || request.ifr_ifindex != index) return -1;
        return up ? index : 0;
    }

    int verify(const CanOps& ops) {
        if (!device) return -1;
        int mtu = 0;
        const int actual = index(ops, device.number, mtu);
        if (actual == boundIndex && mtu == boundMtu) return actual;
        closeChannel();
        return actual == 0 ? 0 : -1;
    }

    BusState sample(const CanOps& ops, bool onboard) {
        const auto live = ops.controller(port.candidate, boundIndex);
        const auto& approved = port.settings;
        // V1.1 端子 17/18 对应 PB7/8 的 CAN1，位置与接口改名无关。
        if (onboard && live.location != "4541800.can" && live.location != "04541800.can")
            return BusState::Unknown;
        if (!resource.physicalKeys.count(live.physicalKey) ||
            live.bitrate != approved.bitrate || live.dataBitrate != approved.dataBitrate ||
            live.mode != unsigned(approved.fdEnabled ? CAN_CTRLMODE_FD : 0)) return BusState::Unknown;
        if (live.state == BusState::BusOff) state = BusState::BusOff;
        return state == BusState::BusOff ? state : live.state;
    }

    void observe(const can_frame& frame) {
        if (frame.can_id & CAN_ERR_BUSOFF) state = BusState::BusOff;
        else if (frame.can_id & CAN_ERR_RESTARTED) state = BusState::Active;
        else if (state != BusState::BusOff && (frame.can_id & CAN_ERR_CRTL) && frame.can_dlc >= 2) {
            if (frame.data[1] & (CAN_ERR_CRTL_RX_PASSIVE | CAN_ERR_CRTL_TX_PASSIVE))
                state = BusState::Passive;
            else if (frame.data[1] & CAN_ERR_CRTL_ACTIVE) state = BusState::Active;
        }
    }
};

bool uniqueIndex(const Keys& keys) {
    int index = 0;
    for (const auto& key : keys) {
        if (key.compare(0, 8, "ifindex:")) continue;
        if (index || key.size() == 8 || key[8] == '0') return false;
        const auto end = key.data() + key.size();
        auto value = std::from_chars(key.data() + 8, end, index);
        if (value.ec != std::errc{} || value.ptr != end || index <= 0) return false;
    }
    return index > 0;
}

bool sameSettings(const CanSettings& a, const CanSettings& b) {
    return a.bitrate == b.bitrate && a.dataBitrate == b.dataBitrate && a.fdEnabled == b.fdEnabled &&
           a.manageInterface == b.manageInterface && a.startupWrites == b.startupWrites;
}

Result<Frame> decode(Channel& channel, const canfd_frame& packet, ssize_t count) {
    Frame frame;
    frame.fd = count == CANFD_MTU;
    if (count != CAN_MTU && !frame.fd) return channel.failure();
    // 只接受内核标注帧型的 FDF 位，接口无法表达的 BRS、ESI 和未知位均拒绝。
    constexpr unsigned fdFlags = 0x04;
    if (frame.fd && (!channel.port.settings.fdEnabled || (packet.flags & ~fdFlags))) return channel.failure();
    // 两种内核帧的标识、长度和数据起始位置相同，不能用载荷长度猜帧型。
    frame.error = packet.can_id & CAN_ERR_FLAG;
    frame.extended = packet.can_id & CAN_EFF_FLAG;
    frame.id = packet.can_id & CAN_EFF_MASK;
    if (!validCanLength(frame.fd, packet.len) || (packet.can_id & CAN_RTR_FLAG) ||
        (!frame.error && !frame.extended && frame.id > CAN_SFF_MASK)) return channel.failure();
    if (frame.error) {
        if (frame.fd || frame.extended || packet.len != CAN_ERR_DLC) return channel.failure();
        can_frame error{};
        std::memcpy(&error, &packet, sizeof error);
        channel.observe(error);
    }
    frame.bytes.assign(packet.data, packet.data + packet.len);
    return frame;
}
}

Result<Resource> LinuxCanBackend::inspect(const Profile& profile, const std::string& name) const {
    for (const auto& port : profile.can) {
        if (port.terminal != name || !ops_ || !port.verified || (port.settings.fdEnabled && !port.fdVerified))
            continue;
        const auto keys = manager().resolve(port.candidate);
        if (!keys) return keys.error();
        if (!uniqueIndex(keys.value())) return Error{ErrorCode::Ambiguous, name, "总线必须有唯一接口索引"};
        return describe(name, BackendKind::Can, keys.value(), port);
    }
    return Error{ErrorCode::MissingCapability, name, "总线或 FD 未验证"};
}

Result<std::unique_ptr<HeldResource>> LinuxCanBackend::reserve(const Resource& resource, Generation) {
    auto data = dynamic_cast<const Parameters<CanPort>*>(resource.details.get());
    if (!data) return Error{ErrorCode::MissingCapability, resource.terminal, "缺少总线核验记录"};
    return std::unique_ptr<HeldResource>(new Channel(resource, data->value));
}

Result<BusState> LinuxCanBackend::inspect(PortId name) const {
    BusState state = BusState::Unknown;
    auto result = query(name, [&](HeldResource& held) -> Result<void> {
        auto& channel = static_cast<Channel&>(held);
        if (!channel.device) return channel.failure();
        const auto index = channel.verify(*ops_);
        if (index < 0) return channel.failure();
        state = index ? channel.state : BusState::Down;
        return {};
    });
    if (!result) return result.error();
    return state;
}

Result<BusState> LinuxCanBackend::liveState(PortId name) const {
    BusState state = BusState::Unknown;
    auto result = query(name, [&](HeldResource& held) -> Result<void> {
        auto& channel = static_cast<Channel&>(held);
        auto index = channel.verify(*ops_);
        if (index < 0) return channel.failure();
        state = index ? channel.sample(*ops_, onboard_) : BusState::Down;
        return {};
    });
    if (!result) return result.error();
    return state;
}

Result<void> LinuxCanBackend::bind(Lease& lease, const CanSettings& settings) {
    const auto requested = settings;
    return access(lease, [&](HeldResource& held) -> Result<void> {
        auto& channel = static_cast<Channel&>(held);
        channel.closeChannel();
        if (channel.state == BusState::Active) channel.state = BusState::Unknown;
        const auto& approved = channel.port.settings;
        if (channel.replaced || !sameSettings(requested, approved) || (approved.fdEnabled && !channel.port.fdVerified))
            return Error{ErrorCode::PermissionDenied, channel.port.terminal, "总线参数与批准值不符"};
        File socket(ops_->create());
        int before = 0, after = 0;
        const auto index = socket ? channel.index(*ops_, socket.number, before) : -1;
        if (index <= 0) return channel.failure();
        const int enable = 1;
        const can_err_mask_t errors = CAN_ERR_MASK;
        if ((approved.fdEnabled && ops_->option(socket.number, CAN_RAW_FD_FRAMES, &enable, sizeof enable)) ||
            ops_->option(socket.number, CAN_RAW_ERR_FILTER, &errors, sizeof errors) ||
            ops_->bindIndex(socket.number, index) || channel.index(*ops_, socket.number, after) != index ||
            before != after || !current(held))
            return channel.failure();
        channel.readers = std::make_shared<ReadWait>();
        if (!channel.readers->available()) return channel.failure();
        channel.device = std::move(socket);
        if (!channel.boundIndex) {
            channel.boundIndex = index;
            channel.boundMtu = after;
        }
        // 接口启用不能证明控制器已恢复。首绑保留未知，重绑保留已经收到的故障。
        return {};
    });
}

Result<void> LinuxCanBackend::configure(Lease& lease, const CanSettings& settings, const WritePermit& permit) {
    if (auto allowed = checkCanConfiguration(settings); !allowed) return allowed;
    return change(lease, permit, Action::Configure, [](HeldResource&) -> Result<void> {
        return Error{ErrorCode::MissingCapability, "can", "当前后端不提供链路启停和配速"};
    });
}

Result<Frame> LinuxCanBackend::receive(Lease& lease, Deadline deadline) {
    Frame frame;
    auto result = access(lease, [&](HeldResource& held) -> Result<void> {
        auto& channel = static_cast<Channel&>(held);
        if (!channel.device) return channel.failure();
        const auto revision = channel.revision;
        const auto readers = channel.readers;
        const int descriptor = channel.device.number;
        for (;;) {
            auto ready = waitReadable(held, deadline, readers, [&](Deadline end) {
                return readers->wait(descriptor, end);
            });
            if (!ready) return ready;
            if (revision != channel.revision || channel.verify(*ops_) <= 0 || !current(held) ||
                std::chrono::steady_clock::now() >= deadline) return channel.failure();
            canfd_frame packet{};
            const auto count = recv(channel.device.number, &packet, sizeof packet, MSG_TRUNC | MSG_DONTWAIT);
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            auto decoded = decode(channel, packet, count);
            if (!decoded) return decoded.error();
            if (channel.verify(*ops_) <= 0 || !current(held) ||
                std::chrono::steady_clock::now() >= deadline) return channel.failure();
            frame = std::move(decoded.value());
            return {};
        }
    });
    if (!result) return result.error();
    return frame;
}

Result<void> LinuxCanBackend::send(Lease& lease, const Frame& frame, const WritePermit& permit) {
    auto deadline = std::chrono::steady_clock::now() + timeout_;
    CanSettings limits{};
    limits.fdEnabled = true;
    if (auto valid = checkCanFrame(limits, frame); !valid) return valid;
    canfd_frame packet{};
    packet.can_id = frame.id | (frame.extended ? CAN_EFF_FLAG : 0);
    packet.len = frame.bytes.size();
    std::copy(frame.bytes.begin(), frame.bytes.end(), packet.data);
    const ssize_t size = frame.fd ? CANFD_MTU : CAN_MTU;
    return change(lease, permit, Action::Transmit, [&](HeldResource& held) -> Result<void> {
        auto& channel = static_cast<Channel&>(held);
        deadline = limitWait(deadline);
        if ((size == CANFD_MTU && !channel.port.settings.fdEnabled) ||
            channel.state == BusState::BusOff || channel.verify(*ops_) <= 0) return channel.failure();
        for (;;) {
            auto ready = waitReady(channel.device.number, POLLOUT, deadline);
            if (!ready) return ready;
            if (channel.verify(*ops_) <= 0 || channel.sample(*ops_, onboard_) != BusState::Active ||
                channel.verify(*ops_) <= 0) return channel.failure();
            if (!current(held)) return Error{ErrorCode::StaleManifest, channel.port.terminal, "总线发送许可已失效"};
            if (std::chrono::steady_clock::now() >= deadline)
                return Error{ErrorCode::Timeout, channel.port.terminal, "总线发送超时"};
            auto count = ::send(channel.device.number, &packet, size, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (count != size) return channel.failure();
            return {};
        }
    });
}
}
