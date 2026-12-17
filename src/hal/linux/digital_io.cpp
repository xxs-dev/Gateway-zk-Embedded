#include "edge_gateway/hal/linux/digital_io.hpp"
#include "device.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <linux/gpio.h>
#include <linux/input.h>
#include <sys/file.h>

namespace edge_gateway::hal {
namespace {
using namespace linux_detail;
namespace fs = std::filesystem;

bool onboard(const DigitalLine& line) {
    return line.chipLabel == "PA" && line.offset &&
           (*line.offset == 0 || *line.offset == 1 || *line.offset == 4 || *line.offset == 3);
}

BackendKind kind(DigitalBackend backend) {
    switch (backend) {
    case DigitalBackend::InputKeys: return BackendKind::InputKeys;
    case DigitalBackend::SysfsGpio: return BackendKind::SysfsGpio;
    case DigitalBackend::Pca9555: return BackendKind::Pca9555;
    case DigitalBackend::GpioChip: return BackendKind::GpioChip;
    default: return BackendKind::Unknown;
    }
}

using KeyBits = std::array<unsigned char, (KEY_MAX + 8) / 8>;
bool bit(const KeyBits& keys, unsigned code) {
    return keys[code / 8] & (1u << (code % 8));
}

struct Line final : DeviceHandle {
    const pid_t process = getpid();
    DigitalLine line;
    LinuxLine binding;
    std::shared_ptr<IoOps> ops;
    std::string root;
    File values, chipDirectory, lineDirectory;
    bool safeRequired = false, dropped = false;

    Line(const Resource& actual, DigitalLine data, LinuxLine approved,
         std::shared_ptr<IoOps> operations, std::string sysfs)
        : DeviceHandle(actual), line(std::move(data)), binding(std::move(approved)),
          ops(std::move(operations)), root(std::move(sysfs)) {}

    bool output() const { return line.terminal.compare(0, 2, "DO") == 0; }
    bool sysfs() const { return line.backend == DigitalBackend::SysfsGpio; }
    bool keys() const { return line.backend == DigitalBackend::InputKeys; }
    bool physical(bool logical) const { return logical == *line.activeHigh; }

    bool checkChip() const {
        gpiochip_info chip{};
        gpioline_info info{};
        info.line_offset = *line.offset;
        if (ops->control(device.number, GPIO_GET_CHIPINFO_IOCTL, &chip) ||
            std::string(chip.label, strnlen(chip.label, sizeof chip.label)) != line.chipLabel ||
            chip.lines != binding.lines || *line.offset >= chip.lines ||
            ops->control(device.number, GPIO_GET_LINEINFO_IOCTL, &info) ||
            info.line_offset != *line.offset || (info.flags & GPIOLINE_FLAG_KERNEL) || info.consumer[0])
            return false;
        return true;
    }

    bool requestLine() {
        gpiohandle_request request{};
        request.fd = -1;
        request.lines = 1;
        request.lineoffsets[0] = *line.offset;
        std::strcpy(request.consumer_label, "gateway-hal");
        request.flags = output() ? GPIOHANDLE_REQUEST_OUTPUT : GPIOHANDLE_REQUEST_INPUT;
        if (output()) request.default_values[0] = physical(*line.safeValue);
        if (ops->control(device.number, GPIO_GET_LINEHANDLE_IOCTL, &request) || request.fd < 0)
            return false;
        values = File(request.fd);
        safeRequired = output();
        return true;
    }

