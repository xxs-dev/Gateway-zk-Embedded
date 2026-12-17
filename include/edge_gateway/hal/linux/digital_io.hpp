#pragma once

#include "edge_gateway/hal/linux/device.hpp"

namespace edge_gateway::hal {

// 由受信装机记录给出。设备号和内核反相不能从业务 Profile 自报。
struct LinuxLine {
    std::string path;
    Keys deviceKeys;
    unsigned lines = 0;
    std::optional<bool> kernelInverted;
    std::optional<unsigned> sysfsBase;
    // 受信装机表指定设备父目录。旧接口还要有原消费者已退出、仅由本锁域接管的证据。
    std::string sysfsParent{};
    bool exclusiveHandover = false;
    // 旧接口的芯片用 sysfsParent，线另列父目录。两者必须归同一批准控制器。
    std::string sysfsLineParent{};
};

struct IoOps : DeviceOps {
    virtual void safeValueFailed(const LineId&) const noexcept;
};

class LinuxDigitalIoBackend final : public LinuxPeripheral, public DigitalIo {
    const std::map<LineId, LinuxLine> bindings_;
    const std::string root_;
    std::shared_ptr<IoOps> ops_;
public:
    LinuxDigitalIoBackend(std::shared_ptr<ResourceManager> manager, std::shared_ptr<const LiveState> state,
                          std::map<LineId, LinuxLine> bindings, std::string sysfsRoot = "/sys",
                          std::shared_ptr<IoOps> ops = std::make_shared<IoOps>())
        : LinuxPeripheral(manager, state), bindings_(std::move(bindings)), root_(std::move(sysfsRoot)),
          ops_(std::move(ops)) {}
    Result<Resource> inspect(const Profile&, const std::string&) const override;
    Result<std::unique_ptr<HeldResource>> reserve(const Resource&, Generation) override;
    Result<InputSample> read(LineId) override;
    Result<bool> driverLevel(LineId);
    Result<Feedback> setTracked(Lease&, bool, const WritePermit&, bool& attempted);
    Result<Feedback> set(Lease&, bool logicalValue, const WritePermit&) override;
};

}
