#include "edge_gateway/builtin_mqtt_driver_publisher.hpp"
#include "edge_gateway/event_store_clock.hpp"
#include "edge_gateway/diagnostic_output_json.hpp"

#include "edge_gateway/json_value_writer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "Ws2_32.lib")
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace edge_gateway {

namespace {

constexpr std::uint8_t kPacketConnect = 0x10;
constexpr std::uint8_t kPacketConnAck = 0x20;
constexpr std::uint8_t kPacketPublishQos0 = 0x30;
constexpr std::uint8_t kPacketPublishQos1 = 0x32;
constexpr std::uint8_t kPacketPublishQos2 = 0x34;
constexpr std::uint8_t kPacketPubAck = 0x40;
constexpr std::uint8_t kPacketPubRec = 0x50;
constexpr std::uint8_t kPacketPubRel = 0x62;
constexpr std::uint8_t kPacketPubComp = 0x70;
constexpr std::uint8_t kPacketSubscribe = 0x82;
constexpr std::uint8_t kPacketSubAck = 0x90;
constexpr std::uint8_t kPacketPingReq = 0xC0;
constexpr std::uint8_t kPacketPingResp = 0xD0;
constexpr std::uint8_t kPacketDisconnect = 0xE0;
constexpr std::size_t kMinIncomingPacketBytes = 512U * 1024U;
constexpr std::size_t kMaxRemainingLengthBytes = 268435455U;
constexpr std::size_t kMaxMqtt3Qos1InFlight = 8;
constexpr std::size_t kMaxLeasedMqtt3Qos1InFlight = 16;

std::string scopedTopic(const std::string& topic, const std::string& machineCode) {
    if (topic.empty() || machineCode.empty()) {
        return topic;
    }
    const std::string suffix = "/" + machineCode;
    if (topic.size() >= suffix.size() &&
        topic.compare(topic.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return topic;
    }
    return topic + suffix;
}

constexpr int kMqttPlainDefaultPort = 1883;
constexpr int kMqttTlsDefaultPort = 8883;  // IANA "secure-mqtt"

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

// JSON string escaping per RFC 8259 (control characters as \u00XX, invalid UTF-8 replaced).
std::string escapeJson(const std::string& value) {
    return escapeDiagnosticOutputJson(value);
}

struct BrokerAddress {
    bool valid = false;
    bool schemeTls = false;
    bool plaintextScheme = false;
    std::string host;
    int port = 0;
    std::string error;
};

// Never echoes the raw broker string: a malformed URL may carry credentials.
BrokerAddress parseBrokerAddress(const std::string& broker) {
    BrokerAddress result;
    std::string address = broker;
    const auto schemePos = address.find("://");
    if (schemePos != std::string::npos) {
        std::string scheme = address.substr(0, schemePos);
        std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (scheme == "ssl" || scheme == "tls" || scheme == "mqtts") {
            result.schemeTls = true;
        } else if (scheme == "tcp" || scheme == "mqtt") {
            result.plaintextScheme = true;
        } else {
            result.error = "unsupported broker scheme (use ssl://<host>:8883)";
            return result;
        }
        address = address.substr(schemePos + 3);
    }
    std::string portText;
    bool hasPort = false;
    if (!address.empty() && address[0] == '[') {
        const auto close = address.find(']');
        if (close == std::string::npos) {
            result.error = "unterminated IPv6 broker address";
            return result;
        }
        result.host = address.substr(1, close - 1);
        const auto rest = address.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':') {
                result.error = "unexpected characters after IPv6 broker address";
                return result;
            }
            hasPort = true;
            portText = rest.substr(1);
        }
    } else {
        const auto colonPos = address.rfind(':');
        if (colonPos != std::string::npos) {
            hasPort = true;
            result.host = address.substr(0, colonPos);
            portText = address.substr(colonPos + 1);
        } else {
            result.host = address;
        }
        if (result.host.find(':') != std::string::npos) {
            result.error = "IPv6 broker address must be written as [address]:port";
            return result;
        }
    }
    if (result.host.empty()) {
        result.error = "broker host is empty";
        return result;
    }
    if (result.host.find_first_of("@/ \t\r\n") != std::string::npos) {
        result.error = "broker host contains invalid characters (credentials or paths are not supported)";
        return result;
    }
    if (hasPort) {
        if (portText.empty() || portText.size() > 5 ||
            portText.find_first_not_of("0123456789") != std::string::npos ||
            std::stoi(portText) < 1 || std::stoi(portText) > 65535) {
            result.error = "broker port must be 1..65535";
            return result;
        }
        result.port = std::stoi(portText);
    }
    result.valid = true;
    return result;
}

std::string brokerLabel(const char* scheme, const std::string& host, int port) {
    const bool ipv6 = host.find(':') != std::string::npos;
    return std::string(scheme) + (ipv6 ? "[" + host + "]" : host) + ":" + std::to_string(port);
}

void appendString(std::vector<std::uint8_t>& bytes, const std::string& value) {
    if (value.size() > 0xFFFF) {
        throw std::runtime_error("mqtt string too long");
    }
    bytes.push_back(static_cast<std::uint8_t>((value.size() >> 8) & 0xFF));
    bytes.push_back(static_cast<std::uint8_t>(value.size() & 0xFF));
    bytes.insert(bytes.end(), value.begin(), value.end());
}

void appendRemainingLength(std::vector<std::uint8_t>& bytes, std::size_t length) {
    do {
        std::uint8_t encoded = static_cast<std::uint8_t>(length % 128);
        length /= 128;
        if (length > 0) {
            encoded |= 0x80;
        }
        bytes.push_back(encoded);
    } while (length > 0);
}

void appendVarint(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    do {
        std::uint8_t encoded = static_cast<std::uint8_t>(value % 128);
        value /= 128;
        if (value > 0) {
            encoded |= 0x80;
        }
        bytes.push_back(encoded);
    } while (value > 0);
}

std::size_t decodeRemainingLength(const std::vector<std::uint8_t>& packet, std::size_t* headerSize) {
    std::size_t multiplier = 1;
    std::size_t value = 0;
    std::size_t offset = 1;
    std::uint8_t encoded = 0;
    do {
        if (offset >= packet.size()) {
            throw std::runtime_error("mqtt malformed remaining length");
        }
        encoded = packet[offset++];
        value += (encoded & 0x7F) * multiplier;
        if (multiplier > 128U * 128U * 128U) {
            throw std::runtime_error("mqtt malformed remaining length");
        }
        multiplier *= 128;
    } while ((encoded & 0x80) != 0);
    *headerSize = offset;
    return value;
}

std::vector<std::uint8_t> buildConnectPacket(const MqttConfig& config, const std::string& clientIdSuffix) {
    std::vector<std::uint8_t> variableHeader;
    std::vector<std::uint8_t> payload;

    if (config.protocolVersion == "mqtt5") {
        appendString(variableHeader, "MQTT");
        variableHeader.push_back(0x05);
        std::uint8_t flags = 0;
        if (config.cleanSession) {
            flags |= 0x02;
        }
        if (!config.username.empty()) {
            flags |= 0x80;
        }
        if (!config.password.empty()) {
            flags |= 0x40;
        }
        variableHeader.push_back(flags);
        variableHeader.push_back(static_cast<std::uint8_t>((config.keepAliveSec >> 8) & 0xFF));
        variableHeader.push_back(static_cast<std::uint8_t>(config.keepAliveSec & 0xFF));

        std::vector<std::uint8_t> properties;
        if (config.sessionExpirySec > 0) {
            properties.push_back(0x11);
            properties.push_back(static_cast<std::uint8_t>((config.sessionExpirySec >> 24) & 0xFF));
            properties.push_back(static_cast<std::uint8_t>((config.sessionExpirySec >> 16) & 0xFF));
            properties.push_back(static_cast<std::uint8_t>((config.sessionExpirySec >> 8) & 0xFF));
            properties.push_back(static_cast<std::uint8_t>(config.sessionExpirySec & 0xFF));
        }
        // Maximum Packet Size: let the broker drop packets we would refuse.
        const auto maxPacket = static_cast<std::uint32_t>(std::min<std::size_t>(
            std::max(kMinIncomingPacketBytes, config.maxPayloadBytes) + 5U, 268435460U));
        properties.push_back(0x27);
        properties.push_back(static_cast<std::uint8_t>((maxPacket >> 24) & 0xFF));
        properties.push_back(static_cast<std::uint8_t>((maxPacket >> 16) & 0xFF));
        properties.push_back(static_cast<std::uint8_t>((maxPacket >> 8) & 0xFF));
        properties.push_back(static_cast<std::uint8_t>(maxPacket & 0xFF));
        appendVarint(variableHeader, static_cast<std::uint32_t>(properties.size()));
        variableHeader.insert(variableHeader.end(), properties.begin(), properties.end());
    } else {
        appendString(variableHeader, "MQTT");
        variableHeader.push_back(0x04);
        std::uint8_t flags = 0;
        if (config.cleanSession) {
            flags |= 0x02;
        }
        if (!config.username.empty()) {
            flags |= 0x80;
        }
        if (!config.password.empty()) {
            flags |= 0x40;
        }
        variableHeader.push_back(flags);
        variableHeader.push_back(static_cast<std::uint8_t>((config.keepAliveSec >> 8) & 0xFF));
        variableHeader.push_back(static_cast<std::uint8_t>(config.keepAliveSec & 0xFF));
    }

    appendString(payload, config.clientId + clientIdSuffix);
    if (!config.username.empty()) {
        appendString(payload, config.username);
    }
    if (!config.password.empty()) {
        appendString(payload, config.password);
    }

    std::vector<std::uint8_t> packet;
    packet.push_back(kPacketConnect);
    appendRemainingLength(packet, variableHeader.size() + payload.size());
    packet.insert(packet.end(), variableHeader.begin(), variableHeader.end());
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

std::vector<std::uint8_t> buildPublishPacket(
    const MqttConfig& config,
    const std::string& topic,
    const std::string& payload,
    std::uint16_t packetId,
    int qos
) {
    qos = std::max(0, std::min(2, qos));
    std::vector<std::uint8_t> variableHeader;
    appendString(variableHeader, topic);
    if (qos > 0) {
        variableHeader.push_back(static_cast<std::uint8_t>((packetId >> 8) & 0xFF));
        variableHeader.push_back(static_cast<std::uint8_t>(packetId & 0xFF));
    }
    if (config.protocolVersion == "mqtt5") {
        appendVarint(variableHeader, 0);
    }

    std::vector<std::uint8_t> packet;
    packet.push_back(qos == 0 ? kPacketPublishQos0 : qos == 1 ? kPacketPublishQos1 : kPacketPublishQos2);
    appendRemainingLength(packet, variableHeader.size() + payload.size());
    packet.insert(packet.end(), variableHeader.begin(), variableHeader.end());
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

std::vector<std::uint8_t> buildSubscribePacket(
    const MqttConfig& config,
    const std::vector<std::pair<std::string, std::uint8_t>>& topics,
    std::uint16_t packetId
) {
    std::vector<std::uint8_t> variableHeader;
    variableHeader.push_back(static_cast<std::uint8_t>((packetId >> 8) & 0xFF));
    variableHeader.push_back(static_cast<std::uint8_t>(packetId & 0xFF));
    if (config.protocolVersion == "mqtt5") {
        appendVarint(variableHeader, 0);
    }

    std::vector<std::uint8_t> payload;
    for (const auto& topic : topics) {
        if (topic.first.empty()) continue;
        appendString(payload, topic.first);
        payload.push_back(topic.second);
    }

    std::vector<std::uint8_t> packet;
    packet.push_back(kPacketSubscribe);
    appendRemainingLength(packet, variableHeader.size() + payload.size());
    packet.insert(packet.end(), variableHeader.begin(), variableHeader.end());
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

std::vector<std::uint8_t> buildPubAckPacket(std::uint16_t packetId, bool mqtt5) {
    std::vector<std::uint8_t> packet;
    packet.push_back(kPacketPubAck);
    if (mqtt5) {
        packet.push_back(0x04);
        packet.push_back(static_cast<std::uint8_t>((packetId >> 8) & 0xFF));
        packet.push_back(static_cast<std::uint8_t>(packetId & 0xFF));
        packet.push_back(0x00);
        packet.push_back(0x00);
    } else {
        packet.push_back(0x02);
        packet.push_back(static_cast<std::uint8_t>((packetId >> 8) & 0xFF));
        packet.push_back(static_cast<std::uint8_t>(packetId & 0xFF));
    }
    return packet;
}

std::vector<std::uint8_t> buildTwoBytePacket(std::uint8_t packetType, std::uint16_t packetId, bool mqtt5) {
    std::vector<std::uint8_t> packet;
    packet.push_back(packetType);
    if (mqtt5) {
        packet.push_back(0x04);
        packet.push_back(static_cast<std::uint8_t>((packetId >> 8) & 0xFF));
        packet.push_back(static_cast<std::uint8_t>(packetId & 0xFF));
        packet.push_back(0x00);
        packet.push_back(0x00);
    } else {
        packet.push_back(0x02);
        packet.push_back(static_cast<std::uint8_t>((packetId >> 8) & 0xFF));
        packet.push_back(static_cast<std::uint8_t>(packetId & 0xFF));
    }
    return packet;
}

std::vector<std::uint8_t> buildPubRelPacket(std::uint16_t packetId, bool mqtt5) {
    return buildTwoBytePacket(kPacketPubRel, packetId, mqtt5);
}

std::vector<std::uint8_t> buildPubRecPacket(std::uint16_t packetId, bool mqtt5) {
    return buildTwoBytePacket(kPacketPubRec, packetId, mqtt5);
}

std::vector<std::uint8_t> buildPubCompPacket(std::uint16_t packetId, bool mqtt5) {
    return buildTwoBytePacket(kPacketPubComp, packetId, mqtt5);
}

std::uint16_t packetIdentifier(const std::vector<std::uint8_t>& packet) {
    if (packet.empty()) {
        return 0;
    }
    std::size_t headerSize = 0;
    decodeRemainingLength(packet, &headerSize);
    if (headerSize + 2 > packet.size()) {
        return 0;
    }
    return static_cast<std::uint16_t>((packet[headerSize] << 8) | packet[headerSize + 1]);
}

std::vector<std::uint8_t> buildPingReqPacket() {
    return {kPacketPingReq, 0x00};
}

std::vector<std::uint8_t> buildDisconnectPacket() {
    return {kPacketDisconnect, 0x00};
}

enum class PointValueJsonFormat {
    CompactArray,
    Object
};

PointValueJsonFormat pointValueJsonFormat(const std::string& value) {
    std::string normalized = value;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return normalized == "object" ? PointValueJsonFormat::Object : PointValueJsonFormat::CompactArray;
}

void appendCompactPointValueJson(std::ostringstream& out, const StoredPointValue& item) {
    out << "[" << item.index
        << ",\"" << escapeJson(item.pointCode) << "\""
        << ",";
    appendJsonNumber(out, item.value);
    out << "," << item.quality
        << "," << item.ts
        << "," << item.expireAt
        << "," << (item.stale ? "true" : "false")
        << "]";
}

void appendObjectPointValueJson(std::ostringstream& out, const StoredPointValue& item) {
    out << "{\"index\":" << item.index
        << ",\"pointCode\":\"" << escapeJson(item.pointCode) << "\""
        << ",\"value\":";
    appendJsonNumber(out, item.value);
    out << ",\"quality\":" << item.quality
        << ",\"ts\":" << item.ts
        << ",\"expireAt\":" << item.expireAt
        << ",\"stale\":" << (item.stale ? "true" : "false")
        << "}";
}

void appendPointValueJson(std::ostringstream& out, const StoredPointValue& item, PointValueJsonFormat format) {
    if (format == PointValueJsonFormat::Object) {
        appendObjectPointValueJson(out, item);
    } else {
        appendCompactPointValueJson(out, item);
    }
}

std::int64_t currentTimeMs();

std::string firstMachineCode(const std::vector<StoredPointValue>& values, const std::string& fallback = std::string()) {
    for (const auto& item : values) {
        if (!item.machineCode.empty()) {
            return item.machineCode;
        }
    }
    return fallback;
}

std::vector<std::string> meterCodesFromValues(const std::vector<StoredPointValue>& values) {
    std::vector<std::string> devices;
    for (const auto& item : values) {
        if (item.meterCode.empty()) {
            continue;
        }
        if (std::find(devices.begin(), devices.end(), item.meterCode) == devices.end()) {
            devices.push_back(item.meterCode);
        }
    }
    return devices;
}

std::string encodeValuesJson(
    const std::vector<StoredPointValue>& values,
    PointValueJsonFormat format,
    const std::string& fallbackMachineCode = std::string()
) {
    std::ostringstream out;
    out << "{\"type\":\"telemetry\",\"machineCode\":\"" << escapeJson(firstMachineCode(values, fallbackMachineCode)) << "\",\"meters\":[";
    const auto devices = meterCodesFromValues(values);
    for (std::size_t d = 0; d < devices.size(); ++d) {
        if (d > 0) {
            out << ",";
        }
        out << "{\"meterCode\":\"" << escapeJson(devices[d]) << "\",\"values\":[";
        bool firstValue = true;
        for (const auto& item : values) {
            if (item.meterCode != devices[d]) {
                continue;
            }
            if (!firstValue) {
                out << ",";
            }
            appendPointValueJson(out, item, format);
            firstValue = false;
        }
        out << "]}";
    }
    out << "]}";
    return out.str();
}

std::string encodeFullJson(
    const std::vector<StoredPointValue>& values,
    PointValueJsonFormat format,
    const std::string& fallbackMachineCode = std::string()
) {
    std::ostringstream out;
    out << "{\"type\":\"snapshot\",\"machineCode\":\"" << escapeJson(firstMachineCode(values, fallbackMachineCode)) << "\",\"meters\":[";
    const auto devices = meterCodesFromValues(values);
    for (std::size_t d = 0; d < devices.size(); ++d) {
        if (d > 0) {
            out << ",";
        }
        out << "{\"meterCode\":\"" << escapeJson(devices[d]) << "\",\"values\":[";
        bool firstValue = true;
        for (const auto& item : values) {
            if (item.meterCode != devices[d]) {
                continue;
            }
            if (!firstValue) {
                out << ",";
            }
            appendPointValueJson(out, item, format);
            firstValue = false;
        }
        out << "]}";
    }
    out << "]}";
    return out.str();
}

std::string randomChunkId() {
    static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
    const auto processId = static_cast<unsigned long>(_getpid());
#else
    const auto processId = static_cast<unsigned long>(getpid());
#endif
    std::ostringstream out;
    out << currentTimeMs() << "-" << processId << "-"
        << counter.fetch_add(1, std::memory_order_relaxed) + 1;
    return out.str();
}

std::string buildRealtimeChunkJson(
    const std::string& type,
    const std::string& machineCode,
    const std::string& sessionId,
    const std::string& chunkId,
    std::size_t chunkIndex,
    std::size_t chunkCount,
    const std::vector<std::pair<std::string, std::vector<std::string>>>& meters
) {
    std::ostringstream out;
    out << "{\"type\":\"" << escapeJson(type) << "\""
        << ",\"machineCode\":\"" << escapeJson(machineCode) << "\"";
    if (!sessionId.empty()) {
        out << ",\"sessionId\":\"" << escapeJson(sessionId) << "\"";
    }
    out << ",\"chunked\":true"
        << ",\"chunkId\":\"" << escapeJson(chunkId) << "\""
        << ",\"chunkIndex\":" << chunkIndex
        << ",\"chunkCount\":" << chunkCount
        << ",\"meters\":[";
    for (std::size_t i = 0; i < meters.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "{\"meterCode\":\"" << escapeJson(meters[i].first) << "\",\"values\":[";
        for (std::size_t j = 0; j < meters[i].second.size(); ++j) {
            if (j > 0) {
                out << ",";
            }
            out << meters[i].second[j];
        }
        out << "]}";
    }
    out << "]}";
    return out.str();
}

std::size_t realtimeChunkBaseBytes(
    const std::string& type,
    const std::string& machineCode,
    const std::string& sessionId,
    const std::string& chunkId
) {
    return buildRealtimeChunkJson(type, machineCode, sessionId, chunkId, 1, 1, {}).size();
}

std::size_t meterWrapperBytes(const std::string& meterCode) {
    static const std::string emptyMeter = "{\"meterCode\":\"\",\"values\":[]}";
    return emptyMeter.size() + escapeJson(meterCode).size();
}

std::vector<std::string> encodeRealtimeChunks(
    const std::string& type,
    const std::vector<StoredPointValue>& values,
    std::size_t maxPayloadBytes,
    PointValueJsonFormat format,
    const std::string& fallbackMachineCode = std::string(),
    const std::string& sessionId = std::string()
) {
    const auto limit = std::max<std::size_t>(4096, maxPayloadBytes);
    const auto machineCode = firstMachineCode(values, fallbackMachineCode);
    const auto chunkId = randomChunkId();
    std::vector<std::vector<std::pair<std::string, std::vector<std::string>>>> chunks;
    std::vector<std::pair<std::string, std::vector<std::string>>> currentMeters;
    std::vector<std::pair<std::string, std::vector<const StoredPointValue*>>> groupedValues;
    std::unordered_map<std::string, std::size_t> groupedIndexByMeter;
    const auto baseBytes = realtimeChunkBaseBytes(type, machineCode, sessionId, chunkId);
    std::size_t currentBytes = baseBytes;

    const auto flushCurrent = [&]() {
        if (!currentMeters.empty()) {
            chunks.push_back(std::move(currentMeters));
            currentMeters.clear();
            currentBytes = baseBytes;
        }
    };

    const auto appendMeter = [&](const std::string& meterCode) {
        const auto separatorBytes = currentMeters.empty() ? 0U : 1U;
        currentMeters.push_back(std::make_pair(meterCode, std::vector<std::string>()));
        currentBytes += separatorBytes + meterWrapperBytes(meterCode);
    };

    // Most snapshots have many points per meter; grow normally if there are more meters.
    groupedValues.reserve(std::min<std::size_t>(values.size(), 1024));
    groupedIndexByMeter.reserve(std::min<std::size_t>(values.size(), 1024));
    for (const auto& item : values) {
        if (item.meterCode.empty()) {
            continue;
        }
        const auto inserted = groupedIndexByMeter.emplace(item.meterCode, groupedValues.size());
        if (inserted.second) {
            groupedValues.push_back(std::make_pair(item.meterCode, std::vector<const StoredPointValue*>()));
        }
        groupedValues[inserted.first->second].second.push_back(&item);
    }

    std::ostringstream itemJson;
    for (const auto& group : groupedValues) {
        const auto& meterCode = group.first;
        for (const auto* itemPtr : group.second) {
            if (itemPtr == nullptr) {
                continue;
            }
            if (currentMeters.empty() || currentMeters.back().first != meterCode) {
                appendMeter(meterCode);
            }
            itemJson.str(std::string());
            itemJson.clear();
            appendPointValueJson(itemJson, *itemPtr, format);
            auto itemPayload = itemJson.str();
            auto& meter = currentMeters.back();
            const auto separatorBytes = meter.second.empty() ? 0U : 1U;
            const auto addedBytes = separatorBytes + itemPayload.size();
            if (meter.second.empty() && currentMeters.size() > 1 && currentBytes + addedBytes > limit) {
                currentBytes -= 1U + meterWrapperBytes(meterCode);
                currentMeters.pop_back();
                flushCurrent();
                appendMeter(meterCode);
            }
            auto& targetMeter = currentMeters.back();
            const auto targetSeparatorBytes = targetMeter.second.empty() ? 0U : 1U;
            const auto targetAddedBytes = targetSeparatorBytes + itemPayload.size();
            if (currentBytes + targetAddedBytes <= limit || targetMeter.second.empty()) {
                targetMeter.second.push_back(std::move(itemPayload));
                currentBytes += targetAddedBytes;
                continue;
            }
            flushCurrent();
            appendMeter(meterCode);
            currentBytes += itemPayload.size();
            currentMeters.back().second.push_back(std::move(itemPayload));
        }
    }
    flushCurrent();

    if (chunks.empty()) {
        chunks.push_back({});
    }

    std::vector<std::string> payloads;
    payloads.reserve(chunks.size());
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        payloads.push_back(buildRealtimeChunkJson(type, machineCode, sessionId, chunkId, i + 1, chunks.size(), chunks[i]));
    }
    return payloads;
}

std::string encodeAlarmJson(std::uint32_t index, const StoredPointValue& value, const std::string& alarmType, bool active) {
    std::ostringstream out;
    out << "{\"type\":\"alarm\""
        << ",\"machineCode\":\"" << escapeJson(value.machineCode) << "\""
        << ",\"meterCode\":\"" << escapeJson(value.meterCode) << "\""
        << ",\"index\":" << index
        << ",\"pointCode\":\"" << escapeJson(value.pointCode) << "\""
        << ",\"alarmType\":\"" << escapeJson(alarmType) << "\""
        << ",\"active\":" << (active ? "true" : "false")
        << ",\"value\":";
    appendJsonNumber(out, value.value);
    out << ",\"quality\":" << value.quality
        << ",\"ts\":" << value.ts
        << ",\"stale\":" << (value.stale ? "true" : "false")
        << "}";
    return out.str();
}

std::string encodeChangeEventJson(const StoredPointValue& value) {
    std::ostringstream out;
    out << "{\"type\":\"change\""
        << ",\"machineCode\":\"" << escapeJson(value.machineCode) << "\""
        << ",\"meterCode\":\"" << escapeJson(value.meterCode) << "\""
        << ",\"index\":" << value.index
        << ",\"pointCode\":\"" << escapeJson(value.pointCode) << "\""
        << ",\"value\":";
    appendJsonNumber(out, value.value);
    out << ",\"quality\":" << value.quality
        << ",\"ts\":" << value.ts
        << ",\"expireAt\":" << value.expireAt
        << ",\"stale\":" << (value.stale ? "true" : "false")
        << "}";
    return out.str();
}

std::string encodeCommandReplyJson(const MqttCommandReply& reply) {
    std::ostringstream out;
    out << "{\"cmdId\":\"" << escapeJson(reply.cmdId) << "\""
        << ",\"machineCode\":\"" << escapeJson(reply.machineCode) << "\""
        << ",\"meterCode\":\"" << escapeJson(reply.meterCode) << "\""
        << ",\"pointCode\":\"" << escapeJson(reply.pointCode) << "\""
        << ",\"index\":" << reply.index
        << ",\"value\":";
    appendJsonNumber(out, reply.value);
    out << ",\"success\":" << (reply.success ? "true" : "false")
        << ",\"outcome\":\"" << escapeJson(reply.outcome) << "\""
        << ",\"final\":" << (reply.isFinal ? "true" : "false")
        << ",\"message\":\"" << escapeJson(reply.message) << "\""
        << ",\"stage\":\"" << escapeJson(reply.stage) << "\""
        << ",\"requestedAt\":" << reply.requestedAt
        << ",\"acceptedAt\":" << reply.acceptedAt
        << ",\"writeStartedAt\":" << reply.writeStartedAt
        << ",\"writeCompletedAt\":" << reply.writeCompletedAt
        << ",\"queueDelayMs\":" << reply.queueDelayMs
        << ",\"deviceWriteMs\":" << reply.deviceWriteMs
        << ",\"edgeElapsedMs\":" << reply.edgeElapsedMs
        << ",\"totalElapsedMs\":" << reply.totalElapsedMs
        << ",\"verifyAttempted\":" << (reply.verifyAttempted ? "true" : "false")
        << ",\"verifyPassed\":" << (reply.verifyPassed ? "true" : "false")
        << ",\"highPriority\":" << (reply.highPriority ? "true" : "false")
        << ",\"ts\":" << reply.ts
        << "}";
    return out.str();
}

std::string encodeOtaReplyJson(const OtaReply& reply) {
    std::ostringstream out;
    out << "{\"jobId\":\"" << escapeJson(reply.jobId) << "\""
        << ",\"machineCode\":\"" << escapeJson(reply.machineCode) << "\""
        << ",\"accepted\":" << (reply.accepted ? "true" : "false")
        << ",\"message\":\"" << escapeJson(reply.message) << "\""
        << ",\"ts\":" << reply.ts
        << "}";
    return out.str();
}

std::string encodeOtaStatusJson(const OtaStatus& status) {
    std::ostringstream out;
    out << "{\"jobId\":\"" << escapeJson(status.jobId) << "\""
        << ",\"machineCode\":\"" << escapeJson(status.machineCode) << "\""
        << ",\"stage\":\"" << escapeJson(status.stage) << "\""
        << ",\"progress\":" << status.progress
        << ",\"downloadedBytes\":" << status.downloadedBytes
        << ",\"totalBytes\":" << status.totalBytes
        << ",\"message\":\"" << escapeJson(status.message) << "\""
        << ",\"ts\":" << status.ts;
    if (!status.occurrenceId.empty()) {
        out << ",\"occurrenceId\":\"" << escapeJson(status.occurrenceId) << "\"";
    }
    if (!status.productionTransaction.empty()) {
        out << ",\"appliedVersion\":\"" << escapeJson(status.appliedVersion) << "\""
            << ",\"appliedSha256\":\"" << escapeJson(status.appliedSha256) << "\""
            << ",\"productionTransaction\":\"" << escapeJson(status.productionTransaction) << "\""
            << ",\"productionCandidateSha256\":\""
            << escapeJson(status.productionCandidateSha256) << "\""
            << ",\"productionHealth\":\"" << escapeJson(status.productionHealth) << "\"";
    }
    out << "}";
    return out.str();
}

void closeSocket(SocketHandle sock) {
    if (sock == kInvalidSocket) {
        return;
    }
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

struct SSL;
struct SSL_CTX;
struct SSL_METHOD;
struct X509;
struct X509_VERIFY_PARAM;

// OpenSSL 1.1 / 3.x loaded at run time. Macros of the C API (SNI, minimum
// protocol) are reached through SSL_ctrl / SSL_CTX_ctrl, which both export.
struct TlsApi {
    void* sslLib = nullptr;
    void* cryptoLib = nullptr;

    using OPENSSL_init_ssl_fn = int (*)(std::uint64_t, const void*);
    using TLS_client_method_fn = const SSL_METHOD* (*)();
    using SSL_CTX_new_fn = SSL_CTX* (*)(const SSL_METHOD*);
    using SSL_CTX_free_fn = void (*)(SSL_CTX*);
    using SSL_CTX_ctrl_fn = long (*)(SSL_CTX*, int, long, void*);
    using SSL_CTX_set_verify_fn = void (*)(SSL_CTX*, int, void*);
    using SSL_CTX_load_verify_locations_fn = int (*)(SSL_CTX*, const char*, const char*);
    using SSL_CTX_set_default_verify_paths_fn = int (*)(SSL_CTX*);
    using SSL_CTX_use_certificate_chain_file_fn = int (*)(SSL_CTX*, const char*);
    using SSL_CTX_use_certificate_file_fn = int (*)(SSL_CTX*, const char*, int);
    using SSL_CTX_use_PrivateKey_file_fn = int (*)(SSL_CTX*, const char*, int);
    using SSL_CTX_check_private_key_fn = int (*)(const SSL_CTX*);
    using SSL_new_fn = SSL* (*)(SSL_CTX*);
    using SSL_free_fn = void (*)(SSL*);
    using SSL_set_fd_fn = int (*)(SSL*, int);
    using SSL_ctrl_fn = long (*)(SSL*, int, long, void*);
    using SSL_get0_param_fn = X509_VERIFY_PARAM* (*)(SSL*);
    using X509_VERIFY_PARAM_set1_host_fn = int (*)(X509_VERIFY_PARAM*, const char*, std::size_t);
    using X509_VERIFY_PARAM_set1_ip_asc_fn = int (*)(X509_VERIFY_PARAM*, const char*);
    using SSL_connect_fn = int (*)(SSL*);
    using SSL_get_error_fn = int (*)(const SSL*, int);
    using SSL_write_fn = int (*)(SSL*, const void*, int);
    using SSL_read_fn = int (*)(SSL*, void*, int);
    using SSL_shutdown_fn = int (*)(SSL*);
    using SSL_get_verify_result_fn = long (*)(const SSL*);
    using SSL_pending_fn = int (*)(const SSL*);
    using SSL_get_peer_certificate_fn = X509* (*)(const SSL*);
    using X509_free_fn = void (*)(X509*);
    using X509_verify_cert_error_string_fn = const char* (*)(long);
    using ERR_get_error_fn = unsigned long (*)();
    using ERR_error_string_n_fn = void (*)(unsigned long, char*, std::size_t);
    using ERR_clear_error_fn = void (*)();
    using X509_get_default_path_fn = const char* (*)();

    OPENSSL_init_ssl_fn initSsl = nullptr;
    TLS_client_method_fn clientMethod = nullptr;
    SSL_CTX_new_fn ctxNew = nullptr;
    SSL_CTX_free_fn ctxFree = nullptr;
    SSL_CTX_ctrl_fn ctxCtrl = nullptr;
    SSL_CTX_set_verify_fn ctxSetVerify = nullptr;
    SSL_CTX_load_verify_locations_fn ctxLoadVerifyLocations = nullptr;
    SSL_CTX_set_default_verify_paths_fn ctxSetDefaultVerifyPaths = nullptr;
    SSL_CTX_use_certificate_chain_file_fn ctxUseCertificateChainFile = nullptr;
    SSL_CTX_use_certificate_file_fn ctxUseCertificateFile = nullptr;
    SSL_CTX_use_PrivateKey_file_fn ctxUsePrivateKeyFile = nullptr;
    SSL_CTX_check_private_key_fn ctxCheckPrivateKey = nullptr;
    SSL_new_fn sslNew = nullptr;
    SSL_free_fn sslFree = nullptr;
    SSL_set_fd_fn sslSetFd = nullptr;
    SSL_ctrl_fn sslCtrl = nullptr;
    SSL_get0_param_fn sslGet0Param = nullptr;
    X509_VERIFY_PARAM_set1_host_fn verifyParamSetHost = nullptr;
    X509_VERIFY_PARAM_set1_ip_asc_fn verifyParamSetIp = nullptr;
    SSL_connect_fn sslConnect = nullptr;
    SSL_get_error_fn sslGetError = nullptr;
    SSL_write_fn sslWrite = nullptr;
    SSL_read_fn sslRead = nullptr;
    SSL_shutdown_fn sslShutdown = nullptr;
    SSL_get_verify_result_fn sslGetVerifyResult = nullptr;
    SSL_pending_fn sslPending = nullptr;
    SSL_get_peer_certificate_fn sslPeerCertificate = nullptr;
    X509_free_fn x509Free = nullptr;
    X509_verify_cert_error_string_fn verifyErrorString = nullptr;
    ERR_get_error_fn errGetError = nullptr;
    ERR_error_string_n_fn errErrorString = nullptr;
    ERR_clear_error_fn errClear = nullptr;
    X509_get_default_path_fn defaultCertFile = nullptr;
    X509_get_default_path_fn defaultCertFileEnv = nullptr;
    X509_get_default_path_fn defaultCertDir = nullptr;
    X509_get_default_path_fn defaultCertDirEnv = nullptr;
};

void* loadDynamicLibrary(const char* name) {
#ifdef _WIN32
    return LoadLibraryA(name);
#else
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}

void* loadDynamicSymbol(void* handle, const char* name) {
    if (handle == nullptr) {
        return nullptr;
    }
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle), name));
#else
    return dlsym(handle, name);
#endif
}

template <typename Fn>
void loadTlsSymbol(const TlsApi& api, Fn& target, const char* name) {
    void* symbol = loadDynamicSymbol(api.sslLib, name);
    if (symbol == nullptr) {
        symbol = loadDynamicSymbol(api.cryptoLib, name);
    }
    target = reinterpret_cast<Fn>(symbol);
}

TlsApi& tlsApi() {
    static std::mutex mutex;
    static TlsApi api;
    static bool loaded = false;
    std::lock_guard<std::mutex> lock(mutex);
    if (loaded) {
        return api;
    }

    // libssl and libcrypto must come from the same OpenSSL release.
    static const char* const kLibraryPairs[][2] = {
        {"libssl.so.1.1", "libcrypto.so.1.1"},
        {"libssl.so.3", "libcrypto.so.3"},
        {"libssl.so", "libcrypto.so"},
        {"libssl-1_1-x64.dll", "libcrypto-1_1-x64.dll"},
        {"libssl-3-x64.dll", "libcrypto-3-x64.dll"}
    };
    for (const auto& pair : kLibraryPairs) {
        api.sslLib = loadDynamicLibrary(pair[0]);
        if (api.sslLib != nullptr) {
            api.cryptoLib = loadDynamicLibrary(pair[1]);
            break;
        }
    }
    if (api.sslLib == nullptr) {
        throw std::runtime_error(
            "mqtt tls requested but libssl is not available (install OpenSSL 1.1 or 3.x); "
            "no plaintext fallback is attempted");
    }

    loadTlsSymbol(api, api.initSsl, "OPENSSL_init_ssl");
    loadTlsSymbol(api, api.clientMethod, "TLS_client_method");
    loadTlsSymbol(api, api.ctxNew, "SSL_CTX_new");
    loadTlsSymbol(api, api.ctxFree, "SSL_CTX_free");
    loadTlsSymbol(api, api.ctxCtrl, "SSL_CTX_ctrl");
    loadTlsSymbol(api, api.ctxSetVerify, "SSL_CTX_set_verify");
    loadTlsSymbol(api, api.ctxLoadVerifyLocations, "SSL_CTX_load_verify_locations");
    loadTlsSymbol(api, api.ctxSetDefaultVerifyPaths, "SSL_CTX_set_default_verify_paths");
    loadTlsSymbol(api, api.ctxUseCertificateChainFile, "SSL_CTX_use_certificate_chain_file");
    loadTlsSymbol(api, api.ctxUseCertificateFile, "SSL_CTX_use_certificate_file");
    loadTlsSymbol(api, api.ctxUsePrivateKeyFile, "SSL_CTX_use_PrivateKey_file");
    loadTlsSymbol(api, api.ctxCheckPrivateKey, "SSL_CTX_check_private_key");
    loadTlsSymbol(api, api.sslNew, "SSL_new");
    loadTlsSymbol(api, api.sslFree, "SSL_free");
    loadTlsSymbol(api, api.sslSetFd, "SSL_set_fd");
    loadTlsSymbol(api, api.sslCtrl, "SSL_ctrl");
    loadTlsSymbol(api, api.sslGet0Param, "SSL_get0_param");
    loadTlsSymbol(api, api.verifyParamSetHost, "X509_VERIFY_PARAM_set1_host");
    loadTlsSymbol(api, api.verifyParamSetIp, "X509_VERIFY_PARAM_set1_ip_asc");
    loadTlsSymbol(api, api.sslConnect, "SSL_connect");
    loadTlsSymbol(api, api.sslGetError, "SSL_get_error");
    loadTlsSymbol(api, api.sslWrite, "SSL_write");
    loadTlsSymbol(api, api.sslRead, "SSL_read");
    loadTlsSymbol(api, api.sslShutdown, "SSL_shutdown");
    loadTlsSymbol(api, api.sslGetVerifyResult, "SSL_get_verify_result");
    loadTlsSymbol(api, api.sslPending, "SSL_pending");
    loadTlsSymbol(api, api.sslPeerCertificate, "SSL_get1_peer_certificate");  // 3.x
    if (api.sslPeerCertificate == nullptr) {
        loadTlsSymbol(api, api.sslPeerCertificate, "SSL_get_peer_certificate");  // 1.1
    }
    loadTlsSymbol(api, api.x509Free, "X509_free");
    loadTlsSymbol(api, api.verifyErrorString, "X509_verify_cert_error_string");
    loadTlsSymbol(api, api.errGetError, "ERR_get_error");
    loadTlsSymbol(api, api.errErrorString, "ERR_error_string_n");
    loadTlsSymbol(api, api.errClear, "ERR_clear_error");
    loadTlsSymbol(api, api.defaultCertFile, "X509_get_default_cert_file");
    loadTlsSymbol(api, api.defaultCertFileEnv, "X509_get_default_cert_file_env");
    loadTlsSymbol(api, api.defaultCertDir, "X509_get_default_cert_dir");
    loadTlsSymbol(api, api.defaultCertDirEnv, "X509_get_default_cert_dir_env");

    // Every symbol needed for chain + host verification is mandatory.
    if (!api.clientMethod || !api.ctxNew || !api.ctxFree || !api.ctxCtrl || !api.ctxSetVerify ||
        !api.ctxLoadVerifyLocations || !api.ctxSetDefaultVerifyPaths ||
        !api.sslNew || !api.sslFree || !api.sslSetFd || !api.sslCtrl || !api.sslGet0Param ||
        !api.verifyParamSetHost || !api.verifyParamSetIp || !api.sslConnect ||
        !api.sslGetError || !api.sslWrite || !api.sslRead || !api.sslShutdown ||
        !api.sslGetVerifyResult || !api.sslPending || !api.sslPeerCertificate || !api.x509Free ||
        !api.verifyErrorString || !api.errGetError || !api.errErrorString || !api.errClear) {
        throw std::runtime_error(
            "mqtt tls requested but required OpenSSL symbols are missing (OpenSSL 1.1 or 3.x required); "
            "no plaintext fallback is attempted");
    }
    if (api.initSsl) {
        api.initSsl(0, nullptr);
    }
    loaded = true;
    return api;
}

struct MqttConnection {
    SocketHandle sock = kInvalidSocket;
    SSL_CTX* sslCtx = nullptr;
    SSL* ssl = nullptr;
    bool tls = false;
};

void closeConnection(MqttConnection& connection) {
    if (connection.ssl != nullptr) {
        auto& api = tlsApi();
        api.sslShutdown(connection.ssl);
        api.sslFree(connection.ssl);
        connection.ssl = nullptr;
    }
    if (connection.sslCtx != nullptr) {
        auto& api = tlsApi();
        api.ctxFree(connection.sslCtx);
        connection.sslCtx = nullptr;
    }
    closeSocket(connection.sock);
    connection.sock = kInvalidSocket;
    connection.tls = false;
}

class SocketGuard {
public:
    explicit SocketGuard(SocketHandle sock) : sock_(sock) {
    }
    ~SocketGuard() {
        closeSocket(sock_);
    }
private:
    SocketHandle sock_;
};

class ConnectionGuard {
public:
    explicit ConnectionGuard(MqttConnection& connection) : connection_(connection) {
    }
    ~ConnectionGuard() {
        closeConnection(connection_);
    }
private:
    MqttConnection& connection_;
};

void ensureSocketRuntime() {
#ifdef _WIN32
    static bool initialized = false;
    if (!initialized) {
        WSADATA wsaData{};
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }
        initialized = true;
    }
#endif
}

