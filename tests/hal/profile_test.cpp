#include "test.hpp"

#include <fstream>
#include <sstream>

namespace hal_test {
namespace {
constexpr auto live = ValidationMode::Commissioned;

std::string readFile(const std::string& name) {
    std::ifstream input(name);
    CHECK(input.good());
    std::ostringstream text;
    text << input.rdbuf();
    return text.str();
}

std::string json() { return readFile(HAL_FIXTURES "/commissioned.json"); }

std::string replace(std::string from, std::string to) {
    auto text = json();
    auto index = text.find(from);
    CHECK(index != std::string::npos);
    return text.replace(index, from.size(), to);
}

void drafts() {
    for (const auto& file : {HAL_PROFILES "/zhongke/draft.json", HAL_PROFILES "/tronlong/draft.json"}) {
        auto text = readFile(file);
        auto parsed = parseProfile(text, ValidationMode::Draft);
        CHECK(parsed && !parsed.value().commissioned);
        fails(parseProfile(text, live), ErrorCode::MissingCapability);
        CHECK(!parsed.value().digital.back().writable);
        CHECK(!parsed.value().serial.front().enabled);
        if (parsed.value().board.vendor == "Zhongke") {
            CHECK(parsed.value().rtcCandidates == std::vector<std::string>{"rtc0"});
            CHECK(parsed.value().watchdogCandidates == std::vector<std::string>{"sunxi-wdt"});
            CHECK(parsed.value().connector == "DPI-1" && !parsed.value().displayVerified);
            CHECK(parsed.value().digital.front().backend == DigitalBackend::Unknown);
        }
    }
    CHECK(parseProfile(json(), live));
}

void strictJson() {
    for (const auto& bad : {replace(R"("schemaVersion": 1)", R"("schemaVersion": 2)"),
                            replace(R"("schemaVersion": 1)", R"("schemaVersion": 1,"schemaVersion": 1)"),
                            replace(R"("verified": true)", R"("verified": "true")"),
                            replace("500000,", "500000.5,"), replace("500000,", "0500000,"),
                            replace("pca9555", "plugin"), replace("AT24C256", "CID"),
                            replace("chipLabel", "command"), replace("/dev/ttyAS16", "/dev/../ttyAS1"),
                            replace("/dev/ttyAS16", "/dev/serial/by-id/abc"), json() + "!"})
        fails(parseProfile(bad, ValidationMode::Draft), ErrorCode::InvalidProfile);
    CHECK(!parseProfile(replace(R"("safeValue": false)", R"("safeValue": null)"), ValidationMode::Draft));
}

void limits() {
    auto sample = json();
    sample.resize(1024 * 1024, ' ');
    CHECK(parseProfile(sample, live));
    sample.push_back(' ');
    fails(parseProfile(sample, live), ErrorCode::InvalidProfile);
    for (const auto& invalid : {std::string("\xc0\x80"), std::string("\xed\xa0\x80"),
                                std::string("\xf4\x90\x80\x80"), std::string("\xe4\x80")})
        fails(parseProfile(replace("Fixture", invalid), live), ErrorCode::InvalidProfile);
    fails(parseProfile(replace(R"("code": 256)", R"("code":256,"co\u0064e":257)"), live),
          ErrorCode::InvalidProfile);
    // 嵌套数组不是板卡对象。边界内应进入结构校验，超过边界则由底层解析器先拒绝。
    auto limitReached = [](const std::string& text) {
        auto result = parseProfile(text, live);
        CHECK(!result);
        return result.error().reason.find("nesting/node limit") != std::string::npos;
    };
    CHECK(!limitReached(std::string(19, '[') + "0" + std::string(19, ']')));
    CHECK(limitReached(std::string(20, '[') + "0" + std::string(20, ']')));
    std::string many = "[0";
    for (unsigned index = 1; index < 19999; ++index) many += ",0";
    CHECK(!limitReached(many + "]"));
    CHECK(limitReached(many + ",0]"));
    for (const auto& number : {"1.00000000000000001", "0.99999999999999999", "100000000000000001e-17"})
        CHECK(!parseProfile(replace(R"("schemaVersion": 1)", std::string(R"("schemaVersion": )") + number), live));
    CHECK(parseProfile(replace(R"("schemaVersion": 1)", R"("schemaVersion": 0.1e1)"), live));
}

void identity() {
    Fixture fixture;
    auto& evidenceSample = fixture.evidence;
    auto identify = [&] { return detect(evidenceSample, {fixture.record}, std::nullopt, fixture.state); };
    CHECK(identify().value().source == EvidenceSource::Manufacturer);
    evidenceSample.manufacturer.reset();
    fails(identify(), ErrorCode::PendingConfirmation);
    evidenceSample.model.clear();
    evidenceSample.topology.clear();
    fails(identify(), ErrorCode::Unrecognized);
    evidenceSample.eeprom = fixture.binding.board;
    evidenceSample.eepromSource = EvidenceSource::At24c256;
    evidenceSample.compatible.clear();
    CHECK(identify().value().source == EvidenceSource::At24c256);
    evidenceSample.eeprom->carrierRevision.clear();
    fails(identify(), ErrorCode::WrongBoard);
    evidenceSample.manufacturer = fixture.binding.board;
    fails(fixture.bound(), ErrorCode::WrongBoard);
    evidenceSample.eeprom.reset();
    auto other = fixture.record;
    other.profile.profileId = "other";
    fails(detect(evidenceSample, {other, fixture.record}, {}, fixture.state), ErrorCode::Ambiguous);
    CHECK(detect(evidenceSample, {other, fixture.record}, fixture.binding, fixture.state));
    fails(detect(evidenceSample, {}, {}, fixture.state), ErrorCode::Unrecognized);
    other.integrityVerified = false;
    fails(detect(evidenceSample, {other}, {}, fixture.state), ErrorCode::Untrusted);
}

void binding() {
    Fixture fixture;
    CHECK(fixture.bound().value().source == EvidenceSource::Installation);
    fixture.evidence.manufacturer.reset();
    CHECK(fixture.bound());
    auto other = fixture.record;
    other.profile.profileId = "same-board-v2";
    CHECK(detect(fixture.evidence, {fixture.record, other}, fixture.binding, fixture.state));
    other.profile.board.vendor = "Zhongke";
    fails(detect(fixture.evidence, {fixture.record, other}, fixture.binding, fixture.state), ErrorCode::Ambiguous);
    other.profile.board = fixture.binding.board;
    other.profile.board.wiringRevision = "other";
    fails(detect(fixture.evidence, {other, fixture.record}, fixture.binding, fixture.state), ErrorCode::Ambiguous);
    fixture.evidence.topology.clear();
    fails(fixture.bound(), ErrorCode::WrongBoard);
    fixture = Fixture{};
    fixture.binding.manual = true;
    fails(fixture.bound(), ErrorCode::PermissionDenied);
    fixture.binding.expires = fixture.state->time;
    fails(fixture.bound(), ErrorCode::StaleManifest);
    fixture.binding.expires = fixture.state->time + 1s;
    CHECK(fixture.bound());
    fixture.evidence.manufacturer->wiringRevision = "W2";
    fails(fixture.bound(), ErrorCode::WrongBoard);
    fixture = Fixture{};
    fixture.binding.profileDigest = "different";
    fails(fixture.bound(), ErrorCode::DigestMismatch);
    fixture.binding.device = "other";
    fails(fixture.bound(), ErrorCode::PermissionDenied);
}

void aliases() {
    Fixture fixture;
    auto& profile = fixture.record.profile;
    profile.serial.front().aliases.push_back("/dev/ttyAS16");
    CHECK(!validate(profile, live));
    profile.serial.front().aliases.pop_back();
    profile.network.modem = "usb0";
    profile.network.atPort = "/dev/ttySP1";
    CHECK(!validate(profile, live));
    profile.network.atPort = "/dev/ttyUSB1";
    CHECK(validate(profile, live));
    profile.can.front().terminal = profile.serial.front().terminal;
    CHECK(!validate(profile, live));
}

void direction() {
    auto settings = R"("rs485-ioctl","ioctl":{"rtsOnSend":true,"rtsAfterSend":false,"beforeMs":0,"afterMs":100,"receiveDuringSend":false})";
    auto good = parseProfile(replace(R"("hardware-auto")", settings), live);
    CHECK(good);
    auto& profile = good.value();
    auto& port = profile.serial.front();
    port.rs485.afterMs++;
    CHECK(!validate(profile, live));
    port.rs485.afterMs--;
    port.rs485.rtsAfterSend = true;
    CHECK(!validate(profile, live));
    port.rs485.direction = Rs485Mode::HardwareAuto;
    CHECK(!validate(profile, live));
    CHECK(!parseProfile(replace("hardware-auto", "rs485-ioctl"), live));
    CHECK(!parseProfile(replace("rs485", "rs232"), live));
    port.rs485 = {};
    port.mode = "rs232";
    port.rs485.direction = Rs485Mode::None;
    CHECK(validate(profile, live));
}

void fd() {
    Fixture fixture;
    auto& profile = fixture.record.profile;
    auto& port = profile.can.front();
    port.fdVerified = false;
    CHECK(!validate(profile, live));
    port.fdVerified = true;
    port.settings.dataBitrate = 250000;
    CHECK(!validate(profile, live));
    port.settings.fdEnabled = false;
    CHECK(!validate(profile, live));
    port.settings.dataBitrate = 0;
    CHECK(validate(profile, live));
    port.settings.bitrate = 0;
    CHECK(!validate(profile, live));
}

void reserved() {
    Fixture fixture;
    auto& profile = fixture.record.profile;
    profile.reservedSerial.clear();
    profile.reservedGpio.clear();
    profile.serial.front().aliases.push_back("/dev/ttyAS0");
    fails(validate(profile, live), ErrorCode::Reserved);
    profile.serial.front().aliases.pop_back();
    auto& line = profile.digital.back();
    CHECK(line.expander == Expander::Nca9555);
    line.expander = Expander::Unspecified;
    line.backend = DigitalBackend::GpioChip;
    for (const auto& pin : std::vector<std::pair<std::string, unsigned>>{
             {"4-0021", 13}, {"4-0021", 14}, {"PJ", 10}, {"PJ", 26}, {"PA", 9}}) {
        line.chipLabel = pin.first;
        line.offset = pin.second;
        fails(validate(profile, live), ErrorCode::Reserved);
    }
    profile.board.vendor = "Zhongke";
    line.offset = 3;
    fails(validate(profile, live), ErrorCode::Reserved);
}

void output() {
    Fixture fixture;
    auto& profile = fixture.record.profile;
    auto& line = profile.digital.back();
    line.activeHigh.reset();
    CHECK(!validate(profile, live));
    line.activeHigh = false;
    line.safeValue.reset();
    CHECK(!validate(profile, live));
    line.safeValue = false;
    line.offset = 16;
    CHECK(!validate(profile, live));
    line.offset = 0;
    line.backend = DigitalBackend::SysfsGpio;
    CHECK(!validate(profile, live));
    line.expander = Expander::Unspecified;
    CHECK(validate(profile, live));
    auto copy = line;
    copy.terminal = "DO2";
    copy.backend = DigitalBackend::GpioChip;
    profile.digital.push_back(copy);
    CHECK(!validate(profile, live));
    profile.digital.pop_back();
    profile.digital.front().writable = true;
    CHECK(!validate(profile, live));
}

void roles() {
    Fixture fixture;
    auto& profile = fixture.record.profile;
    profile.network.modem = "eth0";
    profile.network.atPort = "/dev/ttyUSB1";
    CHECK(!validate(profile, live));
    profile.network.modem = "usb0";
    profile.network.roles[NetworkRole::Cluster] = "eth0";
    CHECK(!validate(profile, live));
    profile.network.roles[NetworkRole::Cluster] = "eth2";
    profile.network.wiredCandidates.push_back("eth2");
    CHECK(!validate(profile, live));
    profile.network.physical["eth2"] = "mac1";
    CHECK(!validate(profile, live));
    profile.network.physical["eth2"] = "mac2";
    CHECK(validate(profile, live));
    profile.network.roles.erase(NetworkRole::Maintenance);
    CHECK(!validate(profile, live));
}

void owners() {
    for (auto text : {replace("clock-manager", ""), replace("rtc0\",", "rtc2\","),
                      replace("\"init\"", "\"any\""), replace("\"ui\"", "null")})
        CHECK(!parseProfile(text, live));
}
}

Fixture::Fixture() {
    record = {parseProfile(json(), live).value(), "fixture-digest", true};
    const auto& profile = record.profile;
    evidence = {"device1", profile.modelHint, profile.topology, profile.compatible, profile.board, {}};
    binding = {evidence.device, profile.profileId, record.digest, profile.board, 3, true, false, {}};
    binding.controlledNodes.emplace("device1", "device1");
}

Cases profileTests() {
    return {{"parser_limits", limits}, {"drafts", drafts}, {"strict_json", strictJson}, {"T01_identity", identity},
            {"T01_binding", binding}, {"T01_aliases", aliases}, {"T03_direction", direction},
            {"T04_fd", fd}, {"T05_reserved", reserved}, {"T05_output", output},
            {"T06_roles", roles}, {"owners", owners}};
}
}
