#pragma once

#include "edge_gateway/hal/linux/device.hpp"

namespace edge_gateway::hal {

enum class SerialWriteStage { BeforeWrite, Partial, Draining, Sent };

class LinuxSerialBackend final : public ResourceBackend, public Serial {
    std::shared_ptr<DeviceOps> ops_;
    std::chrono::milliseconds timeout_;
    Result<void> configure(HeldResource&, const SerialSettings&) override;
    Result<Rs485State> readback(const HeldResource&) const override;
public:
    LinuxSerialBackend(std::shared_ptr<ResourceManager> manager, std::shared_ptr<const LiveState> state,
                       std::shared_ptr<DeviceOps> ops = std::make_shared<DeviceOps>(),
                       std::chrono::milliseconds timeout = std::chrono::seconds(1))
        : ResourceBackend(manager, state), ops_(std::move(ops)), timeout_(timeout) {}
    Result<Resource> inspect(const Profile&, const std::string&) const override;
    Result<std::unique_ptr<HeldResource>> reserve(const Resource&, Generation) override;
    Result<std::vector<std::uint8_t>> read(Lease&, Deadline) override;
    Result<void> write(Lease&, const std::vector<std::uint8_t>&, const WritePermit&) override;
    Result<std::vector<std::uint8_t>> readAvailable(Lease&);
    Result<void> writeGuarded(Lease&, const std::vector<std::uint8_t>&, const WritePermit&,
                              const std::function<void()>& beforeWrite, SerialWriteStage* stage = nullptr);
};

}