int mqttSocketError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool mqttConnectInProgress(int error) {
#ifdef _WIN32
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEINVAL;
#else
    return error == EINPROGRESS || error == EWOULDBLOCK || error == EAGAIN;
#endif
}

bool setMqttSocketBlocking(SocketHandle socketHandle, bool blocking) {
#ifdef _WIN32
    u_long mode = blocking ? 0UL : 1UL;
    return ioctlsocket(socketHandle, FIONBIO, &mode) == 0;
#else
    const auto flags = fcntl(socketHandle, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return fcntl(
        socketHandle,
        F_SETFL,
        blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK)
    ) == 0;
#endif
}

bool waitForMqttConnect(SocketHandle socketHandle, std::chrono::steady_clock::time_point deadline) {
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        const auto remainingUs = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        timeval timeout{};
        timeout.tv_sec = static_cast<long>(remainingUs / 1000000);
        timeout.tv_usec = static_cast<long>(remainingUs % 1000000);
        fd_set writeSet;
        FD_ZERO(&writeSet);
        FD_SET(socketHandle, &writeSet);
        fd_set errorSet;
        FD_ZERO(&errorSet);
        FD_SET(socketHandle, &errorSet);
#ifdef _WIN32
        const auto rc = select(0, nullptr, &writeSet, &errorSet, &timeout);
#else
        const auto rc = select(socketHandle + 1, nullptr, &writeSet, &errorSet, &timeout);
#endif
        if (rc > 0) {
            return true;
        }
        if (rc == 0) {
            return false;
        }
#ifdef _WIN32
        if (mqttSocketError() != WSAEINTR) {
#else
        if (mqttSocketError() != EINTR) {
#endif
            return false;
        }
    }
}

