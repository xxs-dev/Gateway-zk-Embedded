#pragma once

#include "edge_gateway/hal/resources.hpp"

namespace edge_gateway::hal {

enum class DataKind { Unknown, History, Alarm, Soe, Control, Telemetry, Staging, Backup };
struct DirectoryHandle : Backend {};
struct VerifiedPath {
    std::shared_ptr<const DirectoryHandle> directory;
    std::string volume, filesystem;
    DataKind kind = DataKind::Unknown;
    InstanceId instance;
    bool writable = false;
};
struct StoragePlan {
    VerifiedPath target;
    std::uint64_t cost = 0, reserved = 0, quota = 0;
};
struct SpaceReport {
    std::uint64_t freeBytes = 0, freeInodes = 0, used = 0;
};
Result<void> verifyPath(const VerifiedPath&, const std::string& expectedVolume);
Result<SpaceReport> checkSpace(const StoragePlan&, const std::string& expectedVolume, SpaceReport);

struct Storage : Backend {
    virtual Result<VerifiedPath> resolve(DataKind, InstanceId) const = 0;
    virtual Result<SpaceReport> check(const StoragePlan&) const = 0;
    virtual Result<void> sync(const VerifiedPath&) = 0;
};

}
