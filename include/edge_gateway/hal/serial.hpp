#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

enum class Rs485Mode { Unknown, None, HardwareAuto, Ioctl };
struct Rs485State {
    Rs485Mode direction = Rs485Mode::Unknown;
    std::optional<bool> rtsOnSend, rtsAfterSend;
    unsigned beforeMs = 0, afterMs = 0;
    bool receiveDuringSend = false;
};
struct SerialSettings {
    unsigned baud = 0, dataBits = 8, stopBits = 1;
    enum class Parity { None, Even, Odd } parity = Parity::None;
    Rs485State requested;
};
Result<void> verifyReadback(const Rs485State& expected, const Result<Rs485State>& observed);
struct Serial : Backend {
    virtual Result<void> open(Lease&, const SerialSettings&) = 0;
    virtual Result<Rs485State> readback(const Lease&) const = 0;
    virtual Result<std::vector<std::uint8_t>> read(Lease&, Deadline) = 0;
    virtual Result<void> write(Lease&, const std::vector<std::uint8_t>&, const WritePermit&) = 0;
};

}