    bool checkInput(KeyBits& current) const {
        const auto event = fs::path(binding.path).filename().string();
        auto node = classDirectory(root, "input", event, binding.sysfsParent);
        auto parent = directoryAt(root + "/" + binding.sysfsParent, root != "/sys");
        File visible(openat(node.number, "device", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        std::error_code error;
        auto driver = fs::canonical(root + "/" + binding.sysfsParent + "/device/driver", error);
        if (!node || !parent || !sameFile(visible.number, parent.number) || error ||
            driver != fs::path(root) / "bus/platform/drivers/gpio-keys" ||
            attributeText(parent, "name") != line.deviceName) return false;
        char name[128]{};
        KeyBits supported{};
        const auto lastByte = static_cast<int>(*line.code / 8);
        return ops->control(device.number, EVIOCGNAME(sizeof name), name) > 0 &&
               std::string(name, strnlen(name, sizeof name)) == line.deviceName &&
               ops->control(device.number, EVIOCGBIT(EV_KEY, sizeof supported), supported.data()) > lastByte &&
               bit(supported, *line.code) &&
               ops->control(device.number, EVIOCGKEY(sizeof current), current.data()) > lastByte;
    }

    template<class Check>
    std::optional<bool> input(Check current) {
        // 丢包后跨调用丢弃到下一帧结束。只发布内核当前快照，不用旧事件覆盖它。
        for (int i = 0; i < 256; ++i) {
            if (!current()) return {};
            input_event event{};
            auto count = ::read(device.number, &event, sizeof event);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && errno == EAGAIN) {
                KeyBits state{};
                if (dropped || !current() || !checkInput(state)) return {};
                return bit(state, *line.code);
            }
            if (count != sizeof event) return {};
            if (event.type == EV_SYN && event.code == SYN_DROPPED) {
                dropped = true;
                return {};
            }
            if (dropped && event.type == EV_SYN && event.code == SYN_REPORT) dropped = false;
        }
        return {};
    }

    bool sameController() const {
        const fs::path chip(binding.sysfsParent), pin(binding.sysfsLineParent);
        if (chip.filename() != "gpio" || pin.filename() != "gpio") return false;
        if (pin == chip) return true;
        // sunxi 的芯片挂在控制器下，线可多经过一层 gpio_device，编号不等于全局基号。
        return pin.parent_path().parent_path() == chip.parent_path() &&
               numberedDevice(pin.parent_path().filename().string(), "gpiochip");
    }

    File sysfsFile(bool remember = false) {
        if (!binding.exclusiveHandover || !sameController()) return File();
        const auto base = std::to_string(*binding.sysfsBase);
        const auto name = "gpio" + std::to_string(*binding.sysfsBase + *line.offset);
        const auto& parent = binding.sysfsParent;
        auto chip = classDirectory(root, "gpio", "gpiochip" + base, parent);
        auto pin = classDirectory(root, "gpio", name, binding.sysfsLineParent);
        if (!chip || !pin || attributeText(chip, "base") != base ||
            attributeText(chip, "label") != line.chipLabel ||
            attributeText(chip, "ngpio") != std::to_string(binding.lines) ||
            attributeText(pin, "active_low") != "0" ||
            attributeText(pin, "direction") != (output() ? "out" : "in")) return File();
        auto value = attributeFileAt(pin, "value", O_RDONLY);
        if (!sameFile(chip.number, classDirectory(root, "gpio", "gpiochip" + base, parent).number) ||
            !sameFile(pin.number, classDirectory(root, "gpio", name, binding.sysfsLineParent).number)) return File();
        if (remember) {
            chipDirectory = std::move(chip);
            lineDirectory = std::move(pin);
        } else if (!sameFile(chip.number, chipDirectory.number) || !sameFile(pin.number, lineDirectory.number) ||
                   !sameFile(value.number, values.number)) return File();
        return value;
    }

    bool prepare(bool reserve) {
        if (sysfs()) {
            values = sysfsFile(true);
            if (!values || flock(values.number, LOCK_EX | LOCK_NB) || !sysfsFile()) return false;
            // 输入保留独占文件锁。输出每次写时都重新核对归属，并与其他协作写方互斥。
            return (reserve && !output()) || !flock(values.number, LOCK_UN);
        }
        device = File(ops->openDevice(binding.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC, binding.deviceKeys));
        if (!device) return false;
        KeyBits current{};
        if (keys()) return checkInput(current);
        return checkChip() && (!reserve || output() || requestLine());
    }

    std::optional<bool> level() {
        if (sysfs()) {
            auto live = sysfsFile();
            std::string text;
            if (!live || !readAll(live.number, text, 4)) return {};
            if (text == "1\n" || text == "1") return true;
            if (text == "0\n" || text == "0") return false;
            return {};
        }
        gpiohandle_data data{};
        if (!values || ops->control(values.number, GPIOHANDLE_GET_LINE_VALUES_IOCTL, &data) ||
            data.values[0] > 1) return {};
        return data.values[0] != 0;
    }

    template<class Check>
    bool drive(bool value, Check authorized) {
        if (sysfs()) {
            // 先锁装配时固定的文件，再在锁内核对当前路径、方向、极性和本次许可。
            auto live = attributeFileAt(lineDirectory, "value", O_RDWR);
            if (!live || flock(live.number, LOCK_EX | LOCK_NB) || !sameFile(values.number, live.number) ||
                !sysfsFile() || !authorized()) return false;
            const char byte = physical(value) ? '1' : '0';
            // 从这里起，驱动即使返回错误也可能已经改变电平。
            safeRequired = true;
            return pwrite(live.number, &byte, 1, 0) == 1;
        }
        gpiohandle_data data{};
        data.values[0] = physical(value);
        return authorized() && !ops->control(values.number, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &data);
    }

    template<class Check>
    bool arm(Check authorized) {
        // 申请输出线本身就会改变电平，只能在许可范围内设置初值。
        return sysfs() || values || (checkChip() && authorized() && requestLine());
    }

    void beforeRelease(const LockHandle& lock, const Endpoint& endpoint) noexcept override {
        if (!safeRequired || process != getpid()) return;
        // 仅核原占用，撤销业务许可或绑定到期不能阻止安全释放。报警在退出保护后执行。
        try {
            auto guard = lock.protect(endpoint.keys, endpoint.generation);
            if (guard && drive(*line.safeValue, [] { return true; })) safeRequired = false;
        } catch (...) {
            // 析构不能向外抛异常，统一在下面通知监护方。
        }
        if (safeRequired) ops->safeValueFailed(line.terminal);
    }
};
}

void IoOps::safeValueFailed(const LineId& name) const noexcept {
    std::fprintf(stderr, "无法恢复批准的安全值 %s\n", name.c_str());
}

Result<Resource> LinuxDigitalIoBackend::inspect(const Profile& profile, const std::string& name) const {
    auto found = bindings_.find(name);
    const Error denied{ErrorCode::Reserved, name, "未批准的芯片、按键或保留线"};
    if (!ops_ || found == bindings_.end()) return denied;
    const auto& binding = found->second;
    for (const auto& line : profile.digital) {
        if (line.terminal != name || !line.verified || !line.activeHigh) continue;
        if (auto valid = validate(profile, ValidationMode::Commissioned); !valid) return valid.error();
        Keys positions;
        if (line.backend == DigitalBackend::InputKeys) {
            static const std::array<std::string, 4> pins{"PA0", "PA1", "PA4", "PA3"};
            if (!numberedDevice(binding.path, "/dev/input/event") || line.deviceName != "din-keys" ||
                !line.code || *line.code < 256 || *line.code > 259 || pins[*line.code - 256] != line.pin ||
                line.kernelInverted != binding.kernelInverted || !line.kernelInverted || *line.activeHigh)
                return denied;
            positions = {"input:din-keys:" + std::to_string(*line.code), "gpio:PA:" + line.pin.substr(2)};
        } else {
            if (!line.offset || *line.offset >= binding.lines || line.kernelInverted.value_or(false)) return denied;
            if (line.chipLabel == "4-0021" && (binding.lines != 16 || *line.offset < 4 ||
                *line.offset > 7 || !*line.activeHigh || line.backend != DigitalBackend::Pca9555 ||
                line.expander != Expander::Nca9555 || !line.writable)) return denied;
            if (line.backend == DigitalBackend::SysfsGpio) {
                if (!binding.sysfsBase || *binding.sysfsBase > 65535 || onboard(line) ||
                    !binding.path.empty() || line.expander != Expander::Unspecified) return denied;
            } else if (!numberedDevice(binding.path, "/dev/gpiochip")) return denied;
            positions = {"gpio:" + line.chipLabel + ":" + std::to_string(*line.offset)};
        }
        auto resource = describe(name, kind(line.backend), positions, line);
        resource.expander = line.expander;
        resource.safeValue = line.safeValue;
        resource.activeHigh = line.activeHigh;
        resource.input = {line.kernelInverted, line.code, line.deviceName,
                          line.code ? InputOwner::InputDriver : InputOwner::Released};
        Line probe(resource, line, binding, ops_, root_);
        if (!probe.prepare(false)) return probe.failure();
        return resource;
    }
    return denied;
}

Result<std::unique_ptr<HeldResource>> LinuxDigitalIoBackend::reserve(const Resource& resource, Generation) {
    auto data = dynamic_cast<const Parameters<DigitalLine>*>(resource.details.get());
    if (!data || !bindings_.count(resource.terminal))
        return Error{ErrorCode::MissingCapability, resource.terminal, "缺少数字量核验记录"};
    auto line = std::make_unique<Line>(resource, data->value, bindings_.at(resource.terminal), ops_, root_);
    if (!line->prepare(true)) return line->failure();
    if (!line->keys() && !line->output()) line->resource.input.owner = InputOwner::ThisHandle;
    return std::unique_ptr<HeldResource>(std::move(line));
}

Result<InputSample> LinuxDigitalIoBackend::read(LineId name) {
    InputSample sample;
    auto result = query(name, [&](HeldResource& held) -> Result<void> {
        auto& line = static_cast<Line&>(held);
        if (line.output()) return Error{ErrorCode::PermissionDenied, name, "输出电平不作为输入反馈"};
        auto valid = [&] { return current(held); };
        if (!valid()) return line.failure();
        auto raw = line.keys() ? line.input(valid) : line.level();
        if (!raw) return line.failure();
        const bool inverted = line.line.kernelInverted.value_or(false);
        sample.value = (*raw != inverted) == *line.line.activeHigh;
        sample.sampled = std::chrono::steady_clock::now();
        sample.quality = Quality::Good;
        sample.source = line.keys() ? line.line.deviceName : line.line.chipLabel;
        return {};
    });
    if (!result) return result.error();
    return sample;
}

Result<bool> LinuxDigitalIoBackend::driverLevel(LineId name) {
    bool level = false;
    auto result = query(name, [&](HeldResource& held) -> Result<void> {
        auto& line = static_cast<Line&>(held);
        if (!line.output() || !current(held)) return line.failure();
        auto actual = line.level();
        if (!actual || !current(held)) return line.failure();
        level = *actual;
        return {};
    });
    if (!result) return result.error();
    return level;
}

Result<Feedback> LinuxDigitalIoBackend::set(Lease& lease, bool value, const WritePermit& permit) {
    bool attempted = false;
    return setTracked(lease, value, permit, attempted);
}

Result<Feedback> LinuxDigitalIoBackend::setTracked(Lease& lease, bool value, const WritePermit& permit,
                                                   bool& attempted) {
    attempted = false;
    Feedback feedback;
    auto result = change(lease, permit, Action::Output, [&](HeldResource& held) -> Result<void> {
        auto& line = static_cast<Line&>(held);
        if (!line.output() || !line.line.writable || !line.line.safeValue || line.keys() ||
            !current(held)) return line.failure();
        auto authorize = [&] {
            if (!current(held)) return false;
            attempted = true;
            return true;
        };
        if (!line.arm(authorize) || !current(held) || !line.drive(value, authorize)) return line.failure();
        feedback.accepted = true;
        feedback.driverLevel = line.level();
        // 触点反馈必须另接输入线，驱动读数不能填入触点字段。
        return {};
    });
    if (!result) return result.error();
    return feedback;
}

}
