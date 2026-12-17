#pragma once

#include "edge_gateway/hal/clock.hpp"
#include "edge_gateway/hal/services.hpp"

namespace edge_gateway::hal {

class LinuxClockBackend final : public Clock {
    std::string flag_, socket_;
    std::function<std::optional<Deadline>()> witness_;
public:
    explicit LinuxClockBackend(std::string flag = "/run/systemd/timesync/synchronized",
                               std::string socket = "/run/chrony/chronyd.sock",
                               std::function<std::optional<Deadline>()> witness = {})
        : flag_(std::move(flag)), socket_(std::move(socket)), witness_(std::move(witness)) {}
    Result<TimeEvidence> sample(RtcId) const override;
    Result<void> restore(Lease&, RtcId, const WritePermit&) override;
};

struct ServiceStatus {
    std::string load, active, sub, unitFile;
    ServiceState state = ServiceState::Unknown;
    // 只允许独立业务见证提供代次。单元运行本身不能证明业务已就绪。
    Readiness readiness(Generation witnessedGeneration = 0) const {
        return {state, state == ServiceState::Ready ? witnessedGeneration : 0};
    }
};

class LinuxSystemdProbe final : public Backend {
public:
    using Show = std::function<Result<std::string>(const ServiceId&)>;
    explicit LinuxSystemdProbe(Show show = {});
    Result<ServiceStatus> query(const ServiceId&) const;
private:
    Show show_;
};

}
