#include "edge_gateway/hal/profile.hpp"
#include "edge_gateway/json_value.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace edge_gateway::hal {
namespace {

using Value = json::JsonValue;

void fields(const Value& object, std::initializer_list<const char*> allowed) {
    std::set<std::string> keys;
    for (const auto& member : object.asObject().values) {
        if (std::find(allowed.begin(), allowed.end(), member.key) == allowed.end())
            throw std::runtime_error("未知字段 " + member.key);
        if (!keys.insert(member.key).second)
            throw std::runtime_error("重复字段 " + member.key);
    }
}

const Value& require(const Value& object, const char* key) {
    const auto* value = object.find(key);
    if (!value) throw std::runtime_error(std::string("缺少字段 ") + key);
    return *value;
}

std::string stringValue(const Value& value) {
    const auto& text = value.asString();
    if (text.empty() || text.size() > 160 ||
        std::any_of(text.begin(), text.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }))
        throw std::runtime_error("字符串为空、过长或含控制字符");
    return text;
}

std::string text(const Value& object, const char* key) {
    const auto* value = object.find(key);
    return !value || value->isNull() ? "" : stringValue(*value);
}

std::optional<bool> flag(const Value& object, const char* key) {
    const auto* value = object.find(key);
    if (!value || value->isNull()) return {};
    return value->asBool();
}

bool enabled(const Value& object, const char* key) {
    const auto* value = object.find(key);
    return value && value->asBool();
}

unsigned number(const Value& value) {
    const auto n = value.asNumber();
    if (n < 0 || n > 100000000 || std::floor(n) != n)
        throw std::runtime_error("需要范围内的非负整数");
    return static_cast<unsigned>(n);
}

std::optional<unsigned> index(const Value& object, const char* key) {
    const auto* value = object.find(key);
    if (!value || value->isNull()) return {};
    return number(*value);
}

std::vector<std::string> strings(const Value& object, const char* key) {
    std::vector<std::string> result;
    std::set<std::string> seen;
    for (const auto& item : require(object, key).asArray().values) {
        const auto name = stringValue(*item);
        if (!seen.insert(name).second) throw std::runtime_error("列表重复 " + name);
        result.push_back(name);
    }
    return result;
}

template<class T>
T choice(const std::string& name, std::initializer_list<std::pair<const char*, T>> options) {
    for (const auto& option : options)
        if (name == option.first) return option.second;
    throw std::runtime_error("不支持的选项 " + name);
}

void parseBoard(Profile& p, const Value& board, const Value& reserved) {
    fields(board, {"vendor", "product", "carrierRevision", "wiringRevision", "modelHint",
                   "compatible", "topology", "evidenceSources"});
    p.board = {text(board, "vendor"), text(board, "product"),
               text(board, "carrierRevision"), text(board, "wiringRevision")};
    p.modelHint = text(board, "modelHint");
    p.compatible = strings(board, "compatible");
    p.topology = text(board, "topology");
    if (board.find("evidenceSources")) {
        for (const auto& source : strings(board, "evidenceSources")) {
            p.sources.insert(choice<EvidenceSource>(source, {
                {"manufacturer", EvidenceSource::Manufacturer}, {"eeprom", EvidenceSource::Eeprom},
                {"AT24C256", EvidenceSource::At24c256}, {"device-tree", EvidenceSource::DeviceTree},
                {"installation", EvidenceSource::Installation}}));
        }
    }
    fields(reserved, {"serial", "gpio"});
    for (const auto& name : strings(reserved, "serial")) p.reservedSerial.insert(name);
    for (const auto& group : require(reserved, "gpio").asArray().values) {
        fields(*group, {"chipLabel", "offsets"});
        const auto label = stringValue(require(*group, "chipLabel"));
        for (const auto& offset : require(*group, "offsets").asArray().values)
            if (!p.reservedGpio.emplace(label, number(*offset)).second)
                throw std::runtime_error("重复保留线");
    }
}

SerialPort parseSerial(const Value& item) {
    fields(item, {"terminal", "candidate", "aliases", "mode", "direction", "enabled", "verified", "ioctl"});
    SerialPort port;
    port.terminal = text(item, "terminal");
    port.candidate = text(item, "candidate");
    port.aliases = strings(item, "aliases");
    port.mode = text(item, "mode");
    port.enabled = require(item, "enabled").asBool();
    port.verified = enabled(item, "verified");
    port.rs485.direction = choice<Rs485Mode>(text(item, "direction"), {
        {"", Rs485Mode::Unknown}, {"unknown", Rs485Mode::Unknown}, {"none", Rs485Mode::None},
        {"hardware-auto", Rs485Mode::HardwareAuto}, {"rs485-ioctl", Rs485Mode::Ioctl}});
    if (const auto* settings = item.find("ioctl")) {
        if (port.rs485.direction != Rs485Mode::Ioctl)
            throw std::runtime_error("仅驱动换向可配置 RTS");
        fields(*settings, {"rtsOnSend", "rtsAfterSend", "beforeMs", "afterMs", "receiveDuringSend"});
        port.rs485.rtsOnSend = require(*settings, "rtsOnSend").asBool();
        port.rs485.rtsAfterSend = require(*settings, "rtsAfterSend").asBool();
        port.rs485.beforeMs = number(require(*settings, "beforeMs"));
        port.rs485.afterMs = number(require(*settings, "afterMs"));
        port.rs485.receiveDuringSend = require(*settings, "receiveDuringSend").asBool();
    }
    return port;
}