bool configureMqttSocketTimeouts(SocketHandle socketHandle, int timeoutMs) {
#ifdef _WIN32
    const DWORD timeout = static_cast<DWORD>(std::max(1, timeoutMs));
    return setsockopt(socketHandle, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0 &&
        setsockopt(socketHandle, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0;
#else
    timeval timeout{};
    timeout.tv_sec = std::max(1, timeoutMs) / 1000;
    timeout.tv_usec = (std::max(1, timeoutMs) % 1000) * 1000;
    return setsockopt(socketHandle, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        setsockopt(socketHandle, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
#endif
}

bool configureMqttSocketNoSigpipe(SocketHandle socketHandle) {
#if !defined(_WIN32) && defined(SO_NOSIGPIPE)
    const int enabled = 1;
    return setsockopt(socketHandle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == 0;
#else
    (void)socketHandle;
    return true;
#endif
}

int mqttSendFlags() {
#if !defined(_WIN32) && defined(MSG_NOSIGNAL)
    return MSG_NOSIGNAL;
#else
    return 0;
#endif
}

#ifndef _WIN32
class ScopedSigpipeBlock {
public:
    ScopedSigpipeBlock() {
        sigemptyset(&signalSet_);
        sigaddset(&signalSet_, SIGPIPE);
        if (pthread_sigmask(SIG_BLOCK, &signalSet_, &previousMask_) != 0) {
            throw std::runtime_error("mqtt failed to block SIGPIPE for TLS write");
        }
        sigset_t pending{};
        if (sigpending(&pending) != 0) {
            pthread_sigmask(SIG_SETMASK, &previousMask_, nullptr);
            throw std::runtime_error("mqtt failed to inspect pending SIGPIPE state");
        }
        wasPending_ = sigismember(&pending, SIGPIPE) == 1;
        active_ = true;
    }

    ~ScopedSigpipeBlock() {
        if (!active_) return;
        if (!wasPending_) {
            timespec noWait{};
            while (sigtimedwait(&signalSet_, nullptr, &noWait) < 0 && errno == EINTR) {
            }
        }
        pthread_sigmask(SIG_SETMASK, &previousMask_, nullptr);
    }

    ScopedSigpipeBlock(const ScopedSigpipeBlock&) = delete;
    ScopedSigpipeBlock& operator=(const ScopedSigpipeBlock&) = delete;

private:
    sigset_t signalSet_{};
    sigset_t previousMask_{};
    bool wasPending_ = false;
    bool active_ = false;
};
#endif

using MqttDeadline = std::chrono::steady_clock::time_point;

int remainingMqttTimeoutMs(const MqttDeadline& deadline) {
    const auto remainingUs = std::chrono::duration_cast<std::chrono::microseconds>(
        deadline - std::chrono::steady_clock::now()
    ).count();
    if (remainingUs <= 0) {
        throw std::runtime_error("mqtt operation deadline exceeded");
    }
    const auto roundedMs = (remainingUs + 999) / 1000;
    return static_cast<int>(std::min<std::int64_t>(
        roundedMs,
        std::numeric_limits<int>::max()
    ));
}

void applyMqttSocketDeadline(SocketHandle socketHandle, const MqttDeadline& deadline) {
    if (!configureMqttSocketTimeouts(socketHandle, remainingMqttTimeoutMs(deadline))) {
        throw std::runtime_error("mqtt socket deadline configuration failed");
    }
}

[[noreturn]] void throwMqttIoFailure(const char* message, const MqttDeadline& deadline) {
    if (std::chrono::steady_clock::now() >= deadline) {
        throw std::runtime_error("mqtt operation deadline exceeded");
    }
    throw std::runtime_error(message);
}

SocketHandle connectTcp(const std::string& host, int portNumber, int timeoutMs) {
    ensureSocketRuntime();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* result = nullptr;
    const auto port = std::to_string(portNumber);
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0) {
        throw std::runtime_error("getaddrinfo failed");
    }

    SocketHandle sock = kInvalidSocket;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max(1, timeoutMs));
    for (auto* addr = result; addr != nullptr; addr = addr->ai_next) {
        sock = static_cast<SocketHandle>(socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol));
        if (sock == kInvalidSocket) {
            continue;
        }
        if (!configureMqttSocketNoSigpipe(sock) || !setMqttSocketBlocking(sock, false)) {
            closeSocket(sock);
            sock = kInvalidSocket;
            continue;
        }
        const auto connectRc = connect(sock, addr->ai_addr, static_cast<int>(addr->ai_addrlen));
        if (connectRc != 0) {
            const auto error = mqttSocketError();
            if (!mqttConnectInProgress(error) || !waitForMqttConnect(sock, deadline)) {
                closeSocket(sock);
                sock = kInvalidSocket;
                continue;
            }
            int socketError = 0;
#ifdef _WIN32
            int optionLength = sizeof(socketError);
            const auto optionRc = getsockopt(
                sock,
                SOL_SOCKET,
                SO_ERROR,
                reinterpret_cast<char*>(&socketError),
                &optionLength
            );
#else
            socklen_t optionLength = sizeof(socketError);
            const auto optionRc = getsockopt(sock, SOL_SOCKET, SO_ERROR, &socketError, &optionLength);
#endif
            if (optionRc != 0 || socketError != 0) {
                closeSocket(sock);
                sock = kInvalidSocket;
                continue;
            }
        }
        if (!setMqttSocketBlocking(sock, true) || !configureMqttSocketTimeouts(sock, timeoutMs)) {
            closeSocket(sock);
            sock = kInvalidSocket;
            continue;
        }
        break;
    }
    freeaddrinfo(result);

    if (sock == kInvalidSocket) {
        throw std::runtime_error("mqtt tcp connect failed");
    }
    return sock;
}

constexpr int kSslVerifyPeer = 1;
constexpr int kSslFiletypePem = 1;
constexpr int kSslCtrlSetTlsextHostname = 55;
constexpr long kTlsextNametypeHostName = 0;
constexpr int kSslCtrlSetMinProtoVersion = 123;
constexpr long kTls12Version = 0x0303;
constexpr long kX509VerifyOk = 0;
constexpr int kSslErrorSyscall = 5;

bool isIpLiteral(const std::string& host) {
    unsigned char buffer[16];
    return inet_pton(AF_INET, host.c_str(), buffer) == 1 ||
        inet_pton(AF_INET6, host.c_str(), buffer) == 1;
}

bool readableRegularFile(const std::string& path) {
#ifndef _WIN32
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0) {
        return false;
    }
#endif
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    return input.good();
}

bool nonEmptyDirectory(const std::string& path) {
#ifdef _WIN32
    (void)path;
    return false;
#else
    DIR* directory = opendir(path.c_str());
    if (directory == nullptr) {
        return false;
    }
    bool found = false;
    while (const dirent* entry = readdir(directory)) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") {
            found = true;
            break;
        }
    }
    closedir(directory);
    return found;
