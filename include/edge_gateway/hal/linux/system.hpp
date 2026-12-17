#pragma once

#include "edge_gateway/hal/clock.hpp"
#include "edge_gateway/hal/services.hpp"
#include "edge_gateway/hal/release_gate.hpp"

namespace edge_gateway::hal {

class LinuxClockBackend final : public Clock {
    std::string flag_, socket_;
    unsigned timeOwner_, chronyOwner_;
    bool fixture_ = false;
    std::function<std::optional<Deadline>()> witness_;
public:
    using Witness = std::function<std::optional<Deadline>()>;
    explicit LinuxClockBackend(Witness witness = {}, unsigned timeOwner = 0, unsigned chronyOwner = 0)
        : flag_("/run/systemd/timesync/synchronized"), socket_("/run/chrony/chronyd.sock"),
          timeOwner_(timeOwner), chronyOwner_(chronyOwner), witness_(std::move(witness)) {}
    static LinuxClockBackend forTesting(std::string flag, std::string socket, Witness witness = {});
    Result<TimeEvidence> sample(RtcId) const override;
    Result<void> restore(Lease&, RtcId, const WritePermit&) override;
};

// 由独立业务见证方在撤销、重启或代次切换前撤回凭证。
struct ServiceWitness {
    ServiceId unit;
    std::string invocation;
    Generation generation = 0;
    ProcessObservation credential;
};

struct ServiceStatus {
    // state 是本次查询快照。使用前通过 readiness() 再查撤销标志，并核对当前代次。
    std::string load, active, sub, unitFile, invocation, mainPid;
    ServiceState state = ServiceState::Unknown;
    Readiness readiness() const;
private:
    friend class LinuxSystemdProbe;
    ProcessObservation credential_;
    Generation generation_ = 0;
};

// 执行外部查询期间不得切换 SIGCHLD 处置或由信号处理器、其他线程代收本调用的子进程。
class LinuxSystemdProbe final : public Backend {
public:
    using Show = std::function<Result<std::string>(const ServiceId&)>;
    using Witness = std::function<ServiceWitness(const ServiceId&)>;
    explicit LinuxSystemdProbe(Show show = {}, Witness witness = {});
    static LinuxSystemdProbe until(Deadline, Witness = {});
    static LinuxSystemdProbe forTesting(std::string helper, std::chrono::milliseconds timeout);
    Result<ServiceStatus> query(const ServiceId&, Generation expected = 0) const;
private:
    Show show_;
    Witness witness_;
};

}