CanPort parseCan(const Value& item) {
    fields(item, {"terminal", "candidate", "verified", "fdVerified", "fdEnabled", "bitrate",
                  "dataBitrate", "manageInterface", "startupWrites"});
    CanPort port;
    port.terminal = text(item, "terminal");
    port.candidate = text(item, "candidate");
    port.verified = enabled(item, "verified");
    port.fdVerified = require(item, "fdVerified").asBool();
    port.settings = {index(item, "bitrate").value_or(0), index(item, "dataBitrate").value_or(0),
                     enabled(item, "fdEnabled"), require(item, "manageInterface").asBool(),
                     require(item, "startupWrites").asBool()};
    return port;
}

DigitalLine parseDigital(const Value& item) {
    fields(item, {"terminal", "backend", "expander", "deviceName", "code", "chipLabel", "offset", "feedback",
                  "verified", "kernelInverted", "activeHigh", "safeValue", "writable"});
    DigitalLine line;
    line.terminal = text(item, "terminal");
    line.backend = choice<DigitalBackend>(text(item, "backend"), {
        {"", DigitalBackend::Unknown}, {"gpio-chip", DigitalBackend::GpioChip},
        {"pca9555", DigitalBackend::Pca9555}, {"input-keys", DigitalBackend::InputKeys},
        {"sysfs-gpio", DigitalBackend::SysfsGpio}});
    line.expander = choice<Expander>(text(item, "expander"), {
        {"", Expander::Unspecified}, {"PCA9555", Expander::Pca9555}, {"NCA9555", Expander::Nca9555}});
    line.deviceName = text(item, "deviceName");
    line.code = index(item, "code");
    line.chipLabel = text(item, "chipLabel");
    line.offset = index(item, "offset");
    line.kernelInverted = flag(item, "kernelInverted");
    line.activeHigh = flag(item, "activeHigh");
    line.safeValue = flag(item, "safeValue");
    line.feedback = text(item, "feedback");
    line.verified = enabled(item, "verified");
    line.writable = enabled(item, "writable");
    return line;
}

NetworkProfile parseNetwork(const Value& item) {
    fields(item, {"wiredCandidates", "uplink", "maintenance", "cluster", "physical", "verified", "modem"});
    NetworkProfile network;
    network.wiredCandidates = strings(item, "wiredCandidates");
    network.verified = enabled(item, "verified");
    network.roles = {{NetworkRole::Uplink, text(item, "uplink")},
                     {NetworkRole::Maintenance, text(item, "maintenance")},
                     {NetworkRole::Cluster, text(item, "cluster")}};
    if (const auto* devices = item.find("physical")) {
        for (const auto& link : devices->asArray().values) {
            fields(*link, {"name", "device"});
            if (!network.physical.emplace(stringValue(require(*link, "name")),
                                          stringValue(require(*link, "device"))).second)
                throw std::runtime_error("同一网口有多个底层设备");
        }
    }
    const auto& modem = require(item, "modem");
    fields(modem, {"candidate", "atPort"});
    network.modem = text(modem, "candidate");
    network.atPort = text(modem, "atPort");
    return network;
}

Profile decode(const Value& root) {
    fields(root, {"schemaVersion", "profileId", "board", "commissioned", "reserved", "serial", "can",
                  "digital", "network", "clock", "watchdog", "display"});
    Profile p;
    p.schemaVersion = number(require(root, "schemaVersion"));
    p.profileId = stringValue(require(root, "profileId"));
    p.commissioned = require(root, "commissioned").asBool();
    parseBoard(p, require(root, "board"), require(root, "reserved"));
    for (const auto& port : require(root, "serial").asArray().values) p.serial.push_back(parseSerial(*port));
    for (const auto& port : require(root, "can").asArray().values) p.can.push_back(parseCan(*port));
    for (const auto& line : require(root, "digital").asArray().values) p.digital.push_back(parseDigital(*line));
    p.network = parseNetwork(require(root, "network"));
    const auto& clock = require(root, "clock");
    fields(clock, {"rtcCandidates", "selected", "owner", "verified"});
    p.rtcCandidates = strings(clock, "rtcCandidates");
    p.rtc = text(clock, "selected");
    p.clockOwner = text(clock, "owner");
    p.clockVerified = enabled(clock, "verified");
    const auto& dog = require(root, "watchdog");
    fields(dog, {"candidates", "owner", "verified"});
    p.watchdogCandidates = strings(dog, "candidates");
    p.watchdogOwner = text(dog, "owner");
    p.watchdogVerified = enabled(dog, "verified");
    const auto& screen = require(root, "display");
    fields(screen, {"connectorHint", "touch", "backlight", "owner", "verified"});
    p.connector = text(screen, "connectorHint");
    p.touch = text(screen, "touch");
    p.backlight = text(screen, "backlight");
    p.displayOwner = text(screen, "owner");
    p.displayVerified = enabled(screen, "verified");
    return p;
}
}

Result<Profile> parseProfile(const std::string& text, ValidationMode mode) {
    if (text.size() > 1024 * 1024)
        return Error{ErrorCode::InvalidProfile, "profile", "文件过大"};
    try {
        auto profile = decode(json::JsonParser(text, 20, 20000).parse());
        if (auto check = validate(profile, mode); !check) return check.error();
        return profile;
    } catch (const std::runtime_error& error) {
        return Error{ErrorCode::InvalidProfile, "profile", error.what()};
    }
}
}
