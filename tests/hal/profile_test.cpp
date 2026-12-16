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

void identity() {
    Fixture f;
    auto& e = f.evidence;
    auto identify = [&] { return detect(e, {f.record}, std::nullopt, f.now); };
    CHECK(identify().value().source == EvidenceSource::Manufacturer);
    e.manufacturer.reset();
    fails(identify(), ErrorCode::PendingConfirmation);
    e.model.clear();
    e.topology.clear();
    fails(identify(), ErrorCode::Unrecognized);
    e.eeprom = f.binding.board;
    e.eepromSource = EvidenceSource::At24c256;
    e.compatible.clear();
    CHECK(identify().value().source == EvidenceSource::At24c256);
    e.eeprom->carrierRevision.clear();
    fails(identify(), ErrorCode::WrongBoard);
    e.manufacturer = f.binding.board;
    fails(f.bound(), ErrorCode::WrongBoard);
    e.eeprom.reset();
    auto other = f.record;
    other.profile.profileId = "other";
    fails(detect(e, {other, f.record}, {}, f.now), ErrorCode::Ambiguous);
    CHECK(detect(e, {other, f.record}, f.binding, f.now));
    fails(detect(e, {}, {}, f.now), ErrorCode::Unrecognized);
    other.integrityVerified = false;
    fails(detect(e, {other}, {}, f.now), ErrorCode::Untrusted);
}

void binding() {
    Fixture f;
    CHECK(f.bound().value().source == EvidenceSource::Installation);
    f.evidence.manufacturer.reset();
    CHECK(f.bound());
    f.evidence.topology.clear();
    fails(f.bound(), ErrorCode::WrongBoard);
    f = Fixture{};
    f.binding.manual = true;
    fails(f.bound(), ErrorCode::PermissionDenied);
    f.binding.expires = f.now;
    fails(f.bound(), ErrorCode::StaleManifest);
    f.binding.expires = f.now + 1s;
    CHECK(f.bound());
    f.evidence.manufacturer->wiringRevision = "W2";
    fails(f.bound(), ErrorCode::WrongBoard);
    f = Fixture{};
    f.binding.profileDigest = "different";
    fails(f.bound(), ErrorCode::DigestMismatch);
    f.binding.device = "other";
    fails(f.bound(), ErrorCode::PermissionDenied);
}

void aliases() {
    Fixture f;
    auto& p = f.record.profile;
    p.serial.front().aliases.push_back("/dev/ttyAS16");
    CHECK(!validate(p, live));
    p.serial.front().aliases.pop_back();
    p.network.modem = "usb0";
    p.network.atPort = "/dev/ttySP1";
    CHECK(!validate(p, live));
    p.network.atPort = "/dev/ttyUSB1";
    CHECK(validate(p, live));
    p.can.front().terminal = p.serial.front().terminal;
    CHECK(!validate(p, live));
}

void direction() {
    auto settings = R"("rs485-ioctl","ioctl":{"rtsOnSend":true,"rtsAfterSend":false,"beforeMs":0,"afterMs":100,"receiveDuringSend":false})";
    auto good = parseProfile(replace(R"("hardware-auto")", settings), live);
    CHECK(good);
    auto& p = good.value();
    auto& port = p.serial.front();
    port.rs485.afterMs++;
    CHECK(!validate(p, live));
    port.rs485.afterMs--;
    port.rs485.rtsAfterSend = true;
    CHECK(!validate(p, live));
    port.rs485.direction = Rs485Mode::HardwareAuto;
    CHECK(!validate(p, live));
    CHECK(!parseProfile(replace("hardware-auto", "rs485-ioctl"), live));
    CHECK(!parseProfile(replace("rs485", "rs232"), live));
    port.rs485 = {};
    port.mode = "rs232";
    port.rs485.direction = Rs485Mode::None;
    CHECK(validate(p, live));
}

