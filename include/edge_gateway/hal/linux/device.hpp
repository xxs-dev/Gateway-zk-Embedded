#pragma once

#include "edge_gateway/hal/board.hpp"
#include <mutex>

namespace edge_gateway::hal {

// 生产入口先用路径句柄核对设备号，再打开同一节点。替身返回的描述符也由后端关闭。
struct DeviceOps : Backend {
    virtual int locate(const std::string& path, const Keys& expected) const;
    // 实开可能启动看门狗。调用方必须先接管返回的描述符，再核对身份。
    virtual int openLocated(int pin, int flags) const;
    virtual bool verifyLocated(int pin, int descriptor, const Keys& expected) const;
    virtual int openDevice(const std::string& path, int flags, const Keys& expected) const;
    virtual int control(int descriptor, unsigned long request, void* argument) const;
};

// 按端子查询时只借用仍然有效的租约。
class LinuxPeripheral : public ResourceBackend {
    mutable std::mutex mutex_;
    std::map<std::string, std::weak_ptr<Ownership>> active_;
    bool attached(const std::string&, std::weak_ptr<Ownership>) override;
protected:
    using ResourceBackend::ResourceBackend;
    Result<void> query(const std::string&, const Operation&) const;
};

}
