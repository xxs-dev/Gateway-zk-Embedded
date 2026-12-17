#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

enum class BusState { Unknown, Down, Active, Passive, BusOff };
struct CanSettings {
    unsigned bitrate = 0, dataBitrate = 0;
    bool fdEnabled = false, manageInterface = false, startupWrites = false;
};
struct Frame {
    std::uint32_t id = 0;
    bool fd = false, extended = false, error = false;
    std::vector<std::uint8_t> bytes;
};
bool validCanLength(bool fd, std::size_t length);
Result<void> checkCanFrame(const CanSettings&, const Frame&);
Result<void> checkCanConfiguration(const CanSettings&);
struct CanBus : Backend {
    virtual Result<BusState> inspect(PortId) const = 0;
    virtual Result<void> bind(Lease&, const CanSettings&) = 0;
    virtual Result<void> configure(Lease&, const CanSettings&, const WritePermit&) = 0;
    virtual Result<Frame> receive(Lease&, Deadline) = 0;
    virtual Result<void> send(Lease&, const Frame&, const WritePermit&) = 0;
};

}
