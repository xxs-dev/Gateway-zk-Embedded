#pragma once

#include "edge_gateway/hal/storage.hpp"
#include <sys/stat.h>

namespace edge_gateway::hal {

struct LinuxVolumeInfo {
    std::string filesystem;
    std::uint64_t availableBytes;
};

// 仅供 V1.1 探针核对 TF 根分区，业务卷仍须严格匹配自己的挂载来源。
struct V11Root {
    static constexpr const char* partition = "/dev/mmcblk0p5";
    bool sameDevice;
    std::string origin;
    Result<LinuxVolumeInfo> volume;
};
struct stat v11PartitionNode(const std::string& path = V11Root::partition);
V11Root inspectV11Root(const struct stat& node, const std::string& point = "/",
                       const std::string& table = "/proc/self/mountinfo");

// 挂载点和挂载源由受信配置指定。各实例目录按 挂载点/用途/实例 预建。
class LinuxStorageBackend final : public Storage {
    std::string mount_, source_, mountInfo_, volumeRoot_;
    Result<int> checkedDirectory(const VerifiedPath&) const;
public:
    LinuxStorageBackend(std::string mountPoint, std::string source,
                        std::string mountInfo = "/proc/self/mountinfo", std::string volumeRoot = "/")
        : mount_(std::move(mountPoint)), source_(std::move(source)), mountInfo_(std::move(mountInfo)),
          volumeRoot_(std::move(volumeRoot)) {}
    // 只核对已挂载的卷，不创建业务目录，也不试写。
    Result<LinuxVolumeInfo> inspectVolume() const;
    Result<VerifiedPath> resolve(DataKind, InstanceId) const override;
    Result<SpaceReport> check(const StoragePlan&) const override;
    Result<void> sync(const VerifiedPath&) override;
    Result<void> syncFile(const VerifiedPath&, const std::string& name) const;
};

}
