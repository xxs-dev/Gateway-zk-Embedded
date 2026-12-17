#include "edge_gateway/hal/linux/can.hpp"
#include "file.hpp"
#include "digest.hpp"
#include <cstring>
#include <filesystem>
#include <linux/can/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>

namespace edge_gateway::hal {
namespace {
// 内核消息中的属性允许填充字节，按实际长度读取，拒绝重复和截断。
const rtattr* field(const void* data, int length, unsigned type) {
    const rtattr* result = nullptr;
    for (auto entry = static_cast<const rtattr*>(data); RTA_OK(entry, length);
         entry = RTA_NEXT(entry, length)) {
        if ((entry->rta_type & NLA_TYPE_MASK) != type) continue;
        if (result) return nullptr;
        result = entry;
    }
    return length == 0 ? result : nullptr;
}

const rtattr* child(const rtattr* parent, unsigned type) {
    return parent ? field(RTA_DATA(parent), RTA_PAYLOAD(parent), type) : nullptr;
}

template<class T>
bool extract(const rtattr* entry, T& result) {
    if (!entry || RTA_PAYLOAD(entry) != sizeof(T)) return false;
    std::memcpy(&result, RTA_DATA(entry), sizeof(T));
    return true;
}
}

CanController CanOps::controller(const std::string& name, int index) const {
    if (!linux_detail::component(name) || index <= 0 || if_nametoindex(name.c_str()) != unsigned(index)) return {};
    linux_detail::File channel(socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE));
    timeval timeout{0, 100000};
    if (!channel || setsockopt(channel.number, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) return {};
    struct {
        nlmsghdr header;
        ifinfomsg link;
    } query{};
    query.header.nlmsg_len = NLMSG_LENGTH(sizeof(query.link));
    query.header.nlmsg_type = RTM_GETLINK;
    query.header.nlmsg_flags = NLM_F_REQUEST;
    query.header.nlmsg_seq = 1;
    query.link.ifi_index = index;
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    if (sendto(channel.number, &query, sizeof(query), 0, reinterpret_cast<sockaddr*>(&kernel),
               sizeof(kernel)) != sizeof(query)) return {};
    alignas(nlmsghdr) char buffer[32768];
    socklen_t size = sizeof(kernel);
    auto length = recvfrom(channel.number, buffer, sizeof(buffer), MSG_TRUNC,
                           reinterpret_cast<sockaddr*>(&kernel), &size);
    auto reply = reinterpret_cast<const nlmsghdr*>(buffer);
    if (length <= 0 || length > static_cast<ssize_t>(sizeof(buffer)) || kernel.nl_pid ||
        !NLMSG_OK(reply, length) || reply->nlmsg_seq != 1 || reply->nlmsg_type != RTM_NEWLINK ||
        reply->nlmsg_len < NLMSG_LENGTH(sizeof(ifinfomsg))) return {};
    auto link = static_cast<const ifinfomsg*>(NLMSG_DATA(reply));
    if (link->ifi_index != index || !(link->ifi_flags & IFF_UP)) return {};
    auto info = field(IFLA_RTA(link), IFLA_PAYLOAD(reply), IFLA_LINKINFO);
    auto kind = child(info, IFLA_INFO_KIND);
    if (!kind || RTA_PAYLOAD(kind) != 4 || std::memcmp(RTA_DATA(kind), "can", 4)) return {};
    auto data = child(info, IFLA_INFO_DATA);
    can_ctrlmode mode{};
    can_bittiming arbitration{}, fast{};
    unsigned state;
    if (!extract(child(data, IFLA_CAN_CTRLMODE), mode) || !extract(child(data, IFLA_CAN_STATE), state) ||
        !extract(child(data, IFLA_CAN_BITTIMING), arbitration)) return {};
    if ((mode.flags & CAN_CTRLMODE_FD) && !extract(child(data, IFLA_CAN_DATA_BITTIMING), fast)) return {};
    std::error_code error;
    auto path = std::filesystem::canonical("/sys/class/net/" + name + "/device", error);
    if (error || path.string().rfind("/sys/devices/", 0) || if_nametoindex(name.c_str()) != unsigned(index)) return {};
    CanController live;
    live.location = path.filename().string();
    live.physicalKey = "net:net-" + linux_detail::sha256Hex(path.string().substr(5));
    live.bitrate = arbitration.bitrate;
    live.dataBitrate = fast.bitrate;
    live.mode = mode.flags;
    if (state == CAN_STATE_ERROR_ACTIVE) live.state = BusState::Active;
    if (state == CAN_STATE_BUS_OFF) live.state = BusState::BusOff;
    if (state == CAN_STATE_ERROR_PASSIVE) live.state = BusState::Passive;
    return live;
}
}