#endif
}

std::string defaultTrustPath(TlsApi::X509_get_default_path_fn envName, TlsApi::X509_get_default_path_fn fallback) {
    if (envName != nullptr) {
        const char* name = envName();
        const char* value = name != nullptr ? std::getenv(name) : nullptr;
        if (value != nullptr) {
            return value;
        }
    }
    const char* path = fallback != nullptr ? fallback() : nullptr;
    return path != nullptr ? path : "";
}

// OpenSSL's default store is the SSL_CERT_FILE / SSL_CERT_DIR environment
// override or the compiled-in OPENSSLDIR paths. An absent store would make
// every handshake fail with an opaque issuer error, so report it up front.
bool systemTrustStoreAvailable(const TlsApi& api, std::string* checked) {
    const auto file = defaultTrustPath(api.defaultCertFileEnv, api.defaultCertFile);
    const auto dirs = defaultTrustPath(api.defaultCertDirEnv, api.defaultCertDir);
    *checked = "file '" + file + "', dir '" + dirs + "'";
    if (!file.empty() && readableRegularFile(file)) {
        return true;
    }
    std::size_t begin = 0;
    while (begin <= dirs.size()) {
        const auto end = dirs.find(':', begin);
        const auto dir = dirs.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        if (!dir.empty() && nonEmptyDirectory(dir)) {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        begin = end + 1;
    }
    return false;
}

// Drains the thread's OpenSSL error queue; returns the earliest (root cause) entry.
std::string takeOpensslError(const TlsApi& api) {
    const unsigned long first = api.errGetError();
    if (first == 0) {
        return std::string();
    }
    char buffer[256] = {};
    api.errErrorString(first, buffer, sizeof(buffer));
    while (api.errGetError() != 0) {
    }
    return buffer;
}

void loadMqttTrustAnchors(const TlsApi& api, SSL_CTX* context, const std::string& caFile) {
    if (!caFile.empty()) {
        if (!readableRegularFile(caFile)) {
            throw std::runtime_error(
                "mqtt tls caFile is missing or unreadable: " + caFile +
                " (deploy the broker CA certificate there; connection not attempted)");
        }
        api.errClear();
        if (api.ctxLoadVerifyLocations(context, caFile.c_str(), nullptr) != 1) {
            const auto detail = takeOpensslError(api);
            throw std::runtime_error(
                "mqtt tls caFile is not a usable PEM CA certificate: " + caFile +
                (detail.empty() ? std::string() : " (" + detail + ")"));
        }
        return;
    }
    std::string checked;
    if (!systemTrustStoreAvailable(api, &checked)) {
        throw std::runtime_error(
            "mqtt tls.caFile is not configured and no system trust store was found (" + checked +
            "); deploy the broker CA certificate and set tls.caFile");
    }
    api.errClear();
    if (api.ctxSetDefaultVerifyPaths(context) != 1) {
        const auto detail = takeOpensslError(api);
        throw std::runtime_error("mqtt tls system trust store could not be loaded" +
            (detail.empty() ? std::string() : " (" + detail + ")"));
    }
}

// Local trust material is validated before any socket is opened, so a missing
// CA or client certificate never reaches the network.
void prepareTlsContext(MqttConnection& connection, const MqttConfig& config) {
    auto& api = tlsApi();
    connection.sslCtx = api.ctxNew(api.clientMethod());
    if (connection.sslCtx == nullptr) {
        throw std::runtime_error("mqtt tls context create failed");
    }
    if (api.ctxCtrl(connection.sslCtx, kSslCtrlSetMinProtoVersion, kTls12Version, nullptr) != 1) {
        throw std::runtime_error("mqtt tls could not enforce TLS 1.2 as minimum protocol version");
    }
    api.ctxSetVerify(connection.sslCtx, kSslVerifyPeer, nullptr);
    loadMqttTrustAnchors(api, connection.sslCtx, config.tls.caFile);

    if (!config.tls.certFile.empty() || !config.tls.keyFile.empty()) {
        if (config.tls.certFile.empty() || config.tls.keyFile.empty()) {
            throw std::runtime_error("mqtt tls certFile and keyFile must be configured together");
        }
        if ((api.ctxUseCertificateChainFile == nullptr && api.ctxUseCertificateFile == nullptr) ||
            api.ctxUsePrivateKeyFile == nullptr ||
            api.ctxCheckPrivateKey == nullptr) {
            throw std::runtime_error("mqtt tls client certificate support is not available");
        }
        if (!readableRegularFile(config.tls.certFile)) {
            throw std::runtime_error("mqtt tls certFile is missing or unreadable: " + config.tls.certFile);
        }
        if (!readableRegularFile(config.tls.keyFile)) {
            throw std::runtime_error("mqtt tls keyFile is missing or unreadable: " + config.tls.keyFile);
        }
        int loaded = 0;
        if (api.ctxUseCertificateChainFile) {
            loaded = api.ctxUseCertificateChainFile(connection.sslCtx, config.tls.certFile.c_str());
        } else {
            static std::once_flag warned;
            std::call_once(warned, [] {
                std::cerr << "mqtt tls SSL_CTX_use_certificate_chain_file unavailable; sending leaf certificate only" << std::endl;
            });
            loaded = api.ctxUseCertificateFile(connection.sslCtx, config.tls.certFile.c_str(), kSslFiletypePem);
        }
        if (loaded != 1) {
            throw std::runtime_error("mqtt tls client certificate load failed: " + config.tls.certFile);
        }
        if (api.ctxUsePrivateKeyFile(connection.sslCtx, config.tls.keyFile.c_str(), kSslFiletypePem) != 1) {
            throw std::runtime_error("mqtt tls client private key load failed: " + config.tls.keyFile);
        }
        if (api.ctxCheckPrivateKey(connection.sslCtx) != 1) {
            throw std::runtime_error("mqtt tls client certificate and key mismatch");
        }
    }
}

void startTlsOnConnection(MqttConnection& connection, const std::string& host, const MqttDeadline& deadline) {
    auto& api = tlsApi();
    connection.ssl = api.sslNew(connection.sslCtx);
    if (connection.ssl == nullptr) {
        throw std::runtime_error("mqtt tls session create failed");
    }
    if (api.sslSetFd(connection.ssl, static_cast<int>(connection.sock)) != 1) {
        throw std::runtime_error("mqtt tls set socket failed");
    }
    auto* param = api.sslGet0Param(connection.ssl);
    if (param == nullptr) {
        throw std::runtime_error("mqtt tls verification parameters unavailable");
    }
    if (isIpLiteral(host)) {
        // IP brokers are matched against the certificate's IP SAN; SNI must not carry an IP.
        if (api.verifyParamSetIp(param, host.c_str()) != 1) {
            throw std::runtime_error("mqtt tls IP address verification setup failed");
        }
    } else {
        if (api.sslCtrl(connection.ssl, kSslCtrlSetTlsextHostname, kTlsextNametypeHostName,
                const_cast<char*>(host.c_str())) != 1) {
            throw std::runtime_error("mqtt tls SNI setup failed");
        }
        if (api.verifyParamSetHost(param, host.c_str(), host.size()) != 1) {
            throw std::runtime_error("mqtt tls hostname verification setup failed");
        }
    }

    api.errClear();
    const auto rc = api.sslConnect(connection.ssl);
    if (rc != 1) {
        const auto sslError = api.sslGetError(connection.ssl, rc);
        const auto verifyResult = api.sslGetVerifyResult(connection.ssl);
        if (verifyResult != kX509VerifyOk) {
            const char* reason = api.verifyErrorString(verifyResult);
            api.errClear();
            throw std::runtime_error(
                "mqtt tls certificate verification failed for " + host + ": " +
                (reason != nullptr ? reason : "unknown error") + " (X509 error " +
                std::to_string(verifyResult) + ")");
        }
        auto detail = takeOpensslError(api);
        if (std::chrono::steady_clock::now() >= deadline) {
            detail = "deadline exceeded";
        } else if (detail.empty()) {
            detail = sslError == kSslErrorSyscall
                ? "connection closed by broker or I/O error"
                : "SSL error " + std::to_string(sslError);
        }
        throw std::runtime_error("mqtt tls handshake failed for " + host + ": " + detail);
    }
    // A completed handshake must carry a verified broker certificate.
    X509* peer = api.sslPeerCertificate(connection.ssl);
    if (peer == nullptr) {
        throw std::runtime_error("mqtt tls broker presented no certificate");
    }
    api.x509Free(peer);
    if (api.sslGetVerifyResult(connection.ssl) != kX509VerifyOk) {
        throw std::runtime_error("mqtt tls certificate verification failed for " + host);
    }
    connection.tls = true;
}

std::int64_t steadyNowMs();

// Problems an operator must fix on site; repeated reconnects log at most every 10 minutes.
void logMqttTransportProblem(const std::string& message) {
    static std::mutex mutex;
    static std::string lastMessage;
    static std::int64_t lastLogMs = 0;
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = steadyNowMs();
    if (message == lastMessage && now - lastLogMs < 600000) {
        return;
    }
    lastMessage = message;
    lastLogMs = now;
    std::cerr << message << std::endl;
}

// TLS is decided once from configuration; a TLS failure propagates and the
// caller's reconnect retries TLS again. There is no plaintext fallback.
MqttConnection connectMqttTransport(const MqttConfig& config, const MqttDeadline& deadline) {
    const auto policy = evaluateMqttTransportPolicy(config);
    if (policy.kind == MqttTransportPolicy::Kind::Refused) {
        const auto message = "mqtt connection refused clientId=" + config.clientId + ": " + policy.message;
        logMqttTransportProblem(message);
        throw std::runtime_error(message);
    }
    if (policy.kind == MqttTransportPolicy::Kind::InsecurePlaintext) {
        std::cerr << policy.message << " clientId=" << config.clientId << std::endl;
    }
    const bool tls = policy.kind == MqttTransportPolicy::Kind::Tls;
    MqttConnection connection;
    try {
        if (tls) {
            prepareTlsContext(connection, config);
        }
        connection.sock = connectTcp(policy.host, policy.port, remainingMqttTimeoutMs(deadline));
        if (tls) {
            applyMqttSocketDeadline(connection.sock, deadline);
            startTlsOnConnection(connection, policy.host, deadline);
        }
    } catch (const std::exception& ex) {
        closeConnection(connection);
        const std::string message = ex.what();
        if (message.compare(0, 8, "mqtt tls") == 0) {
            logMqttTransportProblem(message + " clientId=" + config.clientId + " (no plaintext fallback)");
        }
        throw;
    } catch (...) {
        closeConnection(connection);
        throw;
    }
    return connection;
}

void sendAll(SocketHandle sock, const std::vector<std::uint8_t>& bytes) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
#ifdef _WIN32
        const auto rc = send(sock, reinterpret_cast<const char*>(bytes.data() + sent), static_cast<int>(bytes.size() - sent), 0);
#else
        const auto rc = send(sock, bytes.data() + sent, bytes.size() - sent, mqttSendFlags());
#endif
        if (rc <= 0) {
            throw std::runtime_error("mqtt send failed");
        }
        sent += static_cast<std::size_t>(rc);
    }
}

void sendAll(MqttConnection& connection, const std::vector<std::uint8_t>& bytes) {
    if (!connection.tls) {
        sendAll(connection.sock, bytes);
        return;
    }
    auto& api = tlsApi();
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const auto chunk = std::min<std::size_t>(bytes.size() - sent, 16384);
#ifndef _WIN32
        ScopedSigpipeBlock sigpipeBlock;
#endif
        const auto rc = api.sslWrite(connection.ssl, bytes.data() + sent, static_cast<int>(chunk));
        if (rc <= 0) {
            throw std::runtime_error("mqtt tls send failed");
        }
        sent += static_cast<std::size_t>(rc);
    }
}

void sendAll(
    MqttConnection& connection,
    const std::vector<std::uint8_t>& bytes,
    const MqttDeadline& deadline
) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        applyMqttSocketDeadline(connection.sock, deadline);
        int rc = 0;
        if (connection.tls) {
            const auto chunk = std::min<std::size_t>(bytes.size() - sent, 16384);
#ifndef _WIN32
            ScopedSigpipeBlock sigpipeBlock;
#endif
            rc = tlsApi().sslWrite(connection.ssl, bytes.data() + sent, static_cast<int>(chunk));
        } else {
#ifdef _WIN32
            rc = send(
                connection.sock,
                reinterpret_cast<const char*>(bytes.data() + sent),
                static_cast<int>(bytes.size() - sent),
                0
            );
#else
            rc = static_cast<int>(send(
                connection.sock,
                bytes.data() + sent,
                bytes.size() - sent,
                mqttSendFlags()
            ));
#endif
        }
        if (rc <= 0) {
            throwMqttIoFailure(connection.tls ? "mqtt tls send failed" : "mqtt send failed", deadline);
        }
        sent += static_cast<std::size_t>(rc);
    }
}

std::uint8_t recvByte(SocketHandle sock) {
    std::uint8_t byte = 0;
#ifdef _WIN32
    const auto rc = recv(sock, reinterpret_cast<char*>(&byte), 1, 0);
#else
    const auto rc = recv(sock, &byte, 1, 0);
#endif
    if (rc != 1) {
        throw std::runtime_error("mqtt recv failed");
    }
    return byte;
}

std::uint8_t recvByte(MqttConnection& connection) {
    if (!connection.tls) {
        return recvByte(connection.sock);
    }
    auto& api = tlsApi();
    std::uint8_t byte = 0;
    const auto rc = api.sslRead(connection.ssl, &byte, 1);
    if (rc != 1) {
        throw std::runtime_error("mqtt tls recv failed");
    }
    return byte;
}

std::uint8_t recvByte(MqttConnection& connection, const MqttDeadline& deadline) {
    applyMqttSocketDeadline(connection.sock, deadline);
    std::uint8_t byte = 0;
    int rc = 0;
    if (connection.tls) {
        rc = tlsApi().sslRead(connection.ssl, &byte, 1);
    } else {
#ifdef _WIN32
        rc = recv(connection.sock, reinterpret_cast<char*>(&byte), 1, 0);
#else
        rc = static_cast<int>(recv(connection.sock, &byte, 1, 0));
#endif
    }
    if (rc != 1) {
        throwMqttIoFailure(connection.tls ? "mqtt tls recv failed" : "mqtt recv failed", deadline);
    }
    return byte;
}

std::vector<std::uint8_t> recvExact(SocketHandle sock, std::size_t len) {
    std::vector<std::uint8_t> bytes(len);
    std::size_t got = 0;
    while (got < len) {
#ifdef _WIN32
        const auto rc = recv(sock, reinterpret_cast<char*>(bytes.data() + got), static_cast<int>(len - got), 0);
#else
        const auto rc = recv(sock, bytes.data() + got, len - got, 0);
#endif
        if (rc <= 0) {
            throw std::runtime_error("mqtt recv payload failed");
        }
        got += static_cast<std::size_t>(rc);
    }
    return bytes;
}

