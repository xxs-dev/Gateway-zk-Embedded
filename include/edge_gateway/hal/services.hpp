#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

using ServiceId = std::string;
using JobId = std::string;
enum class ServiceState { Unknown, Missing, Disabled, Starting, Ready, Degraded, Failed };
struct ServicePlan {
    enum class Operation { Start, Stop, Restart } operation;
    ServiceId service;
    InstanceId instance;
    Generation generation;
};
struct Readiness {
    ServiceState state;
    Generation generation;
    bool ready(Generation expected) const {
        return expected && state == ServiceState::Ready && generation == expected;
    }
};
struct Services : Backend {
    virtual Result<ServiceState> query(ServiceId) const = 0;
    virtual Result<JobId> apply(const ServicePlan&, const WritePermit&) = 0;
    virtual Result<Readiness> waitReady(JobId, Deadline) = 0;
};

}
