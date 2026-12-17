#pragma once

#include "edge_gateway/hal/linux/device.hpp"
#include "file.hpp"
#include <poll.h>

namespace edge_gateway::hal::linux_detail {

template<class T>
struct Parameters final : Backend {
    T value;
    explicit Parameters(const T& data) : value(data) {}
};

template<class T>
Resource describe(const std::string& terminal, BackendKind kind, const Keys& keys, const T& data) {
    Resource result;
    result.terminal = terminal;
    result.kind = kind;
    result.physicalKeys = keys;
    result.verified = true;
    result.details = std::make_shared<Parameters<T>>(data);
    return result;
}

struct DeviceHandle : HeldResource {
    Resource resource;
    File device;
    explicit DeviceHandle(const Resource& actual) : resource(actual) {}
    Result<Resource> inspectHandle() const override { return resource; }
    Error failure() const { return {ErrorCode::ReadbackFailed, resource.terminal, "设备访问或回读失败"}; }
};

bool matches(int descriptor, const Keys&);
bool numberedDevice(const std::string&, const std::string& prefix);
Result<void> waitReady(int descriptor, short events, Deadline deadline);
File classDirectory(const std::string& root, const std::string& category,
                    const std::string& node, const std::string& parent);
File attributeFileAt(const File& directory, const std::string& name, int flags);
std::string attributeText(const File& directory, const std::string& name);

}
