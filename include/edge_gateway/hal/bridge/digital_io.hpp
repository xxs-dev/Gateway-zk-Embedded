#pragma once

#include "edge_gateway/hal/bridge/startup.hpp"
#include "edge_gateway/interfaces.hpp"
#include <mutex>

namespace edge_gateway::hal::bridge {

class FaultLog {
    Deadline next_{};
    std::uint64_t repeated_ = 0;
    std::string fault_;
public:
    std::string observe(const std::string& error, Deadline now);
};

struct OutputFailure : std::runtime_error {
    bool mismatch;
    explicit OutputFailure(bool mismatch)
        : std::runtime_error(mismatch ? "已写出，驱动电平不符，禁止重发" : "输出可能已改变，结果未知，禁止重发"),
          mismatch(mismatch) {}
};

struct ReportedIoFailure : std::runtime_error { using std::runtime_error::runtime_error; };

class DigitalIoHalBridge final : public IGpioPort {
    std::map<int, DigitalLine> lines_;
    std::map<int, FaultLog> faults_;
    FaultLog unknown_;
    std::set<int> blocked_;
    std::mutex mutex_;
    std::set<int> armed_;
    std::shared_ptr<LinuxDigitalIoBackend> backend_;
    Assembly assembly_;
    const DigitalLine& line(int) const;
    void drive(int, bool);
public:
    DigitalIoHalBridge(const StartupHalBridge&, const DeviceConfig&,
                       std::shared_ptr<IoOps> = std::make_shared<IoOps>());
    void exportGpio(int) override;
    void setDirection(int, const std::string&) override;
    bool readValue(int) override;
    void writeValue(int, bool) override;
    void setOutputDirection(int, bool) override;
    bool ensureOutput(int, bool) override;
    void observe(int, const std::string&);
};

std::shared_ptr<IGpioPort> digitalPortFor(const DeviceConfig&);
}
