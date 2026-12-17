#include "edge_gateway/hal/bridge/digital_io.hpp"
#include "edge_gateway/sysfs_gpio_port.hpp"
#include <algorithm>
#include <iostream>

namespace edge_gateway::hal::bridge {

std::string FaultLog::observe(const std::string& error, Deadline now) {
    if (error.empty() && fault_.empty()) return {};
    if (!fault_.empty() && !error.empty()) {
        if (repeated_ < UINT64_MAX) ++repeated_;
        if (now < next_) return {};
    }
    std::string event;
    if (!fault_.empty()) event = fault_ + " 重复 " + std::to_string(repeated_) + " 次";
    if (error.empty()) {
        fault_.clear();
        return event + "，已恢复";
    }
    // 每条线只保留一次故障的有界摘要，交替错误也计入同一分钟。
    size_t length = std::min<size_t>(160, error.size());
    while (length && length < error.size() && (error[length] & 0xc0) == 0x80) --length;
    fault_ = "IO " + error.substr(0, length);
    for (auto& c : fault_) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    repeated_ = 0;
    next_ = now + std::chrono::minutes(1);
    return event.empty() ? fault_ : event;
}

void DigitalIoHalBridge::observe(int gpio, const std::string& error) {
    std::lock_guard guard(mutex_);
    auto found = faults_.find(gpio);
    if (found == faults_.end() && error.empty()) return;
    auto& bucket = found == faults_.end() ? unknown_ : found->second;
    auto event = bucket.observe(error, std::chrono::steady_clock::now());
    if (!event.empty()) std::cerr << "HAL 数字量 " << gpio << " " << event << '\n';
}

std::shared_ptr<IGpioPort> digitalPortFor(const DeviceConfig& config) {
    if (!enabled()) return std::make_shared<SysfsGpioPort>(config.protocol.gpioBasePath);
    return std::make_shared<DigitalIoHalBridge>(StartupHalBridge::load(), config);
}

DigitalIoHalBridge::DigitalIoHalBridge(const StartupHalBridge& site, const DeviceConfig& config,
                                       std::shared_ptr<IoOps> operations) {
    const auto& profile = site.profile();
    Keys terminals;
    auto select = [&](const std::vector<PointDefinition>& points) {
        for (const auto& point : points) {
            if (!point.enabled || point.read.dataType == "feedback_alarm") continue;
            const int gpio = point.read.gpio;
            require(site.points.count(gpio), "点表缺少端子绑定 " + point.pointCode);
            const auto& name = site.points.at(gpio);
            auto found = std::find_if(profile.digital.begin(), profile.digital.end(),
                                      [&](const auto& item) { return item.terminal == name; });
            const bool output = point.read.dataType == "digital_output";
            require(found != profile.digital.end() && found->activeHigh == point.read.activeHigh &&
                    (output || point.read.dataType == "digital_input") &&
                    (output == (name.rfind("DO", 0) == 0)) && (!point.write.enable || output),
                    "点表方向或极性与批准接线不同 " + name);
            if (output) {
                require(found->writable && found->safeValue.has_value(), "缺少输出安全值 " + name);
                const auto startup = point.write.startupValue.value_or(0.0);
                require((startup == 0.0 || startup == 1.0) && (startup == 1.0) == *found->safeValue,
                        "输出启动值与批准安全值不符 " + name);
                if (profile.board.vendor == "Tronlong" && profile.board.carrierRevision == "V1.1")
                    require(found->chipLabel == "4-0021" && found->offset &&
                            *found->offset >= 4 && *found->offset <= 7, "只允许 U47 的四条继电器线");
            }
            require(terminals.insert(name).second, "数字量端子重复 " + name);
            faults_.try_emplace(gpio);
            lines_.emplace(gpio, *found);
        }
    };
    if (config.meters.empty()) select(config.points);
    else for (const auto& meter : config.meters) if (meter.enabled) select(meter.points);
    backend_ = std::make_shared<LinuxDigitalIoBackend>(site.manager, site.detected.state(), site.lines,
                                                       "/sys", std::move(operations));
    assembly_ = site.acquire(terminals, {{BackendKind::Pca9555, backend_}, {BackendKind::GpioChip, backend_},
                                         {BackendKind::InputKeys, backend_}, {BackendKind::SysfsGpio, backend_}});
}

const DigitalLine& DigitalIoHalBridge::line(int gpio) const {
    require(lines_.count(gpio), "未授权的数字量编号 " + std::to_string(gpio));
    return lines_.at(gpio);
}

void DigitalIoHalBridge::exportGpio(int gpio) { line(gpio); }

void DigitalIoHalBridge::setDirection(int gpio, const std::string& direction) {
    require(direction == "in" && !line(gpio).writable, "禁止改变批准的数字量方向");
}

bool DigitalIoHalBridge::readValue(int gpio) {
    std::lock_guard guard(mutex_);
    const auto& target = line(gpio);
    if (target.writable) return checked(backend_->driverLevel(target.terminal));
    auto sample = checked(backend_->read(target.terminal));
    require(sample.quality == Quality::Good, "输入质量无效 " + target.terminal);
    // 旧采集器自己按极性换算，这一层只交付物理电平。
    return sample.value == *target.activeHigh;
}

void DigitalIoHalBridge::drive(int gpio, bool high) {
    const auto& target = line(gpio);
    require(target.writable, "禁止写入输入线 " + target.terminal);
    auto& lease = assembly_.leases.at(target.terminal);
    bool attempted = false;
    auto result = backend_->setTracked(lease, high == *target.activeHigh, permit(lease, Action::Output), attempted);
    if (!result && attempted) throw OutputFailure(false);
    auto feedback = checked(std::move(result));
    if (!feedback.accepted || !feedback.driverLevel) throw OutputFailure(false);
    if (*feedback.driverLevel != high) throw OutputFailure(true);
    armed_.insert(gpio);
}

void DigitalIoHalBridge::writeValue(int gpio, bool high) {
    std::lock_guard guard(mutex_);
    require(armed_.count(gpio) && !blocked_.count(gpio), "启动核验未通过，禁止输出");
    drive(gpio, high);
}

void DigitalIoHalBridge::setOutputDirection(int gpio, bool high) { writeValue(gpio, high); }

bool DigitalIoHalBridge::ensureOutput(int gpio, bool high) {
    std::lock_guard guard(mutex_);
    if (armed_.count(gpio)) return false;
    const auto& target = line(gpio);
    require(target.writable && blocked_.insert(gpio).second, "启动失败，输出已锁定");
    require(target.safeValue && (high == *target.activeHigh) == *target.safeValue,
            "启动电平与批准的安全值不符 " + target.terminal);
    drive(gpio, high);
    blocked_.erase(gpio);
    // 初值已由受控写入完成，旧调用方无需再写一次。
    return false;
}

}