void fd() {
    Fixture f;
    auto& p = f.record.profile;
    auto& port = p.can.front();
    port.fdVerified = false;
    CHECK(!validate(p, live));
    port.fdVerified = true;
    port.settings.dataBitrate = 250000;
    CHECK(!validate(p, live));
    port.settings.fdEnabled = false;
    CHECK(!validate(p, live));
    port.settings.dataBitrate = 0;
    CHECK(validate(p, live));
    port.settings.bitrate = 0;
    CHECK(!validate(p, live));
}

void reserved() {
    Fixture f;
    auto& p = f.record.profile;
    p.reservedSerial.clear();
    p.reservedGpio.clear();
    p.serial.front().aliases.push_back("/dev/ttyAS0");
    fails(validate(p, live), ErrorCode::Reserved);
    p.serial.front().aliases.pop_back();
    auto& line = p.digital.back();
    CHECK(line.expander == Expander::Nca9555);
    line.expander = Expander::Unspecified;
    line.backend = DigitalBackend::GpioChip;
    for (const auto& pin : std::vector<std::pair<std::string, unsigned>>{
             {"4-0021", 13}, {"4-0021", 14}, {"PJ", 10}, {"PJ", 26}, {"PA", 9}}) {
        line.chipLabel = pin.first;
        line.offset = pin.second;
        fails(validate(p, live), ErrorCode::Reserved);
    }
    p.board.vendor = "Zhongke";
    line.offset = 3;
    fails(validate(p, live), ErrorCode::Reserved);
}

void output() {
    Fixture f;
    auto& p = f.record.profile;
    auto& line = p.digital.back();
    line.activeHigh.reset();
    CHECK(!validate(p, live));
    line.activeHigh = false;
    line.safeValue.reset();
    CHECK(!validate(p, live));
    line.safeValue = false;
    line.offset = 16;
    CHECK(!validate(p, live));
    line.offset = 0;
    line.backend = DigitalBackend::SysfsGpio;
    CHECK(!validate(p, live));
    line.expander = Expander::Unspecified;
    CHECK(validate(p, live));
    auto copy = line;
    copy.terminal = "DO2";
    copy.backend = DigitalBackend::GpioChip;
    p.digital.push_back(copy);
    CHECK(!validate(p, live));
    p.digital.pop_back();
    p.digital.front().writable = true;
    CHECK(!validate(p, live));
}

void roles() {
    Fixture f;
    auto& p = f.record.profile;
    p.network.roles[NetworkRole::Cluster] = "eth0";
    CHECK(!validate(p, live));
    p.network.roles[NetworkRole::Cluster] = "eth2";
    p.network.wiredCandidates.push_back("eth2");
    CHECK(!validate(p, live));
    p.network.physical["eth2"] = "mac1";
    CHECK(!validate(p, live));
    p.network.physical["eth2"] = "mac2";
    CHECK(validate(p, live));
    p.network.roles.erase(NetworkRole::Maintenance);
    CHECK(!validate(p, live));
}

void owners() {
    for (auto text : {replace("clock-manager", ""), replace("rtc0\",", "rtc2\","),
                      replace("\"init\"", "\"any\""), replace("\"ui\"", "null")})
        CHECK(!parseProfile(text, live));
}
}

Fixture::Fixture() {
    record = {parseProfile(json(), live).value(), "fixture-digest", true};
    const auto& p = record.profile;
    evidence = {"device1", p.modelHint, p.topology, p.compatible, p.board, {}};
    binding = {evidence.device, p.profileId, record.digest, p.board, 3, true, false, {}};
}

Cases profileTests() {
    return {{"drafts", drafts}, {"strict_json", strictJson}, {"T01_identity", identity},
            {"T01_binding", binding}, {"T01_aliases", aliases}, {"T03_direction", direction},
            {"T04_fd", fd}, {"T05_reserved", reserved}, {"T05_output", output},
            {"T06_roles", roles}, {"owners", owners}};
}
}
