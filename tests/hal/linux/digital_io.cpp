#include "peripherals.hpp"
#include "edge_gateway/hal/linux/digital_io.hpp"

#include <cstring>
#include <linux/gpio.h>
#include <linux/input.h>
#include <sys/file.h>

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
    bool failSnapshot = false;
    std::function<void()> duringRead, duringDrive, onFailure;
    void event(unsigned key, int value, unsigned type = EV_KEY) {
        if (type == EV_KEY && key == code) pressed = value != 0;
        input_event record{};
        record.type = type;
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
    void safeValueFailed(const LineId&) const noexcept override {
        ++failures;
        if (onFailure) onFailure();
    }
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
            if (duringDrive) duringDrive();
            if (failSafe) return -1;
            CHECK(descriptor == handle && fcntl(handle, F_GETFD) >= 0);
            levels.push_back(static_cast<gpiohandle_data*>(argument)->values[0]);
        } else if (command == GPIOHANDLE_GET_LINE_VALUES_IOCTL) {
            ++reads;
            if (duringRead) duringRead();
            if (miss) return -1;
            static_cast<gpiohandle_data*>(argument)->values[0] = levels.empty() ? pressed : levels.back();
        } else if (command == EVIOCGNAME(128)) {
            std::strcpy(static_cast<char*>(argument), wrongName ? "other" : "din-keys");
            return 9;
        } else if (command == EVIOCGBIT(EV_KEY, (KEY_MAX + 8) / 8) ||
                   command == EVIOCGKEY((KEY_MAX + 8) / 8)) {
            if (failSnapshot && command == EVIOCGKEY((KEY_MAX + 8) / 8)) return -1;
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
        binding.sysfsParent = "devices/platform/gpio-keys/input/input1";
        auto device = sys.path / binding.sysfsParent;
        fs::create_directories(device / "event2");
        fs::create_directories(sys.path / "class/input");
        fs::create_directory_symlink(device / "event2", sys.path / "class/input/event2");
        fs::create_directory_symlink(device, device / "event2/device");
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
        binding.sysfsLineParent = binding.sysfsParent = "devices/platform/aux/gpio";
        binding.exclusiveHandover = true;
        auto gpio = sys.path / binding.sysfsParent;
        fs::create_directories(sys.path / "class/gpio");
        for (auto name : {"gpiochip352", "gpio356"}) {
            auto link = sys.path / "class/gpio" / name;
            if (!fs::is_symlink(link)) fs::create_directory_symlink(gpio / name, link);
        }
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

void sysfsRelease() {
    for (auto failure : {"none", "polarity", "direction", "replace", "busy"}) {
        Lines rig;
        rig.legacy(true);
        const auto pin = rig.sys.path / "class/gpio/gpio356";
        auto value = pin / "value";
        File foreign;
        std::string fault = failure;
        {
            auto lease = rig.lease();
            CHECK(rig.io->set(lease, true, rig.permit(lease, Action::Output)));
            CHECK(get(value) == "0\n");
            ++rig.manager->revision;
            if (fault == "polarity") put(pin / "active_low", "1\n");
            if (fault == "direction") put(pin / "direction", "in\n");
            if (fault == "replace") {
                fs::rename(value, pin / "old");
                put(value, "0\n");
            }
            if (fault == "busy") {
                foreign = File(::open(value.c_str(), O_RDWR));
                CHECK(!flock(foreign.number, LOCK_EX | LOCK_NB));
            }
        }
        CHECK(get(value) == (fault == "none" ? "1\n" : "0\n"));
        CHECK(rig.ops->failures == (fault != "none"));
        if (fault == "replace") CHECK(get(pin / "old") == "0\n");
        CHECK(rig.manager->locks.active->empty());
    }
}

void sysfsTakeover() {
    Lines rig;
    rig.legacy(true);
    const auto value = rig.sys.path / "class/gpio/gpio356/value";
    std::optional<Lease> first(rig.lease());
    CHECK(rig.io->set(*first, false, rig.permit(*first, Action::Output)));
    rig.manager->locks.active->revoke("gpio:aux:4");
    {
        auto next = rig.lease();
        CHECK(rig.io->set(next, true, rig.permit(next, Action::Output)));
        CHECK(get(value) == "0\n");
        first.reset();
        CHECK(get(value) == "0\n" && rig.ops->failures == 1 && next.holds("DO1"));
    }
    CHECK(get(value) == "1\n" && rig.ops->failures == 1);
}

void sysfsTopology() {
    for (bool output : {true, false}) {
        Lines rig;
        rig.legacy(output);
        rig.binding.exclusiveHandover = false;
        rig.denied();
        rig.binding.exclusiveHandover = true;
        auto pin = rig.sys.path / "class/gpio/gpio356";
        {
            File original(::open((pin / "value").c_str(), O_RDONLY));
            CHECK(!flock(original.number, LOCK_EX | LOCK_NB));
            rig.denied();
        }
        {
            auto lease = rig.lease();
            if (!output) {
                File other(::open((pin / "value").c_str(), O_RDONLY));
                CHECK(flock(other.number, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK);
            }
        }
        auto other = rig.sys.path / "devices/platform/other/gpio/gpio356";
        for (auto attribute : {"value", "direction", "active_low"}) put(other / attribute, get(pin / attribute));
        fs::remove(pin);
        fs::create_directory_symlink(other, pin);
        rig.denied();
    }
}

void leaseAssignment() {
    for (bool clear : {false, true}) {
        Lines first, second(5);
        std::map<std::string, Lease> leases;
        leases.emplace("A", first.lease());
        leases.emplace("B", second.lease());
        auto& target = leases.at("A");
        auto& source = leases.at("B");
        CHECK(first.io->set(target, true, first.permit(target, Action::Output)));
        auto old = second.permit(source, Action::Output);
        bool accepted = true;
        first.ops->failSafe = true;
        first.ops->onFailure = [&] {
            accepted = bool(second.io->set(target, true, old));
            if (clear) leases.clear();
        };
        target = std::move(source);
        CHECK(!accepted && first.ops->failures == 1 && first.manager->locks.active->empty());
        CHECK(second.ops->levels.empty() && !second.ops->requests && leases.empty() == clear);
        if (!clear) {
            CHECK(!second.io->set(target, true, old));
            CHECK(second.io->set(target, true, second.permit(target, Action::Output)));
            leases.clear();
        }
        CHECK(second.manager->locks.active->empty());
    }
    Lines rig;
    auto lease = rig.lease();
    std::optional<Lease> moved;
    rig.state->duringGeneration = [&] { if (!moved) moved.emplace(std::move(lease)); };
    CHECK(!lease.request(Action::Output, rig.state->time + 1s));
    CHECK(moved && moved->holds(rig.line().terminal) && rig.ops->levels.empty());
}

void releaseReentry() {
    for (int phase : {0, 1, 2}) {
        Lines first, second(5);
        auto table = second.manager->locks.active = first.manager->locks.active;
        std::map<int, Lease> leases;
        leases.emplace(0, first.lease());
        leases.emplace(1, second.lease());
        auto& a = leases.at(0);
        auto& b = leases.at(1);
        CHECK(first.io->set(a, true, first.permit(a, Action::Output)));
        CHECK(second.io->set(b, true, second.permit(b, Action::Output)));
        bool called = false, held = true;
        first.ops->duringDrive = [&] {
            if (called) return;
            called = true;
            held = b.holds(second.line().terminal);
            if (phase == 1) leases.erase(1);
            if (phase == 2) leases.clear();
        };
        if (phase == 0) leases.erase(0);
        else {
            auto result = first.io->set(a, true, first.permit(a, Action::Output));
            // 清理发生在驱动已接收命令之后。两种路径都必须在解锁后各自归位。
            CHECK(result && result.value().accepted);
        }
        CHECK(called && !held);
        leases.clear();
        CHECK(table->empty() && !first.ops->failures && !second.ops->failures);
        CHECK(second.ops->levels == std::vector<bool>({false, true, false}));
        auto expected = std::vector<bool>{false, true};
        if (phase) expected.push_back(true);
        expected.push_back(false);
        CHECK(first.ops->levels == expected);
    }
}

struct CanAssembly : Startup {
    struct Backend : MemoryResources {
        using MemoryResources::MemoryResources;
        unsigned attachments = 0;
        bool attached(const std::string& name, std::weak_ptr<Ownership>) override {
            CHECK(name == "CAN1");
            ++attachments;
            return true;
        }
    };
    std::shared_ptr<Backend> can = std::make_shared<Backend>(manager, state);
    explicit CanAssembly(const Lines& output) {
        manager->locks.active = output.manager->locks.active;
        plan.required = {"CAN1"};
        plan.optional.clear();
        registry[BackendKind::Can] = can;
    }
};

void assembleDuringDrive(bool restoring) {
    Lines output;
    CanAssembly next(output);
    unsigned calls = 0;
    bool busy = false;
    std::optional<Lease> lease(output.lease());
    CHECK(output.io->set(*lease, true, output.permit(*lease, Action::Output)));
    output.ops->duringDrive = [&] {
        ++calls;
        auto result = next.start();
        busy = !result && result.error().code == ErrorCode::Busy;
    };
    if (!restoring) {
        CHECK(output.io->set(*lease, true, output.permit(*lease, Action::Output)));
        output.ops->duringDrive = {};
    }
    lease.reset();
    CHECK(calls == 1 && busy && !next.manager->locks.calls);
    CHECK(!next.can->attempts && !next.can->attachments && !*next.can->held);
    auto expected = std::vector<bool>{false, true};
    if (!restoring) expected.push_back(true);
    expected.push_back(false);
    CHECK(output.ops->levels == expected && !output.ops->failures);
    CHECK(output.manager->locks.active->empty());
}

enum class GenerationResult { Current, Changed, Throws };

void releaseDuringAssembly(GenerationResult outcome) {
    struct QueryFailure {};
    Lines output;
    CanAssembly next(output);
    auto table = output.manager->locks.active;
    std::optional<Lease> lease(output.lease());
    CHECK(output.io->set(*lease, true, output.permit(*lease, Action::Output)));
    bool deferred = false, threw = false;
    next.can->afterReserve = [&](Resource&) {
        // 跳过申请前的代次查询，在整组保护下清掉旧租约。回调内不能再取表锁。
        next.state->duringGeneration = [&] {
            if (!lease) return;
            lease.reset();
            deferred = output.ops->levels == std::vector<bool>({false, true}) &&
                       fcntl(output.ops->handle, F_GETFD) >= 0 && *next.can->held == 1;
            if (outcome == GenerationResult::Changed) ++next.state->current;
            if (outcome == GenerationResult::Throws) throw QueryFailure{};
        };
    };
    try {
        auto result = next.start();
        if (outcome == GenerationResult::Current) {
            CHECK(result && result.value().leases.at("CAN1").holds("CAN1"));
            CHECK(table->size() == 1 && table->count("controller:can0") == 1);
        } else fails(result, ErrorCode::StaleManifest);
    } catch (const QueryFailure&) {
        threw = true;
    }
    CHECK(deferred && !lease && threw == (outcome == GenerationResult::Throws));
    CHECK(next.manager->locks.calls == 1 && next.can->attempts == 1);
    CHECK(next.can->attachments == (outcome == GenerationResult::Current ? 1u : 0u));
    CHECK(output.ops->levels == std::vector<bool>({false, true, false}) && !output.ops->failures);
    CHECK(!*next.can->held && table->empty());
}

void sysfsFirstWrite() {
    for (int phase : {0, 1, 2, 3, 4}) {
        Lines rig;
        rig.legacy(true);
        const auto pin = rig.sys.path / "class/gpio/gpio356";
        const auto value = pin / "value";
        put(value, "0\n");
        levelWrites = 0;
        {
            auto lease = rig.lease();
            auto permit = rig.permit(lease, Action::Output);
            if (phase == 1 || phase == 4) CHECK(rig.io->set(lease, true, permit));
            File other(::open(value.c_str(), O_RDWR));
            if (phase < 2) CHECK(!flock(other.number, LOCK_EX | LOCK_NB));
            if (phase == 2) {
                beforeValueLock = [&] {
                    CHECK(!flock(other.number, LOCK_EX | LOCK_NB));
                    put(pin / "active_low", "1\n");
                    CHECK(!flock(other.number, LOCK_UN));
                };
            }
            if (phase == 3) beforeValueLock = [&] {
                rig.state->duringGeneration = [&] { rig.state->time += 3s; };
            };
            if (phase != 4) CHECK(!rig.io->set(lease, false, permit));
            CHECK(levelWrites == (phase == 1 || phase == 4) && get(value) == "0\n");
            if (phase < 2) CHECK(!flock(other.number, LOCK_UN));
            if (phase == 2) put(pin / "active_low", "0\n");
            if (phase == 4) {
                // 在归位试图加锁时改变极性，不能按旧极性写入。
                beforeValueLock = [&] { put(pin / "active_low", "1\n"); };
            }
        }
        CHECK(!beforeValueLock && rig.ops->failures == (phase == 4));
        CHECK(levelWrites == (phase == 1 ? 2 : phase == 4 ? 1 : 0));
        CHECK(get(value) == (phase == 1 ? "1\n" : "0\n"));
    }
}

void sysfsController() {
    for (bool output : {true, false}) {
        Lines rig;
        rig.legacy(output);
        const auto link = rig.sys.path / "class/gpio/gpio356";
        const auto chip = rig.sys.path / rig.binding.sysfsParent;
        for (const std::string parent : {"devices/platform/aux/gpio", "devices/platform/aux/gpiochip2/gpio",
                                         "devices/platform/other/gpiochip2/gpio",
                                         "devices/platform/aux/unrelated/gpio"}) {
            const auto target = rig.sys.path / parent / "gpio356";
            if (target != chip / "gpio356") {
                fs::create_directories(target.parent_path());
                fs::copy(chip / "gpio356", target, fs::copy_options::recursive);
                fs::remove(link);
                fs::create_directory_symlink(target, link);
            }
            rig.binding.sysfsLineParent = parent;
            if (parent.find("other") != std::string::npos || parent.find("unrelated") != std::string::npos) {
                rig.denied();
                continue;
            }
            {
                auto lease = rig.lease();
                if (output) CHECK(rig.io->set(lease, true, rig.permit(lease, Action::Output)));
                else CHECK(rig.io->read("DI1"));
            }
            CHECK(get(link / "value") == "1\n" && !rig.ops->failures);
        }
    }
}

void droppedEvents() {
    Lines rig;
    rig.key(0, true);
    auto& ops = *rig.ops;
    ops.pressed = true;
    auto lease = rig.lease();
    auto read = [&] { return rig.io->read(rig.line().terminal); };
    CHECK(read().value().value && read().value().value);
    ops.event(SYN_DROPPED, 0, EV_SYN);
    ops.event(256, 0);
    CHECK(!read() && !read());
    ops.event(SYN_REPORT, 0, EV_SYN);
    ops.failSnapshot = true;
    CHECK(!read());
    ops.failSnapshot = false;
    CHECK(!read().value().value);
    for (int i = 0; i < 32; ++i) ops.event(256, i % 2);
    CHECK(read().value().value && read().value().value);
    CHECK(!ops.requests);
}

void inputExpiry() {
    for (int event : {0, 1, 2}) {
        Lines rig;
        rig.legacy(false);
        rig.line().backend = DigitalBackend::GpioChip;
        rig.kind = BackendKind::GpioChip;
        rig.binding.path = "/dev/gpiochip1";
        rig.Rig::binding.manual = true;
        rig.Rig::binding.expires = rig.state->time + 1s;
        std::optional<Lease> lease(rig.lease());
        rig.ops->duringRead = [&] {
            if (event == 0) rig.state->time += 2s;
            if (event == 1) ++rig.state->current;
            if (event == 2) lease.reset();
        };
        fails(rig.io->read("DI1"), ErrorCode::StaleManifest);
        CHECK(rig.ops->reads == 1);
    }
}
}

Cases digitalTests() {
    return {{"lease_assignment", leaseAssignment}, {"release_reentry", releaseReentry},
            {"assemble_on_restore", [] { assembleDuringDrive(true); }},
            {"assemble_on_write", [] { assembleDuringDrive(false); }},
            {"assembly_release", [] { releaseDuringAssembly(GenerationResult::Current); }},
            {"assembly_release_stale", [] { releaseDuringAssembly(GenerationResult::Changed); }},
            {"assembly_release_throw", [] { releaseDuringAssembly(GenerationResult::Throws); }},
            {"sysfs_first_write", sysfsFirstWrite}, {"sysfs_controller", sysfsController},
            {"sysfs_release", sysfsRelease}, {"sysfs_takeover", sysfsTakeover}, {"sysfs_topology", sysfsTopology},
            {"din_dropped", droppedEvents}, {"input_expiry", inputExpiry},
            {"relay_safe", safe}, {"relay_reserved", reserved}, {"relay_evidence", evidence},
            {"relay_feedback", feedback}, {"gpio_input", gpioInput}, {"din_events", events},
            {"din_evidence", inputEvidence}, {"sysfs_lines", sysfsLines}, {"sysfs_denied", sysfsDenied}};
}
}
