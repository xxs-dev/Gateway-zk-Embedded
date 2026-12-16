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
    // 解析器已检查 UTF-8，统计非续字节即可得到与 Schema 一致的字符数。
    const auto characters = std::count_if(text.begin(), text.end(),
        [](unsigned char byte) { return (byte & 0xc0) != 0x80; });
    if (text.empty() || characters > 160 ||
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

// 数值语法由严格解析器检查。另从原文核对小数点与指数，避免 double 舍入把小数当成整数。
void exactIntegers(const std::string& source) {
    bool quoted = false;
    for (std::size_t position = 0; position < source.size(); ++position) {
        const auto ch = source[position];
        if (quoted && ch == '\\') { ++position; continue; }
        if (ch == '"') { quoted = !quoted; continue; }
        if (quoted || (ch != '-' && (ch < '0' || ch > '9'))) continue;
        const auto end = source.find_first_not_of("-+0123456789.eE", position);
        const auto token = source.substr(position, end - position);
        position += token.size() - 1;
        const auto marker = token.find_first_of("eE");
        const auto point = token.find('.');
        const auto mantissa = token.substr(0, marker);
        if (mantissa.find_first_of("123456789") == std::string::npos) continue;
        if (token.front() == '-') throw std::runtime_error("不允许负数");
        int exponent = 0;
        if (marker != std::string::npos) {
            for (auto index = marker + 1; index < token.size(); ++index)
                if (token[index] >= '0' && token[index] <= '9' && exponent < 2000000)
                    exponent = exponent * 10 + token[index] - '0';
            if (token[marker + 1] == '-') exponent = -exponent;
        }
        const int fraction = point == std::string::npos ? 0 : int(mantissa.size() - point - 1);
        int trailing = 0;
        for (auto digit = mantissa.rbegin(); digit != mantissa.rend(); ++digit) {
            if (*digit == '0') ++trailing;
            else if (*digit != '.') break;
        }
        if (exponent + trailing < fraction) throw std::runtime_error("原始数值不是整数");
    }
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

void parseBoard(Profile& profile, const Value& board, const Value& reserved) {
    fields(board, {"vendor", "product", "carrierRevision", "wiringRevision", "modelHint",
                   "compatible", "topology", "evidenceSources"});
    profile.board = {text(board, "vendor"), text(board, "product"),
               text(board, "carrierRevision"), text(board, "wiringRevision")};
    profile.modelHint = text(board, "modelHint");
    profile.compatible = strings(board, "compatible");
    profile.topology = text(board, "topology");
    if (board.find("evidenceSources")) {
        for (const auto& source : strings(board, "evidenceSources")) {
            profile.sources.insert(choice<EvidenceSource>(source, {
                {"manufacturer", EvidenceSource::Manufacturer}, {"eeprom", EvidenceSource::Eeprom},
                {"AT24C256", EvidenceSource::At24c256}, {"device-tree", EvidenceSource::DeviceTree},
                {"installation", EvidenceSource::Installation}}));
        }
    }
    fields(reserved, {"serial", "gpio"});
    for (const auto& name : strings(reserved, "serial")) profile.reservedSerial.insert(name);
    for (const auto& group : require(reserved, "gpio").asArray().values) {
        fields(*group, {"chipLabel", "offsets"});
        const auto label = stringValue(require(*group, "chipLabel"));
        const auto& offsets = require(*group, "offsets").asArray().values;
        if (offsets.empty()) throw std::runtime_error("保留线分组不能为空");
        for (const auto& offset : offsets)
            if (!profile.reservedGpio.emplace(label, number(*offset)).second)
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
    fields(item, {"terminal", "backend", "expander", "pin", "deviceName", "code", "chipLabel", "offset", "feedback",
                  "verified", "kernelInverted", "activeHigh", "safeValue", "writable"});
    DigitalLine line;
    line.terminal = stringValue(require(item, "terminal"));
    line.pin = text(item, "pin");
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
                  "digital", "network", "clock", "watchdog", "display", "wiring"});
    Profile profile;
    if (const auto* wiring = root.find("wiring")) {
        fields(*wiring, {"carrier", "inputs", "leds", "relays", "u47", "can", "i2c"});
        for (auto section : {"carrier", "inputs", "leds", "relays", "u47", "can", "i2c"}) {
            auto lines = strings(*wiring, section);
            if (lines.empty()) throw std::runtime_error("接线表分组不能为空");
            profile.wiring.emplace(section, std::move(lines));
        }
    }
    profile.schemaVersion = number(require(root, "schemaVersion"));
    profile.profileId = stringValue(require(root, "profileId"));
    profile.commissioned = require(root, "commissioned").asBool();
    parseBoard(profile, require(root, "board"), require(root, "reserved"));
    for (const auto& port : require(root, "serial").asArray().values) profile.serial.push_back(parseSerial(*port));
    for (const auto& port : require(root, "can").asArray().values) profile.can.push_back(parseCan(*port));
    for (const auto& line : require(root, "digital").asArray().values) profile.digital.push_back(parseDigital(*line));
    profile.network = parseNetwork(require(root, "network"));
    const auto& clock = require(root, "clock");
    fields(clock, {"rtcCandidates", "selected", "owner", "verified"});
    profile.rtcCandidates = strings(clock, "rtcCandidates");
    profile.rtc = text(clock, "selected");
    profile.clockOwner = text(clock, "owner");
    profile.clockVerified = enabled(clock, "verified");
    const auto& dog = require(root, "watchdog");
    fields(dog, {"candidates", "owner", "verified"});
    profile.watchdogCandidates = strings(dog, "candidates");
    profile.watchdogOwner = text(dog, "owner");
    profile.watchdogVerified = enabled(dog, "verified");
    const auto& screen = require(root, "display");
    fields(screen, {"connectorHint", "touch", "backlight", "owner", "verified"});
    profile.connector = text(screen, "connectorHint");
    profile.touch = text(screen, "touch");
    profile.backlight = text(screen, "backlight");
    profile.displayOwner = text(screen, "owner");
    profile.displayVerified = enabled(screen, "verified");
    return profile;
}
}

Result<Profile> parseProfile(const std::string& text, ValidationMode mode) {
    if (text.size() > 1024 * 1024)
        return Error{ErrorCode::InvalidProfile, "profile", "文件过大"};
    try {
        const auto root = json::JsonParser(text, 20, 20000).parse();
        exactIntegers(text);
        auto profile = decode(root);
        if (auto check = validate(profile, mode); !check) return check.error();
        return profile;
    } catch (const std::runtime_error& error) {
        return Error{ErrorCode::InvalidProfile, "profile", error.what()};
    }
}
}
