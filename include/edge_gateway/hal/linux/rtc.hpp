#pragma once

#include "edge_gateway/hal/linux/device.hpp"
#include "edge_gateway/hal/linux/system.hpp"

namespace edge_gateway::hal {

struct RtcReading {
    int year, month, day, hour, minute, second;
};

class LinuxRtcBackend final : public LinuxPeripheral, public Clock {
    const RtcId id_;
    const std::string name_, parent_, root_;
    Result<RtcReading> measure(const Resource&, const HeldResource* = nullptr) const;
    LinuxClockBackend clock_;
    std::shared_ptr<DeviceOps> ops_;
public:
    LinuxRtcBackend(std::shared_ptr<ResourceManager> manager, std::shared_ptr<const LiveState> state,
                    RtcId id, std::string name, std::string parent, std::string sysfsRoot = "/sys",
                    std::shared_ptr<DeviceOps> ops = std::make_shared<DeviceOps>(),
                    LinuxClockBackend::Witness witness = {})
        : LinuxPeripheral(manager, state), id_(std::move(id)), name_(std::move(name)),
          parent_(std::move(parent)), root_(std::move(sysfsRoot)), clock_(std::move(witness)), ops_(std::move(ops)) {}
    Result<Resource> inspect(const Profile&, const std::string&) const override;
    Result<std::unique_ptr<HeldResource>> reserve(const Resource&, Generation) override;
    Result<RtcReading> readTime(RtcId) const;
    Result<TimeEvidence> sample(RtcId) const override;
    Result<void> restore(Lease&, RtcId, const WritePermit&) override;
};

}
