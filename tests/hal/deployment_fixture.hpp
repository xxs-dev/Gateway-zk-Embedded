#pragma once

#include "test.hpp"
#include "edge_gateway/hal/release_gate.hpp"
#include <array>

namespace hal_test {


constexpr auto allStages = std::array{Stage::FirstInstall, Stage::OtaUpdate, Stage::Downgrade, Stage::Rollback};
constexpr auto modes = std::array{ReleaseMode::AllInOne, ReleaseMode::Standalone, ReleaseMode::Controlled};

inline Deployment deployment(ReleaseMode mode, Role role = Role::Coord) {
    Deployment target;
    target.mode = mode;
    target.generation = 3;
    target.node = "device1";
    target.contactsVerified = target.ccuConfigured = true;
    target.upsBlocked = false;
    target.role = role;
    target.dependenciesVerified = target.uniqueInstances = true;
    if (mode == ReleaseMode::AllInOne) {
        target.classifiedLegacy = true;
        target.role = Role::Legacy;
    } else if (mode == ReleaseMode::Standalone) {
        target.approvedImage = target.standaloneInstalled = target.standaloneUps = true;
        target.upsReady = target.haReady = target.gateReady = target.bridgeReady = true;
        target.epochParentApproved = target.varLibStation = true;
    } else {
        target.approvedImage = target.projectInstalled = target.monitorUps = true;
        target.policy = target.upgradeGuard = target.journal = target.witnessLibrary = true;
        target.gatewayServices = target.healthWatchdog = target.systemMonitor = target.mirror = true;
        target.fieldDriver = target.agcInstance = target.history = target.projection = true;
    }
    return target;
}


Cases admissionTests();
}
