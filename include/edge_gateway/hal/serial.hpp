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
struct HeldResource;
struct Serial : Backend {
private:
    // 配置只接收本次独占句柄，预占时还没有配置许可。
    virtual Result<void> configure(HeldResource&, const SerialSettings&) = 0;
    // 回读沿用配置时受保护的句柄，不再通过公开租约申请整组锁。
    virtual Result<Rs485State> readback(const HeldResource&) const = 0;
public:
    Result<void> open(Lease&, SerialSettings, const WritePermit&);
    virtual Result<std::vector<std::uint8_t>> read(Lease&, Deadline) = 0;
    virtual Result<void> write(Lease&, const std::vector<std::uint8_t>&, const WritePermit&) = 0;
};

}
