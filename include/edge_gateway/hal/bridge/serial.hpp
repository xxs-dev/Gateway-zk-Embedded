#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include "edge_gateway/hal/linux/serial.hpp"
#include "edge_gateway/serial_port.hpp"

namespace edge_gateway::hal::bridge {

class SerialHalBridge final : public ISerialPort {
    StartupHalBridge site_;
    SerialSettings settings_;
    std::string terminal_;
    int timeoutMs_;
    std::shared_ptr<LinuxSerialBackend> backend_;
    Assembly reserved_, assembly_;
    std::vector<std::uint8_t> buffered_;
    Lease& lease();
public:
    SerialHalBridge(StartupHalBridge, const SerialPortOptions&,
                    std::shared_ptr<DeviceOps> = std::make_shared<DeviceOps>());
    void open() override;
    bool isOpen() const override;
    void close() override;
    void write(const std::vector<std::uint8_t>&) override;
    void write(const std::vector<std::uint8_t>&, const BeforePhysicalWrite&) override;
    std::vector<std::uint8_t> read(std::size_t, int) override;
};

std::shared_ptr<ISerialPort> serialPortFor(const SerialPortOptions&);
}
