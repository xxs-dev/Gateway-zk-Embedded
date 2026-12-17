#pragma once

#include "edge_gateway/hal/linux/device.hpp"

namespace edge_gateway::hal {

struct CanController {
    std::string physicalKey, location;
    unsigned bitrate = 0, dataBitrate = 0, mode = 0;
    BusState state = BusState::Unknown;
};

struct CanOps : DeviceOps {
    virtual CanController controller(const std::string& name, int index) const;
    virtual int create() const;
    virtual int option(int descriptor, int name, const void* value, unsigned size) const;
    virtual int bindIndex(int descriptor, int index) const;
};

class LinuxCanBackend final : public LinuxPeripheral, public CanBus {
    std::shared_ptr<CanOps> ops_;
    std::chrono::milliseconds timeout_;
    bool onboard_;
public:
    LinuxCanBackend(std::shared_ptr<ResourceManager> manager, std::shared_ptr<const LiveState> state,
                    std::shared_ptr<CanOps> ops = std::make_shared<CanOps>(),
                    std::chrono::milliseconds timeout = std::chrono::seconds(1), bool onboard = false)
        : LinuxPeripheral(manager, state), ops_(std::move(ops)), timeout_(timeout), onboard_(onboard) {}
    Result<Resource> inspect(const Profile&, const std::string&) const override;
    Result<std::unique_ptr<HeldResource>> reserve(const Resource&, Generation) override;
    Result<BusState> inspect(PortId) const override;
    Result<BusState> liveState(PortId) const;
    Result<void> bind(Lease&, const CanSettings&) override;
    Result<void> configure(Lease&, const CanSettings&, const WritePermit&) override;
    Result<Frame> receive(Lease&, Deadline) override;
    Result<void> send(Lease&, const Frame&, const WritePermit&) override;
};

}
