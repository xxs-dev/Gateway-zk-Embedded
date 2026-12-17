#include "peripherals.hpp"
#include "edge_gateway/hal/linux/digital_io.hpp"

#include <cstring>
#include <linux/gpio.h>
#include <linux/input.h>

namespace hal_test {
namespace {

struct Pins final : IoOps {
    File events, writer;
    mutable int opened = 0, requests = 0, reads = 0, handle = -1, failures = 0;
    mutable std::vector<bool> levels;
    unsigned count = 16, offset = 4, code = 256;
    bool busy = false, pressed = false, wrongName = false, miss = false, failSafe = false;
    std::string label = "4-0021";
    Pins() {
        int streams[2];
        CHECK(!pipe2(streams, O_NONBLOCK | O_CLOEXEC));
        events = File(streams[0]);
        writer = File(streams[1]);
    }
    void event(unsigned key, int value) {
        input_event record{};
        record.type = EV_KEY;
        record.code = key;
        record.value = value;
        CHECK(write(writer.number, &record, sizeof record) == sizeof record);
    }
    int openDevice(const std::string& path, int flags, const Keys& keys) const override {
        ++opened;
        CHECK((flags & O_ACCMODE) == O_RDONLY && (flags & O_NONBLOCK));
        if (keys != Keys{"dev:240:7"}) return -1;
        if (path == "/dev/input/event2") return dup(events.number);
        CHECK(path == "/dev/gpiochip1");
        return ::open("/dev/null", flags);
    }
    void safeValueFailed(const LineId&) const noexcept override { ++failures; }
    int control(int descriptor, unsigned long command, void* argument) const override {
        if (command == GPIO_GET_CHIPINFO_IOCTL) {
            auto& chip = *static_cast<gpiochip_info*>(argument);
            std::strcpy(chip.label, label.c_str());
            chip.lines = count;
        } else if (command == GPIO_GET_LINEINFO_IOCTL) {
            auto& info = *static_cast<gpioline_info*>(argument);
            CHECK(info.line_offset == offset);
            info.flags = busy ? GPIOLINE_FLAG_KERNEL : 0;
        } else if (command == GPIO_GET_LINEHANDLE_IOCTL) {
            auto& request = *static_cast<gpiohandle_request*>(argument);
            CHECK(request.lines == 1 && request.lineoffsets[0] == offset);
            if (request.flags == GPIOHANDLE_REQUEST_OUTPUT) levels.push_back(request.default_values[0]);
            else CHECK(request.flags == GPIOHANDLE_REQUEST_INPUT);
            ++requests;
            handle = request.fd = dup(descriptor);
        } else if (command == GPIOHANDLE_SET_LINE_VALUES_IOCTL) {
            if (failSafe) return -1;
            CHECK(descriptor == handle && fcntl(handle, F_GETFD) >= 0);
            levels.push_back(static_cast<gpiohandle_data*>(argument)->values[0]);
        } else if (command == GPIOHANDLE_GET_LINE_VALUES_IOCTL) {
            ++reads;
            if (miss) return -1;
            static_cast<gpiohandle_data*>(argument)->values[0] = levels.empty() ? pressed : levels.back();
        } else if (command == EVIOCGNAME(128)) {
            std::strcpy(static_cast<char*>(argument), wrongName ? "other" : "din-keys");
            return 9;
        } else if (command == EVIOCGBIT(EV_KEY, (KEY_MAX + 8) / 8) ||
                   command == EVIOCGKEY((KEY_MAX + 8) / 8)) {
            if (pressed || command != EVIOCGKEY((KEY_MAX + 8) / 8))
                static_cast<unsigned char*>(argument)[code / 8] |= 1u << (code % 8);
            return (KEY_MAX + 8) / 8;
        } else CHECK(false);
        return 0;
    }
};

struct Lines : Rig {
    Temporary sys;
    std::shared_ptr<Pins> ops = std::make_shared<Pins>();
    std::shared_ptr<LinuxDigitalIoBackend> io;
    LinuxLine binding{"/dev/gpiochip1", {"dev:240:7"}, 16, {}, {}};
    BackendKind kind = BackendKind::Pca9555;
    Keys positions;
    DigitalLine& line() { return profile.digital.front(); }
    explicit Lines(unsigned offset = 4) {
        v11();
        profile.digital.emplace_back();
        ops->offset = offset;
        line().terminal = "DO_" + std::to_string(offset >= 4 ? offset - 3 : 1);
        line().backend = DigitalBackend::Pca9555;
        line().expander = Expander::Nca9555;
        line().chipLabel = "4-0021";
        line().offset = offset;
        line().verified = line().writable = true;
        line().activeHigh = true;
        line().safeValue = false;
        line().feedback = "external";
        positions = {"gpio:4-0021:" + std::to_string(offset)};
    }
    void create() {
        io = std::make_shared<LinuxDigitalIoBackend>(manager, state,
            std::map<LineId, LinuxLine>{{line().terminal, binding}}, sys.path, ops);
    }
    Lease lease() {
        create();
        return take(line().terminal, kind, positions, io);
    }
    void denied() {
        create();
        CHECK(!assembleOne(line().terminal, kind, positions, io));
        CHECK(ops->levels.empty() && !ops->requests);
    }
    void key(unsigned i, bool inverted) {
        static const std::array<std::string, 4> pins{"PA0", "PA1", "PA4", "PA3"};
        line() = {};
        line().terminal = "DI_" + std::to_string(i + 1);
        kind = BackendKind::InputKeys;
        line().backend = DigitalBackend::InputKeys;
        line().pin = pins.at(i);
        line().deviceName = "din-keys";
        line().code = ops->code = 256 + i;
        line().kernelInverted = binding.kernelInverted = inverted;
        line().activeHigh = false;
        line().verified = true;
        binding.path = "/dev/input/event2";
        positions = {"input:din-keys:" + std::to_string(ops->code), "gpio:PA:" + line().pin.substr(2)};
        auto device = sys.path / "class/input/event2/device";
        put(device / "name", "din-keys\n");
        fs::create_directories(device / "device");
        auto driver = sys.path / "bus/platform/drivers/gpio-keys";
        fs::create_directories(driver);
        fs::create_directory_symlink(driver, device / "device/driver");
    }
    void legacy(bool output) {
        profile.board.carrierRevision = "A";
        manager->board = Rig::binding.board = profile.board;
        evidence.manufacturer = profile.board;
        line().chipLabel = ops->label = "aux";
        line().expander = Expander::Unspecified;
        line().backend = DigitalBackend::SysfsGpio;
        line().terminal = output ? "DO1" : "DI1";
        line().activeHigh = false;
        line().writable = output;
        kind = BackendKind::SysfsGpio;
        binding.sysfsBase = 352;
        binding.path.clear();
        positions = {"gpio:aux:4"};
        auto gpio = sys.path / "class/gpio";
        put(gpio / "gpiochip352/base", "352\n");
        put(gpio / "gpiochip352/label", "aux\n");
        put(gpio / "gpiochip352/ngpio", "16\n");
        put(gpio / "gpio356/active_low", "0\n");
        put(gpio / "gpio356/direction", output ? "out\n" : "in\n");
        put(gpio / "gpio356/value", "1\n");
    }
};

void safe() {
    for (unsigned offset = 4; offset <= 7; ++offset) {
        Lines rig(offset);
        auto& ops = *rig.ops;
        {
            auto lease = rig.lease();
            CHECK(ops.levels.empty() && !ops.requests);
            auto permit = rig.permit(lease, Action::Output);
            CHECK(rig.io->set(lease, true, permit));
            CHECK(ops.levels == std::vector<bool>({false, true}));
            ++rig.manager->revision;
            fails(rig.io->set(lease, false, permit), ErrorCode::PermissionDenied);
            CHECK(ops.levels.size() == 2);
        }
        CHECK(ops.levels == std::vector<bool>({false, true, false}));
        CHECK(ops.requests == 1 && fcntl(ops.handle, F_GETFD) == -1 && errno == EBADF);
    }
    Lines rig;
    rig.line().safeValue = true;
    rejects([&] {
        auto lease = rig.lease();
        CHECK(rig.io->set(lease, false, rig.permit(lease, Action::Output)));
        throw std::runtime_error("模拟上层异常");
    });
    CHECK(rig.ops->levels == std::vector<bool>({true, false, true}));
}

void reserved() {
    for (unsigned offset = 0; offset < 16; ++offset) {
        if (offset >= 4 && offset <= 7) continue;
        Lines rig(offset);
        rig.denied();
        CHECK(!rig.ops->opened);
    }
    Lines rig;
    rig.line().activeHigh = false;
    rig.denied();
    rig.line().activeHigh = true;
    rig.profile.reservedGpio.insert({"4-0021", 4});
    rig.denied();
    CHECK(!rig.ops->opened);
}

void evidence() {
    Lines rig;
    rig.ops->count = 8;
    rig.denied();
    rig.ops->count = 16;
    rig.ops->label = "2-0021";
    rig.denied();
    rig.ops->label = "4-0021";
    rig.ops->busy = true;
    rig.denied();
    rig.ops->busy = false;
    rig.binding.deviceKeys = {"dev:240:8"};
    rig.denied();
    rig.binding.path = "/dev/gpiochip1/../watchdog";
    rig.denied();
    File null(::open("/dev/null", O_RDONLY));
    DeviceOps real;
    CHECK(real.openDevice("/dev/null", O_RDONLY, {"dev:240:8"}) == -1);
    File opened(real.openDevice("/dev/null", O_RDONLY, {deviceKey(null.number)}));
    CHECK(opened);
}

void feedback() {
    Lines rig;
    {
        auto lease = rig.lease();
        auto permit = rig.permit(lease, Action::Output);
        auto set = rig.io->set(lease, true, permit);
        CHECK(set && set.value().accepted && set.value().driverLevel == true && !set.value().externalContact);
        rig.ops->miss = true;
        set = rig.io->set(lease, false, permit);
        CHECK(set && set.value().accepted && !set.value().driverLevel && !set.value().externalContact);
        CHECK(!rig.io->read("DO_1"));
        rig.ops->failSafe = true;
    }
    CHECK(rig.ops->failures == 1);
}

void gpioInput() {
    Lines rig;
    rig.legacy(false);
    rig.line().backend = DigitalBackend::GpioChip;
    rig.kind = BackendKind::GpioChip;
    rig.binding.path = "/dev/gpiochip1";
    {
        auto lease = rig.lease();
        CHECK(rig.io->read("DI1").value().value);
        rig.ops->pressed = true;
        CHECK(!rig.io->read("DI1").value().value);
        CHECK(!lease.request(Action::Output, rig.state->time + 1s));
        ++rig.state->current;
        fails(rig.io->read("DI1"), ErrorCode::StaleManifest);
    }
    CHECK(!rig.io->read("DI1") && rig.ops->levels.empty());
}

void events() {
    for (unsigned i = 0; i < 4; ++i) for (bool inverted : {false, true}) {
        Lines rig;
        rig.key(i, inverted);
        auto lease = rig.lease();
        auto sample = [&] {
            auto result = rig.io->read(rig.line().terminal);
            CHECK(result && result.value().quality == Quality::Good && result.value().source == "din-keys");
            return result.value().value;
        };
        CHECK(sample() == !inverted);
        rig.ops->event(256 + i, 1);
        rig.ops->event(300, 0);
        CHECK(sample() == inverted);
        rig.ops->event(256 + i, 0);
        CHECK(sample() == !inverted);
        CHECK(!lease.request(Action::Output, rig.state->time + 1s));
        CHECK(rig.ops->levels.empty());
    }
}

void inputEvidence() {
    Lines rig;
    rig.key(2, true);
    rig.binding.kernelInverted = false;
    rig.denied();
    rig.binding.kernelInverted = true;
    rig.ops->wrongName = true;
    rig.denied();
    rig.ops->wrongName = false;
    rig.ops->code = 256;
    rig.denied();
    rig.ops->code = 258;
    rig.line().code = 259;
    rig.denied();
    rig.line().code = 258;
    fs::remove(rig.sys.path / "class/input/event2/device/device/driver");
    rig.denied();
}

void sysfsLines() {
    Lines rig;
    rig.legacy(true);
    const auto value = rig.sys.path / "class/gpio/gpio356/value";
    {
        auto lease = rig.lease();
        auto result = rig.io->set(lease, true, rig.permit(lease, Action::Output));
        CHECK(result && result.value().driverLevel == false && get(value) == "0\n");
    }
    CHECK(get(value) == "1\n");
    rig.legacy(false);
    auto lease = rig.lease();
    CHECK(!rig.io->read("DI1").value().value);
    put(value, "0\n");
    CHECK(rig.io->read("DI1").value().value);
    CHECK(!lease.request(Action::Output, rig.state->time + 1s));
}

void sysfsDenied() {
    Lines rig;
    rig.legacy(true);
    auto gpio = rig.sys.path / "class/gpio";
    put(gpio / "gpio356/active_low", "1\n");
    rig.denied();
    put(gpio / "gpio356/active_low", "0\n");
    rig.profile.reservedGpio.insert({"aux", 4});
    rig.denied();
    rig.profile.reservedGpio.erase({"aux", 4});
    Temporary other;
    put(other.path / "gpio356/value", "1\n");
    fs::remove(gpio / "gpio356/value");
    fs::create_symlink(other.path / "gpio356/value", gpio / "gpio356/value");
    rig.denied();
    CHECK(get(other.path / "gpio356/value") == "1\n");
    Lines keys;
    keys.line() = {};
    keys.line().terminal = "DI_1";
    keys.line().backend = DigitalBackend::SysfsGpio;
    keys.line().chipLabel = "PA";
    keys.line().offset = 0;
    keys.line().activeHigh = false;
    keys.line().verified = true;
    keys.binding.sysfsBase = 0;
    keys.binding.path.clear();
    keys.kind = BackendKind::SysfsGpio;
    keys.positions = {"gpio:PA:0"};
    keys.denied();
}
}

Cases digitalTests() {
    return {{"relay_safe", safe}, {"relay_reserved", reserved}, {"relay_evidence", evidence},
            {"relay_feedback", feedback}, {"gpio_input", gpioInput}, {"din_events", events},
            {"din_evidence", inputEvidence}, {"sysfs_lines", sysfsLines}, {"sysfs_denied", sysfsDenied}};
}
}