std::vector<std::uint8_t> recvExact(MqttConnection& connection, std::size_t len) {
    if (!connection.tls) {
        return recvExact(connection.sock, len);
    }
    auto& api = tlsApi();
    std::vector<std::uint8_t> bytes(len);
    std::size_t got = 0;
    while (got < len) {
        const auto chunk = std::min<std::size_t>(len - got, 16384);
        const auto rc = api.sslRead(connection.ssl, bytes.data() + got, static_cast<int>(chunk));
        if (rc <= 0) {
            throw std::runtime_error("mqtt tls recv payload failed");
        }
        got += static_cast<std::size_t>(rc);
    }
    return bytes;
}

std::vector<std::uint8_t> recvExact(
    MqttConnection& connection,
    std::size_t len,
    const MqttDeadline& deadline
) {
    std::vector<std::uint8_t> bytes(len);
    std::size_t got = 0;
    while (got < len) {
        applyMqttSocketDeadline(connection.sock, deadline);
        int rc = 0;
        if (connection.tls) {
            const auto chunk = std::min<std::size_t>(len - got, 16384);
            rc = tlsApi().sslRead(connection.ssl, bytes.data() + got, static_cast<int>(chunk));
        } else {
#ifdef _WIN32
            rc = recv(
                connection.sock,
                reinterpret_cast<char*>(bytes.data() + got),
                static_cast<int>(len - got),
                0
            );
#else
            rc = static_cast<int>(recv(connection.sock, bytes.data() + got, len - got, 0));
#endif
        }
        if (rc <= 0) {
            throwMqttIoFailure(
                connection.tls ? "mqtt tls recv payload failed" : "mqtt recv payload failed",
                deadline
            );
        }
        got += static_cast<std::size_t>(rc);
    }
    return bytes;
}

std::int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::size_t incomingPacketLimit(const MqttConfig& config) {
    return std::max(kMinIncomingPacketBytes, config.maxPayloadBytes);
}

void rejectOversizedPacket(std::size_t remaining, std::size_t limit) {
    if (remaining > limit) {
        throw std::runtime_error("mqtt incoming packet is too large");
    }
}

std::vector<std::uint8_t> readPacket(SocketHandle sock, std::size_t maxRemainingBytes = kMaxRemainingLengthBytes) {
    std::vector<std::uint8_t> packet;
    packet.push_back(recvByte(sock));
    std::size_t multiplier = 1;
    std::size_t remaining = 0;
    std::uint8_t encoded = 0;
    do {
        encoded = recvByte(sock);
        packet.push_back(encoded);
        remaining += (encoded & 0x7F) * multiplier;
        if (multiplier > 128U * 128U * 128U) {
            throw std::runtime_error("mqtt malformed remaining length");
        }
        multiplier *= 128;
    } while ((encoded & 0x80) != 0);
    rejectOversizedPacket(remaining, maxRemainingBytes);
    const auto body = recvExact(sock, remaining);
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

std::vector<std::uint8_t> readPacket(MqttConnection& connection, std::size_t maxRemainingBytes = kMaxRemainingLengthBytes) {
    std::vector<std::uint8_t> packet;
    packet.push_back(recvByte(connection));
    std::size_t multiplier = 1;
    std::size_t remaining = 0;
    std::uint8_t encoded = 0;
    do {
        encoded = recvByte(connection);
        packet.push_back(encoded);
        remaining += (encoded & 0x7F) * multiplier;
        if (multiplier > 128U * 128U * 128U) {
            throw std::runtime_error("mqtt malformed remaining length");
        }
        multiplier *= 128;
    } while ((encoded & 0x80) != 0);
    rejectOversizedPacket(remaining, maxRemainingBytes);
    const auto body = recvExact(connection, remaining);
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

std::vector<std::uint8_t> readPacket(
    MqttConnection& connection,
    std::size_t maxRemainingBytes,
    const MqttDeadline& deadline
) {
    std::vector<std::uint8_t> packet;
    packet.push_back(recvByte(connection, deadline));
    std::size_t multiplier = 1;
    std::size_t remaining = 0;
    std::uint8_t encoded = 0;
    do {
        encoded = recvByte(connection, deadline);
        packet.push_back(encoded);
        remaining += (encoded & 0x7F) * multiplier;
        if (multiplier > 128U * 128U * 128U) {
            throw std::runtime_error("mqtt malformed remaining length");
        }
        multiplier *= 128;
    } while ((encoded & 0x80) != 0);
    rejectOversizedPacket(remaining, maxRemainingBytes);
    const auto body = recvExact(connection, remaining, deadline);
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

bool waitReadable(SocketHandle sock, int timeoutMs) {
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(sock, &readSet);
    timeval timeout{};
    timeout.tv_sec = timeoutMs / 1000;
    timeout.tv_usec = (timeoutMs % 1000) * 1000;
#ifdef _WIN32
    const auto rc = select(0, &readSet, nullptr, nullptr, &timeout);
#else
    const auto rc = select(sock + 1, &readSet, nullptr, nullptr, &timeout);
#endif
    if (rc < 0) {
        throw std::runtime_error("mqtt select failed");
    }
    return rc > 0;
}

bool waitReadable(const MqttConnection& connection, int timeoutMs) {
    // OpenSSL may already hold decrypted bytes of a later MQTT packet from the
    // same TLS record; select() on the socket cannot see them.
    if (connection.tls && connection.ssl != nullptr && tlsApi().sslPending != nullptr &&
        tlsApi().sslPending(connection.ssl) > 0) {
        return true;
    }
    return waitReadable(connection.sock, timeoutMs);
}

// Subscriber reads: oversized PUBLISH packets are drained and reported instead
// of tearing down the session (a retained oversized message on any subscribed
// topic would otherwise cause a permanent reconnect loop). Only the fixed
// header, topic and packet identifier are kept in the returned packet.
std::vector<std::uint8_t> readSubscriberPacket(
    MqttConnection& connection,
    std::size_t maxRemainingBytes,
    const MqttDeadline& deadline,
    bool* discarded
) {
    *discarded = false;
    std::vector<std::uint8_t> packet;
    packet.push_back(recvByte(connection, deadline));
    std::size_t multiplier = 1;
    std::size_t remaining = 0;
    std::uint8_t encoded = 0;
    int lengthBytes = 0;
    do {
        if (++lengthBytes > 4) {
            throw std::runtime_error("mqtt malformed remaining length");
        }
        encoded = recvByte(connection, deadline);
        packet.push_back(encoded);
        remaining += (encoded & 0x7F) * multiplier;
        multiplier *= 128;
    } while ((encoded & 0x80) != 0);
    if (remaining <= maxRemainingBytes) {
        const auto body = recvExact(connection, remaining, deadline);
        packet.insert(packet.end(), body.begin(), body.end());
        return packet;
    }
    if ((packet[0] & 0xF0) != 0x30) {
        throw std::runtime_error("mqtt incoming packet is too large");
    }
    const int qos = (packet[0] >> 1) & 0x03;
    std::size_t consumed = 0;
    const auto topicHeader = recvExact(connection, std::min<std::size_t>(remaining, 2), deadline);
    consumed += topicHeader.size();
    packet.insert(packet.end(), topicHeader.begin(), topicHeader.end());
    if (topicHeader.size() == 2) {
        const auto topicLength = (static_cast<std::size_t>(topicHeader[0]) << 8) | topicHeader[1];
        const auto wanted = std::min(remaining - consumed, topicLength + (qos > 0 ? 2U : 0U));
        const auto prefix = recvExact(connection, wanted, deadline);
        consumed += prefix.size();
        packet.insert(packet.end(), prefix.begin(), prefix.end());
    }
    while (consumed < remaining) {
        const auto chunk = std::min<std::size_t>(remaining - consumed, 64U * 1024U);
        (void)recvExact(connection, chunk, deadline);
        consumed += chunk;
    }
    *discarded = true;
    return packet;
}

void validateConnAck(const MqttConfig& config, const std::vector<std::uint8_t>& packet) {
    if (packet.empty() || (packet[0] & 0xF0) != kPacketConnAck) {
        throw std::runtime_error("mqtt connack missing");
    }
    // MQTT5 CONNACK properties can push the remaining length past one byte.
    std::size_t headerSize = 0;
    decodeRemainingLength(packet, &headerSize);
    const auto reasonOffset = headerSize + 1;
    if (packet.size() <= reasonOffset || packet[reasonOffset] != 0x00) {
        throw std::runtime_error(config.protocolVersion == "mqtt5"
            ? "mqtt5 connect rejected" : "mqtt3 connect rejected");
    }
}

std::uint16_t validatedPublishAckPacketId(
    const std::vector<std::uint8_t>& packet,
    std::uint8_t expectedType,
    bool mqtt5,
    const char* name
) {
    if (packet.empty() || (packet[0] & 0xF0) != expectedType) {
        throw std::runtime_error(std::string("mqtt ") + name + " missing");
    }

    std::size_t cursor = 1;
    int remainingBytes = 0;
    std::uint32_t multiplier = 1;
    std::uint32_t remaining = 0;
    std::uint8_t encoded = 0;
    do {
        if (cursor >= packet.size() || remainingBytes++ >= 4) {
            throw std::runtime_error(std::string("mqtt malformed ") + name);
        }
        encoded = packet[cursor++];
        remaining += static_cast<std::uint32_t>(encoded & 0x7F) * multiplier;
        multiplier *= 128;
    } while ((encoded & 0x80) != 0);

    if (remaining < 2 || cursor + remaining > packet.size()) {
        throw std::runtime_error(std::string("mqtt malformed ") + name);
    }
    const auto packetId = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(packet[cursor]) << 8) |
        static_cast<std::uint16_t>(packet[cursor + 1])
    );
    if (mqtt5 && remaining >= 3 && packet[cursor + 2] >= 0x80) {
        throw std::runtime_error(std::string("mqtt ") + name + " rejected");
    }
    return packetId;
}

void validatePublishAck(
    const std::vector<std::uint8_t>& packet,
    std::uint8_t expectedType,
    std::uint16_t expectedPacketId,
    bool mqtt5,
    const char* name
) {
    if (validatedPublishAckPacketId(packet, expectedType, mqtt5, name) != expectedPacketId) {
        throw std::runtime_error(std::string("mqtt ") + name + " packet id mismatch");
    }
}

// One SUBSCRIBE carries every ingress topic, in the order of `topics`
// (empty topics are not sent). Only a rejected command topic (or every topic
// rejected) fails the session; an ACL-denied optional topic is logged and the
// remaining subscriptions stay usable.
void validateSubAck(
    const std::vector<std::uint8_t>& packet,
    std::uint16_t expectedPacketId,
    bool mqtt5,
    const std::vector<std::pair<std::string, std::uint8_t>>& topics,
    const std::string& commandTopic
) {
    if (packet.empty() || (packet[0] & 0xF0) != kPacketSubAck) {
        throw std::runtime_error("mqtt suback missing");
    }
    std::size_t cursor = 0;
    const auto remaining = decodeRemainingLength(packet, &cursor);
    if (remaining < 3 || cursor + remaining > packet.size()) {
        throw std::runtime_error("mqtt malformed suback");
    }
    const auto end = cursor + remaining;
    const auto packetId = static_cast<std::uint16_t>((packet[cursor] << 8) | packet[cursor + 1]);
    if (packetId != expectedPacketId) {
        throw std::runtime_error("mqtt suback packet id mismatch");
    }
    cursor += 2;
    if (mqtt5) {
        std::size_t propertyLength = 0;
        std::size_t multiplier = 1;
        std::uint8_t encoded = 0;
        int lengthBytes = 0;
        do {
            if (cursor >= end || ++lengthBytes > 4) {
                throw std::runtime_error("mqtt malformed suback properties");
            }
            encoded = packet[cursor++];
            propertyLength += (encoded & 0x7F) * multiplier;
            multiplier *= 128;
        } while ((encoded & 0x80) != 0);
        if (propertyLength > end - cursor) {
            throw std::runtime_error("mqtt malformed suback properties");
        }
        cursor += propertyLength;
    }
    if (cursor >= end) {
        throw std::runtime_error("mqtt suback has no return codes");
    }
    std::vector<std::string> sent;
    for (const auto& topic : topics) {
        if (!topic.first.empty()) sent.push_back(topic.first);
    }
    if (end - cursor != sent.size())
        throw std::runtime_error("mqtt suback return code count mismatch");
    std::size_t rejected = 0;
    std::string rejectedTopics;
    const auto codes = end - cursor;
    for (std::size_t i = 0; i < codes; ++i) {
        // 0x80+ is a failure/reason code (typically an ACL denial).
        if (packet[cursor + i] < 0x80) continue;
        ++rejected;
        const auto topic = i < sent.size() ? sent[i] : std::string("#") + std::to_string(i);
        if (!commandTopic.empty() && topic == commandTopic) {
            throw std::runtime_error("mqtt command topic subscription rejected by broker: " + topic);
        }
        rejectedTopics += (rejectedTopics.empty() ? "" : ",") + topic;
    }
    if (rejected == codes) {
        throw std::runtime_error("mqtt subscription rejected by broker");
    }
    if (rejected > 0) {
        static std::atomic<std::int64_t> lastLogMs{0};
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto previous = lastLogMs.load();
        if (now - previous >= 60000 && lastLogMs.compare_exchange_strong(previous, now)) {
            std::cerr << "mqtt optional subscriptions rejected by broker topics=" << rejectedTopics << std::endl;
        }
    }
}

std::int64_t currentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

std::string joinPath(const std::string& left, const std::string& right) {
    if (left.empty()) {
        return right;
    }
    const char tail = left[left.size() - 1];
    if (tail == '/' || tail == '\\') {
        return left + right;
    }
#ifdef _WIN32
    return left + "\\" + right;
#else
    return left + "/" + right;
#endif
}

bool directoryExists(const std::string& path) {
#ifdef _WIN32
    return _access(path.c_str(), 0) == 0;
#else
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

void makeDirectory(const std::string& path) {
    if (path.empty() || directoryExists(path)) {
        return;
    }
    const auto pos = path.find_last_of("/\\");
    if (pos != std::string::npos) {
        makeDirectory(path.substr(0, pos));
    }
#ifdef _WIN32
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
}

std::uint64_t fileSize(const std::string& path) {
    std::ifstream input(path.c_str(), std::ios::binary | std::ios::ate);
    if (!input.is_open()) {
        return 0;
    }
    return static_cast<std::uint64_t>(input.tellg());
}

bool replaceFile(const std::string& from, const std::string& to) {
#ifdef _WIN32
    remove(to.c_str());
#endif
    return rename(from.c_str(), to.c_str()) == 0;
}

class OfflineQueueFileLock {
public:
    explicit OfflineQueueFileLock(const std::string& queuePath) {
#ifdef _WIN32
        (void)queuePath;
        locked_ = true;
#else
        fd_ = open((queuePath + ".lock").c_str(), O_CREAT | O_RDWR, 0644);
        if (fd_ < 0) {
            return;
        }
        if (flock(fd_, LOCK_EX) == 0) {
            locked_ = true;
            return;
        }
        close(fd_);
        fd_ = -1;
#endif
    }

    ~OfflineQueueFileLock() {
#ifndef _WIN32
        if (fd_ >= 0) {
            if (locked_) {
                flock(fd_, LOCK_UN);
            }
            close(fd_);
        }
#endif
    }

    bool locked() const {
        return locked_;
    }

private:
    bool locked_ = false;
#ifndef _WIN32
    int fd_ = -1;
#endif
};

bool trimFileToMaxBytes(const std::string& path, std::uint64_t maxBytes) {
    if (maxBytes == 0) {
        return false;
    }
    const auto size = fileSize(path);
    if (size <= maxBytes) {
        return false;
    }

    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input.is_open()) {
        return false;
    }
    const auto tempPath = path + ".tmp";
    std::ofstream output(tempPath.c_str(), std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        return false;
    }

    const auto start = size - maxBytes;
    input.seekg(static_cast<std::streamoff>(start), std::ios::beg);
    if (start > 0) {
        std::string partialLine;
        std::getline(input, partialLine);
    }

    std::string line;
    while (std::getline(input, line)) {
        output << line << "\n";
    }
    input.close();
    output.close();
    if (!output) {
        remove(tempPath.c_str());
        return false;
    }
    if (!replaceFile(tempPath, path)) {
        remove(tempPath.c_str());
        return false;
    }
    return true;
}

char hexDigit(unsigned char value) {
    return static_cast<char>(value < 10 ? ('0' + value) : ('A' + value - 10));
}

std::string hexEncode(const std::string& value) {
    std::string out;
    out.reserve(value.size() * 2);
    for (const unsigned char ch : value) {
        out.push_back(hexDigit((ch >> 4) & 0x0F));
        out.push_back(hexDigit(ch & 0x0F));
    }
    return out;
}

int hexValue(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + ch - 'a';
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + ch - 'A';
    }
    return -1;
}

