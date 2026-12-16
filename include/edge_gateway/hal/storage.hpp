#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

enum class DataKind { History, Alarm, Soe, Control, Telemetry, Staging, Backup };
struct DirectoryHandle : Backend {};
struct VerifiedPath {
    std::shared_ptr<const DirectoryHandle> directory;
    std::string volume, filesystem;
    DataKind kind;
    InstanceId instance;
    bool writable;
};
struct StoragePlan {
    VerifiedPath target;
    std::uint64_t cost, reserved, quota;
};
struct SpaceReport {
    std::uint64_t freeBytes, freeInodes, used;
};
struct Storage : Backend {
    virtual Result<VerifiedPath> resolve(DataKind, InstanceId) const = 0;
    virtual Result<SpaceReport> check(const StoragePlan&) const = 0;
    virtual Result<void> sync(const VerifiedPath&) = 0;
};

}
