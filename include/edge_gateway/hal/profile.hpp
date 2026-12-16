#pragma once

#include "edge_gateway/hal/identity.hpp"
#include "edge_gateway/hal/serial.hpp"
#include "edge_gateway/hal/can.hpp"
#include "edge_gateway/hal/digital_io.hpp"
#include "edge_gateway/hal/network.hpp"
#include <map>
#include <set>

namespace edge_gateway::hal {

enum class ValidationMode { Draft, Commissioned };

struct SerialPort {
    std::string terminal, candidate, mode;
    std::vector<std::string> aliases;
    Rs485State rs485;
    bool enabled = false, verified = false;
};
struct CanPort {
    std::string terminal, candidate;
    CanSettings settings;
    bool verified = false, fdVerified = false;
};
struct DigitalLine {
    std::string terminal, chipLabel, deviceName, feedback, pin;
    DigitalBackend backend = DigitalBackend::Unknown;
    Expander expander = Expander::Unspecified;
    std::optional<unsigned> offset, code;
    std::optional<bool> activeHigh, safeValue, kernelInverted;
    bool verified = false, writable = false;
};
struct NetworkProfile {
    std::vector<std::string> wiredCandidates;
    std::map<NetworkRole, std::string> roles;
    std::map<std::string, std::string> physical;
    std::string modem, atPort;
    bool verified = false;
};

struct Profile {
    unsigned schemaVersion = 0;
    std::string profileId, modelHint, topology;
    BoardId board;
    // 仅供核线，不能作为设备身份、可写授权或实测证据。
    std::map<std::string, std::vector<std::string>> wiring;
    std::vector<std::string> compatible;
    std::set<EvidenceSource> sources;
    bool commissioned = false;
    std::set<std::string> reservedSerial;
    std::set<std::pair<std::string, unsigned>> reservedGpio;
    std::vector<SerialPort> serial;
    std::vector<CanPort> can;
    std::vector<DigitalLine> digital;
    NetworkProfile network;
    std::vector<std::string> rtcCandidates, watchdogCandidates;
    std::string rtc, clockOwner, watchdogOwner, connector, touch, backlight, displayOwner;
    bool clockVerified = false, watchdogVerified = false, displayVerified = false;
};

// 已标记投运的文件即使在编辑器里读取，也要过完整校验。
Result<Profile> parseProfile(const std::string& text, ValidationMode mode);
Result<void> validate(const Profile&, ValidationMode mode);

}
