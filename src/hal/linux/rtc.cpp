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

Result<RtcReading> LinuxRtcBackend::measure(const Resource& resource, const HeldResource* held) const {
    const Error failed{ErrorCode::ReadbackFailed, id_, "RTC 身份或日历字段异常"};
    auto frozen = dynamic_cast<const Parameters<std::shared_ptr<File>>*>(resource.details.get());
    if (!frozen || !ops_ || !numberedDevice(id_, "rtc") || name_.empty()) return failed;
    const auto& directory = *frozen->value;
    const auto& keys = resource.physicalKeys;
    auto matchesClock = [&] {
        auto resolved = manager().resolve(id_);
        auto visible = classDirectory(root_, "rtc", id_, parent_);
        return resolved && resolved.value() == keys && sameFile(directory.number, visible.number) &&
               attributeText(directory, "name") == name_ &&
               keys.count("dev:" + attributeText(directory, "dev")) && (!held || current(*held));
    };
    if (!matchesClock()) return failed;
    File device(ops_->openDevice("/dev/" + id_, O_RDONLY | O_CLOEXEC, keys));
    rtc_time value{};
    if (!device || !matches(device.number, keys) || !matchesClock() ||
        ops_->control(device.number, RTC_RD_TIME, &value) || !valid(value) || !matchesClock()) return failed;
    return RtcReading{value.tm_year + 1900, value.tm_mon + 1, value.tm_mday,
                      value.tm_hour, value.tm_min, value.tm_sec};
}

Result<Resource> LinuxRtcBackend::inspect(const Profile& profile, const std::string& name) const {
    if (name != "clock" || !profile.clockVerified || profile.rtc != id_)
        return Error{ErrorCode::MissingCapability, name, "未核实指定 RTC"};
    auto keys = manager().resolve(id_);
    if (!keys) return keys.error();
    auto directory = std::make_shared<File>(classDirectory(root_, "rtc", id_, parent_));
    auto resource = describe(name, BackendKind::Clock, keys.value(), directory);
    if (auto time = measure(resource); !time) return time.error();
    return resource;
}

Result<std::unique_ptr<HeldResource>> LinuxRtcBackend::reserve(const Resource& resource, Generation) {
    if (auto time = measure(resource); !time) return time.error();
    return std::unique_ptr<HeldResource>(new DeviceHandle(resource));
}

Result<RtcReading> LinuxRtcBackend::readTime(RtcId id) const {
    if (id != id_) return Error{ErrorCode::WrongBoard, id, "未登记此 RTC"};
    RtcReading value{};
    auto result = query("clock", [&](HeldResource& held) -> Result<void> {
        auto reading = measure(static_cast<DeviceHandle&>(held).resource, &held);
        if (!reading) return reading.error();
        value = reading.value();
        return {};
    });
    if (!result) return result.error();
    return value;
}

Result<TimeEvidence> LinuxRtcBackend::sample(RtcId id) const {
    if (id != id_) return Error{ErrorCode::WrongBoard, id, "未登记此 RTC"};
    TimeEvidence value{};
    auto result = query("clock", [&](HeldResource& held) -> Result<void> {
        auto reading = measure(static_cast<DeviceHandle&>(held).resource, &held);
        if (!reading) return reading.error();
        // 硬件日历合法不能证明已授时。授时状态也必须在本次占用内取得。
        auto evidence = clock_.sample(id);
        if (!evidence) return evidence.error();
        value = evidence.value();
        return {};
    });
    if (!result) return result.error();
    return value;
}

Result<void> LinuxRtcBackend::restore(Lease&, RtcId id, const WritePermit&) {
    return Error{ErrorCode::PermissionDenied, id, "只读 RTC 禁止写回"};
}

}
