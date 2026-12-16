#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

using ServiceId = std::string;
using JobId = std::string;
enum class ServiceState { Unknown, Missing, Disabled, Starting, Ready, Degraded, Failed };
struct ServicePlan {
    Action operation = Action::Unknown;
    ServiceId service;
    InstanceId instance;
    Generation generation = 0;
};
struct Readiness {
    ServiceState state = ServiceState::Unknown;
    Generation generation = 0;
    bool ready(Generation expected) const {
        return expected && state == ServiceState::Ready && generation == expected;
    }
};
struct Services : Backend {
    virtual Result<ServiceState> query(ServiceId) const = 0;
    virtual Result<JobId> apply(Lease&, const ServicePlan&, const WritePermit&) = 0;
    virtual Result<Readiness> waitReady(JobId, Deadline) = 0;
};

}