bool hexDecode(const std::string& value, std::string* out) {
    if (value.size() % 2 != 0) {
        return false;
    }
    std::string decoded;
    decoded.reserve(value.size() / 2);
    for (std::size_t i = 0; i < value.size(); i += 2) {
        const int high = hexValue(value[i]);
        const int low = hexValue(value[i + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        decoded.push_back(static_cast<char>((high << 4) | low));
    }
    *out = decoded;
    return true;
}

bool validOfflineTopic(const std::string& topic) {
    if (topic.empty()) {
        return false;
    }
    for (const unsigned char ch : topic) {
        if (ch < 0x20 || ch == 0x7F) {
            return false;
        }
    }
    return true;
}

bool parsePublishPacket(
    const MqttConfig& config,
    const std::vector<std::uint8_t>& packet,
    MqttIncomingMessage* message,
    std::uint16_t* packetId
) {
    if (packet.empty() || (packet[0] & 0xF0) != 0x30) {
        return false;
    }

    std::size_t headerSize = 0;
    const auto remainingLength = decodeRemainingLength(packet, &headerSize);
    if (remainingLength > incomingPacketLimit(config) || packet.size() > headerSize + incomingPacketLimit(config)) {
        throw std::runtime_error("mqtt incoming packet is too large");
    }
    std::size_t cursor = headerSize;
    if (cursor + 2 > packet.size()) {
        throw std::runtime_error("mqtt publish topic length missing");
    }
    const auto topicLength = (static_cast<std::size_t>(packet[cursor]) << 8) | packet[cursor + 1];
    cursor += 2;
    if (cursor + topicLength > packet.size()) {
        throw std::runtime_error("mqtt publish topic malformed");
    }
    const std::string topic(
        reinterpret_cast<const char*>(packet.data() + cursor),
        reinterpret_cast<const char*>(packet.data() + cursor + topicLength)
    );
    cursor += topicLength;

    const int qos = (packet[0] >> 1) & 0x03;
    *packetId = 0;
    if (qos > 0) {
        if (cursor + 2 > packet.size()) {
            throw std::runtime_error("mqtt publish packetId missing");
        }
        *packetId = static_cast<std::uint16_t>((packet[cursor] << 8) | packet[cursor + 1]);
        cursor += 2;
    }

    if (config.protocolVersion == "mqtt5") {
        std::size_t propertyMultiplier = 1;
        std::size_t propertyLength = 0;
        std::uint8_t encoded = 0;
        int propertyLengthBytes = 0;
        do {
            if (cursor >= packet.size() || ++propertyLengthBytes > 4) {
                throw std::runtime_error("mqtt publish properties malformed");
            }
            encoded = packet[cursor++];
            propertyLength += (encoded & 0x7F) * propertyMultiplier;
            propertyMultiplier *= 128;
        } while ((encoded & 0x80) != 0);
        if (propertyLength > packet.size() - cursor) {
            throw std::runtime_error("mqtt publish properties overflow");
        }
        cursor += propertyLength;
    }

    std::string payload;
    if (cursor < packet.size()) {
        payload.assign(
            reinterpret_cast<const char*>(packet.data() + cursor),
            reinterpret_cast<const char*>(packet.data() + packet.size())
        );
    }

    const auto commandRequestTopic = config.commandRequestTopicMachineScoped
        ? scopedTopic(config.commandRequestTopic, config.topicMachineCode)
        : config.commandRequestTopic;
    if (topic == commandRequestTopic) {
        message->type = MqttIncomingType::CommandRequest;
    } else if (topic == scopedTopic(config.otaRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::OtaRequest;
    } else if (topic == scopedTopic(config.otaQueryRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::OtaQueryRequest;
    } else if (topic == scopedTopic(config.realtimeRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::RealtimeRequest;
    } else if (topic == scopedTopic(config.systemMonitorRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::SystemMonitorRequest;
    } else if (topic == scopedTopic(config.diagRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::DiagRequest;
    } else if (topic == scopedTopic(config.configPullRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::ConfigPullRequest;
    } else if (topic == scopedTopic(config.configApplyRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::ConfigApplyRequest;
    } else if (topic == scopedTopic(config.configDeleteRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::ConfigDeleteRequest;
    } else if (topic == scopedTopic(config.configRestoreRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::ConfigRestoreRequest;
    } else if (topic == scopedTopic(config.recordingRequestTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::RecordingRequest;
    } else if (topic == scopedTopic(config.recordingAckTopic, config.topicMachineCode)) {
        message->type = MqttIncomingType::RecordingAck;
    } else {
        return false;
    }
    message->topic = topic;
    message->payload = payload;
    message->retained = (packet[0] & 0x01) != 0;
    return true;
}

}  // namespace

MqttTransportPolicy evaluateMqttTransportPolicy(const MqttConfig& config) {
    MqttTransportPolicy policy;
    if (config.broker.find_first_not_of(" \t\r\n") == std::string::npos) {
        policy.message = "mqtt broker is not configured: deploy ssl://<broker-host>:8883 and "
            "tls.caFile (no default broker address is assumed)";
        return policy;
    }
    const auto address = parseBrokerAddress(config.broker);
    if (!address.valid) {
        policy.message = "mqtt broker address is invalid: " + address.error;
        return policy;
    }
    const bool tls = address.schemeTls || config.tls.enabled;
    policy.host = address.host;
    policy.port = address.port > 0 ? address.port : (tls ? kMqttTlsDefaultPort : kMqttPlainDefaultPort);
    if (tls) {
        if (config.tls.insecureSkipVerify) {
            policy.message = "tls.insecureSkipVerify=true is not supported: certificate chain and "
                "broker host verification cannot be disabled; remove it and deploy the broker CA "
                "as tls.caFile";
            return policy;
        }
        if (config.tls.certFile.empty() != config.tls.keyFile.empty()) {
            policy.message = "tls.certFile and tls.keyFile must be configured together";
            return policy;
        }
        policy.kind = MqttTransportPolicy::Kind::Tls;
        return policy;
    }
    const auto label = brokerLabel(address.plaintextScheme ? "tcp://" : "", policy.host, policy.port);
    if (!config.allowInsecurePlaintext) {
        policy.message = "plaintext broker " + label + " refused: credentials, telemetry and control "
            "commands would be unencrypted and the broker unauthenticated; use ssl://<host>:8883 "
            "with tls.caFile (allowInsecurePlaintext=true exists for isolated experiments only)";
        return policy;
    }
    policy.kind = MqttTransportPolicy::Kind::InsecurePlaintext;
    policy.message = "WARNING: INSECURE PLAINTEXT MQTT to " + label +
        " (allowInsecurePlaintext=true): credentials, telemetry and control commands are "
        "unencrypted and the broker is not authenticated; experimental use only, never in production";
    return policy;
}

std::string encodeBuiltinOtaStatusJson(const OtaStatus& status) {
    return encodeOtaStatusJson(status);
}

std::string encodeBuiltinCommandReplyJson(const MqttCommandReply& reply) {
    return encodeCommandReplyJson(reply);
}

struct BuiltinMqttDriverPublisher::MqttConnectionHandle {
    explicit MqttConnectionHandle(MqttConnection connectionValue)
        : connection(std::move(connectionValue)) {
    }

    ~MqttConnectionHandle() {
        closeConnection(connection);
    }

    MqttConnection connection;
};

BuiltinMqttDriverPublisher::BuiltinMqttDriverPublisher(
    MqttConfig config,
    MqttPublisherMode mode,
    MqttEventOutboxOwnership eventOutboxOwnership,
    std::function<void(const std::string&, const std::string&, const std::string&, std::int64_t)>
        durableEventSubmit
)
    : config_(std::move(config)),
      mode_(mode),
      eventOutboxOwnership_(eventOutboxOwnership), durableEventSubmit_(std::move(durableEventSubmit)) {
    // Configuration still loads when the transport is unusable; every connect
    // attempt is refused with the same reason instead of falling back.
    const auto transport = evaluateMqttTransportPolicy(config_);
    if (transport.kind == MqttTransportPolicy::Kind::Refused) {
        std::cerr << "mqtt transport refused clientId=" << config_.clientId << ": "
                  << transport.message << std::endl;
    } else if (transport.kind == MqttTransportPolicy::Kind::InsecurePlaintext) {
        std::cerr << transport.message << " clientId=" << config_.clientId << std::endl;
    }
    const auto& queryRequest = config_.otaQueryRequestTopic;
    const auto& queryReply = config_.otaQueryReplyTopic;
    if (queryRequest.empty() != queryReply.empty() ||
        (!queryRequest.empty() && (queryRequest.back() == '/' || queryReply.back() == '/' ||
            queryRequest.find_first_of("+#") != std::string::npos ||
            queryReply.find_first_of("+#") != std::string::npos)))
        throw std::invalid_argument("invalid OTA query topic configuration");
    if (!queryRequest.empty()) {
        const auto request = scopedTopic(queryRequest, config_.topicMachineCode);
        const auto reply = scopedTopic(queryReply, config_.topicMachineCode);
        const auto commandRequest = config_.commandRequestTopicMachineScoped
            ? scopedTopic(config_.commandRequestTopic, config_.topicMachineCode)
            : config_.commandRequestTopic;
        const std::vector<std::string> occupied = {
            commandRequest,
            scopedTopic(config_.otaRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.otaReplyTopic, config_.topicMachineCode),
            scopedTopic(config_.otaStatusTopic, config_.topicMachineCode),
            scopedTopic(config_.realtimeRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.systemMonitorRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.diagRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.configPullRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.configApplyRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.configDeleteRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.configRestoreRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.recordingRequestTopic, config_.topicMachineCode),
            scopedTopic(config_.recordingAckTopic, config_.topicMachineCode)
        };
        if (request == reply || std::any_of(occupied.begin(), occupied.end(),
                [&](const std::string& topic) { return !topic.empty() && (request == topic || reply == topic); }))
            throw std::invalid_argument("OTA query topic collides with another route");
    }
    if (durableEventSubmit_ && eventOutboxOwnership_ != MqttEventOutboxOwnership::External)
        throw std::invalid_argument("IPC event submission cannot coexist with publisher-owned SQLite");
    if (mode_ == MqttPublisherMode::TxOnly) {
        config_.offlineBufferEnabled = false;
    }
    if (config_.offlineBufferEnabled) {
        try {
            realtimeRing_.reset(new MqttRealtimeRingBuffer(
                config_.offlineRealtimeFile,
                config_.offlineRealtimeFileSizeBytes,
                config_.offlineMaxRealtimeMessageBytes,
                config_.offlineBufferReplayBatchSize
            ));
        } catch (...) {
            realtimeRing_.reset();
        }
        if (eventOutboxOwnership_ == MqttEventOutboxOwnership::PublisherManaged) {
            try {
                eventOutbox_.reset(new MqttEventOutbox(
                    config_.eventOutboxSqlitePath,
                    config_.eventOutboxSqliteLibraryPath,
                    config_.eventOutboxRetentionMonths,
                    config_.eventOutboxCleanupIntervalHours,
                    config_.eventOutboxReplayBatchSize,
                    config_.eventOutboxMaxDiskBytes,
                    MqttEventOutbox::StorageProfile::DeleteNormal,
                    MqttEventOutbox::AccessMode::ReadWrite,
                    config_.eventOutboxRetentionDays
                ));
            } catch (...) {
                eventOutbox_.reset();
            }
        }
    }
}

BuiltinMqttDriverPublisher::~BuiltinMqttDriverPublisher() {
    std::lock_guard<std::mutex> lock(mutex_);
    flushOfflineBuffer(true);
    closeTx();
    closeSubscriber();
}

void BuiltinMqttDriverPublisher::publishFullSnapshot(
    const std::string& topic,
    const std::vector<StoredPointValue>& values,
    const std::string& valueFormat
) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto format = pointValueJsonFormat(valueFormat);
    for (const auto& payload : encodeRealtimeChunks("snapshot", values, config_.maxPayloadBytes, format, config_.topicMachineCode)) {
        if (config_.fullSnapshotOfflineBufferEnabled) {
            publishRealtimeJson(topic, payload);
            continue;
        }
        const auto scoped = scopedPublishTopic(topic);
        if (!scoped.empty()) {
            sendJsonNow(scoped, payload);
        }
    }
}

void BuiltinMqttDriverPublisher::publishAlarm(
    const std::string& topic,
    std::uint32_t index,
    const StoredPointValue& value,
    const std::string& alarmType,
    bool active
) {
    if (mode_ == MqttPublisherMode::TxOnly) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    publishEventJson("alarm", topic, encodeAlarmJson(index, value, alarmType, active), value.ts);
}

void BuiltinMqttDriverPublisher::publishOnDemand(
    const std::string& topic,
    const std::vector<StoredPointValue>& values,
    const std::string& valueFormat
) {
    publishRealtime(topic, values, valueFormat, std::string());
}

void BuiltinMqttDriverPublisher::publishRealtime(
    const std::string& topic,
    const std::vector<StoredPointValue>& values,
    const std::string& valueFormat,
    const std::string& sessionId
) {
    if (mode_ == MqttPublisherMode::TxOnly) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto format = pointValueJsonFormat(valueFormat);
    auto payloads = encodeRealtimeChunks(
        "telemetry",
        values,
        config_.maxPayloadBytes,
        format,
        config_.topicMachineCode,
        sessionId
    );
    const auto scoped = scopedPublishTopic(topic);
    if (scoped.empty()) return;
    // Keep persisted replay and MQTT5 Receive Maximum handling on the serial path.
    if (!config_.offlineBufferEnabled && config_.protocolVersion != "mqtt5" &&
        qosForTopic(scoped) == 1 && payloads.size() > 1) {
        std::vector<MqttJsonMessage> messages;
        messages.reserve(payloads.size());
        for (auto& payload : payloads) messages.push_back({scoped, std::move(payload)});
        try {
            sendQos1BatchOnTxConnection(messages);
        } catch (...) {
            // Live snapshots are not queued when buffering is disabled. Discard
            // outstanding ACKs with this connection; the next snapshot is fresh.
            closeTx(false);
        }
        return;
    }
    for (const auto& payload : payloads) {
        publishRealtimeJson(topic, payload);
    }
}

void BuiltinMqttDriverPublisher::publishChangeEvent(
    const std::string& topic,
    const StoredPointValue& value
) {
    if (mode_ == MqttPublisherMode::TxOnly) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    publishEventJson("change", topic, encodeChangeEventJson(value), value.ts);
}

void BuiltinMqttDriverPublisher::publishCommandReply(
    const std::string& topic,
    const MqttCommandReply& reply
) {
    if (mode_ == MqttPublisherMode::TxOnly) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    publishJson(topic, encodeCommandReplyJson(reply));
}

void BuiltinMqttDriverPublisher::publishOtaReply(
    const std::string& topic,
    const OtaReply& reply
) {
    if (mode_ == MqttPublisherMode::TxOnly) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    publishJson(topic, encodeOtaReplyJson(reply));
}

void BuiltinMqttDriverPublisher::publishOtaStatus(
    const std::string& topic,
    const OtaStatus& status
) {
    if (mode_ == MqttPublisherMode::TxOnly) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    publishEventJson("ota_status", topic, encodeBuiltinOtaStatusJson(status), status.ts);
}

void BuiltinMqttDriverPublisher::publishJsonMessage(
    const std::string& topic,
    const std::string& payload
) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mode_ == MqttPublisherMode::TxOnly) {
        publishRealtimeJson(topic, payload);
    } else {
        publishJson(topic, payload);
    }
}

void BuiltinMqttDriverPublisher::maintain() {
    std::lock_guard<std::mutex> lock(mutex_);
    maintainTxConnection();
}

void BuiltinMqttDriverPublisher::probeConnection() {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(std::max(1, config_.connectTimeoutMs));
        maintainTxConnection(deadline);
        ensureTxConnected(deadline);
        auto& connection = txConnection_->connection;
        sendAll(connection, buildPingReqPacket(), deadline);
        const auto packet = readPacket(connection, incomingPacketLimit(config_), deadline);
        if (packet.empty() || (packet[0] & 0xF0) != kPacketPingResp) {
            throw std::runtime_error("mqtt PINGRESP missing");
        }
        lastTxActivityMs_ = currentTimeMs();
    } catch (...) {
        closeTx(false);
        throw;
    }
}

void BuiltinMqttDriverPublisher::publishReliableJsonMessage(
    const std::string& topic,
    const std::string& payload
) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto scoped = scopedPublishTopic(topic);
    if (!scoped.empty()) {
        sendJsonNow(scoped, payload);
    }
}

void BuiltinMqttDriverPublisher::publishLeasedEvent(const std::string& topic, const std::string& payload,
    const std::string& bootId, std::int64_t deadlineMs) {
    const auto remaining = [&]() {
        const auto now = readEventStoreLeaseTime();
        if (now.bootId != bootId || now.milliseconds >= deadlineMs)
            throw std::runtime_error("MQTT event lease expired before transport operation");
        return deadlineMs - now.milliseconds;
    };
    std::unique_lock<std::mutex> lock(mutex_, std::defer_lock);
    while (!lock.try_lock()) {
        (void)remaining();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(remaining());
    try {
        maintainTxConnection(deadline);
        ensureTxConnected(deadline);
        (void)remaining();
        auto& connection = txConnection_->connection;
        const auto packetId = nextPacketIdentifier();
        sendAll(connection, buildPublishPacket(config_, topic, payload, packetId, 1), deadline);
        validatePublishAck(readPacket(connection, incomingPacketLimit(config_), deadline),
            kPacketPubAck, packetId, config_.protocolVersion == "mqtt5", "puback");
        (void)remaining();
        lastTxActivityMs_ = currentTimeMs();
    } catch (...) { closeTx(false); throw; }
}

void BuiltinMqttDriverPublisher::publishLeasedEvents(const std::vector<MqttJsonMessage>& messages,
    const std::string& bootId, std::int64_t deadlineMs,
    const std::function<bool()>& canSend, const std::function<void(std::size_t)>& onAttempt,
    const std::function<void(std::size_t)>& onConfirmed) {
    if (!config_.cleanSession || (config_.protocolVersion == "mqtt5" && config_.sessionExpirySec != 0))
        throw std::invalid_argument("leased MQTT batch requires a nonpersistent session");
    if (messages.size() > kMaxLeasedMqtt3Qos1InFlight || !canSend || !onAttempt || !onConfirmed)
        throw std::invalid_argument("invalid leased MQTT batch");
    std::size_t bytes = 0;
    for (const auto& message : messages) {
        if (message.topic.empty() || message.topic.size() > 32768 - bytes)
            throw std::invalid_argument("invalid leased MQTT topic or batch bytes");
        bytes += message.topic.size();
        if (message.payload.size() > 32768 - bytes)
            throw std::invalid_argument("leased MQTT batch bytes exceeded");
        bytes += message.payload.size();
    }
    if (messages.empty()) return;
    const auto remaining = [&]() {
        const auto now = readEventStoreLeaseTime();
        if (now.bootId != bootId || now.milliseconds < 0 || now.milliseconds >= deadlineMs)
            throw std::runtime_error("MQTT batch deadline expired");
        return deadlineMs - now.milliseconds;
    };
    bool denied = false;
    const auto permitted = [&]() {
        (void)remaining();
        if (!denied) {
            try { denied = !canSend(); } catch (...) { denied = true; }
        }
        return !denied;
    };
    std::unique_lock<std::mutex> lock(mutex_, std::defer_lock);
    while (!lock.try_lock()) {
        if (!permitted()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // Refresh the steady I/O deadline from BOOTTIME for every operation so
    // suspend cannot give a later operation more time than the original lease.
    const auto ioDeadline = [&]() {
        return std::chrono::steady_clock::now() + std::chrono::milliseconds(remaining());
    };
    try {
        if (!permitted()) return;
        maintainTxConnection(ioDeadline());
        if (!permitted()) return;
        if (nextPacketId_ == 0 || static_cast<std::size_t>(nextPacketId_) + messages.size() > 65536) {
            closeTx(false);
            nextPacketId_ = 1;
            ++packetIdGeneration_;
        } else if (txPacketIdGeneration_ != packetIdGeneration_) {
            closeTx(false);
        }
        ensureTxConnected(ioDeadline());
        auto& connection = txConnection_->connection;
        const std::size_t window = config_.protocolVersion == "mqtt5" ? 1 : kMaxLeasedMqtt3Qos1InFlight;
        std::vector<std::pair<std::uint16_t, std::size_t>> pending;
        pending.reserve(window);
        std::size_t next = 0;
        while (next < messages.size() || !pending.empty()) {
            while (next < messages.size() && pending.size() < window && permitted()) {
                const auto packetId = nextPacketIdentifier();
                const auto packet = buildPublishPacket(config_, messages[next].topic, messages[next].payload, packetId, 1);
                if (!permitted()) break;
                onAttempt(next);
                sendAll(connection, packet, ioDeadline());
                pending.emplace_back(packetId, next++);
            }
            if (pending.empty()) break;
            const auto ack = readPacket(connection, incomingPacketLimit(config_), ioDeadline());
            // MQTT3 PUBACK is exactly four bytes with zero fixed-header flags.
            if (ack.empty() || ack[0] != kPacketPubAck ||
                (config_.protocolVersion != "mqtt5" && (ack.size() != 4 || ack[1] != 2)))
                throw std::runtime_error("mqtt malformed batch puback");
            const auto packetId = validatedPublishAckPacketId(ack,
                kPacketPubAck, config_.protocolVersion == "mqtt5", "puback");
            (void)remaining();
            const auto found = std::find_if(pending.begin(), pending.end(),
                [packetId](const auto& entry) { return entry.first == packetId; });
            if (found == pending.end()) throw std::runtime_error("mqtt batch puback packet id mismatch");
            onConfirmed(found->second);
            pending.erase(found);
            lastTxActivityMs_ = currentTimeMs();
        }
    } catch (...) {
        // Incomplete frames or outstanding packet IDs must not survive into
        // another claim. The sender already owns all prior confirmation bits.
        closeTx(false);
        throw;
    }
}

void BuiltinMqttDriverPublisher::publishReliableJsonMessages(
    const std::vector<MqttJsonMessage>& messages
) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<MqttJsonMessage> scopedMessages;
    scopedMessages.reserve(messages.size());
    bool allQos1 = true;
    for (const auto& message : messages) {
        const auto scoped = scopedPublishTopic(message.topic);
        if (scoped.empty()) {
            continue;
        }
        scopedMessages.push_back(MqttJsonMessage{scoped, message.payload});
        allQos1 = allQos1 && qosForTopic(scoped) == 1;
    }
    if (scopedMessages.empty()) {
        return;
    }
    if (!allQos1 || scopedMessages.size() == 1 || config_.protocolVersion == "mqtt5") {
        for (const auto& message : scopedMessages) {
            sendJsonNow(message.topic, message.payload);
        }
        return;
    }
    try {
        sendQos1BatchOnTxConnection(scopedMessages);
    } catch (...) {
        closeTx(false);
        throw;
    }
}

std::vector<MqttIncomingMessage> BuiltinMqttDriverPublisher::pollIncoming(int timeoutMs) {
    if (mode_ == MqttPublisherMode::TxOnly) {
        return {};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<MqttIncomingMessage> messages;
    maintainTxConnection();
    if (config_.commandRequestTopic.empty() &&
        config_.otaRequestTopic.empty() &&
        config_.otaQueryRequestTopic.empty() &&
        config_.realtimeRequestTopic.empty() &&
        config_.systemMonitorRequestTopic.empty() &&
        config_.diagRequestTopic.empty() &&
        config_.configPullRequestTopic.empty() &&
        config_.configApplyRequestTopic.empty() &&
        config_.configDeleteRequestTopic.empty() &&
        config_.configRestoreRequestTopic.empty() &&
        config_.recordingRequestTopic.empty() &&
        config_.recordingAckTopic.empty()) {
        return messages;
    }

    try {
        ensureSubscriberConnected();
        auto& connection = subscriberConnection_->connection;
        const bool mqtt5 = config_.protocolVersion == "mqtt5";
        // Each packet gets a fresh bounded deadline; the socket timeout left by
        // the connect handshake may be only a few milliseconds.
        const auto packetDeadline = [&]() {
            return std::chrono::steady_clock::now() +
                std::chrono::milliseconds(std::max(10000, config_.connectTimeoutMs * 10));
        };
        const auto sendControl = [&](const std::vector<std::uint8_t>& bytes) {
            sendAll(connection, bytes, packetDeadline());
            lastSubscriberTxMs_ = currentTimeMs();
        };
        // MQTT keepalive is measured on client->broker traffic, and a missing
        // PINGRESP is the only way to notice a half-open connection.
        const auto serviceKeepAlive = [&]() {
            if (config_.keepAliveSec <= 0) {
                return;
            }
            const auto now = currentTimeMs();
            const auto keepAliveMs = static_cast<std::int64_t>(config_.keepAliveSec) * 1000;
            if (subscriberPingSentMs_ > 0) {
                const auto grace = std::max<std::int64_t>(keepAliveMs / 2,
                    static_cast<std::int64_t>(config_.connectTimeoutMs) * 2);
                if (now - subscriberPingSentMs_ > grace) {
                    throw std::runtime_error("mqtt subscriber PINGRESP timeout");
                }
                return;
            }
            if (now - lastSubscriberTxMs_ >= keepAliveMs / 2) {
                sendControl(buildPingReqPacket());
                subscriberPingSentMs_ = now;
            }
        };

        if (!waitReadable(connection, timeoutMs)) {
            serviceKeepAlive();
            return messages;
        }

        while (true) {
            bool discarded = false;
            const auto packet = readSubscriberPacket(
                connection, incomingPacketLimit(config_), packetDeadline(), &discarded);
            lastSubscriberActivityMs_ = currentTimeMs();
            const auto type = packet[0] & 0xF0;
            if (discarded) {
                // Acknowledge so the broker does not redeliver it, then move on.
                const int incomingQos = (packet[0] >> 1) & 0x03;
                std::size_t headerSize = 0;
                decodeRemainingLength(packet, &headerSize);
                std::uint16_t packetId = 0;
                if (incomingQos > 0 && headerSize + 2 <= packet.size()) {
                    const auto topicLength = (static_cast<std::size_t>(packet[headerSize]) << 8) |
                        packet[headerSize + 1];
                    const auto idOffset = headerSize + 2 + topicLength;
                    if (idOffset + 2 <= packet.size()) {
                        packetId = static_cast<std::uint16_t>((packet[idOffset] << 8) | packet[idOffset + 1]);
                    }
                }
                if (packetId != 0) {
                    sendControl(incomingQos == 2 ? buildPubRecPacket(packetId, mqtt5)
                                                 : buildPubAckPacket(packetId, mqtt5));
                }
                std::cerr << "mqtt dropped oversized incoming publish limit="
                          << incomingPacketLimit(config_) << std::endl;
            } else if (type == kPacketPingResp) {
                subscriberPingSentMs_ = 0;
            } else if (packet[0] == kPacketPubRel) {
                const auto id = packetIdentifier(packet);
                if (id != 0) {
                    incomingQos2PacketIds_.erase(id);
                    sendControl(buildPubCompPacket(id, mqtt5));
                }
            } else {
                MqttIncomingMessage message;
                std::uint16_t packetId = 0;
                const bool known = parsePublishPacket(config_, packet, &message, &packetId);
                const int incomingQos = (packet[0] >> 1) & 0x03;
                // QoS 2 exactly-once (MQTT "method B"): a PUBLISH whose packet id still awaits PUBREL
                // is a redelivery of a message already handed over; acknowledge it again, never
                // deliver it twice.
                const bool redelivery = incomingQos == 2 && packetId != 0 &&
                    !incomingQos2PacketIds_.insert(packetId).second;
                if (known && !redelivery) {
                    messages.push_back(message);
                }
                if (packetId != 0) {
                    sendControl(incomingQos == 2 ? buildPubRecPacket(packetId, mqtt5)
                                                 : buildPubAckPacket(packetId, mqtt5));
                }
            }

            if (!waitReadable(connection, 0)) {
                break;
            }
        }
        serviceKeepAlive();
    } catch (...) {
        closeSubscriber(false);
        // Messages already parsed (and acknowledged) in this poll must still be
        // delivered; the next poll reconnects.
        if (!messages.empty()) {
            return messages;
        }
        throw;
    }

    return messages;
}

void BuiltinMqttDriverPublisher::publishJson(const std::string& topic, const std::string& payload) {
    const std::string scoped = scopedPublishTopic(topic);
    if (scoped.empty()) {
        return;
    }
    if (eventOutbox_) {
        try {
            eventOutbox_->replay([this](const std::string& replayTopic, const std::string& replayPayload) {
                sendJsonNow(replayTopic, replayPayload);
            });
            eventOutbox_->cleanupIfDue(currentTimeMs());
        } catch (...) {
        }
    }
    if (config_.offlineBufferEnabled) {
        replayOfflineBuffer();
    }
    try {
        sendJsonNow(scoped, payload);
    } catch (...) {
        enqueueOffline(scoped, payload);
    }
}

bool BuiltinMqttDriverPublisher::parseIncomingPublishPacket(
    const MqttConfig& config,
    const std::vector<std::uint8_t>& packet,
    MqttIncomingMessage* message
) {
    std::uint16_t packetId = 0;
    return parsePublishPacket(config, packet, message, &packetId);
}

void BuiltinMqttDriverPublisher::publishRealtimeJson(const std::string& topic, const std::string& payload) {
    const std::string scoped = scopedPublishTopic(topic);
    if (scoped.empty()) {
        return;
    }
    if (eventOutbox_) {
        try {
            eventOutbox_->replay([this](const std::string& replayTopic, const std::string& replayPayload) {
                sendJsonNow(replayTopic, replayPayload);
            });
            eventOutbox_->cleanupIfDue(currentTimeMs());
        } catch (...) {
        }
    }
    if (realtimeRing_) {
        try {
            realtimeRing_->replay([this](const std::string& replayTopic, const std::string& replayPayload) {
                sendJsonNow(replayTopic, replayPayload);
            });
        } catch (...) {
        }
    }
    if (config_.offlineBufferEnabled) {
        replayOfflineBuffer();
    }
    try {
        sendJsonNow(scoped, payload);
    } catch (...) {
        if (mode_ == MqttPublisherMode::TxOnly) {
            throw;
        }
        if (realtimeRing_) {
            realtimeRing_->enqueue(scoped, payload);
        } else {
            enqueueOffline(scoped, payload);
        }
    }
}

void BuiltinMqttDriverPublisher::publishEventJson(
    const std::string& eventType,
    const std::string& topic,
    const std::string& payload,
    std::int64_t eventTs
) {
    const std::string scoped = scopedPublishTopic(topic);
    if (scoped.empty()) {
        return;
    }
    if (durableEventSubmit_) {
        durableEventSubmit_(eventType, scoped, payload, eventTs);
        return;
    }
    if (eventOutbox_) {
        try {
            eventOutbox_->replay([this](const std::string& replayTopic, const std::string& replayPayload) {
                sendJsonNow(replayTopic, replayPayload);
            });
            eventOutbox_->cleanupIfDue(currentTimeMs());
        } catch (...) {
        }
        std::int64_t id = 0;
        try {
            id = eventOutbox_->enqueue(eventType, scoped, payload, eventTs);
        } catch (...) {
            id = 0;
        }
        try {
            sendJsonNow(scoped, payload);
            if (id > 0) {
                eventOutbox_->markSent(id, currentTimeMs());
            }
        } catch (...) {
        }
        return;
    }
    publishJson(scoped, payload);
}

void BuiltinMqttDriverPublisher::sendJsonNow(const std::string& topic, const std::string& payload) {
    sendJsonNow(topic, payload, qosForTopic(topic));
}

void BuiltinMqttDriverPublisher::sendJsonNow(const std::string& topic, const std::string& payload, int qos) {
    try {
        sendJsonOnTxConnection(topic, payload, qos);
    } catch (...) {
        closeTx(false);
        throw;
    }
}

void BuiltinMqttDriverPublisher::sendJsonOnTxConnection(const std::string& topic, const std::string& payload, int qos) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max(1, config_.connectTimeoutMs));
    maintainTxConnection(deadline);
    ensureTxConnected(deadline);
    auto& connection = txConnection_->connection;

    qos = std::max(0, std::min(2, qos));
    const auto packetId = nextPacketIdentifier();
    sendAll(connection, buildPublishPacket(config_, topic, payload, packetId, qos), deadline);
    if (qos == 1) {
        validatePublishAck(
            readPacket(connection, incomingPacketLimit(config_), deadline),
            kPacketPubAck,
            packetId,
            config_.protocolVersion == "mqtt5",
            "puback"
        );
    } else if (qos == 2) {
        validatePublishAck(
            readPacket(connection, incomingPacketLimit(config_), deadline),
            kPacketPubRec,
            packetId,
            config_.protocolVersion == "mqtt5",
            "pubrec"
        );
        sendAll(
            connection,
            buildPubRelPacket(packetId, config_.protocolVersion == "mqtt5"),
            deadline
        );
        validatePublishAck(
            readPacket(connection, incomingPacketLimit(config_), deadline),
            kPacketPubComp,
            packetId,
            config_.protocolVersion == "mqtt5",
            "pubcomp"
        );
    }
    lastTxActivityMs_ = currentTimeMs();
}

void BuiltinMqttDriverPublisher::sendQos1BatchOnTxConnection(
    const std::vector<MqttJsonMessage>& messages
) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max(1, config_.connectTimeoutMs));
    maintainTxConnection(deadline);
    ensureTxConnected(deadline);
    auto& connection = txConnection_->connection;

    for (std::size_t begin = 0; begin < messages.size(); begin += kMaxMqtt3Qos1InFlight) {
        const auto end = std::min(messages.size(), begin + kMaxMqtt3Qos1InFlight);
        std::vector<std::uint16_t> packetIds;
        packetIds.reserve(end - begin);
        for (auto index = begin; index < end; ++index) {
            const auto packetId = nextPacketIdentifier();
            sendAll(
                connection,
                buildPublishPacket(
                    config_,
                    messages[index].topic,
                    messages[index].payload,
                    packetId,
                    1
                ),
                deadline
            );
            packetIds.push_back(packetId);
        }
        while (!packetIds.empty()) {
            const auto packetId = validatedPublishAckPacketId(
                readPacket(connection, incomingPacketLimit(config_), deadline),
                kPacketPubAck,
                false,
                "puback"
            );
            const auto acknowledged = std::find(packetIds.begin(), packetIds.end(), packetId);
            if (acknowledged == packetIds.end()) {
                throw std::runtime_error("mqtt puback packet id mismatch");
            }
            packetIds.erase(acknowledged);
        }
    }
    lastTxActivityMs_ = currentTimeMs();
}

int BuiltinMqttDriverPublisher::qosForTopic(const std::string& scopedTopicValue) const {
    const auto matches = [&](const std::string& topic) {
        return !topic.empty() && scopedTopic(topic, config_.topicMachineCode) == scopedTopicValue;
    };
    if (matches(config_.commandReplyTopic) ||
        matches(config_.otaReplyTopic) ||
        matches(config_.otaStatusTopic) ||
        matches(config_.otaQueryReplyTopic) ||
        matches(config_.diagReplyTopic) ||
        matches(config_.configApplyReplyTopic) ||
        matches(config_.configDeleteReplyTopic) ||
        matches(config_.configRestoreReplyTopic) ||
        matches(config_.recordingReplyTopic) ||
        matches(config_.recordingStatusTopic)) {
        return std::max(0, std::min(2, config_.controlQos));
    }
    return std::max(0, std::min(2, config_.qos));
}

void BuiltinMqttDriverPublisher::enqueueOffline(const std::string& topic, const std::string& payload) {
    if (!config_.offlineBufferEnabled) {
        return;
    }
    offlineMessages_.push_back(OfflineMessage{topic, payload});
    while (offlineMessages_.size() > config_.offlineBufferMaxMemoryMessages &&
           offlineMessages_.size() > config_.offlineBufferFlushBatchSize) {
        flushOfflineBuffer(true);
        if (offlineMessages_.size() <= config_.offlineBufferMaxMemoryMessages) {
            break;
        }
        offlineMessages_.erase(offlineMessages_.begin());
    }
    flushOfflineBuffer(false);
}

void BuiltinMqttDriverPublisher::flushOfflineBuffer(bool force) {
    if (!config_.offlineBufferEnabled || offlineMessages_.empty()) {
        return;
    }
    const auto now = currentTimeMs();
    const auto flushBatch = std::max<std::size_t>(1, config_.offlineBufferFlushBatchSize);
    if (!force &&
        offlineMessages_.size() < flushBatch &&
        now - lastOfflineFlushMs_ < config_.offlineBufferFlushIntervalMs) {
        return;
    }

    makeDirectory(config_.offlineBufferDir);
    const auto path = joinPath(config_.offlineBufferDir, "mqtt_offline_queue.log");
    OfflineQueueFileLock lock(path);
    if (!lock.locked()) {
        return;
    }
    std::ofstream output(path.c_str(), std::ios::app);
    if (!output.is_open()) {
        return;
    }

    std::size_t count = force ? offlineMessages_.size() : std::min(flushBatch, offlineMessages_.size());
    for (std::size_t i = 0; i < count; ++i) {
        output << hexEncode(offlineMessages_[i].topic)
               << "\t"
               << hexEncode(offlineMessages_[i].payload)
               << "\n";
    }
    output.close();
    offlineMessages_.erase(offlineMessages_.begin(), offlineMessages_.begin() + static_cast<std::ptrdiff_t>(count));
    lastOfflineFlushMs_ = now;

    if (config_.offlineBufferMaxDiskBytes > 0) {
        trimFileToMaxBytes(path, config_.offlineBufferMaxDiskBytes);
    }
}

void BuiltinMqttDriverPublisher::replayOfflineBuffer() {
    if (replayingOffline_ || !config_.offlineBufferEnabled) {
        return;
    }
    replayingOffline_ = true;
    struct ReplayGuard {
        explicit ReplayGuard(bool& value) : value_(value) {}
        ~ReplayGuard() { value_ = false; }
        bool& value_;
    } guard(replayingOffline_);

    const auto path = joinPath(config_.offlineBufferDir, "mqtt_offline_queue.log");
    const auto replayBatch = std::max<std::size_t>(1, config_.offlineBufferReplayBatchSize);
    OfflineQueueFileLock lock(path);
    if (!lock.locked()) {
        return;
    }
    std::ifstream input(path.c_str());
    if (input.is_open()) {
        const auto tempPath = path + ".tmp";
        std::ofstream output(tempPath.c_str(), std::ios::trunc);
        if (!output.is_open()) {
            return;
        }
        std::string line;
        bool replayFailed = false;
        bool wroteRemaining = false;
        std::size_t sentFile = 0;
        std::size_t skippedMalformed = 0;
        while (std::getline(input, line)) {
            if (sentFile >= replayBatch || replayFailed) {
                output << line << "\n";
                wroteRemaining = true;
                continue;
            }
            const auto tab = line.find('\t');
            if (tab == std::string::npos) {
                ++skippedMalformed;
                continue;
            }
            std::string topic;
            std::string payload;
            if (!hexDecode(line.substr(0, tab), &topic) ||
                !hexDecode(line.substr(tab + 1), &payload) ||
                !validOfflineTopic(topic)) {
                ++skippedMalformed;
                continue;
            }
            try {
                sendJsonNow(topic, payload);
                ++sentFile;
            } catch (...) {
                output << line << "\n";
                replayFailed = true;
                wroteRemaining = true;
            }
        }
        input.close();
        output.close();
        if (!output) {
            remove(tempPath.c_str());
            return;
        }
        if (sentFile > 0 || skippedMalformed > 0) {
            if (wroteRemaining) {
                if (!replaceFile(tempPath, path)) {
                    remove(tempPath.c_str());
                    return;
                }
            } else {
                remove(tempPath.c_str());
                remove(path.c_str());
            }
        } else {
            remove(tempPath.c_str());
        }
        if (replayFailed || wroteRemaining) {
            return;
        }
    }

    std::size_t sentMemory = 0;
    for (; sentMemory < offlineMessages_.size() && sentMemory < replayBatch; ++sentMemory) {
        try {
            sendJsonNow(offlineMessages_[sentMemory].topic, offlineMessages_[sentMemory].payload);
        } catch (...) {
            break;
        }
    }
    if (sentMemory > 0) {
        offlineMessages_.erase(
            offlineMessages_.begin(),
            offlineMessages_.begin() + static_cast<std::ptrdiff_t>(sentMemory)
        );
    }
}

void BuiltinMqttDriverPublisher::checkReconnectBackoff(const ReconnectBackoff& backoff) const {
    if (backoff.nextAttemptMs > 0 && steadyNowMs() < backoff.nextAttemptMs) {
        throw std::runtime_error("mqtt reconnect backoff active");
    }
}

void BuiltinMqttDriverPublisher::recordConnectResult(ReconnectBackoff& backoff, bool success) const {
    if (success || config_.reconnectBackoffMinMs <= 0) {
        backoff = ReconnectBackoff();
        return;
    }
    const auto maximum = std::max(config_.reconnectBackoffMinMs, config_.reconnectBackoffMaxMs);
    backoff.delayMs = backoff.delayMs <= 0
        ? config_.reconnectBackoffMinMs
        : std::min(maximum, backoff.delayMs > maximum / 2 ? maximum : backoff.delayMs * 2);
    // Up to 25% jitter so a fleet does not reconnect in lock-step.
    const auto jitterSpan = std::max(1, backoff.delayMs / 4);
    const auto jitter = static_cast<int>((static_cast<std::uint64_t>(steadyNowMs()) * 2654435761ULL) %
        static_cast<std::uint64_t>(jitterSpan));
    backoff.nextAttemptMs = steadyNowMs() + backoff.delayMs + jitter;
}

void BuiltinMqttDriverPublisher::ensureTxConnected(const MqttDeadline& deadline) {
    if (txConnected_) {
        return;
    }
    checkReconnectBackoff(txBackoff_);
    std::unique_ptr<MqttConnectionHandle> handle;
    try {
        handle.reset(new MqttConnectionHandle(connectMqttTransport(config_, deadline)));
        auto& connection = handle->connection;
        sendAll(
            connection,
            buildConnectPacket(config_, mode_ == MqttPublisherMode::TxOnly ? "" : "-tx"),
            deadline
        );
        validateConnAck(config_, readPacket(connection, incomingPacketLimit(config_), deadline));
    } catch (...) {
        recordConnectResult(txBackoff_, false);
        throw;
    }
    recordConnectResult(txBackoff_, true);
    txConnection_ = std::move(handle);
    txConnected_ = true;
    txPacketIdGeneration_ = packetIdGeneration_;
    lastTxActivityMs_ = currentTimeMs();
}

void BuiltinMqttDriverPublisher::maintainTxConnection() {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max(1, config_.connectTimeoutMs));
    maintainTxConnection(deadline);
}

void BuiltinMqttDriverPublisher::maintainTxConnection(const MqttDeadline& deadline) {
    if (!txConnected_ || !txConnection_) {
        return;
    }

    auto& connection = txConnection_->connection;
    try {
        if (!waitReadable(connection, 0)) {
            return;
        }

        // A publish connection has no asynchronous application traffic. If it
        // becomes readable while idle, consume a possible PINGRESP; EOF, TLS
        // close-notify, broker DISCONNECT, and every other packet invalidate it.
        const auto packet = readPacket(connection, incomingPacketLimit(config_), deadline);
        if (!packet.empty() && (packet[0] & 0xF0) == kPacketPingResp) {
            lastTxActivityMs_ = currentTimeMs();
            return;
        }
    } catch (...) {
    }
    closeTx(false);
}

std::string BuiltinMqttDriverPublisher::scopedPublishTopic(const std::string& topic) const {
    if (!config_.legacyTelemetryTopic.empty() &&
        topic == config_.legacyTelemetryTopic &&
        !config_.legacyTopicMachineCode.empty()) {
        return scopedTopic(topic, config_.legacyTopicMachineCode);
    }
    if (!config_.commandReplyTopicMachineScoped && topic == config_.commandReplyTopic) {
        return topic;
    }
    if (!config_.fullTelemetryTopicMachineScoped && topic == config_.fullTelemetryTopic) {
        return topic;
    }
    if (!config_.changeEventTopicMachineScoped && topic == config_.changeEventTopic) {
        return topic;
    }
    if (!config_.alarmTopicMachineScoped && topic == config_.alarmTopic) {
        return topic;
    }
    return scopedTopic(topic, config_.topicMachineCode);
}

std::uint16_t BuiltinMqttDriverPublisher::nextPacketIdentifier() {
    auto packetId = nextPacketId_++;
    if (packetId == 0) {
        ++packetIdGeneration_;
        packetId = nextPacketId_++;
    }
    return packetId;
}

void BuiltinMqttDriverPublisher::closeTx(bool graceful) {
    if (!txConnected_) {
        return;
    }

    if (graceful) {
        try {
            if (txConnection_) {
                sendAll(txConnection_->connection, buildDisconnectPacket());
            }
        } catch (...) {
        }
    }
    txConnection_.reset();
    txConnected_ = false;
    lastTxActivityMs_ = 0;
}

void BuiltinMqttDriverPublisher::ensureSubscriberConnected() {
    if (mode_ == MqttPublisherMode::TxOnly) {
        throw std::logic_error("mqtt publisher is TX-only and must not create an RX subscription");
    }
    if (subscriberConnected_) {
        return;
    }

    checkReconnectBackoff(rxBackoff_);
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max(1, config_.connectTimeoutMs));
    std::unique_ptr<MqttConnectionHandle> handle;
    try {
        handle.reset(new MqttConnectionHandle(connectMqttTransport(config_, deadline)));
        auto& connection = handle->connection;
        sendAll(connection, buildConnectPacket(config_, "-rx"), deadline);
        const auto subscribePacketId = nextPacketIdentifier();
        const auto connAck = readPacket(connection, incomingPacketLimit(config_), deadline);
        validateConnAck(config_, connAck);
        // Without a resumed session (CONNACK session-present 0) the broker discarded every QoS 2
        // exchange still awaiting PUBREL, so no redelivery of those packet ids can follow.
        std::size_t connAckHeader = 0;
        decodeRemainingLength(connAck, &connAckHeader);
        if (connAck.size() <= connAckHeader || (connAck[connAckHeader] & 0x01) == 0) {
            incomingQos2PacketIds_.clear();
        }

        const auto normalQos = static_cast<std::uint8_t>(std::max(0, std::min(2, config_.qos)));
        const auto controlQos = static_cast<std::uint8_t>(std::max(0, std::min(2, config_.controlQos)));
        const std::vector<std::pair<std::string, std::uint8_t>> topics = {
            {config_.commandRequestTopicMachineScoped
                ? scopedTopic(config_.commandRequestTopic, config_.topicMachineCode)
                : config_.commandRequestTopic, controlQos},
            {scopedTopic(config_.otaRequestTopic, config_.topicMachineCode), controlQos},
            {scopedTopic(config_.otaQueryRequestTopic, config_.topicMachineCode), controlQos},
            {scopedTopic(config_.realtimeRequestTopic, config_.topicMachineCode), normalQos},
            {scopedTopic(config_.systemMonitorRequestTopic, config_.topicMachineCode), normalQos},
            {scopedTopic(config_.diagRequestTopic, config_.topicMachineCode), controlQos},
            {scopedTopic(config_.configPullRequestTopic, config_.topicMachineCode), normalQos},
            {scopedTopic(config_.configApplyRequestTopic, config_.topicMachineCode), controlQos},
            {scopedTopic(config_.configDeleteRequestTopic, config_.topicMachineCode), controlQos},
            {scopedTopic(config_.configRestoreRequestTopic, config_.topicMachineCode), controlQos},
            {scopedTopic(config_.recordingRequestTopic, config_.topicMachineCode), controlQos},
            {scopedTopic(config_.recordingAckTopic, config_.topicMachineCode), controlQos}
        };
        sendAll(
            connection,
            buildSubscribePacket(config_, topics, subscribePacketId),
            deadline
        );
        validateSubAck(readPacket(connection, incomingPacketLimit(config_), deadline),
            subscribePacketId, config_.protocolVersion == "mqtt5", topics, topics[0].first);
    } catch (...) {
        recordConnectResult(rxBackoff_, false);
        throw;
    }
    recordConnectResult(rxBackoff_, true);

    subscriberConnection_ = std::move(handle);
    subscriberConnected_ = true;
    lastSubscriberActivityMs_ = currentTimeMs();
    lastSubscriberTxMs_ = lastSubscriberActivityMs_;
    subscriberPingSentMs_ = 0;
}

void BuiltinMqttDriverPublisher::closeSubscriber(bool graceful) {
    if (!subscriberConnected_) {
        return;
    }

    if (graceful) {
        try {
            if (subscriberConnection_) {
                sendAll(subscriberConnection_->connection, buildDisconnectPacket());
            }
        } catch (...) {
        }
    }
    subscriberConnection_.reset();
    subscriberConnected_ = false;
    lastSubscriberActivityMs_ = 0;
    lastSubscriberTxMs_ = 0;
    subscriberPingSentMs_ = 0;
}

}  // namespace edge_gateway
