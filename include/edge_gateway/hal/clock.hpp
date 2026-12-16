#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

using RtcId = std::string;
enum class TimePrecheck { Pass, Warn };
struct TimeEvidence {
    bool timesyncFlag = false, chronydSocket = false;
    std::optional<Deadline> witnessUntil;

    // 套接字仅供诊断，预检通过也不能代替仍有效的授时见证。
    TimePrecheck ntpChrony() const { return timesyncFlag ? TimePrecheck::Pass : TimePrecheck::Warn; }
    bool witnessed(Deadline now) const { return witnessUntil && now < *witnessUntil; }
};
struct Clock : Backend {
    virtual Result<TimeEvidence> sample(RtcId) const = 0;
    virtual Result<void> restore(Lease&, RtcId, const WritePermit&) = 0;
};

}
