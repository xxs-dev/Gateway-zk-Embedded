#include "edge_gateway/hal/linux/rtc.hpp"
#include "device.hpp"
#include <linux/rtc.h>
#include <sys/ioctl.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;
bool valid(const rtc_time& value) {
    if (value.tm_year < 70 || value.tm_year > 8099 || value.tm_mon < 0 || value.tm_mon > 11 ||
        value.tm_hour < 0 || value.tm_hour > 23 || value.tm_min < 0 || value.tm_min > 59 ||
        value.tm_sec < 0 || value.tm_sec > 59) return false;
    constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const int year = value.tm_year + 1900;
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return value.tm_mday >= 1 && value.tm_mday <= days[value.tm_mon] + (leap && value.tm_mon == 1);
}
}

Result<RtcReading> LinuxRtcBackend::readTime(RtcId id) const {
    const Error failed{ErrorCode::ReadbackFailed, id, "RTC 身份或日历字段异常"};
    if (!ops_ || id != id_ || !numberedDevice(id, "rtc") || name_.empty()) return failed;
    auto keys = manager().resolve(id);
    const auto path = "class/rtc/" + id + "/name";
    if (!keys || attributeText(root_, path) != name_) return failed;
    File device(ops_->openDevice("/dev/" + id, O_RDONLY | O_CLOEXEC, keys.value()));
    rtc_time value{};
    if (!device || ops_->control(device.number, RTC_RD_TIME, &value) || !valid(value) ||
        attributeText(root_, path) != name_) return failed;
    return RtcReading{value.tm_year + 1900, value.tm_mon + 1, value.tm_mday,
                      value.tm_hour, value.tm_min, value.tm_sec};
}

Result<Resource> LinuxRtcBackend::inspect(const Profile& profile, const std::string& name) const {
    if (name != "clock" || !profile.clockVerified || profile.rtc != id_)
        return Error{ErrorCode::MissingCapability, name, "未核实指定 RTC"};
    auto keys = manager().resolve(id_);
    if (!keys) return keys.error();
    if (auto time = readTime(id_); !time) return time.error();
    return describe(name, BackendKind::Clock, keys.value(), id_);
}

Result<std::unique_ptr<HeldResource>> LinuxRtcBackend::reserve(const Resource& resource, Generation) {
    if (auto time = readTime(id_); !time) return time.error();
    return std::unique_ptr<HeldResource>(new DeviceHandle(resource));
}

Result<TimeEvidence> LinuxRtcBackend::sample(RtcId id) const {
    if (auto time = readTime(id); !time) return time.error();
    // 硬件日历合法不能证明已授时。
    return clock_.sample(id);
}

Result<void> LinuxRtcBackend::restore(Lease&, RtcId id, const WritePermit&) {
    return Error{ErrorCode::PermissionDenied, id, "只读 RTC 禁止写回"};
}

}
