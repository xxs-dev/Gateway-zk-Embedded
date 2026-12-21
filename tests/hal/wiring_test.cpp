#include "resources_fixture.hpp"

#include <array>
#include <fstream>
#include <sstream>

namespace hal_test {
namespace {

Profile draft() {
    std::ifstream stream(HAL_PROFILES "/tronlong/draft.json");
    std::ostringstream text;
    text << stream.rdbuf();
    auto parsed = parseProfile(text.str(), ValidationMode::Draft);
    CHECK(parsed);
    return parsed.value();
}

void drawing() {
    const auto profile = draft();
    CHECK(!profile.commissioned && profile.board.carrierRevision == "V1.1");
    CHECK(profile.board.product.empty() && profile.board.wiringRevision.empty());
    CHECK(profile.wiring.at("carrier") == std::vector<std::string>({"SOM-TLT536-B", "4×70-pin", "V1.1", "2026-10-22"}));
    CHECK(profile.serial.size() == 6 && profile.digital.size() == 8 && profile.can.size() == 1);
    const std::array ports{16, 7, 3, 8, 2, 11};
    for (std::size_t index = 0; index < ports.size(); ++index) {
        const auto& port = profile.serial[index];
        CHECK(port.terminal == "RS485_" + std::to_string(index + 1));
        CHECK(port.candidate == "/dev/ttyAS" + std::to_string(ports[index]));
        CHECK(!port.enabled && !port.verified && port.mode == "rs485");
        auto changed = profile;
        changed.serial[index].rs485 = {Rs485Mode::Ioctl, true, false, 5, 10, false};
        fails(validate(changed, ValidationMode::Draft), ErrorCode::InvalidProfile);
        changed.serial[index].terminal = "other";
        fails(validate(changed, ValidationMode::Draft), ErrorCode::InvalidProfile);
        CHECK(port.rs485.direction == Rs485Mode::HardwareAuto && !port.rs485.rtsOnSend);
    }
    const std::array inputs{0, 1, 4, 3};
    const std::array leds{9, 2, 7, 8};
    const std::array relays{3, 1, 2, 4};
    for (unsigned index = 0; index < 4; ++index) {
        const auto number = std::to_string(index + 1);
        const auto& input = profile.digital.at(index);
        const auto& output = profile.digital.at(index + 4);
        CHECK(input.terminal == "DI_" + number && input.pin == "PA" + std::to_string(inputs[index]));
        CHECK(!input.verified && !input.writable && input.activeHigh == false && !input.kernelInverted);
        CHECK(input.code == 256 + index);
        CHECK(profile.wiring.at("leds").at(index) == "LED_" + number + " PA" + std::to_string(leds[index]));
        CHECK(profile.reservedGpio.count({"PA", leds[index]}));
        CHECK(output.terminal == "DO_" + number && output.chipLabel == "4-0021");
        CHECK(output.offset == index + 4 && output.activeHigh == true && !output.safeValue);
        CHECK(!output.verified && !output.writable && output.feedback.empty());
        CHECK(profile.wiring.at("relays").at(index) ==
              output.terminal + " K" + std::to_string(relays[index]) + " U47:" +
              std::to_string(index + 4) + " gpio" + std::to_string(index + 500));
    }
    CHECK(profile.wiring.at("u47").size() == 12 && profile.wiring.at("i2c").size() == 8);
    for (unsigned offset = 0; offset < 16; ++offset)
        CHECK(bool(profile.reservedGpio.count({"4-0021", offset})) == (offset < 4 || offset > 7));
    for (const auto& name : {"TWI4 U47 NCA9555 0x21", "TWI6 PCF8563 0x51", "TWI6 AT24C256 0x50",
                             "TWI3 U22", "TWI1 LT8912B", "TWI0 HDMI DDC", "TWI2 U51", "S-TWI1"}) {
        bool found = false;
        for (const auto& line : profile.wiring.at("i2c")) found |= line.find(name) != std::string::npos;
        CHECK(found);
    }
    CHECK(profile.wiring.at("can").front().find("设计目标") != std::string::npos);
    CHECK(profile.wiring.at("i2c").at(3).find("历史驱动") != std::string::npos);
    CHECK(profile.wiring.at("i2c").at(6).find("原因待核验") != std::string::npos);
    CHECK(profile.wiring.at("can").at(1) == "SoC CAN1 PB7 TX PB8 RX");
    CHECK(profile.wiring.at("can").at(2).find("CAN0_H/CAN0_L") != std::string::npos);
    const auto& can = profile.can.front();
    CHECK(profile.modelHint == "SOM-TLT536-B EMS V1.1");
    CHECK(profile.topology == "linux-32858fd968fe7836a46155ff3b47fbd83ed3224f81d35c510bfa97bc44590348");
    CHECK(can.candidate == "can0" && profile.network.modem.empty() && profile.connector.empty());
    CHECK(profile.watchdogCandidates == std::vector<std::string>{"sunxi-wdt"});
    CHECK(!can.verified && !can.fdVerified && !can.settings.manageInterface && !can.settings.startupWrites);
}

void pins() {
    Startup fixture;
    auto& profile = fixture.record.profile;
    fixture.binding.board.carrierRevision = "V1.1";
    fixture.manager->board = profile.board = fixture.binding.board;
    fixture.evidence.manufacturer = profile.board;
    profile.reservedGpio.clear();
    const auto drawing = draft();
    auto& backend = *fixture.memory;
    auto reject = [&](bool invalidProfile = true) {
        if (invalidProfile) fails(fixture.bound(), ErrorCode::Reserved);
        backend.attempts = 0;
        CHECK(!fixture.reload());
        CHECK(!backend.attempts && !*backend.held && !backend.writes);
    };
    for (unsigned ordinal = 0; ordinal < 4; ++ordinal) {
        auto output = drawing.digital.at(ordinal + 4);
        output.writable = output.verified = true;
        output.safeValue = false;
        output.feedback = "external";
        const auto name = output.terminal;
        fixture.plan.required = fixture.plan.authorized = fixture.plan.installed = {name};
        const auto location = "gpio:4-0021:" + std::to_string(ordinal + 4);
        fixture.manager->positions[name] = {location};
        backend.resources[name] = {name, BackendKind::Pca9555, {location}, true, false,
                                   Expander::Nca9555, false, true};
        profile.digital = {output};
        CHECK(fixture.reload());
        auto& line = profile.digital.front();
        line.activeHigh = false;
        reject();
        line.activeHigh = true;
        for (unsigned offset = 0; offset <= 16; ++offset) {
            for (auto kind : {DigitalBackend::Pca9555, DigitalBackend::GpioChip, DigitalBackend::SysfsGpio}) {
                line.backend = kind;
                line.expander = kind == DigitalBackend::Pca9555 ? Expander::Nca9555 : Expander::Unspecified;
                line.offset = offset;
                if (kind != DigitalBackend::Pca9555 || offset != ordinal + 4) reject();
            }
        }
        for (auto chip : {"PA", "PJ", "U47", "gpiochip496", "2-0021", "4-0021-alias"}) {
            line.chipLabel = chip;
            for (unsigned offset : {0, 1, 2, 3, 4, 7, 8, 9, 10, 26}) {
                line.offset = offset;
                reject();
            }
        }
        line = output;
        backend.resources.at(name).verified = false;
        reject(false);
        backend.resources.at(name).verified = true;
        backend.resources.at(name).physicalKeys = {"gpio:4-0021:1"};
        reject(false);
        auto input = drawing.digital.at(ordinal);
        input.verified = true;
        input.kernelInverted = true;
        input.code = 256 + ordinal;
        profile.digital = {input};
        const auto terminal = input.terminal;
        const auto position = "gpio:PA:" + input.pin.substr(2);
        const Keys keys{position, "input:din-keys:" + std::to_string(*input.code)};
        fixture.plan.required = fixture.plan.authorized = fixture.plan.installed = {terminal};
        fixture.manager->positions[terminal] = keys;
        backend.resources[terminal] = {terminal, BackendKind::InputKeys, keys, true, false,
                                       Expander::Unspecified, {}, false,
                                       {true, 256 + ordinal, "din-keys", InputOwner::InputDriver}};
        auto& measured = backend.resources.at(terminal);
        const auto expected = measured.input;
        auto rejectChange = [&](auto change, ErrorCode error) {
            change(measured);
            backend.attempts = 0;
            fails(fixture.reload(), error);
            CHECK(!backend.attempts);
            measured.input = expected;
            backend.afterReserve = change;
            fails(fixture.reload(), error);
            CHECK(backend.attempts == 1 && !*backend.held && fixture.manager->locks.active->empty());
            backend.afterReserve = {};
        };
        rejectChange([](Resource& r) { r.input.kernelInverted = false; }, ErrorCode::ReadbackFailed);
        rejectChange([](Resource& r) { r.input.code = 300; }, ErrorCode::ReadbackFailed);
        rejectChange([](Resource& r) { r.input.driver = "other"; }, ErrorCode::ReadbackFailed);
        rejectChange([](Resource& r) { r.input.owner = InputOwner::Released; }, ErrorCode::Busy);
        profile.digital.front().kernelInverted = false;
        fails(fixture.reload(), ErrorCode::ReadbackFailed);
        profile.digital.front().kernelInverted = true;
        CHECK(fixture.reload());
        backend.resources[terminal].physicalKeys = {"gpio:PA:9"};
        reject(false);
        backend.resources[terminal].physicalKeys = keys;
        profile.reservedGpio.emplace("PA", unsigned(input.pin.back() - '0'));
        reject();
        profile.reservedGpio.clear();
        profile.digital.front().activeHigh = true;
        reject();
        profile.digital.front().activeHigh = false;
        profile.digital.front().pin = "PA9";
        reject();
        input.kernelInverted.reset();
        input.code.reset();
        input.deviceName.clear();
        input.pin.clear();
        input.chipLabel = "PA";
        input.offset = unsigned(drawing.digital.at(ordinal).pin.back() - '0');
        for (const auto kind : {BackendKind::GpioChip, BackendKind::SysfsGpio}) {
            input.backend = kind == BackendKind::GpioChip ? DigitalBackend::GpioChip : DigitalBackend::SysfsGpio;
            profile.digital = {input};
            fixture.registry[kind] = fixture.memory;
            measured.kind = kind;
            measured.physicalKeys = fixture.manager->positions[terminal] = {position};
            measured.input = {};
            measured.input.owner = InputOwner::Released;
            fixture.manager->approvedReplacement = BackendKind::Unknown;
            fails(fixture.reload(), ErrorCode::PermissionDenied);
            fixture.manager->approvedReplacement = kind;
            measured.input.owner = InputOwner::InputDriver;
            fails(fixture.reload(), ErrorCode::Busy);
            measured.input.owner = InputOwner::Released;
            backend.afterReserve = [](Resource& r) { r.input.owner = InputOwner::InputDriver; };
            fails(fixture.reload(), ErrorCode::Busy);
            CHECK(!*backend.held && fixture.manager->locks.active->empty());
            backend.afterReserve = [](Resource& r) { r.input.owner = InputOwner::ThisHandle; };
            CHECK(fixture.reload());
            backend.afterReserve = {};
        }
        input.backend = DigitalBackend::Pca9555;
        profile.digital = {input};
        reject();
        input.backend = DigitalBackend::GpioChip;
        input.chipLabel = "4-0021";
        for (unsigned offset = 0; offset < 16; ++offset) {
            input.offset = offset;
            profile.digital = {input};
            reject();
        }
    }
}
}

Cases wiringTests() { return {{"V11_drawing", drawing}, {"V11_pins", pins}}; }
}
