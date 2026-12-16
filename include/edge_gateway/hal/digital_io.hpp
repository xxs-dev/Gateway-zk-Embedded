#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

enum class DigitalBackend { Unknown, GpioChip, Pca9555, InputKeys, SysfsGpio };
enum class Expander { Unspecified, Pca9555, Nca9555 };
enum class Quality { Unknown, Good, Disconnected, Invalid };
struct InputSample {
    bool value;
    Quality quality;
    Deadline sampled;
    std::string source;
};
struct Feedback {
    bool accepted;
    std::optional<bool> driverLevel, externalContact;
};
struct DigitalIo : Backend {
    virtual Result<InputSample> read(LineId) = 0;
    virtual Result<Lease> reserveOutput(LineId, const WritePermit&) = 0;
    virtual Result<Feedback> set(Lease&, bool logicalValue, const WritePermit&) = 0;
};

}
