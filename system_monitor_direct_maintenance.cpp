#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <iomanip>
#include <iterator>
#include <list>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "edge_gateway/config_loader.hpp"
#include "edge_gateway/compute_graph_observation.hpp"
#include "edge_gateway/channel_trace.hpp"
#include "edge_gateway/system_monitor_runtime_discovery.hpp"
#include "edge_gateway/diagnostic_process.hpp"
#include "edge_gateway/diagnostic_output_json.hpp"
#include "edge_gateway/control_dedup_store.hpp"
#include "edge_gateway/agc_avc_command_mailbox.hpp"
#include "edge_gateway/graph_ems_engine.hpp"
#include "edge_gateway/system_monitor_direct_maintenance.hpp"
#include "edge_gateway/system_monitor_direct_maintenance_bridge.hpp"
#include "edge_gateway/memory_point_store.hpp"
#include "edge_gateway/ota_service.hpp"
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
#include "edge_gateway/hal/bridge/ota.hpp"
#endif
#include "edge_gateway/point_store_router.hpp"
#include "edge_gateway/mqtt_driver_service.hpp"
#include "edge_gateway/scada_control_lease.hpp"
#include "edge_gateway/scada_upper_computer_safety.hpp"
#include "edge_gateway/priority_control_lease.hpp"
#include "edge_gateway/writeback_outcome.hpp"
#include "edge_gateway/system_monitor_service.hpp"
#include "edge_gateway/json_value.hpp"
#include "edge_gateway/ota_request_json.hpp"

#ifndef _WIN32
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

std::atomic<bool> g_running{true};

constexpr const char* kFixedMaintenancePasswordSha256 =
    "5c2358ee05dbd6bc6d52939f51a45c315533ad9191eecf1631fd788ec8ab76b3";
constexpr std::size_t kMaxConfigSnapshotFiles = 512;
constexpr std::size_t kMaxConfigSnapshotFileBytes = 5 * 1024 * 1024;
constexpr std::size_t kMaxConfigSnapshotTotalBytes = 48 * 1024 * 1024;
constexpr std::size_t kMaxConfigSnapshotReplyBytes = 96 * 1024 * 1024;
constexpr std::size_t kMaxConfigApplyFiles = 512;
constexpr std::size_t kMaxBatchControlCommands = 128;
constexpr std::size_t kMaxDiagOutputBytes = 64 * 1024;
constexpr std::size_t kMaxDirectDiagReplies = 16;
constexpr std::size_t kMaxDirectDiagReplyBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxHttpRequestBytes = 96 * 1024 * 1024;

void handleSignal(int) {
    g_running = false;
}

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

std::string readFile(const std::string& path) {
    std::ifstream input(path, std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        return "";
    }
    std::stringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

std::string base64Encode(const std::string& bytes) {
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const unsigned int b0 = static_cast<unsigned char>(bytes[i]);
        const unsigned int b1 = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0;
        const unsigned int b2 = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0;
        out.push_back(table[(b0 >> 2) & 0x3F]);
        out.push_back(table[((b0 << 4) | (b1 >> 4)) & 0x3F]);
        out.push_back(i + 1 < bytes.size() ? table[((b1 << 2) | (b2 >> 6)) & 0x3F] : '=');
        out.push_back(i + 2 < bytes.size() ? table[b2 & 0x3F] : '=');
    }
    return out;
}

int base64Value(char ch) {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

std::string base64Decode(const std::string& text) {
    std::string out;
    int value = 0;
    int bits = -8;
    for (char ch : text) {
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
            continue;
        }
        if (ch == '=') {
            break;
        }
        const int digit = base64Value(ch);
        if (digit < 0) {
            throw std::runtime_error("invalid base64 content");
        }
        value = (value << 6) | digit;
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((value >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

std::string dirnameOf(const std::string& path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? std::string(".") : path.substr(0, pos);
}

void addUniquePath(std::vector<std::string>& paths, const std::string& path) {
    if (path.empty()) {
        return;
    }
    if (std::find(paths.begin(), paths.end(), path) == paths.end()) {
        paths.push_back(path);
    }
}

std::vector<std::string> discoverSiblingAppConfigFiles(const std::string& appConfigPath) {
    std::vector<std::string> files;
#ifndef _WIN32
    const auto dir = dirnameOf(appConfigPath);
    DIR* handle = opendir(dir.c_str());
    if (handle == nullptr) {
        return files;
    }
    while (dirent* entry = readdir(handle)) {
        const std::string name = entry->d_name;
        if (name.size() < 6 || name.substr(name.size() - 5) != ".json") {
            continue;
        }
        files.push_back(dir + "/" + name);
    }
    closedir(handle);
    std::sort(files.begin(), files.end());
#else
    (void)appConfigPath;
#endif
    return files;
}

bool isRegularFile(const std::string& path) {
#ifndef _WIN32
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#else
    (void)path;
    return false;
#endif
}

std::uint64_t fileSizeBytes(const std::string& path) {
#ifndef _WIN32
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || st.st_size < 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(st.st_size);
#else
    (void)path;
    return 0;
#endif
}

std::int64_t modifiedAtMs(const std::string& path) {
#ifndef _WIN32
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return 0;
    }
    return static_cast<std::int64_t>(st.st_mtime) * 1000;
#else
    (void)path;
    return 0;
#endif
}

std::string jsonEscape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (const char ch : value) {
        switch (ch) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20) {
                out += "?";
            } else {
                out += ch;
            }
            break;
        }
    }
    return out;
}

std::string trim(std::string value) {
    auto isSpace = [](unsigned char ch) { return std::isspace(ch) != 0; };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [&](char ch) {
        return !isSpace(static_cast<unsigned char>(ch));
    }));
    value.erase(std::find_if(value.rbegin(), value.rend(), [&](char ch) {
        return !isSpace(static_cast<unsigned char>(ch));
    }).base(), value.end());
    return value;
}

std::string urlDecode(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const auto ch = value[i];
        if (ch == '+') {
            out += ' ';
            continue;
        }
        if (ch == '%' && i + 2 < value.size()) {
            const auto hex = value.substr(i + 1, 2);
            char* end = nullptr;
            const auto decoded = std::strtoul(hex.c_str(), &end, 16);
            if (end != hex.c_str() + 2) {
                out += ch;
                continue;
            }
            out += static_cast<char>(decoded);
            i += 2;
            continue;
        }
        out += ch;
    }
    return out;
}

std::string queryValue(const std::string& query, const std::string& name) {
    std::size_t pos = 0;
    while (pos < query.size()) {
        const auto amp = query.find('&', pos);
        const auto end = amp == std::string::npos ? query.size() : amp;
        const auto eq = query.find('=', pos);
        const auto keyEnd = eq == std::string::npos || eq > end ? end : eq;
        const auto key = urlDecode(query.substr(pos, keyEnd - pos));
        if (key == name) {
            if (eq == std::string::npos || eq > end) {
                return "";
            }
            return trim(urlDecode(query.substr(eq + 1, end - eq - 1)));
        }
        if (amp == std::string::npos) {
            break;
        }
        pos = amp + 1;
    }
    return "";
}

int hexDigit(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

void appendUtf8Codepoint(std::string& out, unsigned int codepoint) {
    if (codepoint <= 0x7F) {
        out.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((codepoint >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((codepoint >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | ((codepoint >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

bool parseJsonUnicodeEscape(const std::string& text, std::size_t* pos, unsigned int* codepoint) {
    if (*pos + 4 > text.size()) {
        return false;
    }
    unsigned int value = 0;
    for (int i = 0; i < 4; ++i) {
        const int digit = hexDigit(text[*pos + i]);
        if (digit < 0) {
            return false;
        }
        value = (value << 4) | static_cast<unsigned int>(digit);
    }
    *pos += 4;
    *codepoint = value;
    return true;
}

std::size_t findJsonValue(const std::string& text, const std::string& key) {
    const auto keyPattern = "\"" + key + "\"";
    const auto keyPos = text.find(keyPattern);
    if (keyPos == std::string::npos) {
        return std::string::npos;
    }
    const auto colonPos = text.find(':', keyPos + keyPattern.size());
    if (colonPos == std::string::npos) {
        return std::string::npos;
    }
    auto valuePos = colonPos + 1;
    while (valuePos < text.size() && std::isspace(static_cast<unsigned char>(text[valuePos])) != 0) {
        ++valuePos;
    }
    return valuePos;
}

std::string parseJsonStringAt(const std::string& text, std::size_t pos) {
    if (pos == std::string::npos || pos >= text.size() || text[pos] != '"') {
        return "";
    }
    ++pos;
    std::string out;
    while (pos < text.size()) {
        const char ch = text[pos++];
        if (ch == '"') {
            return out;
        }
        if (ch == '\\' && pos < text.size()) {
            const char esc = text[pos++];
            switch (esc) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned int codepoint = 0;
                if (!parseJsonUnicodeEscape(text, &pos, &codepoint)) {
                    out += 'u';
                    break;
                }
                if (codepoint >= 0xD800 && codepoint <= 0xDBFF &&
                    pos + 6 <= text.size() &&
                    text[pos] == '\\' &&
                    text[pos + 1] == 'u') {
                    pos += 2;
                    unsigned int low = 0;
                    if (parseJsonUnicodeEscape(text, &pos, &low) &&
                        low >= 0xDC00 &&
                        low <= 0xDFFF) {
                        codepoint = 0x10000 + (((codepoint - 0xD800) << 10) | (low - 0xDC00));
                    }
                }
                appendUtf8Codepoint(out, codepoint);
                break;
            }
            default: out += esc; break;
            }
        } else {
            out += ch;
        }
    }
    return out;
}

std::string jsonString(const std::string& text, const std::string& key, const std::string& fallback = "") {
    const auto pos = findJsonValue(text, key);
    const auto value = parseJsonStringAt(text, pos);
    return value.empty() ? fallback : value;
}

std::string jsonStringAfter(const std::string& text, const std::string& key, std::size_t start, const std::string& fallback = "") {
    if (start >= text.size()) {
        return fallback;
    }
    const auto keyPattern = "\"" + key + "\"";
    const auto keyPos = text.find(keyPattern, start);
    if (keyPos == std::string::npos) {
        return fallback;
    }
    const auto colonPos = text.find(':', keyPos + keyPattern.size());
    if (colonPos == std::string::npos) {
        return fallback;
    }
    auto valuePos = colonPos + 1;
    while (valuePos < text.size() && std::isspace(static_cast<unsigned char>(text[valuePos])) != 0) {
        ++valuePos;
    }
    const auto value = parseJsonStringAt(text, valuePos);
    return value.empty() ? fallback : value;
}

bool jsonBool(const std::string& text, const std::string& key, bool fallback) {
    const auto pos = findJsonValue(text, key);
    if (pos == std::string::npos) {
        return fallback;
    }
    if (text.compare(pos, 4, "true") == 0) {
        return true;
    }
    if (text.compare(pos, 5, "false") == 0) {
        return false;
    }
    return fallback;
}

int jsonInt(const std::string& text, const std::string& key, int fallback) {
    const auto pos = findJsonValue(text, key);
    if (pos == std::string::npos) {
        return fallback;
    }
    char* end = nullptr;
    const long value = std::strtol(text.c_str() + pos, &end, 10);
    if (end == text.c_str() + pos) {
        return fallback;
    }
    return static_cast<int>(value);
}

bool tryJsonDouble(const std::string& text, const std::string& key, double* output) {
    const auto pos = findJsonValue(text, key);
    if (pos == std::string::npos) {
        return false;
    }
    char* end = nullptr;
    const auto value = std::strtod(text.c_str() + pos, &end);
    if (end == text.c_str() + pos) {
        return false;
    }
    if (output != nullptr) {
        *output = value;
    }
    return true;
}

std::uint64_t jsonUint64(const std::string& text, const std::string& key, std::uint64_t fallback = 0) {
    const auto pos = findJsonValue(text, key);
    if (pos == std::string::npos) {
        return fallback;
    }
    char* end = nullptr;
    const auto value = std::strtoull(text.c_str() + pos, &end, 10);
    if (end == text.c_str() + pos) {
        return fallback;
    }
    return static_cast<std::uint64_t>(value);
}

std::vector<std::string> jsonStringArray(const std::string& text, const std::string& key) {
    std::vector<std::string> values;
    auto pos = findJsonValue(text, key);
    if (pos == std::string::npos || pos >= text.size() || text[pos] != '[') {
        return values;
    }
    ++pos;
    while (pos < text.size()) {
        while (pos < text.size() &&
            (std::isspace(static_cast<unsigned char>(text[pos])) != 0 || text[pos] == ',')) {
            ++pos;
        }
        if (pos >= text.size() || text[pos] == ']') {
            break;
        }
        if (text[pos] != '"') {
            break;
        }
        ++pos;
        std::string value;
        while (pos < text.size()) {
            const char ch = text[pos++];
            if (ch == '"') {
                break;
            }
            if (ch == '\\' && pos < text.size()) {
                const char esc = text[pos++];
                switch (esc) {
                case '"': value += '"'; break;
                case '\\': value += '\\'; break;
                case '/': value += '/'; break;
                case 'b': value += '\b'; break;
                case 'f': value += '\f'; break;
                case 'n': value += '\n'; break;
                case 'r': value += '\r'; break;
                case 't': value += '\t'; break;
                case 'u': {
                    unsigned int codepoint = 0;
                    if (parseJsonUnicodeEscape(text, &pos, &codepoint)) {
                        appendUtf8Codepoint(value, codepoint);
                    } else {
                        value += 'u';
                    }
                    break;
                }
                default: value += esc; break;
                }
            } else {
                value += ch;
            }
        }
        value = trim(value);
        if (!value.empty() && std::find(values.begin(), values.end(), value) == values.end()) {
            values.push_back(value);
        }
    }
    return values;
}

std::string joinStrings(const std::vector<std::string>& values, const std::string& separator) {
    std::ostringstream out;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) {
            out << separator;
        }
        out << values[i];
    }
    return out.str();
}

std::int64_t nonNegativeDuration(std::int64_t endMs, std::int64_t startMs) {
    if (endMs <= 0 || startMs <= 0 || endMs < startMs) {
        return 0;
    }
    return endMs - startMs;
}

std::vector<std::string> normalizeStringList(const std::vector<std::string>& values) {
    std::vector<std::string> normalized;
    for (auto value : values) {
        value = trim(value);
        if (!value.empty() && std::find(normalized.begin(), normalized.end(), value) == normalized.end()) {
            normalized.push_back(value);
        }
    }
    return normalized;
}

bool constantTimeEquals(const std::string& a, const std::string& b) {
    const std::size_t maxSize = std::max(a.size(), b.size());
    unsigned char diff = static_cast<unsigned char>(a.size() ^ b.size());
    for (std::size_t i = 0; i < maxSize; ++i) {
        const unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<unsigned char>(ca ^ cb);
    }
    return diff == 0;
}

std::string response(int code, const std::string& status, const std::string& body);
std::size_t skipWhitespace(const std::string& text, std::size_t pos);
std::size_t findMatchingJsonToken(const std::string& text, std::size_t begin, char openToken, char closeToken);

using SystemMonitorDirectMaintenanceConfig = edge_gateway::SystemMonitorConfig::DirectMaintenanceConfig;

struct AgentDeviceIdentity {
    std::string machineCode;
    std::string imei;
    std::string serialNumber;
    std::string model;
    std::string hardwareVersion;
    std::string firmwareVersion;
};

struct AuthState {
    bool paired = false;
    bool usingDefaultPassword = true;
    bool bootstrapMode = true;
    bool sensitiveApiEnabled = false;
};

struct ConfigApplyFile {
    std::string path;
    std::string content;
    std::string encoding = "utf8";
};

struct DirectControlCommand {
    std::string cmdId;
    std::string meterCode;
    std::string pointCode;
    std::uint32_t index = 0;
    double value = 0.0;
    std::string source;
    std::int64_t ts = 0;
    bool highPriority = false;
};

struct RealtimeContext {
    edge_gateway::AppConfig appConfig;
    std::vector<edge_gateway::DeviceConfig> deviceConfigs;
    std::vector<std::unique_ptr<edge_gateway::MemoryPointStore>> stores;
    edge_gateway::PointStoreRouter router;
    edge_gateway::AgcAvcCommandMailboxRuntime agcAvcCommandMailbox;
};

edge_gateway::Optional<edge_gateway::WritebackResultRecord> waitForWritebackResult(
    const edge_gateway::PointStoreRouter& router,
    const edge_gateway::PointStoreRoute& route,
    const std::string& cmdId,
    std::int64_t acceptedAt,
    int timeoutMs
) {
    // Monotonic deadline: a wall-clock step must neither cut the wait short nor stretch it.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
    do {
        auto result = router.getDurableWritebackResult(route, cmdId, acceptedAt);
        if (result) {
            return result;
        }
        if (timeoutMs <= 0 || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (true);
    return edge_gateway::NullOpt;
}

void appendControlTimingJson(
    std::ostringstream& out,
    const edge_gateway::WritebackResultRecord& result
) {
    // outcome: succeeded / failed (definite) / unknown (the write may have reached the device: feedback
    // mismatch, no conclusive reply, or an unconfirmed dispatch; read back before deciding, never resend
    // automatically or under a new cmdId). stage keeps the cause, message the executor's own text.
    out << ",\"stage\":\"" << jsonEscape(result.stage) << "\""
        << ",\"outcome\":\"" << edge_gateway::writebackOutcome(result) << "\""
        << ",\"requestedAt\":" << result.requestedAt
        << ",\"acceptedAt\":" << result.acceptedAt
        << ",\"writeStartedAt\":" << result.startedAt
        << ",\"writeCompletedAt\":" << result.completedAt
        << ",\"queueDelayMs\":" << result.queueDelayMs
        << ",\"deviceWriteMs\":" << result.deviceWriteMs
        << ",\"edgeElapsedMs\":" << result.edgeElapsedMs
        << ",\"totalElapsedMs\":" << result.totalElapsedMs
        << ",\"verifyAttempted\":" << (result.verifyAttempted ? "true" : "false")
        << ",\"verifyPassed\":" << (result.verifyPassed ? "true" : "false")
        << ",\"highPriority\":" << (result.highPriority ? "true" : "false");
}

std::unique_ptr<RealtimeContext> createRealtimeContext(
    const SystemMonitorDirectMaintenanceConfig& config,
    bool failOnRequiredStoreError = false
) {
    using namespace edge_gateway;
    std::unique_ptr<RealtimeContext> context(new RealtimeContext());
    context->router.setFailOnStoreReadError(failOnRequiredStoreError);
    context->appConfig = ConfigLoader::loadAppConfigFromFile(config.appConfigFile);
    context->router.setPowerControlOwnershipFile(
        context->appConfig.mqttDriver.powerControlOwnershipFile,
        "system-monitor"
    );

    edge_gateway::DeviceIdentity identity;
    if (!context->appConfig.identityConfigFile.empty()) {
        identity = ConfigLoader::loadDeviceIdentityFromFile(context->appConfig.identityConfigFile);
    }
    const auto runtimeDependencies = discoverSystemMonitorRuntimeDependencies(
        config.appConfigFile,
        context->appConfig
    );
    for (const auto& warning : runtimeDependencies.warnings) {
        std::cerr << "SystemMonitor direct maintenance skipped sibling app config "
                  << warning << std::endl;
    }
    context->deviceConfigs = ConfigLoader::loadMany(context->appConfig.deviceConfigFiles, identity);
    std::unordered_set<std::string> primaryDeviceFiles(
        context->appConfig.deviceConfigFiles.begin(),
        context->appConfig.deviceConfigFiles.end()
    );
    for (const auto& file : runtimeDependencies.deviceConfigFiles) {
        if (primaryDeviceFiles.find(file) != primaryDeviceFiles.end()) {
            continue;
        }
        try {
            context->deviceConfigs.push_back(ConfigLoader::loadFromFile(file, identity));
        } catch (const std::exception& ex) {
            std::cerr << "SystemMonitor direct maintenance skipped sibling device config "
                      << file << ": " << ex.what() << std::endl;
        }
    }

    std::vector<DeviceConfig> mailboxDeviceConfigs;
    std::vector<std::string> mailboxSharedMemoryNames;
    context->agcAvcCommandMailbox = appendSiblingAgcAvcRuntime(
        config.appConfigFile,
        identity,
        mailboxDeviceConfigs,
        mailboxSharedMemoryNames
    );
    context->router.addRoutesFromDeviceConfigs(
        context->deviceConfigs,
        context->appConfig.mqttDriver.sharedMemoryName
    );
    const auto machineCode = !identity.machineCode.empty()
        ? identity.machineCode : context->appConfig.mqtt.clientId;
    for (const auto& cameraService : runtimeDependencies.cameraServices) {
        context->router.addRoutesFromCameraServiceConfig(cameraService, machineCode);
    }

    std::vector<std::string> requiredStoreNames;
    std::unordered_set<std::string> seen;
    if (!failOnRequiredStoreError) {
        for (const auto& name : runtimeDependencies.sharedMemoryNames) {
            if (!name.empty() && seen.insert(name).second) requiredStoreNames.push_back(name);
        }
    }
    for (const auto& entry : context->router.routes()) {
        const auto& name = entry.second.sharedMemoryName;
        if (!name.empty() && seen.insert(name).second) {
            requiredStoreNames.push_back(name);
        }
    }
    context->stores.reserve(requiredStoreNames.size());
    for (const auto& name : requiredStoreNames) {
        try {
            context->stores.emplace_back(new MemoryPointStore(
                name,
                failOnRequiredStoreError
                    ? MemoryStoreOpenMode::OpenExisting
                    : MemoryStoreOpenMode::CreateOrOpen
            ));
            if (failOnRequiredStoreError) {
                (void)context->stores.back()->getStats();
            }
            context->router.addStore(name, *context->stores.back());
        } catch (const std::exception& ex) {
            if (failOnRequiredStoreError) {
                throw std::runtime_error(
                    "required shared memory store is unavailable: " + name + ": " + ex.what()
                );
            }
            std::cerr << "SystemMonitor direct maintenance skipped shared memory "
                      << name
                      << ": "
                      << ex.what()
                      << std::endl;
        }
    }
    return context;
}

AgentDeviceIdentity loadIdentity(const std::string& path) {
    AgentDeviceIdentity identity;
    const auto text = readFile(path);
    if (text.empty()) {
        return identity;
    }
    identity.machineCode = jsonString(text, "machineCode");
    identity.imei = jsonString(text, "imei");
    identity.serialNumber = jsonString(text, "serialNumber");
    identity.model = jsonString(text, "model");
    identity.hardwareVersion = jsonString(text, "hardwareVersion");
    identity.firmwareVersion = jsonString(text, "firmwareVersion");
    return identity;
}

std::string resolveMachineCode(
    const SystemMonitorDirectMaintenanceConfig& config,
    const edge_gateway::AppConfig& appConfig
) {
    auto machineCode = appConfig.mqtt.clientId;
    try {
        const auto identity = loadIdentity(config.identityConfigFile);
        if (!identity.machineCode.empty()) {
            machineCode = identity.machineCode;
        }
    } catch (const std::exception&) {
    }
    return machineCode;
}

AuthState loadAuthState(const SystemMonitorDirectMaintenanceConfig& config) {
    AuthState state;
    const auto text = readFile(config.authStateFile);
    if (text.empty()) {
        return state;
    }
    state.paired = jsonBool(text, "paired", state.paired);
    state.usingDefaultPassword = jsonBool(text, "usingDefaultPassword", state.usingDefaultPassword);
    state.bootstrapMode = jsonBool(text, "bootstrapMode", !state.paired);
    state.sensitiveApiEnabled = jsonBool(
        text,
        "sensitiveApiEnabled",
        state.paired && !state.usingDefaultPassword
    );
    return state;
}

std::string healthJson() {
    std::ostringstream out;
    out << "{\"success\":true,\"status\":\"ok\",\"ts\":" << nowMs()
        << ",\"message\":\"SystemMonitor direct maintenance is running\"}";
    return out.str();
}

std::string identityJson(const AgentDeviceIdentity& identity) {
    std::ostringstream out;
    out << "{\"machineCode\":\"" << jsonEscape(identity.machineCode)
        << "\",\"imei\":\"" << jsonEscape(identity.imei)
        << "\",\"serialNumber\":\"" << jsonEscape(identity.serialNumber)
        << "\",\"model\":\"" << jsonEscape(identity.model)
        << "\",\"hardwareVersion\":\"" << jsonEscape(identity.hardwareVersion)
        << "\",\"firmwareVersion\":\"" << jsonEscape(identity.firmwareVersion)
        << "\"}";
    return out.str();
}

std::string authStateJson(const AuthState& state) {
    std::ostringstream out;
    out << "{\"paired\":" << (state.paired ? "true" : "false")
        << ",\"usingDefaultPassword\":" << (state.usingDefaultPassword ? "true" : "false")
        << ",\"bootstrapMode\":" << (state.bootstrapMode ? "true" : "false")
        << ",\"sensitiveApiEnabled\":" << (state.sensitiveApiEnabled ? "true" : "false")
        << "}";
    return out.str();
}

std::string realtimePointsJson(
    const SystemMonitorDirectMaintenanceConfig& config,
    const std::string& meterCode,
    bool writeScadaHeartbeat
) {
    auto context = createRealtimeContext(config);
    const auto ts = nowMs();
    const auto machineCode = resolveMachineCode(config, context->appConfig);
    const auto values = meterCode.empty()
        ? context->router.getAllLatest(ts)
        : context->router.getLatestByMeter(machineCode, meterCode, ts);
    if (config.scadaUpperComputerSafetyEnabled && writeScadaHeartbeat) {
        edge_gateway::ScadaUpperComputerSafetyMonitor::writeHeartbeat(
            config.scadaUpperComputerLeaseFile,
            machineCode,
            ts
        );
    }
    const auto limit = config.maxRealtimePoints <= 0
        ? values.size()
        : std::min(values.size(), static_cast<std::size_t>(config.maxRealtimePoints));

    std::ostringstream out;
    out << "{\"ts\":" << ts << ",\"count\":" << limit
        << ",\"availableCount\":" << values.size()
        << ",\"truncated\":" << (limit < values.size() ? "true" : "false") << ",\"points\":[";
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& item = values[i];
        if (i > 0) {
            out << ",";
        }
        out << "{\"index\":" << item.index
            << ",\"machineCode\":\"" << jsonEscape(item.machineCode)
            << "\",\"meterCode\":\"" << jsonEscape(item.meterCode)
            << "\",\"pointCode\":\"" << jsonEscape(item.pointCode)
            << "\",\"value\":" << item.value
            << ",\"quality\":" << item.quality
            << ",\"ts\":" << item.ts
            << ",\"expireAt\":" << item.expireAt
            << ",\"stale\":" << (item.stale ? "true" : "false")
            << "}";
    }
    out << "]}";
    return out.str();
}

std::string fullTelemetryJson(const SystemMonitorDirectMaintenanceConfig& config) {
    auto context = createRealtimeContext(config, true);
    auto machineCode = resolveMachineCode(config, context->appConfig);
    const auto ts = nowMs();
    const auto values = context->router.getAllLatest(ts);
    const auto limit = config.maxRealtimePoints <= 0
        ? values.size()
        : std::min(values.size(), static_cast<std::size_t>(config.maxRealtimePoints));

    std::ostringstream points;
    points << "[";
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& item = values[i];
        if (i > 0) {
            points << ",";
        }
        points << "{\"index\":" << item.index
               << ",\"machineCode\":\"" << jsonEscape(item.machineCode)
               << "\",\"meterCode\":\"" << jsonEscape(item.meterCode)
               << "\",\"pointCode\":\"" << jsonEscape(item.pointCode)
               << "\",\"value\":" << item.value
               << ",\"quality\":" << item.quality
               << ",\"ts\":" << item.ts
               << ",\"expireAt\":" << item.expireAt
               << ",\"stale\":" << (item.stale ? "true" : "false")
               << "}";
    }
    points << "]";

    const auto pointsJson = points.str();
    std::ostringstream raw;
    raw << "{\"type\":\"telemetry/snapshot\",\"machineCode\":\"" << jsonEscape(machineCode)
        << "\",\"ts\":" << ts
        << ",\"count\":" << limit
        << ",\"availableCount\":" << values.size()
        << ",\"truncated\":" << (limit < values.size() ? "true" : "false")
        << ",\"points\":" << pointsJson
        << "}";

    std::ostringstream out;
    out << "{\"ts\":" << ts
        << ",\"count\":" << limit
        << ",\"availableCount\":" << values.size()
        << ",\"truncated\":" << (limit < values.size() ? "true" : "false")
        << ",\"topic\":\"direct:/api/v1/telemetry/full\""
        << ",\"rawPayload\":\"" << jsonEscape(raw.str()) << "\""
        << ",\"points\":" << pointsJson
        << "}";
    return out.str();
}

std::string otaStatusLine(const edge_gateway::OtaStatus& status) {
    std::ostringstream out;
    out << "{\"jobId\":\"" << jsonEscape(status.jobId)
        << "\",\"machineCode\":\"" << jsonEscape(status.machineCode) << "\"";
    if (!status.occurrenceId.empty())
        out << ",\"occurrenceId\":\"" << jsonEscape(status.occurrenceId) << "\"";
    out << ",\"stage\":\"" << jsonEscape(status.stage)
        << "\",\"progress\":" << status.progress
        << ",\"downloadedBytes\":" << status.downloadedBytes
        << ",\"totalBytes\":" << status.totalBytes
        << ",\"message\":\"" << jsonEscape(status.message)
        << "\",\"ts\":" << status.ts << "}";
    return out.str();
}

// Progress occurrenceId identifies an event, not the execution. This key is display-only.
using OtaDisplayKey = std::pair<std::string, std::string>;

bool otaDisplayKey(const std::string& line, OtaDisplayKey& key) {
    try {
        const auto value = edge_gateway::json::JsonParser(line, 4, 32).parse();
        if (!value.isObject()) return false;
        std::map<std::string, std::string> fields;
        for (const auto& member : value.asObject().values) {
            if (member.key != "jobId" && member.key != "machineCode") continue;
            if (!member.value || !member.value->isString() ||
                !fields.emplace(member.key, member.value->asString()).second)
                return false;
        }
        if (fields.size() != 2 || fields.at("jobId").empty() || fields.at("jobId").size() > 128 ||
            fields.at("machineCode").empty() || fields.at("machineCode").size() > 128)
            return false;
        key = OtaDisplayKey{fields.at("jobId"), fields.at("machineCode")};
        return true;
    } catch (const std::exception&) { return false; }
}

void appendOtaStatus(const SystemMonitorDirectMaintenanceConfig& config, const edge_gateway::OtaStatus& status) {
#ifndef _WIN32
    const auto slash = config.otaStatusFile.find_last_of('/');
    if (slash != std::string::npos) {
        const auto dir = config.otaStatusFile.substr(0, slash);
        std::string current;
        for (const auto ch : dir) {
            current += ch;
            if (ch == '/' && current.size() > 1) {
                (void)::mkdir(current.c_str(), 0755);
            }
        }
        if (!current.empty()) {
            (void)::mkdir(current.c_str(), 0755);
        }
    }
#endif

    std::ofstream output(config.otaStatusFile, std::ios::app);
    if (!output.is_open()) {
        return;
    }
    output << otaStatusLine(status) << "\n";
}

// ---- Maintenance credential (per device, salted PBKDF2-HMAC-SHA256) ----------------------
//
// The wire protocol is unchanged: clients send passwordSha256 = hex(SHA-256(password)).
// The device never stores that value; it stores PBKDF2-HMAC-SHA256(passwordSha256, salt).

constexpr int kCredentialDefaultIterations = 120000;
constexpr int kCredentialMinIterations = 10000;
constexpr int kCredentialMaxIterations = 5000000;

class MaintenanceCrypto {
public:
    static const MaintenanceCrypto& instance() {
        static const MaintenanceCrypto crypto;
        return crypto;
    }

    bool available() const {
        return pbkdf2_ != nullptr && sha256Md_ != nullptr && sha256_ != nullptr;
    }

    bool pbkdf2(const std::string& secret, const std::string& salt, int iterations, std::string* output) const {
        if (!available()) {
            return false;
        }
        unsigned char derived[32] = {};
        const auto* digest = sha256Md_();
        if (digest == nullptr ||
            pbkdf2_(secret.data(), static_cast<int>(secret.size()),
                    reinterpret_cast<const unsigned char*>(salt.data()), static_cast<int>(salt.size()),
                    iterations, digest, static_cast<int>(sizeof(derived)), derived) != 1) {
            return false;
        }
        *output = std::string(reinterpret_cast<const char*>(derived), sizeof(derived));
        return true;
    }

    bool sha256(const std::string& input, std::string* output) const {
        if (!available()) {
            return false;
        }
        unsigned char digest[32] = {};
        if (sha256_(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest) == nullptr) {
            return false;
        }
        *output = std::string(reinterpret_cast<const char*>(digest), sizeof(digest));
        return true;
    }

private:
    using Pbkdf2Function = int (*)(const char*, int, const unsigned char*, int, int, const void*, int, unsigned char*);
    using DigestFunction = const void* (*)();
    using Sha256Function = unsigned char* (*)(const unsigned char*, std::size_t, unsigned char*);

    MaintenanceCrypto() {
#ifndef _WIN32
        // Same system libcrypto ABI families already dlopened by the MQTT TLS transport.
        for (const auto* name : {"libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so"}) {
            library_ = ::dlopen(name, RTLD_NOW | RTLD_LOCAL);
            if (library_ == nullptr) {
                continue;
            }
            pbkdf2_ = reinterpret_cast<Pbkdf2Function>(::dlsym(library_, "PKCS5_PBKDF2_HMAC"));
            sha256Md_ = reinterpret_cast<DigestFunction>(::dlsym(library_, "EVP_sha256"));
            sha256_ = reinterpret_cast<Sha256Function>(::dlsym(library_, "SHA256"));
            if (available()) {
                return;
            }
            ::dlclose(library_);
            library_ = nullptr;
            pbkdf2_ = nullptr;
            sha256Md_ = nullptr;
            sha256_ = nullptr;
        }
#endif
    }

    void* library_ = nullptr;
    Pbkdf2Function pbkdf2_ = nullptr;
    DigestFunction sha256Md_ = nullptr;
    Sha256Function sha256_ = nullptr;
};

std::string toHex(const std::string& bytes) {
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto ch : bytes) {
        const auto byte = static_cast<unsigned char>(ch);
        out.push_back(hex[byte >> 4]);
        out.push_back(hex[byte & 0x0f]);
    }
    return out;
}

bool fromHexString(const std::string& text, std::string* output) {
    if (text.size() % 2 != 0) {
        return false;
    }
    std::string bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const auto value = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
        };
        const int high = value(text[i]);
        const int low = value(text[i + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        bytes.push_back(static_cast<char>((high << 4) | low));
    }
    *output = std::move(bytes);
    return true;
}

std::string normalizedPasswordSha256(const std::string& value) {
    auto normalized = trim(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    std::string ignored;
    return normalized.size() == 64 && fromHexString(normalized, &ignored) ? normalized : std::string();
}

struct StoredCredential {
    int iterations = 0;
    std::string salt;
    std::string hashHex;
};

bool loadStoredCredential(const SystemMonitorDirectMaintenanceConfig& config, StoredCredential* credential) {
    if (config.credentialFile.empty()) {
        return false;
    }
    const auto text = readFile(config.credentialFile);
    if (text.empty() || jsonString(text, "kdf") != "pbkdf2-hmac-sha256") {
        return false;
    }
    StoredCredential loaded;
    loaded.iterations = jsonInt(text, "iterations", 0);
    loaded.hashHex = trim(jsonString(text, "hash"));
    if (loaded.iterations < kCredentialMinIterations || loaded.iterations > kCredentialMaxIterations ||
        loaded.hashHex.size() != 64 || !fromHexString(trim(jsonString(text, "salt")), &loaded.salt) ||
        loaded.salt.size() < 16) {
        return false;
    }
    *credential = std::move(loaded);
    return true;
}

bool credentialProvisionedFor(const SystemMonitorDirectMaintenanceConfig& config) {
    StoredCredential credential;
    return loadStoredCredential(config, &credential) && MaintenanceCrypto::instance().available();
}

bool verifyPasswordSha256For(const SystemMonitorDirectMaintenanceConfig& config, const std::string& provided) {
    const auto normalized = normalizedPasswordSha256(provided);
    if (normalized.empty()) {
        return false;
    }
    if (config.allowLegacyFixedPassword && constantTimeEquals(normalized, kFixedMaintenancePasswordSha256)) {
        return true;
    }
    StoredCredential credential;
    if (!loadStoredCredential(config, &credential)) {
        return false;
    }
    std::string derived;
    if (!MaintenanceCrypto::instance().pbkdf2(normalized, credential.salt, credential.iterations, &derived)) {
        return false;
    }
    std::string expected = credential.hashHex;
    std::transform(expected.begin(), expected.end(), expected.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return constantTimeEquals(toHex(derived), expected);
}

// Per-client lockout after repeated failures (the server loop is single threaded, the mutex
// keeps the helpers safe for tests and future callers).
struct AuthFailureState {
    int failures = 0;
    std::int64_t lockedUntilMs = 0;
    std::int64_t lastFailureMs = 0;
};

std::mutex g_authFailuresMutex;
std::map<std::string, AuthFailureState> g_authFailures;
thread_local bool tl_requestAuthorized = false;

bool clientLockedOut(const SystemMonitorDirectMaintenanceConfig& config, const std::string& clientKey, std::int64_t now) {
    std::lock_guard<std::mutex> lock(g_authFailuresMutex);
    const auto it = g_authFailures.find(clientKey);
    if (it == g_authFailures.end()) {
        return false;
    }
    if (it->second.lockedUntilMs > now) {
        return true;
    }
    if (now - it->second.lastFailureMs > static_cast<std::int64_t>(config.authLockoutSec) * 1000) {
        g_authFailures.erase(it);
    }
    return false;
}

void recordAuthResult(
    const SystemMonitorDirectMaintenanceConfig& config,
    const std::string& clientKey,
    bool success,
    std::int64_t now
) {
    std::lock_guard<std::mutex> lock(g_authFailuresMutex);
    if (success) {
        g_authFailures.erase(clientKey);
        return;
    }
    if (g_authFailures.size() >= 1024 && g_authFailures.find(clientKey) == g_authFailures.end()) {
        for (auto it = g_authFailures.begin(); it != g_authFailures.end();) {
            it = it->second.lockedUntilMs > now ? std::next(it) : g_authFailures.erase(it);
        }
    }
    auto& state = g_authFailures[clientKey];
    state.lastFailureMs = now;
    if (++state.failures >= std::max(1, config.maxAuthFailures)) {
        state.failures = 0;
        state.lockedUntilMs = now + static_cast<std::int64_t>(config.authLockoutSec) * 1000;
        std::cerr << "SystemMonitor direct maintenance locked client " << clientKey
                  << " for " << config.authLockoutSec << "s after repeated authentication failures" << std::endl;
    }
}

bool maintenancePasswordAccepted(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body) {
    (void)config;
    (void)body;
    // Set by authorizeSensitiveRequest() for the request being handled.
    return tl_requestAuthorized;
}

void collectConfigFilesFromAppConfig(std::vector<std::string>& files, const std::string& appConfigPath) {
    if (appConfigPath.empty()) {
        return;
    }
    addUniquePath(files, appConfigPath);
    for (const auto& sibling : discoverSiblingAppConfigFiles(appConfigPath)) {
        addUniquePath(files, sibling);
        try {
            const auto siblingApp = edge_gateway::ConfigLoader::loadAppConfigFromFile(sibling);
            addUniquePath(files, siblingApp.identityConfigFile);
            for (const auto& file : siblingApp.deviceConfigFiles) {
                addUniquePath(files, file);
            }
        } catch (...) {
            // A malformed unrelated sibling must not block export of the active project.
        }
    }

    const auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(appConfigPath);
    addUniquePath(files, appConfig.identityConfigFile);
    for (const auto& file : appConfig.deviceConfigFiles) {
        addUniquePath(files, file);
    }
}

bool endsWithIgnoreCase(const std::string& value, const std::string& suffix) {
    if (value.size() < suffix.size()) {
        return false;
    }
    return std::equal(suffix.rbegin(), suffix.rend(), value.rbegin(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
}

bool isKyEmsSnapshotFile(const std::string& path) {
    return endsWithIgnoreCase(path, ".ui") ||
           endsWithIgnoreCase(path, ".qrc") ||
           endsWithIgnoreCase(path, ".xml") ||
           endsWithIgnoreCase(path, ".json") ||
           endsWithIgnoreCase(path, ".csv") ||
           endsWithIgnoreCase(path, ".png") ||
           endsWithIgnoreCase(path, ".jpg") ||
           endsWithIgnoreCase(path, ".jpeg") ||
           endsWithIgnoreCase(path, ".bmp") ||
           endsWithIgnoreCase(path, ".gif") ||
           endsWithIgnoreCase(path, ".webp") ||
           endsWithIgnoreCase(path, ".ico") ||
           endsWithIgnoreCase(path, ".svg") ||
           endsWithIgnoreCase(path, ".ttf") ||
           endsWithIgnoreCase(path, ".otf");
}

bool isRuntimeLogicSnapshotFile(const std::string& path) {
    auto normalized = path;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    return normalized.find("/config/runtime/logic/") != std::string::npos &&
           endsWithIgnoreCase(normalized, ".json");
}

std::vector<std::string> logicRootsFromConfigFiles(const std::vector<std::string>& configFiles) {
    std::vector<std::string> roots;
    for (const auto& path : configFiles) {
        auto normalized = path;
        std::replace(normalized.begin(), normalized.end(), '\\', '/');
        const auto marker = normalized.find("/config/runtime/");
        if (marker == std::string::npos) {
            continue;
        }
        addUniquePath(roots, normalized.substr(0, marker) + "/config/runtime/logic");
    }
    return roots;
}

bool isBase64SnapshotFile(const std::string& path) {
    return (path.find("/ky-ems/") != std::string::npos ||
            path.find("\\ky-ems\\") != std::string::npos) &&
           isKyEmsSnapshotFile(path);
}

std::string normalizeDirectoryPath(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

bool isPathInsideDirectory(const std::string& path, const std::string& directory) {
    const auto normalizedPath = normalizeDirectoryPath(path);
    const auto normalizedDirectory = normalizeDirectoryPath(directory);
    return normalizedPath.size() > normalizedDirectory.size() &&
           normalizedPath.compare(0, normalizedDirectory.size(), normalizedDirectory) == 0 &&
           normalizedPath[normalizedDirectory.size()] == '/';
}

bool isScadaAssetFile(const std::string& path, const std::string& projectDirectory) {
    return isPathInsideDirectory(path, normalizeDirectoryPath(projectDirectory) + "/assets");
}

std::string kyEmsHomeFromConfig(const SystemMonitorDirectMaintenanceConfig& config) {
    try {
        const auto appText = readFile(config.appConfigFile);
        const auto localDisplayPos = appText.find("\"localDisplay\"");
        if (localDisplayPos != std::string::npos) {
            const auto qtRuntimePos = appText.find("\"qtRuntime\"", localDisplayPos);
            if (qtRuntimePos != std::string::npos) {
                const auto home = jsonStringAfter(appText, "home", qtRuntimePos);
                if (!home.empty()) {
                    return home;
                }
            }
        }
    } catch (...) {
        // localDisplay 未配置时回落到生产默认目录。
    }
    return "/opt/modbus-gateway/ky-ems";
}

template <typename IncludeFile>
void collectFilesRecursive(
    std::vector<std::string>& files,
    const std::string& root,
    IncludeFile includeFile
) {
#ifndef _WIN32
    DIR* handle = ::opendir(root.c_str());
    if (handle == nullptr) {
        return;
    }
    while (auto* entry = ::readdir(handle)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        const auto path = root + "/" + name;
        struct stat st {};
        if (::stat(path.c_str(), &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            collectFilesRecursive(files, path, includeFile);
        } else if (S_ISREG(st.st_mode) && includeFile(path)) {
            addUniquePath(files, path);
        }
    }
    ::closedir(handle);
#else
    (void)files;
    (void)root;
    (void)includeFile;
#endif
}

template <typename IncludeFile>
void collectScadaFilesRecursive(
    std::vector<std::string>& files,
    const std::string& root,
    IncludeFile includeFile
) {
#ifndef _WIN32
    DIR* handle = ::opendir(root.c_str());
    if (handle == nullptr) {
        return;
    }
    while (auto* entry = ::readdir(handle)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        const auto path = root + "/" + name;
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            collectScadaFilesRecursive(files, path, includeFile);
        } else if (S_ISREG(st.st_mode) && includeFile(path)) {
            addUniquePath(files, path);
        }
    }
    ::closedir(handle);
#else
    (void)files;
    (void)root;
    (void)includeFile;
#endif
}

std::vector<std::string> collectScadaSnapshotFiles(const std::string& projectDirectory) {
    std::vector<std::string> files;
    const auto root = normalizeDirectoryPath(projectDirectory);
    const char* metadataFiles[] = {
        "manifest.json",
        "topology.json",
        "nodes.json",
        "tags.json",
        "runtime-map.json",
        "symbols.json",
        "alarms.json",
        "trends.json",
        "permissions.json",
        "checksums.json"
    };
    for (const auto* name : metadataFiles) {
        const auto path = root + "/" + name;
        if (isRegularFile(path)) {
            addUniquePath(files, path);
        }
    }
    collectScadaFilesRecursive(files, root + "/screens", [](const std::string& path) {
        return endsWithIgnoreCase(path, ".json");
    });
    collectScadaFilesRecursive(files, root + "/assets", [](const std::string&) {
        return true;
    });
    std::sort(files.begin(), files.end());
    return files;
}

std::vector<std::string> collectConfigSnapshotFiles(const SystemMonitorDirectMaintenanceConfig& config) {
    std::vector<std::string> files;
    addUniquePath(files, config.identityConfigFile);
    collectConfigFilesFromAppConfig(files, config.appConfigFile);
    collectConfigFilesFromAppConfig(files, config.otaAppConfigFile);
    const auto referencedByConfigs = files;
    for (const auto& path : referencedByConfigs) {
        if (!isRegularFile(path)) {
            continue;
        }
        try {
            const auto deviceConfig = edge_gateway::ConfigLoader::loadFromText(readFile(path));
            const auto reference = deviceConfig.protocol.standardPointsFile;
            if (reference.empty()) {
                continue;
            }
            if (isRegularFile(reference)) {
                addUniquePath(files, reference);
                continue;
            }

            const auto separator = path.find_last_of("/\\");
            auto base = separator == std::string::npos ? std::string(".") : path.substr(0, separator);
            for (int level = 0; level < 6; ++level) {
                const auto candidate = base + "/" + reference;
                if (isRegularFile(candidate)) {
                    addUniquePath(files, candidate);
                    break;
                }
                base += "/..";
            }
        } catch (...) {
            // App、identity 等非设备配置不包含标准点表引用，不影响快照收集。
        }
    }
    for (const auto& logicRoot : logicRootsFromConfigFiles(files)) {
        collectFilesRecursive(files, logicRoot, [](const std::string& path) {
            return isRuntimeLogicSnapshotFile(path);
        });
    }
    const auto kyEmsHome = kyEmsHomeFromConfig(config);
    collectFilesRecursive(files, kyEmsHome, [](const std::string& path) {
        return isKyEmsSnapshotFile(path);
    });
    return files;
}

bool startsWith(const std::string& value, const std::string& prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool containsPathSegment(const std::string& path, const std::string& segment) {
    return path.find(segment) != std::string::npos;
}

std::string baseNameOf(const std::string& path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

std::string readRequiredFile(const std::string& path) {
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        throw std::runtime_error("failed to open file: " + path);
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

int makeDir(const std::string& path) {
#ifndef _WIN32
    return ::mkdir(path.c_str(), 0755);
#else
    (void)path;
    return 0;
#endif
}

std::string parentDirectory(const std::string& path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? std::string() : path.substr(0, pos);
}

void ensureDirectory(const std::string& path) {
    if (path.empty()) {
        return;
    }
    std::string current;
    std::size_t cursor = 0;
    if (path.front() == '/' || path.front() == '\\') {
        current = path.substr(0, 1);
        cursor = 1;
    }
    while (cursor <= path.size()) {
        const auto next = path.find_first_of("/\\", cursor);
        const auto part = path.substr(cursor, next == std::string::npos ? std::string::npos : next - cursor);
        if (!part.empty()) {
            if (!current.empty() && current.back() != '/' && current.back() != '\\') {
                current += "/";
            }
            current += part;
            if (makeDir(current) != 0 && errno != EEXIST) {
                throw std::runtime_error("failed to create directory: " + current);
            }
        }
        if (next == std::string::npos) {
            break;
        }
        cursor = next + 1;
    }
}

void writeTextFileAtomically(const std::string& path, const std::string& content) {
    ensureDirectory(parentDirectory(path));
    // Checked write + fsync + rename (a full disk must never truncate a live config).
    edge_gateway::system_monitor_config_safety::writeFileAtomically(path, content, true);
}

std::string backupFileIfExistsWithPath(const std::string& path) {
    if (!isRegularFile(path)) {
        return std::string();
    }
    const auto backupPath = path + ".bak." + std::to_string(nowMs());
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    std::ofstream output(backupPath.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    if (!input.is_open() || !output.is_open()) {
        throw std::runtime_error("failed to create backup for: " + path);
    }
    output << input.rdbuf();
    output.close();
    if (!output) {
        throw std::runtime_error("failed to write backup for: " + path);
    }
    edge_gateway::system_monitor_config_safety::pruneBackups(
        path,
        edge_gateway::system_monitor_config_safety::kConfigBackupsToKeep
    );
    return backupPath;
}

void backupFileIfExists(const std::string& path) {
    (void)backupFileIfExistsWithPath(path);
}

std::string latestBackupPathFor(const std::string& path) {
    const auto dir = dirnameOf(path);
    const auto base = baseNameOf(path);
    const auto prefix = base + ".bak.";
    std::string bestName;
#ifndef _WIN32
    DIR* handle = ::opendir(dir.c_str());
    if (handle == nullptr) {
        return std::string();
    }
    while (auto* entry = ::readdir(handle)) {
        const std::string name = entry->d_name;
        if (startsWith(name, prefix) && (bestName.empty() || name > bestName)) {
            bestName = name;
        }
    }
    ::closedir(handle);
#else
    (void)prefix;
#endif
    if (bestName.empty()) {
        return std::string();
    }
    return dir == "." ? bestName : dir + "/" + bestName;
}

bool isAllowedConfigPath(const SystemMonitorDirectMaintenanceConfig& config, const std::string& path) {
    if (path.empty() || path.find("..") != std::string::npos) {
        return false;
    }
    const auto allowed = collectConfigSnapshotFiles(config);
    return std::find(allowed.begin(), allowed.end(), path) != allowed.end();
}

void validateConfigContentForPath(const SystemMonitorDirectMaintenanceConfig& config, const std::string& path, const std::string& content) {
    const auto normalized = path;
    const auto name = baseNameOf(path);
    if (containsPathSegment(normalized, "/ky-ems/") && isKyEmsSnapshotFile(path)) {
        edge_gateway::system_monitor_config_safety::validateKyEmsFile(path, content);
        return;
    }
    if (isRuntimeLogicSnapshotFile(path)) {
        (void)edge_gateway::json::JsonParser(content, 64, 4000000).parse();
        const auto valuePos = skipWhitespace(content, 0);
        if (valuePos == std::string::npos || valuePos >= content.size() || content[valuePos] != '{') {
            throw std::runtime_error("runtime logic config must be a JSON object: " + path);
        }
        const auto objectEnd = findMatchingJsonToken(content, valuePos, '{', '}');
        if (objectEnd == std::string::npos) {
            throw std::runtime_error("runtime logic config JSON is malformed: " + path);
        }
        const auto trailing = skipWhitespace(content, objectEnd + 1);
        if (trailing != std::string::npos && trailing < content.size()) {
            throw std::runtime_error("runtime logic config has trailing content: " + path);
        }
        return;
    }
    if (containsPathSegment(normalized, "/devices/")) {
        (void)edge_gateway::ConfigLoader::loadFromText(content);
        return;
    }

    const auto tempPath = path + ".validate." + std::to_string(nowMs());
    writeTextFileAtomically(tempPath, content);
    try {
        if (path == config.identityConfigFile || name == "device_identity.json") {
            (void)edge_gateway::ConfigLoader::loadDeviceIdentityFromFile(tempPath);
        } else if (path == config.appConfigFile ||
                   path == config.otaAppConfigFile ||
                   containsPathSegment(normalized, "/apps/")) {
            const auto candidate = edge_gateway::ConfigLoader::loadAppConfigFromFile(tempPath);
            edge_gateway::system_monitor_config_safety::rejectRemoteCameraCommandChange(candidate, path);
        } else {
            (void)edge_gateway::ConfigLoader::loadFromText(content);
            if (content.find("\"cameraService\"") != std::string::npos) {
                const auto candidate = edge_gateway::ConfigLoader::loadAppConfigFromFile(tempPath);
                edge_gateway::system_monitor_config_safety::rejectRemoteCameraCommandChange(candidate, path);
            }
        }
    } catch (...) {
        std::remove(tempPath.c_str());
        throw;
    }
    std::remove(tempPath.c_str());
}

std::size_t skipWhitespace(const std::string& text, std::size_t pos) {
    while (pos < text.size() && std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
        ++pos;
    }
    return pos;
}

std::size_t skipJsonString(const std::string& text, std::size_t pos) {
    if (pos >= text.size() || text[pos] != '"') {
        return std::string::npos;
    }
    ++pos;
    while (pos < text.size()) {
        const char ch = text[pos++];
        if (ch == '"') {
            return pos;
        }
        if (ch == '\\' && pos < text.size()) {
            ++pos;
        }
    }
    return std::string::npos;
}

std::size_t findMatchingJsonToken(const std::string& text, std::size_t begin, char openToken, char closeToken) {
    if (begin >= text.size() || text[begin] != openToken) {
        return std::string::npos;
    }
    int depth = 0;
    for (std::size_t pos = begin; pos < text.size();) {
        if (text[pos] == '"') {
            pos = skipJsonString(text, pos);
            if (pos == std::string::npos) {
                return std::string::npos;
            }
            continue;
        }
        if (text[pos] == openToken) {
            ++depth;
        } else if (text[pos] == closeToken) {
            --depth;
            if (depth == 0) {
                return pos;
            }
        }
        ++pos;
    }
    return std::string::npos;
}

std::vector<ConfigApplyFile> parseConfigApplyFiles(const std::string& body) {
    const auto filesPos = findJsonValue(body, "files");
    auto pos = skipWhitespace(body, filesPos);
    if (pos == std::string::npos || pos >= body.size() || body[pos] != '[') {
        throw std::runtime_error("config apply files array is required");
    }
    const auto arrayEnd = findMatchingJsonToken(body, pos, '[', ']');
    if (arrayEnd == std::string::npos) {
        throw std::runtime_error("config apply files array is malformed");
    }

    std::vector<ConfigApplyFile> files;
    ++pos;
    while (pos < arrayEnd) {
        pos = skipWhitespace(body, pos);
        if (pos >= arrayEnd) {
            break;
        }
        if (body[pos] == ',') {
            ++pos;
            continue;
        }
        if (body[pos] != '{') {
            throw std::runtime_error("config apply file item must be object");
        }
        const auto objectEnd = findMatchingJsonToken(body, pos, '{', '}');
        if (objectEnd == std::string::npos || objectEnd > arrayEnd) {
            throw std::runtime_error("config apply file item is malformed");
        }
        const auto objectText = body.substr(pos, objectEnd - pos + 1);
        ConfigApplyFile file;
        file.path = jsonString(objectText, "path");
        file.content = jsonString(objectText, "content");
        file.encoding = jsonString(objectText, "encoding", "utf8");
        if (file.encoding == "base64") {
            file.content = base64Decode(file.content);
        }
        if (file.path.empty()) {
            throw std::runtime_error("config apply file path is required");
        }
        if (file.content.size() > kMaxConfigSnapshotFileBytes) {
            throw std::runtime_error("config apply file is too large: " + file.path);
        }
        files.push_back(std::move(file));
        if (files.size() > kMaxConfigApplyFiles) {
            throw std::runtime_error("too many config apply files");
        }
        pos = objectEnd + 1;
    }
    if (files.empty()) {
        throw std::runtime_error("config apply files cannot be empty");
    }
    return files;
}

std::vector<DirectControlCommand> parseBatchControlCommands(const std::string& body) {
    const auto commandsPos = findJsonValue(body, "commands");
    auto pos = skipWhitespace(body, commandsPos);
    if (pos == std::string::npos || pos >= body.size() || body[pos] != '[') {
        throw std::runtime_error("batch control commands array is required");
    }
    const auto arrayEnd = findMatchingJsonToken(body, pos, '[', ']');
    if (arrayEnd == std::string::npos) {
        throw std::runtime_error("batch control commands array is malformed");
    }

    std::vector<DirectControlCommand> commands;
    ++pos;
    while (pos < arrayEnd) {
        pos = skipWhitespace(body, pos);
        if (pos >= arrayEnd) {
            break;
        }
        if (body[pos] == ',') {
            ++pos;
            continue;
        }
        if (body[pos] != '{') {
            throw std::runtime_error("batch control command item must be object");
        }
        const auto objectEnd = findMatchingJsonToken(body, pos, '{', '}');
        if (objectEnd == std::string::npos || objectEnd > arrayEnd) {
            throw std::runtime_error("batch control command item is malformed");
        }
        const auto objectText = body.substr(pos, objectEnd - pos + 1);
        DirectControlCommand command;
        command.cmdId = jsonString(objectText, "cmdId");
        command.meterCode = jsonString(objectText, "meterCode");
        command.pointCode = jsonString(objectText, "pointCode");
        const auto rawIndex = jsonUint64(objectText, "index", 0);
        if (rawIndex == 0 || rawIndex > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("batch control command index is required");
        }
        command.index = static_cast<std::uint32_t>(rawIndex);
        if (!tryJsonDouble(objectText, "value", &command.value)) {
            throw std::runtime_error("batch control command value is required");
        }
        command.source = jsonString(objectText, "source", "system-monitor-direct-maintenance");
        command.ts = static_cast<std::int64_t>(jsonUint64(objectText, "ts", static_cast<std::uint64_t>(nowMs())));
        command.highPriority = jsonBool(objectText, "highPriority", false) ||
            jsonBool(objectText, "priority", false) ||
            jsonBool(objectText, "priorityControl", false);
        if (findJsonValue(objectText, "cmdId") == std::string::npos) {
            std::random_device random;
            std::ostringstream id;
            id << "DIRECT_" << std::hex << std::setfill('0');
            for (int part = 0; part < 4; ++part) id << std::setw(8) << random();
            command.cmdId = id.str();
        }
        edge_gateway::validateControlCommandId(command.cmdId);
        commands.push_back(std::move(command));
        if (commands.size() > kMaxBatchControlCommands) {
            throw std::runtime_error("too many batch control commands");
        }
        pos = objectEnd + 1;
    }
    if (commands.empty()) {
        throw std::runtime_error("batch control commands cannot be empty");
    }
    return commands;
}

std::string runShellCommand(const std::string& command, int* exitCode = nullptr, std::size_t maxOutputBytes = 0) {
    std::string output;
    bool truncated = false;
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) {
        if (exitCode != nullptr) {
            *exitCode = -1;
        }
        return output;
    }
    char buffer[512];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        const std::size_t chunkSize = std::strlen(buffer);
        if (maxOutputBytes == 0) {
            output.append(buffer, chunkSize);
            continue;
        }
        if (output.size() < maxOutputBytes) {
            const auto remaining = maxOutputBytes - output.size();
            output.append(buffer, std::min(remaining, chunkSize));
            if (chunkSize > remaining) {
                truncated = true;
            }
        } else if (chunkSize > 0) {
            truncated = true;
        }
    }
    const int rc = pclose(pipe);
    if (exitCode != nullptr) {
#ifndef _WIN32
        *exitCode = WIFEXITED(rc) ? WEXITSTATUS(rc) : rc;
#else
        *exitCode = rc;
#endif
    }
    if (truncated) {
        output += "\n[truncated]";
    }
    return output;
}

bool isSafeSystemdUnitName(const std::string& value) {
    if (value.empty() || value.size() > 128) {
        return false;
    }
    const std::string suffix = ".service";
    if (value.size() <= suffix.size() ||
        value.compare(value.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return false;
    }
    for (const auto ch : value) {
        const bool ok = std::isalnum(static_cast<unsigned char>(ch)) != 0 ||
            ch == '_' || ch == '-' || ch == '.' || ch == '@' || ch == ':';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool readCpuCounters(std::uint64_t* total, std::uint64_t* idleTotal) {
    std::ifstream stat("/proc/stat");
    std::string label;
    std::uint64_t user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    if (!(stat >> label >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal)) {
        return false;
    }
    *total = user + nice + system + idle + iowait + irq + softirq + steal;
    *idleTotal = idle + iowait;
    return true;
}

double cpuUsagePercent() {
    std::uint64_t total1 = 0, idle1 = 0, total2 = 0, idle2 = 0;
    if (!readCpuCounters(&total1, &idle1)) {
        return 0.0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!readCpuCounters(&total2, &idle2) || total2 <= total1) {
        return 0.0;
    }
    const auto totalDiff = total2 - total1;
    const auto idleDiff = idle2 >= idle1 ? idle2 - idle1 : 0;
    return totalDiff == 0 ? 0.0 : 100.0 * static_cast<double>(totalDiff - idleDiff) / static_cast<double>(totalDiff);
}

int countProcesses() {
    int count = 0;
#ifndef _WIN32
    DIR* dir = opendir("/proc");
    if (dir == nullptr) {
        return 0;
    }
    while (const auto* entry = readdir(dir)) {
        if (entry->d_name == nullptr || entry->d_name[0] == '\0') {
            continue;
        }
        bool numeric = true;
        for (const char* p = entry->d_name; *p != '\0'; ++p) {
            if (*p < '0' || *p > '9') {
                numeric = false;
                break;
            }
        }
        if (numeric) {
            ++count;
        }
    }
    closedir(dir);
#endif
    return count;
}

double memUsagePercent() {
    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    std::uint64_t totalMem = 0, availMem = 0;
    while (meminfo >> key) {
        std::uint64_t value = 0;
        meminfo >> value;
        if (key == "MemTotal:") {
            totalMem = value;
        } else if (key == "MemAvailable:") {
            availMem = value;
        }
        meminfo.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    if (totalMem == 0 || availMem > totalMem) {
        return 0.0;
    }
    return 100.0 * static_cast<double>(totalMem - availMem) / static_cast<double>(totalMem);
}

double diskUsagePercent() {
#ifndef _WIN32
    struct statvfs vfs {};
    if (statvfs("/", &vfs) != 0 || vfs.f_blocks == 0) {
        return 0.0;
    }
    const auto used = vfs.f_blocks - vfs.f_bavail;
    return 100.0 * static_cast<double>(used) / static_cast<double>(vfs.f_blocks);
#else
    return 0.0;
#endif
}

double load1Value() {
    std::ifstream loadavg("/proc/loadavg");
    double load1 = 0.0;
    if (loadavg) {
        loadavg >> load1;
    }
    return load1;
}

std::string serviceState(const std::string& service) {
    if (!isSafeSystemdUnitName(service)) {
        return "unknown";
    }
    int exitCode = 0;
    auto state = trim(runShellCommand("systemctl is-active " + service + " 2>/dev/null", &exitCode, 256));
    if (state.empty()) {
        state = exitCode == 0 ? "active" : "unknown";
    }
    return state;
}

std::string systemStatusJson(const SystemMonitorDirectMaintenanceConfig& config) {
    const auto identity = loadIdentity(config.identityConfigFile);
    auto machineCode = identity.machineCode;
    if (machineCode.empty()) {
        try {
            const auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.appConfigFile);
            machineCode = appConfig.mqtt.clientId;
        } catch (...) {
        }
    }

    const std::vector<std::string> services = {
        "gateway-services.service",
        "mqtt-driver@mqtt-service.service",
        "system-monitor@monitor-service.service",
        "compute-engine@mqtt-service.service",
        "event-engine@mqtt-service.service"
    };

    std::ostringstream out;
    out << "{\"machineCode\":\"" << jsonEscape(machineCode)
        << "\",\"cpuUsage\":" << cpuUsagePercent()
        << ",\"memUsage\":" << memUsagePercent()
        << ",\"diskUsage\":" << diskUsagePercent()
        << ",\"load1\":" << load1Value()
        << ",\"processCount\":" << countProcesses()
        << ",\"cellular\":{"
        << "\"enabled\":false,\"present\":false,\"registered\":false,\"connected\":false,\"simReady\":false,\"toolsAvailable\":false"
        << ",\"operator\":\"\",\"accessTech\":\"\",\"interfaceName\":\"\",\"ipAddress\":\"\",\"gateway\":\"\",\"dns\":\"\""
        << ",\"simStatus\":\"\",\"imei\":\"\",\"imsi\":\"\",\"iccid\":\"\",\"modemDevice\":\"\",\"lastError\":\"\""
        << ",\"signalPercent\":-1,\"rssiDbm\":0,\"rsrpDbm\":0,\"rsrqDb\":0,\"sinrDb\":0"
        << ",\"rxBytes\":0,\"txBytes\":0,\"rxRateBps\":0,\"txRateBps\":0,\"ts\":" << nowMs() << "}"
        << ",\"services\":[";
    for (std::size_t i = 0; i < services.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "{\"name\":\"" << jsonEscape(services[i])
            << "\",\"state\":\"" << jsonEscape(serviceState(services[i]))
            << "\",\"message\":\"\"}";
    }
    out << "],\"ts\":" << nowMs() << "}";
    return out.str();
}

std::string directDiagShellCommand(const std::string& command, const std::string& service, int tailLines) {
    std::string shellCommand;
    if (command == "uptime") {
        shellCommand = "uptime 2>&1";
    } else if (command == "free_m") {
        shellCommand = "free -m 2>&1";
    } else if (command == "df_root") {
        shellCommand = "df -h / 2>&1";
    } else if (command == "top_once") {
        shellCommand = "top -b -n 1 2>&1";
    } else if (command == "ps_gateway") {
        shellCommand = "ps | grep -E 'ModbusRtu|Dlt645Driver|MqttDriver|EventEngine|SystemMonitor|SystemMonitor direct maintenance' 2>&1";
    } else if (command == "journal_tail") {
        const int boundedLines = std::max(1, std::min(500, tailLines));
        shellCommand = "journalctl -n " + std::to_string(boundedLines) + " --no-pager 2>&1";
    } else if (command == "systemctl_status") {
        if (!isSafeSystemdUnitName(service)) {
            throw std::runtime_error("invalid service name");
        }
        shellCommand = "systemctl status " + service + " --no-pager 2>&1";
    } else if (command == "cellular_status") {
        shellCommand =
            "sh -c 'echo \"# network interfaces\"; ip -br addr 2>&1 || true; "
            "echo; echo \"# route\"; ip route 2>&1 || true; "
            "echo; echo \"# dns\"; cat /etc/resolv.conf 2>&1 || true; "
            "echo; echo \"# modem devices\"; ls -l /dev/ttyUSB* /dev/cdc-wdm* 2>/dev/null || true; "
            "echo; echo \"# traffic\"; cat /proc/net/dev 2>&1 || true'";
    } else {
        throw std::runtime_error("unsupported diag command");
    }
    return shellCommand;
}

struct DirectDiagRecord {
    std::string command;
    std::string arg;
    std::string operatorName;
    std::string reply;
    std::chrono::steady_clock::time_point expiresAt;
};

struct DirectDiagState {
    std::mutex mutex;
    edge_gateway::DiagnosticProcess process;
    std::map<std::string, DirectDiagRecord> replies;
    std::string identityPath;
    std::string machineCode;
#ifdef EDGE_DIAGNOSTIC_PROCESS_TEST_HOOKS
    bool signalLeaderForTest = false;
#endif
};

DirectDiagState& directDiagState() {
    static DirectDiagState state;
    return state;
}

void pollDirectDiagOwner() {
    auto& state = directDiagState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.process.active()) state.process.poll();
}

std::string directDiagReplyJson(const std::string& cmdId, const std::string& machineCode,
    const std::string& operatorName, const std::string& command, const std::string& arg, std::int64_t requestTs,
    const edge_gateway::DiagnosticProcessResult& result, const std::string& reason, bool cleanupConfirmed) {
    std::ostringstream out;
    out << "{\"cmdId\":\"" << jsonEscape(cmdId)
        << "\",\"machineCode\":\"" << jsonEscape(machineCode)
        << "\",\"operator\":\"" << jsonEscape(operatorName)
        << "\",\"command\":\"" << jsonEscape(command)
        << "\",\"arg\":\"" << jsonEscape(arg)
        << "\",\"success\":" << (result.exitCode == 0 && cleanupConfirmed ? "true" : "false")
        << ",\"exitCode\":" << result.exitCode
        << ",\"reason\":\"" << reason << "\",\"signal\":" << result.signal
        << ",\"timedOut\":" << (result.timedOut ? "true" : "false")
        << ",\"cleanupConfirmed\":" << (cleanupConfirmed ? "true" : "false")
        << ",\"truncated\":" << (result.truncated ? "true" : "false")
        << ",\"stdout\":\"" << edge_gateway::escapeDiagnosticOutputJson(result.output)
        << "\",\"stderr\":\"\""
        << ",\"requestTs\":" << requestTs
        << ",\"ts\":" << nowMs() << "}";
    return out.str();
}

struct DirectDiagResponse {
    int status;
    std::string body;
};

DirectDiagResponse diagResponseJson(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body) {
    if (!maintenancePasswordAccepted(config, body)) {
        throw std::runtime_error("invalid maintenance password");
    }
    const auto command = jsonString(body, "command");
    auto cmdId = jsonString(body, "cmdId");
    if (cmdId.empty()) {
        std::random_device random;
        std::ostringstream generated;
        generated << "DIAG_" << std::hex << std::setfill('0');
        for (int part = 0; part < 4; ++part) generated << std::setw(8) << random();
        cmdId = generated.str();
    }
    const auto requestedMachineCode = jsonString(body, "machineCode");
    const auto operatorName = jsonString(body, "operator");
    const auto service = jsonString(body, "service");
    const auto tailLines = jsonInt(body, "tailLines", 100);
    const auto requestTs = static_cast<std::int64_t>(jsonUint64(body, "requestTs", static_cast<std::uint64_t>(nowMs())));
    if (cmdId.size() > 128 || command.size() > 64 || operatorName.size() > 128 || service.size() > 128)
        throw std::runtime_error("diag request too large");
    const auto machineCode = loadIdentity(config.identityConfigFile).machineCode;
    if (machineCode.empty() || requestedMachineCode != machineCode)
        throw std::runtime_error("machineCode mismatch");
    const auto arg = command == "journal_tail" ? std::to_string(std::max(1, std::min(500, tailLines))) :
        command == "systemctl_status" ? service : std::string();
    auto& state = directDiagState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.identityPath.empty()) {
        state.identityPath = config.identityConfigFile;
        state.machineCode = machineCode;
    } else if (state.identityPath != config.identityConfigFile || state.machineCode != machineCode) {
        throw std::runtime_error("direct diagnostic identity changed");
    }
    const auto steadyNow = std::chrono::steady_clock::now();
    for (auto it = state.replies.begin(); it != state.replies.end();) {
        it = it->second.expiresAt <= steadyNow ? state.replies.erase(it) : std::next(it);
    }
    const auto existing = state.replies.find(cmdId);
    if (existing != state.replies.end()) {
        const auto& saved = existing->second;
        if (saved.command == command && saved.arg == arg && saved.operatorName == operatorName)
            return {200, saved.reply};
        return {409, "{\"success\":false,\"reason\":\"cmdId_conflict\"}"};
    }
    auto shellCommand = directDiagShellCommand(command, service, tailLines);
#ifdef EDGE_DIAGNOSTIC_PROCESS_TEST_HOOKS
    if (state.signalLeaderForTest) {
        shellCommand += "; kill -TERM $$";
        state.signalLeaderForTest = false;
    }
#endif
    if (state.process.active()) state.process.poll();
    if (state.process.active() || state.process.unavailable()) {
        return {503, state.process.unavailable() ?
            "{\"success\":false,\"reason\":\"cleanup_unknown\"}" :
            "{\"success\":false,\"reason\":\"busy\"}"};
    }
    std::size_t replyBytes = 0;
    for (const auto& entry : state.replies) replyBytes += entry.second.reply.size();
    if (state.replies.size() >= kMaxDirectDiagReplies ||
            replyBytes + 6 * kMaxDiagOutputBytes + 4096 > kMaxDirectDiagReplyBytes) {
        return {429, "{\"success\":false,\"reason\":\"cache_full\"}"};
    }
    const bool started = state.process.start(shellCommand, kMaxDiagOutputBytes, 10000);
    if (started) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(13);
        while (!state.process.poll()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                const bool cleaned = state.process.cancelAndWait();
                auto result = state.process.result();
                result.timedOut = true;
                result.cleanupFailed = !cleaned;
                result.exitCode = cleaned ? 124 : -1;
                const auto reason = cleaned ? "timeout" : "cleanup_unknown";
                const auto reply = directDiagReplyJson(cmdId, machineCode, operatorName, command, arg, requestTs,
                                                      result, reason, cleaned);
                state.replies.emplace(cmdId, DirectDiagRecord{command, arg, operatorName, reply,
                    std::chrono::steady_clock::now() + std::chrono::minutes(5)});
                return {200, reply};
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    auto result = state.process.result();
    if (state.process.active()) { result.cleanupFailed = true; result.exitCode = -1; }
    const auto reason = result.cleanupFailed ? "cleanup_unknown" : result.cancelled ? "cancelled" :
        result.timedOut ? "timeout" : result.signal ? "signal" : result.exitCode < 0 ? "launch_failed" : "exit";
    const auto reply = directDiagReplyJson(cmdId, machineCode, operatorName, command, arg, requestTs,
                                          result, reason, !result.cleanupFailed && !state.process.active());
    state.replies.emplace(cmdId, DirectDiagRecord{command, arg, operatorName, reply,
        std::chrono::steady_clock::now() + std::chrono::minutes(5)});
    return {200, reply};
}

void restartGatewayServicesLater() {
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        (void)runShellCommand(
            "sh -c 'if command -v systemctl >/dev/null 2>&1; then systemctl restart gateway-services.service; "
            "elif [ -x /opt/modbus-gateway/bin/gateway-services.sh ]; then /opt/modbus-gateway/bin/gateway-services.sh restart; fi' "
            ">/dev/null 2>&1"
        );
    }).detach();
}

std::string configApplyJson(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body, bool requirePassword) {
    if (requirePassword && !maintenancePasswordAccepted(config, body)) {
        throw std::runtime_error("invalid maintenance password");
    }
    const auto now = nowMs();
    const auto requestId = jsonString(body, "requestId", "CFG_APPLY_" + std::to_string(now));
    const auto requestedMachineCode = trim(jsonString(body, "machineCode"));
    const auto dryRun = jsonBool(body, "dryRun", true);
    const auto restartServices = jsonBool(body, "restartServices", false);
    if (!dryRun && edge_gateway::system_monitor_config_safety::requiresProductionConfigTransaction(config.identityConfigFile)) {
        throw std::runtime_error("production config mutation requires an approved provision transaction");
    }
    const auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.appConfigFile);
    const auto identity = loadIdentity(config.identityConfigFile);
    const auto machineCode = identity.machineCode.empty() ? appConfig.mqtt.clientId : identity.machineCode;
    if (!requestedMachineCode.empty() &&
        !machineCode.empty() &&
        requestedMachineCode != machineCode) {
        throw std::runtime_error("machineCode mismatch");
    }
    const auto files = parseConfigApplyFiles(body);
    bool allSuccess = true;
    int changedFiles = 0;
    int appliedFiles = 0;
    std::ostringstream results;
    results << "[";
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto& file = files[i];
        bool success = true;
        bool changed = false;
        std::string message = "ok";
        try {
            if (!isAllowedConfigPath(config, file.path)) {
                throw std::runtime_error("path is not allowed");
            }
            const auto current = readFile(file.path);
            // Secrets were redacted in the snapshot export; restore the on-disk values.
            const auto content = file.encoding == "utf8"
                ? edge_gateway::system_monitor_config_safety::restoreRedactedSecrets(file.content, current)
                : file.content;
            validateConfigContentForPath(config, file.path, content);
            changed = current != content;
            if (changed) {
                ++changedFiles;
            }
            if (!dryRun && changed) {
                backupFileIfExists(file.path);
                writeTextFileAtomically(file.path, content);
                ++appliedFiles;
            }
        } catch (const std::exception& ex) {
            success = false;
            allSuccess = false;
            message = ex.what();
        }
        if (i > 0) {
            results << ",";
        }
        results << "{\"path\":\"" << jsonEscape(file.path)
                << "\",\"success\":" << (success ? "true" : "false")
                << ",\"changed\":" << (changed ? "true" : "false")
                << ",\"message\":\"" << jsonEscape(message) << "\"}";
    }
    results << "]";

    if (!dryRun && restartServices && allSuccess && changedFiles > 0) {
        restartGatewayServicesLater();
    }

    std::ostringstream out;
    out << "{\"requestId\":\"" << jsonEscape(requestId)
        << "\",\"machineCode\":\"" << jsonEscape(machineCode)
        << "\",\"success\":" << (allSuccess ? "true" : "false")
        << ",\"dryRun\":" << (dryRun ? "true" : "false")
        << ",\"appliedFiles\":" << appliedFiles
        << ",\"changedFiles\":" << changedFiles
        << ",\"message\":\"" << (allSuccess ? (dryRun ? "config apply dry-run passed" : "config apply completed") : "config apply failed")
        << "\",\"files\":" << results.str()
        << ",\"ts\":" << now << "}";
    return out.str();
}

std::string configFileOperationJson(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body, const std::string& operation) {
    const auto now = nowMs();
    const auto requestId = jsonString(body, "requestId", "CFG_" + operation + "_" + std::to_string(now));
    const auto requestedMachineCode = trim(jsonString(body, "machineCode"));
    const auto path = trim(jsonString(body, "path"));
    const auto dryRun = jsonBool(body, "dryRun", true);
    const auto restartServices = jsonBool(body, "restartServices", false);
    if (!dryRun && edge_gateway::system_monitor_config_safety::requiresProductionConfigTransaction(config.identityConfigFile)) {
        throw std::runtime_error("production config mutation requires an approved provision transaction");
    }
    const auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.appConfigFile);
    const auto identity = loadIdentity(config.identityConfigFile);
    const auto machineCode = identity.machineCode.empty() ? appConfig.mqtt.clientId : identity.machineCode;
    if (!requestedMachineCode.empty() &&
        !machineCode.empty() &&
        requestedMachineCode != machineCode) {
        throw std::runtime_error("machineCode mismatch");
    }
    if (!isAllowedConfigPath(config, path)) {
        throw std::runtime_error("path is not allowed");
    }

    bool changed = false;
    std::string backupPath;
    std::string message;
    if (operation == "delete") {
        changed = isRegularFile(path);
        if (!dryRun && changed) {
            backupPath = backupFileIfExistsWithPath(path);
            if (std::remove(path.c_str()) != 0) {
                throw std::runtime_error("failed to delete file: " + path);
            }
        }
        message = dryRun
            ? (changed ? "config delete dry-run passed" : "config file already missing")
            : (changed ? "config file deleted" : "config file already missing");
    } else if (operation == "restore") {
        const auto restorePath = latestBackupPathFor(path);
        if (restorePath.empty() || !isRegularFile(restorePath)) {
            throw std::runtime_error("backup file not found for: " + path);
        }
        const auto content = readRequiredFile(restorePath);
        validateConfigContentForPath(config, path, content);
        changed = true;
        if (!dryRun) {
            backupPath = backupFileIfExistsWithPath(path);
            writeTextFileAtomically(path, content);
        }
        message = dryRun ? "config restore dry-run passed" : "config backup restored from " + restorePath;
    } else {
        throw std::runtime_error("unsupported config operation");
    }

    if (!dryRun && restartServices && changed) {
        restartGatewayServicesLater();
    }

    std::ostringstream out;
    out << "{\"requestId\":\"" << jsonEscape(requestId)
        << "\",\"machineCode\":\"" << jsonEscape(machineCode)
        << "\",\"success\":true"
        << ",\"dryRun\":" << (dryRun ? "true" : "false")
        << ",\"operation\":\"" << jsonEscape(operation)
        << "\",\"path\":\"" << jsonEscape(path)
        << "\",\"changed\":" << (changed ? "true" : "false")
        << ",\"message\":\"" << jsonEscape(message)
        << "\",\"backupPath\":\"" << jsonEscape(backupPath)
        << "\",\"ts\":" << now << "}";
    return out.str();
}

std::string configFileOperationResponse(
    const SystemMonitorDirectMaintenanceConfig& config,
    const std::string& body,
    const std::string& operation
) {
    if (!maintenancePasswordAccepted(config, body)) {
        return response(
            401,
            "Unauthorized",
            "{\"success\":false,\"message\":\"invalid maintenance password\"}"
        );
    }

    try {
        return response(200, "OK", configFileOperationJson(config, body, operation));
    } catch (const std::exception& ex) {
        return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
    }
}

std::string configSnapshotJson(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body) {
    const auto now = nowMs();
    const auto requestId = jsonString(body, "requestId", "DIRECT_CFG_PULL_" + std::to_string(now));
    const auto requestedMachineCode = trim(jsonString(body, "machineCode"));
    auto scope = trim(jsonString(body, "scope", "config"));
    if (scope.empty()) {
        scope = "config";
    }
    if (scope != "config" && scope != "scada") {
        throw std::runtime_error("unsupported config pull scope");
    }
    const auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.appConfigFile);
    const auto identity = loadIdentity(config.identityConfigFile);
    const auto machineCode = identity.machineCode.empty() ? appConfig.mqtt.clientId : identity.machineCode;
    if (!requestedMachineCode.empty() &&
        !machineCode.empty() &&
        requestedMachineCode != machineCode) {
        throw std::runtime_error("machineCode mismatch");
    }

    const auto projectDirectory = config.scadaUpperComputerProjectDirectory;
    const auto files = scope == "scada"
        ? collectScadaSnapshotFiles(projectDirectory)
        : collectConfigSnapshotFiles(config);
    if (scope == "scada" &&
        std::find(files.begin(), files.end(), normalizeDirectoryPath(projectDirectory) + "/manifest.json") == files.end()) {
        throw std::runtime_error("SCADA project manifest not found");
    }
    std::size_t emittedFiles = 0;
    std::size_t skippedFiles = 0;
    std::size_t totalBytes = 0;

    std::ostringstream out;
    out << "{\"requestId\":\"" << jsonEscape(requestId)
        << "\",\"machineCode\":\"" << jsonEscape(machineCode)
        << "\",\"scope\":\"" << jsonEscape(scope)
        << "\",\"success\":true"
        << ",\"message\":\"config snapshot exported\""
        << ",\"files\":[";

    for (const auto& path : files) {
        if (path.empty()) {
            continue;
        }
        if (emittedFiles >= kMaxConfigSnapshotFiles) {
            ++skippedFiles;
            continue;
        }
        if (!isRegularFile(path)) {
            ++skippedFiles;
            continue;
        }
        const auto size = static_cast<std::size_t>(fileSizeBytes(path));
        if (size > kMaxConfigSnapshotFileBytes || totalBytes > kMaxConfigSnapshotTotalBytes - size) {
            ++skippedFiles;
            continue;
        }

        const auto content = readFile(path);
        if (content.size() > kMaxConfigSnapshotFileBytes ||
            totalBytes > kMaxConfigSnapshotTotalBytes - content.size()) {
            ++skippedFiles;
            continue;
        }
        totalBytes += content.size();
        const auto encoding = (isBase64SnapshotFile(path) ||
                               (scope == "scada" && isScadaAssetFile(path, projectDirectory)))
            ? std::string("base64")
            : std::string("utf8");
        const auto encodedContent = encoding == "base64"
            ? base64Encode(content)
            : edge_gateway::system_monitor_config_safety::redactSecrets(content);
        if (emittedFiles > 0) {
            out << ",";
        }
        out << "{\"path\":\"" << jsonEscape(path)
            << "\",\"sizeBytes\":" << static_cast<long long>(content.size())
            << ",\"modifiedAtMs\":" << static_cast<long long>(modifiedAtMs(path))
            << ",\"encoding\":\"" << encoding << "\""
            << ",\"content\":\"" << jsonEscape(encodedContent) << "\"}";
        ++emittedFiles;
        if (out.tellp() > static_cast<std::streampos>(kMaxConfigSnapshotReplyBytes)) {
            throw std::runtime_error("config snapshot reply is too large");
        }
    }

    out << "],\"fileCount\":" << static_cast<long long>(emittedFiles)
        << ",\"skippedFiles\":" << static_cast<long long>(skippedFiles)
        << ",\"totalBytes\":" << static_cast<long long>(totalBytes)
        << ",\"ts\":" << now << "}";
    if (out.tellp() > static_cast<std::streampos>(kMaxConfigSnapshotReplyBytes)) {
        throw std::runtime_error("config snapshot reply is too large");
    }
    return out.str();
}

std::string configSnapshotResponse(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body) {
    if (!maintenancePasswordAccepted(config, body)) {
        return response(
            401,
            "Unauthorized",
            "{\"success\":false,\"message\":\"invalid maintenance password\"}"
        );
    }

    try {
        return response(200, "OK", configSnapshotJson(config, body));
    } catch (const std::exception& ex) {
        return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
    }
}

std::string batchControlJson(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body) {
    const auto requestTs = nowMs();
    auto context = createRealtimeContext(config);
    const auto resolvedMachineCode = resolveMachineCode(config, context->appConfig);
    const auto requestedMachineCode = trim(jsonString(body, "machineCode"));
    const auto machineCode = requestedMachineCode.empty() ? resolvedMachineCode : requestedMachineCode;
    if (!requestedMachineCode.empty() &&
        !resolvedMachineCode.empty() &&
        requestedMachineCode != resolvedMachineCode) {
        throw std::runtime_error("machineCode mismatch");
    }

    const auto requestId = jsonString(body, "requestId", "CTRL_BATCH_" + std::to_string(requestTs));
    const auto commands = parseBatchControlCommands(body);
    const auto hasScadaCommand = std::any_of(commands.begin(), commands.end(), [](const DirectControlCommand& command) {
        return command.source.rfind("scada-windows:", 0) == 0;
    });
    if (hasScadaCommand && config.scadaUpperComputerSafetyEnabled) {
        edge_gateway::SystemMonitorConfig::ScadaUpperComputerSafetyConfig safetyConfig;
        safetyConfig.enabled = config.scadaUpperComputerSafetyEnabled;
        safetyConfig.projectDirectory = config.scadaUpperComputerProjectDirectory;
        safetyConfig.leaseFile = config.scadaUpperComputerLeaseFile;
        std::string leaseMessage;
        if (!edge_gateway::ScadaControlLease::isFresh(
                safetyConfig.projectDirectory,
                safetyConfig.leaseFile,
                machineCode,
                requestTs,
                &leaseMessage)) {
            throw std::runtime_error(leaseMessage);
        }
    }
    edge_gateway::PriorityControlLease priorityLease(
        context->appConfig.mqttDriver.priorityControlLeaseFile,
        "system-monitor-direct-maintenance"
    );
    int accepted = 0;
    std::ostringstream results;
    results << "[";
    for (std::size_t i = 0; i < commands.size(); ++i) {
        const auto& item = commands[i];
        bool success = false;
        std::string message;
        auto route = context->router.routeByIndex(item.index);
        edge_gateway::Optional<edge_gateway::WritebackResultRecord> writeback = edge_gateway::NullOpt;
        std::string stage = "rejected";
        // succeeded / failed (definite: rejected, refused or failed by the device) / unknown (the
        // write may have reached the device; read back before deciding, never resend under a new cmdId).
        std::string outcome = "failed";
        std::int64_t itemTs = nowMs();
        std::int64_t requestedAt = item.ts > 0 ? item.ts : itemTs;
        std::int64_t acceptedAt = 0;
        try {
            if (!route) {
                throw std::runtime_error("command index not found");
            }
            if (!machineCode.empty() && machineCode != route->machineCode) {
                throw std::runtime_error("machineCode mismatch");
            }
            if (!item.meterCode.empty() && item.meterCode != route->meterCode) {
                throw std::runtime_error("meterCode mismatch");
            }
            if (!item.pointCode.empty() && item.pointCode != route->pointCode) {
                throw std::runtime_error("pointCode mismatch");
            }
            edge_gateway::PendingWriteCommand command;
            command.cmdId = item.cmdId;
            command.index = item.index;
            command.value = item.value;
            command.source = item.source.empty() ? "system-monitor-direct-maintenance" : item.source;
            command.ts = requestedAt;
            command.acceptedAt = nowMs();
            command.highPriority = item.highPriority;
            command.durableControl = context->router.isOrdinaryPhysicalWrite(item.index);
            acceptedAt = command.acceptedAt;
            if (route->commandMailbox) {
                command.durableControl = false;
                // This ingress (authenticated maintenance batch control) may only inject shadow tests,
                // and only when agcAvc.commandMailbox.maintenanceShadowTest is on while shadowMode is on
                // and submitWrites off. The request's "source" is audit only.
                stage = "control-rejected";
                if (!context->agcAvcCommandMailbox.contains(item.index)) {
                    throw std::runtime_error("AGC/AVC command mailbox is not configured for this index");
                }
                const auto refusal = context->agcAvcCommandMailbox.refusal(
                    edge_gateway::LatestValueOrigin::MaintenanceShadowTest);
                if (!refusal.empty()) {
                    throw std::runtime_error(refusal);
                }
                if (item.highPriority) {
                    throw std::runtime_error("AGC/AVC command mailbox does not accept high-priority device writes");
                }
                stage = "rejected";
                const auto submitResult = context->router.submitCommandMailbox(
                    command, edge_gateway::LatestValueOrigin::MaintenanceShadowTest);
                if (!submitResult.accepted) {
                    throw std::runtime_error(submitResult.message);
                }
                route = submitResult.route;
                success = true;
                outcome = "succeeded";
                message = submitResult.message;
                stage = "mailbox-committed";
                itemTs = nowMs();
            } else {
                const auto activePriorityLease = priorityLease.activeLease(nowMs());
                if (activePriorityLease && activePriorityLease->cmdId != item.cmdId) {
                    throw std::runtime_error("priority control in progress");
                }
                if (item.highPriority) {
                    priorityLease.acquire(
                        item.cmdId,
                        route->meterCode,
                        item.index,
                        nowMs(),
                        context->appConfig.mqttDriver.priorityControlLeaseTtlMs
                    );
                }
                const auto submitResult = context->router.submitWriteCommand(command);
                if (!submitResult.accepted) {
                    if (item.highPriority) {
                        priorityLease.release(item.cmdId);
                    }
                    throw std::runtime_error(submitResult.message);
                }

                route = submitResult.route;
                writeback = submitResult.writeback;
                if (!writeback || edge_gateway::isUnconfirmedWriteback(*writeback)) {
                    // A replay of a dispatch reserved without a recorded result waits for that result
                    // like a fresh command; it is never dispatched again.
                    const auto recorded = waitForWritebackResult(
                        context->router,
                        *route,
                        item.cmdId,
                        acceptedAt,
                        edge_gateway::effectiveControlResultWaitMs(context->appConfig.mqttDriver, context->deviceConfigs)
                    );
                    if (recorded) {
                        writeback = recorded;
                    }
                }
                if (submitResult.writeback && item.highPriority) priorityLease.release(item.cmdId);
                if (writeback) {
                    success = writeback->success;
                    message = writeback->message.empty() ? (success ? "ok" : "writeback failed") : writeback->message;
                    stage = writeback->stage;
                    writeback->highPriority = item.highPriority;
                    itemTs = writeback->completedAt > 0 ? writeback->completedAt : nowMs();
                } else {
                    itemTs = nowMs();
                    success = false;
                    message = "writeback result timeout; the queued write may still have run, read back before resending";
                    stage = "writeback-timeout";
                    outcome = "unknown";
                }
            }
            if (success) {
                ++accepted;
            }
        } catch (const std::exception& ex) {
            message = ex.what();
        }

        if (i > 0) {
            results << ",";
        }
        results << "{\"cmdId\":\"" << jsonEscape(item.cmdId)
                << "\",\"machineCode\":\"" << jsonEscape(route ? route->machineCode : machineCode)
                << "\",\"meterCode\":\"" << jsonEscape(route ? route->meterCode : item.meterCode)
                << "\",\"pointCode\":\"" << jsonEscape(route ? route->pointCode : item.pointCode)
                << "\",\"index\":" << item.index
                << ",\"value\":" << item.value
                << ",\"success\":" << (success ? "true" : "false")
                << ",\"message\":\"" << jsonEscape(message)
                << "\",\"ts\":" << itemTs;
        if (writeback) {
            appendControlTimingJson(results, *writeback);
        } else {
            results << ",\"stage\":\"" << jsonEscape(stage) << "\""
                    << ",\"outcome\":\"" << outcome << "\""
                    << ",\"requestedAt\":" << requestedAt
                    << ",\"acceptedAt\":" << acceptedAt
                    << ",\"writeStartedAt\":0"
                    << ",\"writeCompletedAt\":0"
                    << ",\"queueDelayMs\":0"
                    << ",\"deviceWriteMs\":0"
                    << ",\"edgeElapsedMs\":" << nonNegativeDuration(itemTs, acceptedAt)
                    << ",\"totalElapsedMs\":" << nonNegativeDuration(itemTs, requestedAt)
                    << ",\"verifyAttempted\":false"
                    << ",\"verifyPassed\":false"
                    << ",\"highPriority\":" << (item.highPriority ? "true" : "false");
        }
        results << "}";
    }
    results << "]";

    const auto total = static_cast<int>(commands.size());
    const auto failed = total - accepted;
    std::ostringstream out;
    out << "{\"requestId\":\"" << jsonEscape(requestId)
        << "\",\"machineCode\":\"" << jsonEscape(machineCode)
        << "\",\"success\":" << (failed == 0 ? "true" : "false")
        << ",\"total\":" << total
        << ",\"accepted\":" << accepted
        << ",\"failed\":" << failed
        << ",\"message\":\""
        << (failed == 0 ? "direct batch control accepted" : "direct batch control partially failed")
        << "\",\"results\":" << results.str()
        << ",\"ts\":" << requestTs
        << "}";
    return out.str();
}

std::string batchControlResponse(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body) {
    if (!maintenancePasswordAccepted(config, body)) {
        return response(
            401,
            "Unauthorized",
            "{\"success\":false,\"message\":\"invalid maintenance password\"}"
        );
    }

    try {
        return response(200, "OK", batchControlJson(config, body));
    } catch (const std::exception& ex) {
        return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
    }
}

#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
// 日志只能提供进度。旧终态或来源不明的行不能直接进入查询结果。
std::string progressForDisplay(const std::string& line, const OtaDisplayKey& key) {
    const auto value = edge_gateway::json::JsonParser(line, 4, 32).parse();
    std::set<std::string> seen;
    std::string stage;
    for (const auto& item : value.asObject().values) {
        if (!seen.insert(item.key).second) { stage.clear(); break; }
        if (item.key == "stage" && item.value && item.value->isString()) stage = item.value->asString();
        if (item.key == "productionHealth" || item.key == "status") { stage.clear(); break; }
    }
    static const std::set<std::string> allowed{"accepted", "downloading", "verifying", "applying", "health-check"};
    if (allowed.count(stage)) return line;
    edge_gateway::OtaStatus pending{};
    pending.jobId = key.first;
    pending.machineCode = key.second;
    pending.stage = "health-check";
    pending.message = "终态证据待核";
    return otaStatusLine(pending);
}
#endif

std::string otaStatusJson(const SystemMonitorDirectMaintenanceConfig& config) {
    std::ifstream input(config.otaStatusFile, std::ios::binary);
    std::vector<std::string> lines;
    std::string line;
    bool reconciliationFailed = false;
    bool truncated = false;
    std::string statusBytes;
    char chunk[4096];
    while (input) {
        input.read(chunk, sizeof(chunk));
        const auto count = input.gcount();
        if (count <= 0) break;
        if (statusBytes.size() + static_cast<std::size_t>(count) > 1024 * 1024) {
            reconciliationFailed = true;
            break;
        }
        statusBytes.append(chunk, static_cast<std::size_t>(count));
    }
    if (!reconciliationFailed && input.bad()) reconciliationFailed = true;
    if (reconciliationFailed) statusBytes.clear();
    std::istringstream statusInput(statusBytes);
    struct DisplayLine {
        std::string json;
        OtaDisplayKey key;
        bool hasKey;
    };
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    std::map<OtaDisplayKey, std::string> terminalTokens;
#endif
    std::list<DisplayLine> recent;
    std::map<OtaDisplayKey, std::list<DisplayLine>::iterator> byIdentity;
    while (std::getline(statusInput, line)) {
        line = trim(line);
        if (line.empty()) continue;
        OtaDisplayKey key;
        const bool hasKey = otaDisplayKey(line, key);
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
        if (edge_gateway::hal::bridge::enabled()) {
            if (!hasKey) continue;
            auto progress = progressForDisplay(line, key);
            terminalTokens.erase(key);
            if (progress != line) {
                const auto value = edge_gateway::json::JsonParser(line, 4, 32).parse();
                const auto* token = value.find("occurrenceId");
                terminalTokens[key] = token && token->isString() ? token->asString() : "";
            }
            line = std::move(progress);
        }
#endif
        if (hasKey) {
            const auto old = byIdentity.find(key);
            if (old != byIdentity.end()) {
                recent.erase(old->second);
                byIdentity.erase(old);
            }
        }
        recent.push_back({line, key, hasKey});
        if (hasKey) byIdentity[key] = std::prev(recent.end());
        if (recent.size() > 100) {
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
            terminalTokens.erase(recent.front().key);
#endif
            if (recent.front().hasKey) byIdentity.erase(recent.front().key);
            recent.pop_front();
            truncated = true;
        }
    }
    for (const auto& item : recent) lines.push_back(item.json);

    std::vector<edge_gateway::OtaStatus> finals;
    try {
        const auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.otaAppConfigFile);
        edge_gateway::OtaService service(appConfig.ota);
        auto listing = service.loadFinalStatusesReadOnly();
        finals = std::move(listing.items);
        truncated = truncated || listing.truncated;
        std::set<OtaDisplayKey> terminalIds;
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
        if (edge_gateway::hal::bridge::enabled()) {
            finals.erase(std::remove_if(finals.begin(), finals.end(), [&](const auto& item) {
                auto token = terminalTokens.find({item.jobId, item.machineCode});
                return item.occurrenceId.empty() ||
                       (token != terminalTokens.end() && token->second != item.occurrenceId);
            }), finals.end());
            for (const auto& item : finals) terminalIds.emplace(item.jobId, item.machineCode);
        } else
#endif
        for (const auto& item : listing.terminalJobs)
            terminalIds.emplace(item.jobId, item.machineCode);
        lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const std::string& item) {
            OtaDisplayKey key;
            return otaDisplayKey(item, key) && terminalIds.count(key) != 0;
        }), lines.end());
    } catch (...) {
        reconciliationFailed = true;
    }
    std::sort(finals.begin(), finals.end(), [](const auto& a, const auto& b) {
        return a.ts != b.ts ? a.ts < b.ts : a.jobId < b.jobId;
    });
    if (!finals.empty() && lines.size() == 100) {
        lines.erase(lines.begin());
        truncated = true;
    }
    const auto available = 100 - lines.size();
    const auto firstFinal = finals.size() > available ? finals.size() - available : 0;
    if (firstFinal != 0) truncated = true;
    for (std::size_t i = firstFinal; i < finals.size(); ++i) {
        const auto& status = finals[i];
        lines.push_back(otaStatusLine(status));
    }

    std::ostringstream out;
    out << "{\"ts\":" << nowMs() << ",\"truncated\":"
        << (truncated ? "true" : "false") << ",\"reconciliationFailed\":"
        << (reconciliationFailed ? "true" : "false")
        << ",\"count\":" << lines.size() << ",\"items\":[";
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << lines[i];
    }
    out << "]}";
    return out.str();
}

std::string startOtaJob(const SystemMonitorDirectMaintenanceConfig& config, const std::string& body) {
    if (!maintenancePasswordAccepted(config, body)) {
        return response(
            401,
            "Unauthorized",
            "{\"success\":false,\"message\":\"invalid maintenance password\"}"
        );
    }

    auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.otaAppConfigFile);
    edge_gateway::OtaService service(appConfig.ota);
    const auto identity = loadIdentity(config.identityConfigFile);
    const auto machineCode = identity.machineCode.empty() ? appConfig.mqtt.clientId : identity.machineCode;
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
    // 请求省略机器码时，执行线程仍会使用本机值。受理前先核对它，保留请求原值供后续校验。
    if (!edge_gateway::hal::bridge::validMachineCode(machineCode))
        return response(400, "Bad Request", "{\"success\":false,\"message\":\"invalid machineCode\"}");
#endif
    const auto root = edge_gateway::ota_request_json::parseRoot(body);
    const auto target = edge_gateway::ota_request_json::stringField(root, "machineCode");
    if (!target.empty() && target != machineCode)
        return response(400, "Bad Request", "{\"success\":false,\"message\":\"machineCode mismatch\"}");
    const auto explicitId = edge_gateway::ota_request_json::stringField(root, "jobId");
    if (!explicitId.empty()) service.rejectDuplicateRequest(explicitId);
    auto request = edge_gateway::ota_request_json::request(root);
    if (request.jobId.empty() && request.signature.empty()) request.jobId = "DIRECT_OTA_" + std::to_string(nowMs());
    if (request.packageType.empty()) request.packageType = "full";
    if (request.upgradeMode.empty()) request.upgradeMode = "download_install_reboot";
    request.ts = nowMs();
    const auto packageType = request.packageType.empty() ? std::string("full") : request.packageType;
    if (packageType != "full" && packageType != "config" && packageType != "scada") {
        return response(400, "Bad Request", "{\"success\":false,\"message\":\"unsupported packageType\"}");
    }

    std::string error;
    if (!service.validateRequest(request, &error)) {
        return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(error) + "\"}");
    }

    const auto responseBody = "{\"success\":true,\"jobId\":\"" + jsonEscape(request.jobId) +
        "\",\"packageType\":\"" + jsonEscape(packageType) +
        "\",\"message\":\"direct OTA job accepted\"}";

    std::thread([config, request, machineCode]() {
        try {
            const auto appConfig = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.otaAppConfigFile);
            edge_gateway::OtaService service(appConfig.ota);
#ifdef EDGE_GATEWAY_ENABLE_HAL_INTEGRATION
            service.requireIndependentWatch();
#endif
            edge_gateway::OtaReply reply;
            edge_gateway::OtaStatus status;
            service.execute(
                request,
                machineCode,
                nowMs(),
                &reply,
                &status,
                [&](const edge_gateway::OtaStatus& item) {
                    appendOtaStatus(config, item);
                }
            );
        } catch (const edge_gateway::OtaRequestRejected& ex) {
            std::cerr << "direct OTA request rejected jobId=" << request.jobId
                      << " duplicate=" << (ex.reason() == edge_gateway::OtaRejectionReason::Duplicate)
                      << " error=" << ex.what() << std::endl;
        } catch (const std::exception& ex) {
            // execute owns durable task failures; do not synthesize one from a request ID.
            std::cerr << "direct OTA worker error jobId=" << request.jobId
                      << " error=" << ex.what() << std::endl;
        }
    }).detach();

    return response(202, "Accepted", responseBody);
}

std::string response(int code, const std::string& status, const std::string& body) {
    std::ostringstream out;
    out << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: application/json; charset=utf-8\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n"
        << "Content-Length: " << body.size() << "\r\n\r\n"
        << body;
    return out.str();
}

std::string headerValue(const std::string& headers, const std::string& name) {
    std::istringstream lines(headers);
    std::string line;
    while (std::getline(lines, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        auto key = trim(line.substr(0, colon));
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (key == name) {
            return trim(line.substr(colon + 1));
        }
    }
    return std::string();
}

// Lockout, provisioning and credential check. Returns an empty string on success,
// otherwise the complete HTTP error response.
std::string authenticateRequest(
    const SystemMonitorDirectMaintenanceConfig& config,
    const std::string& providedPasswordSha256,
    const std::string& clientKey
) {
    const auto now = nowMs();
    if (clientLockedOut(config, clientKey, now)) {
        return response(429, "Too Many Requests",
            "{\"success\":false,\"message\":\"too many failed authentication attempts; retry later\"}");
    }
    const bool legacyAccepted = config.allowLegacyFixedPassword &&
        constantTimeEquals(normalizedPasswordSha256(providedPasswordSha256), kFixedMaintenancePasswordSha256);
    if (!legacyAccepted && !credentialProvisionedFor(config)) {
        return response(503, "Service Unavailable",
            "{\"success\":false,\"message\":\"maintenance credential is not provisioned (SystemMonitor --set-maintenance-password)\"}");
    }
    if (!verifyPasswordSha256For(config, providedPasswordSha256)) {
        recordAuthResult(config, clientKey, false, now);
        return response(401, "Unauthorized", "{\"success\":false,\"message\":\"invalid maintenance password\"}");
    }
    recordAuthResult(config, clientKey, true, now);
    return std::string();
}

bool isSensitiveEndpoint(const std::string& method, const std::string& path) {
    if (method != "POST") {
        return false;
    }
    static const char* const kSensitivePaths[] = {
        "/api/v1/channel-trace/capabilities",
        "/api/v1/channel-trace/start",
        "/api/v1/channel-trace/read",
        "/api/v1/channel-trace/stop",
        "/api/v1/config/snapshot",
        "/api/v1/compute/loaded-graphs",
        "/api/v1/control/receipts",
        "/api/v1/control/batch",
        "/api/v1/diag/execute",
        "/api/v1/config/apply",
        "/api/v1/config/delete",
        "/api/v1/config/restore",
        "/api/v1/ota/production-inspect",
        "/api/v1/ota/production-inspect-v2",
        "/api/v1/ota/jobs"
    };
    for (const auto* candidate : kSensitivePaths) {
        if (path == candidate) {
            return true;
        }
    }
    return false;
}

bool isV1WriteRequest(const std::string& method, const std::string& path, const std::string& body) {
    if (method != "POST") {
        return false;
    }
    if (path == "/api/v1/config/apply") {
        return !jsonBool(body, "dryRun", true);
    }
    return path == "/api/v1/control/batch" ||
           path == "/api/v1/config/delete" ||
           path == "/api/v1/config/restore" ||
           path == "/api/v1/ota/jobs";
}

std::string handleRequest(
    const SystemMonitorDirectMaintenanceConfig& config,
    const std::string& method,
    const std::string& path,
    const std::string& query,
    const std::string& headers,
    const std::string& body,
    const std::string& clientKey
) {
    tl_requestAuthorized = false;
    if (config.v2.enabled && config.v2.v1ReadOnly && isV1WriteRequest(method, path, body)) {
        // Writes need a field ticket on maintenance v2; knowing the password is not enough.
        return response(403, "Forbidden",
            "{\"success\":false,\"code\":\"use_maintenance_v2\",\"message\":\"v1 write endpoints are disabled while maintenance v2 is enabled\"}");
    }
    if (isSensitiveEndpoint(method, path)) {
        const auto denied = authenticateRequest(config, jsonString(body, "passwordSha256"), clientKey);
        if (!denied.empty()) {
            return denied;
        }
        if (config.requireSensitiveApiEnabled && !loadAuthState(config).sensitiveApiEnabled) {
            return response(403, "Forbidden",
                "{\"success\":false,\"message\":\"sensitive maintenance API is disabled (authState.sensitiveApiEnabled=false)\"}");
        }
        tl_requestAuthorized = true;
    }
    if (method == "POST" && path.rfind("/api/v1/channel-trace/", 0) == 0) {
        if (!maintenancePasswordAccepted(config, body)) return response(401, "Unauthorized", "{\"success\":false,\"message\":\"invalid maintenance password\"}");
        try {
            const auto app = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.otaAppConfigFile);
            const auto machine = resolveMachineCode(config, app);
            if (machine.empty() || jsonString(body, "machineCode") != machine) throw std::runtime_error("machineCode mismatch");
            const auto action = path.substr(std::string("/api/v1/channel-trace/").size());
            std::ostringstream out;
            out << "{\"success\":true,\"machineCode\":\"" << jsonEscape(machine) << "\"";
            if (action == "capabilities") {
                out << ",\"version\":1,\"supported\":true,\"transport\":\"direct\",\"maxDurationSec\":300,\"capacity\":512,\"maxChunkBytes\":2048,\"boundary\":\"io-chunk\",\"protocols\":[\"modbus_rtu\",\"modbus_tcp\",\"iec101\",\"iec103\",\"iec104\",\"iec103_tcp\",\"iec103_serial\"]}";
                return response(200, "OK", out.str());
            }
            const auto session = jsonString(body, "sessionId");
            edge_gateway::ChannelTrace trace;
            if (action == "start") {
                const auto requested = jsonString(body, "channel");
                std::vector<std::string> files;
                collectConfigFilesFromAppConfig(files, config.otaAppConfigFile);
                bool found = false;
                for (const auto& file : files) {
                    if (file.find("/devices/") != std::string::npos) {
                        try { if (edge_gateway::traceChannelKey(file) == requested) { found = true; break; } } catch (...) { /* Ignore absent unrelated files. */ }
                    }
                }
                if (!found) throw std::runtime_error("channel is not referenced by edge app configuration");
                const auto protocol = edge_gateway::ConfigLoader::loadFromFile(requested).protocol.type;
                const std::set<std::string> supported{"modbus_rtu", "modbus_tcp", "iec101", "iec103", "iec104", "iec103_tcp", "iec103_serial"};
                if (!supported.count(protocol)) throw std::runtime_error("channel protocol capture not supported");
                double duration = 60;
                if (!tryJsonDouble(body, "durationSec", &duration) || !std::isfinite(duration) || duration < 1 || duration > 300 || std::floor(duration) != duration) throw std::runtime_error("durationSec must be an integer in 1-300");
                trace.start(requested, session, static_cast<int>(duration));
            } else if (action == "stop") { trace.stop(session); }
            else if (action != "read") throw std::runtime_error("unknown trace action");
            double after = 0;
            if (action == "read" && (!tryJsonDouble(body, "after", &after) || !std::isfinite(after) || after < 0 || after > 9007199254740991.0 || std::floor(after) != after)) throw std::runtime_error("invalid cursor");
            auto page = trace.read(session, static_cast<std::uint64_t>(after));
            out << ",\"sessionId\":\"" << jsonEscape(session) << "\",\"channel\":\"" << jsonEscape(page.channel)
                << "\",\"active\":" << (page.active ? "true" : "false") << ",\"expiresAt\":" << page.expiresAt
                << ",\"cursor\":" << page.cursor << ",\"overwritten\":" << page.overwritten << ",\"boundary\":\"io-chunk\",\"chunks\":[";
            bool first = true; const char* hex = "0123456789ABCDEF";
            for (const auto& chunk : page.chunks) {
                if (!first) out << ','; first = false;
                out << "{\"seq\":" << chunk.seq << ",\"ts\":" << chunk.ts << ",\"direction\":\"" << (chunk.tx ? "TX" : "RX") << "\",\"originalLength\":" << chunk.originalLength << ",\"hex\":\"";
                for (const auto byte : chunk.bytes) out << hex[byte >> 4] << hex[byte & 15];
                out << "\"}";
            }
            out << "]}"; return response(200, "OK", out.str());
        } catch (const std::exception& ex) {
            return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        }
    }
    if (method == "GET" && path == "/api/v1/health") {
        return response(200, "OK", healthJson());
    }
    if (method == "GET" && path == "/api/v1/identity") {
        return response(200, "OK", identityJson(loadIdentity(config.identityConfigFile)));
    }
    if (method == "GET" && path == "/api/v1/auth/state") {
        return response(200, "OK", authStateJson(loadAuthState(config)));
    }
    if (method == "POST" && path == "/api/v1/config/snapshot") {
        return configSnapshotResponse(config, body);
    }
    if (method == "POST" && path == "/api/v1/compute/loaded-graphs") {
        const auto requestId = jsonString(body, "requestId");
        const auto machine = loadIdentity(config.identityConfigFile).machineCode;
        if (machine.empty() || jsonString(body, "machineCode") != machine || requestId.empty() || requestId.size() > 128)
            return response(400, "Bad Request", "{\"success\":false,\"message\":\"invalid observation identity\"}");
        try {
            const auto app = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.otaAppConfigFile);
            const auto observedAt = nowMs();
            const auto observation = edge_gateway::observeComputeGraphs(app.computeEngine.healthFile, observedAt);
            return response(200, "OK", "{\"format\":\"gateway-loaded-graphs/1\",\"machineCode\":\"" + jsonEscape(machine) +
                "\",\"requestId\":\"" + jsonEscape(requestId) + "\",\"appPath\":\"" + jsonEscape(config.otaAppConfigFile) +
                "\",\"observedAt\":" + std::to_string(observedAt) + ",\"observation\":" + observation + "}");
        } catch (...) {
            return response(503, "Service Unavailable", "{\"success\":false,\"message\":\"loaded graph observation unavailable; check ComputeEngine version and health publication\"}");
        }
    }
    if (method == "POST" && path == "/api/v1/control/batch") {
        return batchControlResponse(config, body);
    }
    if (method == "POST" && path == "/api/v1/control/receipts") {
        try {
            const auto doc = [&]() {
                try {
                    if (body.size() > 8192) throw std::invalid_argument("receipt request too large");
                    return edge_gateway::json::JsonParser(body, 8, 100).parse();
                } catch (...) { throw std::invalid_argument("invalid receipt query JSON"); }
            }();
            const auto text = [&](const char* key) {
                const auto* v = doc.find(key);
                if (!v || !v->isString() || v->asString().empty() || v->asString().size() > 128)
                    throw std::invalid_argument("invalid receipt query identity");
                return v->asString();
            };
            const auto machine = text("machineCode"), requestId = text("requestId"),
                meter = text("meterCode"), point = text("pointCode");
            const auto* number = doc.find("index");
            if (!number || !number->isNumber() || !std::isfinite(number->asNumber()) ||
                number->asNumber() < 1 || number->asNumber() > 4294967295.0 ||
                std::floor(number->asNumber()) != number->asNumber())
                throw std::invalid_argument("invalid receipt query index");
            const auto index = static_cast<std::uint32_t>(number->asNumber());
            if (machine != loadIdentity(config.identityConfigFile).machineCode)
                throw std::invalid_argument("receipt machineCode mismatch");
            const auto app = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.appConfigFile);
            edge_gateway::DeviceIdentity identity;
            if (!app.identityConfigFile.empty()) identity = edge_gateway::ConfigLoader::loadDeviceIdentityFromFile(app.identityConfigFile);
            const auto devices = edge_gateway::ConfigLoader::loadMany(app.deviceConfigFiles, identity);
            edge_gateway::Optional<edge_gateway::PointStoreRoute> selected;
            for (auto device : devices) {
                // Build routing metadata without attaching stores: no point registration,
                // virtual parameter restoration, ledger creation or command submission.
                device.memoryStore.allowDuplicateIndexAcrossSegments = false;
                edge_gateway::PointStoreRouter metadata;
                metadata.addRoutesFromDeviceConfigs({device}, app.mqttDriver.sharedMemoryName);
                const auto route = metadata.routeByIndex(index);
                if (!route) continue;
                if (selected) throw std::invalid_argument("ambiguous receipt point index");
                selected = route;
            }
            if (!selected || selected->derived || selected->machineCode != machine ||
                selected->meterCode != meter || selected->pointCode != point || selected->sharedMemoryName.empty())
                throw std::invalid_argument("receipt point identity mismatch or unavailable");
            edge_gateway::MemoryPointStore store(selected->sharedMemoryName, edge_gateway::MemoryStoreOpenMode::OpenExisting);
            const auto records = store.recentWritebackResults(index, 20);
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out << std::setprecision(std::numeric_limits<double>::max_digits10)
                << "{\"format\":\"gateway-command-receipts/1\",\"requestId\":\"" << jsonEscape(requestId)
                << "\",\"machineCode\":\"" << jsonEscape(machine) << "\",\"meterCode\":\"" << jsonEscape(meter)
                << "\",\"pointCode\":\"" << jsonEscape(point) << "\",\"index\":" << index
                << ",\"observedAt\":" << nowMs() << ",\"retention\":\"bounded-shared-memory\",\"limit\":20,\"records\":[";
            bool comma = false;
            for (const auto& r : records) {
                if (!std::isfinite(r.value)) throw std::runtime_error("invalid stored receipt value");
                if (comma) out << ',';
                comma = true;
                out << "{\"cmdId\":\"" << jsonEscape(r.cmdId) << "\",\"index\":" << r.index
                    << ",\"value\":" << r.value << ",\"success\":" << (r.success ? "true" : "false")
                    << ",\"message\":\"" << jsonEscape(r.message) << '"';
                appendControlTimingJson(out, r);
                out << '}';
            }
            out << "]}";
            return response(200, "OK", out.str());
        } catch (const std::invalid_argument& ex) {
            return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        } catch (const std::exception& ex) {
            std::cerr << "SystemMonitor command receipt observation unavailable: " << ex.what() << std::endl;
            return response(503, "Service Unavailable", "{\"success\":false,\"message\":\"command receipt observation unavailable\"}");
        }
    }
    if (method == "GET" && path == "/api/v1/system/status") {
        try {
            return response(200, "OK", systemStatusJson(config));
        } catch (const std::exception& ex) {
            return response(503, "Service Unavailable", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        }
    }
    if (method == "POST" && path == "/api/v1/diag/execute") {
        if (!maintenancePasswordAccepted(config, body)) {
            return response(401, "Unauthorized", "{\"success\":false,\"message\":\"invalid maintenance password\"}");
        }
        try {
            const auto result = diagResponseJson(config, body);
            return response(result.status, result.status == 409 ? "Conflict" :
                            result.status == 429 ? "Too Many Requests" :
                            result.status == 503 ? "Service Unavailable" : "OK", result.body);
        } catch (const std::exception& ex) {
            return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        }
    }
    if (method == "POST" && path == "/api/v1/config/apply") {
        if (!maintenancePasswordAccepted(config, body)) {
            return response(401, "Unauthorized", "{\"success\":false,\"message\":\"invalid maintenance password\"}");
        }
        try {
            return response(200, "OK", configApplyJson(config, body, false));
        } catch (const std::exception& ex) {
            return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        }
    }
    if (method == "POST" && path == "/api/v1/config/delete") {
        return configFileOperationResponse(config, body, "delete");
    }
    if (method == "POST" && path == "/api/v1/config/restore") {
        return configFileOperationResponse(config, body, "restore");
    }
    if (method == "GET" && path == "/api/v1/realtime/points") {
        try {
            bool writeHeartbeat = true;
            if (config.realtimeHeartbeatRequiresAuth) {
                const auto provided = headerValue(headers, "x-maintenance-password-sha256");
                writeHeartbeat = !provided.empty() && authenticateRequest(config, provided, clientKey).empty();
            }
            return response(200, "OK", realtimePointsJson(config, queryValue(query, "meterCode"), writeHeartbeat));
        } catch (const std::exception& ex) {
            return response(503, "Service Unavailable", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        }
    }
    if (method == "GET" && path == "/api/v1/telemetry/full") {
        try {
            return response(200, "OK", fullTelemetryJson(config));
        } catch (const std::exception& ex) {
            return response(503, "Service Unavailable", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        }
    }
    if (method == "GET" && path == "/api/v1/ota/capabilities") {
        return response(
            200,
            "OK",
            edge_gateway::system_monitor_direct_maintenance::otaCapabilitiesJson()
        );
    }
    if (method == "GET" && path == "/api/v1/ota/status") {
        return response(200, "OK", otaStatusJson(config));
    }
    if (method == "POST" && (path == "/api/v1/ota/production-inspect" || path == "/api/v1/ota/production-inspect-v2")) {
        try {
            const auto request = edge_gateway::ota_request_json::parseRoot(body);
            const auto requestId = edge_gateway::ota_request_json::stringField(request, "requestId");
            if (requestId.empty() || requestId.size() > 128 ||
                requestId.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos)
                throw std::runtime_error("invalid production inspection request ID");
            const auto app = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.otaAppConfigFile);
            const auto machine = resolveMachineCode(config, app);
            if (machine.empty() || edge_gateway::ota_request_json::stringField(request, "machineCode") != machine)
                throw std::runtime_error("machineCode mismatch");
            const bool fullConfiguration = path == "/api/v1/ota/production-inspect-v2";
            const auto value = edge_gateway::OtaService(app.ota).inspectProduction(machine, fullConfiguration);
            std::ostringstream out;
            out << "{\"format\":\"gateway-production-inspection/" << (fullConfiguration ? "2" : "1") << "\",\"success\":true,\"requestId\":\"" << jsonEscape(requestId)
                << "\",\"machineCode\":\"" << jsonEscape(machine)
                << "\",\"installer\":\"production-owner-v2\",\"baselineJson\":\"" << jsonEscape(value.baselineJson)
                << "\",\"baselineSha256\":\"" << value.baselineSha256
                << "\",\"pointerSha256\":\"" << value.pointerSha256
                << "\",\"publicKeySha256\":\"" << value.publicKeySha256
                << "\",\"installerSha256\":\"" << value.installerSha256 << "\"";
            if (fullConfiguration) {
                out << ",\"configSha256\":{";
                bool first = true;
                for (const auto& item : value.configSha256) {
                    if (!first) out << ",";
                    first = false;
                    out << "\"" << jsonEscape(item.first) << "\":\"" << item.second << "\"";
                }
                out << "}";
            }
            out << ",\"runtimeVerified\":false,\"reservationCreated\":false,\"ts\":" << nowMs() << "}";
            return response(200, "OK", out.str());
        } catch (const std::exception&) {
            return response(409, "Conflict", "{\"success\":false,\"message\":\"production baseline or installer cannot be verified\"}");
        }
    }
    if (method == "POST" && path == "/api/v1/ota/jobs") {
        try {
            return startOtaJob(config, body);
        } catch (const std::exception& ex) {
            return response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
        }
    }
    if (method == "POST" && path == "/api/v1/auth/bootstrap-login") {
        const auto denied = authenticateRequest(config, jsonString(body, "passwordSha256"), clientKey);
        if (!denied.empty()) {
            return denied;
        }
        const bool sensitive = !config.requireSensitiveApiEnabled || loadAuthState(config).sensitiveApiEnabled;
        return response(200, "OK", std::string("{\"success\":true,\"message\":\"maintenance password accepted\",\"sensitiveApiEnabled\":") +
            (sensitive ? "true" : "false") + "}");
    }
    return response(404, "Not Found", "{\"success\":false,\"message\":\"endpoint not found\"}");
}

bool parseRequest(
    const std::string& raw,
    std::string* method,
    std::string* path,
    std::string* query,
    std::string* headers,
    std::string* body
) {
    const auto lineEnd = raw.find("\r\n");
    if (lineEnd == std::string::npos) {
        return false;
    }
    std::istringstream line(raw.substr(0, lineEnd));
    std::string version;
    line >> *method >> *path >> version;
    const auto queryPos = path->find('?');
    if (queryPos != std::string::npos) {
        *query = path->substr(queryPos + 1);
        *path = path->substr(0, queryPos);
    } else {
        query->clear();
    }
    const auto bodyPos = raw.find("\r\n\r\n");
    *headers = bodyPos == std::string::npos || bodyPos <= lineEnd
        ? std::string()
        : raw.substr(lineEnd + 2, bodyPos - lineEnd - 2);
    *body = bodyPos == std::string::npos ? std::string() : raw.substr(bodyPos + 4);
    return !method->empty() && !path->empty();
}

std::size_t parseContentLength(const std::string& raw) {
    const auto headerEnd = raw.find("\r\n\r\n");
    const auto limit = headerEnd == std::string::npos ? raw.size() : headerEnd;
    std::size_t pos = 0;
    while (pos < limit) {
        const auto lineEnd = raw.find("\r\n", pos);
        const auto end = lineEnd == std::string::npos ? limit : std::min(lineEnd, limit);
        auto line = raw.substr(pos, end - pos);
        const auto colon = line.find(':');
        if (colon != std::string::npos) {
            auto name = line.substr(0, colon);
            std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (name == "content-length") {
                const auto value = trim(line.substr(colon + 1));
                char* parsedEnd = nullptr;
                const auto parsed = std::strtoull(value.c_str(), &parsedEnd, 10);
                if (parsedEnd != value.c_str()) {
                    return static_cast<std::size_t>(parsed);
                }
            }
        }
        if (lineEnd == std::string::npos || lineEnd >= limit) {
            break;
        }
        pos = lineEnd + 2;
    }
    return 0;
}

std::string readHttpRequest(int client, const SystemMonitorDirectMaintenanceConfig& config) {
    std::string raw;
#ifndef _WIN32
    const auto maxRequestBytes = std::min(kMaxHttpRequestBytes, config.maxRequestBytes);
    // One overall deadline per request: slow senders can no longer hold the single-threaded
    // server indefinitely by trickling bytes under the per-recv timeout.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config.requestTimeoutMs);
    char buffer[4096];
    while (true) {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("http request timed out");
        }
        const auto readCount = ::recv(client, buffer, sizeof(buffer), 0);
        if (readCount <= 0) {
            break;
        }
        raw.append(buffer, buffer + readCount);
        if (raw.size() > maxRequestBytes) {
            throw std::runtime_error("http request is too large");
        }
        const auto bodyPos = raw.find("\r\n\r\n");
        if (bodyPos == std::string::npos) {
            if (raw.size() > config.maxHeaderBytes) {
                throw std::runtime_error("http request header is too large");
            }
            continue;
        }
        if (bodyPos > config.maxHeaderBytes) {
            throw std::runtime_error("http request header is too large");
        }
        const auto contentLength = parseContentLength(raw);
        if (contentLength > maxRequestBytes) {
            throw std::runtime_error("http request body is too large");
        }
        const auto expectedSize = bodyPos + 4 + contentLength;
        if (expectedSize > maxRequestBytes) {
            throw std::runtime_error("http request body is too large");
        }
        if (raw.size() >= expectedSize) {
            break;
        }
    }
#else
    (void)client;
    (void)config;
#endif
    return raw;
}

void sendAll(int fd, const std::string& data) {
#ifndef _WIN32
    const char* ptr = data.data();
    std::size_t remaining = data.size();
    while (remaining > 0) {
        const auto written = ::send(fd, ptr, remaining, 0);
        if (written <= 0) {
            return;
        }
        ptr += written;
        remaining -= static_cast<std::size_t>(written);
    }
#else
    (void)fd;
    (void)data;
#endif
}

#ifndef _WIN32
struct ListenSocket {
    int fd = -1;
    std::string host;
};

bool parseIpv4HostOrder(const std::string& value, std::uint32_t* output) {
    in_addr addr{};
    if (::inet_pton(AF_INET, value.c_str(), &addr) != 1) {
        return false;
    }
    if (output != nullptr) {
        *output = ntohl(addr.s_addr);
    }
    return true;
}

bool parseClientCidr(const std::string& value, std::uint32_t* network, std::uint32_t* mask) {
    const auto cidr = trim(value);
    if (cidr.empty()) {
        return false;
    }
    const auto slash = cidr.find('/');
    const auto ipText = slash == std::string::npos ? cidr : cidr.substr(0, slash);
    int prefix = slash == std::string::npos ? 32 : -1;
    if (slash != std::string::npos) {
        const auto prefixText = cidr.substr(slash + 1);
        char* end = nullptr;
        prefix = static_cast<int>(std::strtol(prefixText.c_str(), &end, 10));
        if (end == prefixText.c_str() || prefix < 0 || prefix > 32) {
            return false;
        }
    }

    std::uint32_t ip = 0;
    if (!parseIpv4HostOrder(ipText, &ip)) {
        return false;
    }

    const std::uint32_t parsedMask = prefix == 0
        ? 0
        : static_cast<std::uint32_t>(0xFFFFFFFFu << (32 - prefix));
    if (network != nullptr) {
        *network = ip & parsedMask;
    }
    if (mask != nullptr) {
        *mask = parsedMask;
    }
    return true;
}

bool isClientAllowed(const SystemMonitorDirectMaintenanceConfig& config, const sockaddr_in& clientAddr) {
    if (config.allowedClientCidrs.empty()) {
        return config.allowAnyClient;
    }

    const auto client = ntohl(clientAddr.sin_addr.s_addr);
    for (const auto& cidr : config.allowedClientCidrs) {
        std::uint32_t network = 0;
        std::uint32_t mask = 0;
        if (!parseClientCidr(cidr, &network, &mask)) {
            continue;
        }
        if ((client & mask) == network) {
            return true;
        }
    }
    return false;
}

std::string sockaddrToString(const sockaddr_in& addr) {
    char buffer[INET_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET, &addr.sin_addr, buffer, sizeof(buffer)) == nullptr) {
        return "";
    }
    return buffer;
}

void validateServerConfig(const SystemMonitorDirectMaintenanceConfig& config) {
    if (config.listenHosts.empty()) {
        throw std::runtime_error("listenHosts cannot be empty");
    }
    if (config.allowedClientCidrs.empty() && !config.allowAnyClient) {
        throw std::runtime_error(
            "direct maintenance NOT started: systemMonitor.directMaintenance.allowedClientCidrs is empty. "
            "Remedy: list the maintenance subnet(s), e.g. \"allowedClientCidrs\": [\"192.168.1.0/24\"], "
            "or (not recommended) set \"allowAnyClient\": true to accept every client"
        );
    }
    for (const auto& cidr : config.allowedClientCidrs) {
        std::uint32_t network = 0;
        std::uint32_t mask = 0;
        if (!parseClientCidr(cidr, &network, &mask)) {
            throw std::runtime_error("invalid allowedClientCidrs item: " + cidr);
        }
    }
}

ListenSocket openListenSocket(const std::string& host, int port) {
    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        throw std::runtime_error("failed to create socket");
    }

    int yes = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        ::close(server);
        throw std::runtime_error("invalid listenHost: " + host);
    }

    if (::bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const std::string message = std::strerror(errno);
        ::close(server);
        throw std::runtime_error("failed to bind " + host + ":" +
            std::to_string(port) + ": " + message);
    }

    if (::listen(server, 16) != 0) {
        const std::string message = std::strerror(errno);
        ::close(server);
        throw std::runtime_error("failed to listen on " + host + ":" +
            std::to_string(port) + ": " + message);
    }

    ListenSocket result;
    result.fd = server;
    result.host = host;
    return result;
}
#endif

int runServer(const SystemMonitorDirectMaintenanceConfig& config) {
#ifdef _WIN32
    (void)config;
    std::cerr << "SystemMonitor direct maintenance is supported on Linux edge devices only" << std::endl;
    return 2;
#else
    validateServerConfig(config);
    if (!config.allowLegacyFixedPassword && !credentialProvisionedFor(config)) {
        std::cerr << "SystemMonitor direct maintenance: no maintenance credential provisioned at "
                  << config.credentialFile
                  << "; sensitive endpoints stay disabled until `SystemMonitor --set-maintenance-password` is run"
                  << std::endl;
    }
    std::vector<ListenSocket> servers;
    for (const auto& host : config.listenHosts) {
        servers.push_back(openListenSocket(host, config.listenPort));
        std::cout << "SystemMonitor direct maintenance listening on " << host << ":"
                  << config.listenPort << std::endl;
    }
    if (config.allowedClientCidrs.empty()) {
        std::cout << "SystemMonitor direct maintenance allowed clients: all" << std::endl;
    } else {
        std::cout << "SystemMonitor direct maintenance allowed clients: "
                  << joinStrings(config.allowedClientCidrs, ",") << std::endl;
    }

    while (g_running) {
        pollDirectDiagOwner();
        fd_set readSet;
        FD_ZERO(&readSet);
        int maxFd = -1;
        for (const auto& server : servers) {
            FD_SET(server.fd, &readSet);
            maxFd = std::max(maxFd, server.fd);
        }
        timeval timeout{};
        timeout.tv_sec = 0;
        timeout.tv_usec = 500000;
        const int ready = ::select(maxFd + 1, &readSet, nullptr, nullptr, &timeout);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready == 0) {
            continue;
        }

        for (const auto& server : servers) {
            if (!FD_ISSET(server.fd, &readSet)) {
                continue;
            }
            sockaddr_in clientAddr{};
            socklen_t clientLen = sizeof(clientAddr);
            const int client = ::accept(server.fd, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
            if (client < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }

            timeval clientTimeout{};
            clientTimeout.tv_sec = std::min(10, std::max(1, config.requestTimeoutMs / 1000));
            clientTimeout.tv_usec = 0;
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &clientTimeout, sizeof(clientTimeout));
            ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &clientTimeout, sizeof(clientTimeout));

            if (!isClientAllowed(config, clientAddr)) {
                const auto peer = sockaddrToString(clientAddr);
                std::cerr << "SystemMonitor direct maintenance rejected client " << peer
                          << " on " << server.host << ":" << config.listenPort << std::endl;
                sendAll(client, response(
                    403,
                    "Forbidden",
                    "{\"success\":false,\"message\":\"client is not allowed for maintenance mode\"}"
                ));
                ::close(client);
                continue;
            }

            std::string method;
            std::string path;
            std::string query;
            std::string headers;
            std::string body;
            std::string out;
            try {
                const auto raw = readHttpRequest(client, config);
                if (parseRequest(raw, &method, &path, &query, &headers, &body)) {
                    out = handleRequest(config, method, path, query, headers, body, sockaddrToString(clientAddr));
                } else {
                    out = response(400, "Bad Request", "{\"success\":false,\"message\":\"invalid request\"}");
                }
            } catch (const std::exception& ex) {
                out = response(400, "Bad Request", "{\"success\":false,\"message\":\"" + jsonEscape(ex.what()) + "\"}");
            }
            sendAll(client, out);
            ::close(client);
        }
    }

    for (const auto& server : servers) {
        ::close(server.fd);
    }
    return 0;
#endif
}

}  // namespace

namespace edge_gateway {
namespace system_monitor_direct_maintenance {

#ifdef EDGE_DIAGNOSTIC_PROCESS_TEST_HOOKS
void setDirectDiagFaultForTest(bool signalLeader, bool delayCleanupFailure) {
    auto& state = directDiagState();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.signalLeaderForTest = signalLeader;
    state.process.delayCleanupFailure = delayCleanupFailure;
}

bool directDiagOwnerActiveForTest() {
    auto& state = directDiagState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.process.active();
}

bool directDiagOwnerUnavailableForTest() {
    auto& state = directDiagState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.process.unavailable();
}
#endif

std::string otaCapabilitiesJson() {
    std::ostringstream payload;
    payload << "{\"supportedPackageTypes\":[\"config\",\"full\",\"scada\"]"
            << ",\"directUpload\":false"
            << ",\"emsLogic\":{\"editorSourceSchema\":\""
            << GraphEmsRuntimeCapabilities::editorSourceSchema()
            << "\",\"runtimeSchema\":\""
            << GraphEmsRuntimeCapabilities::runtimeSchema()
            << "\",\"compilerContract\":\""
            << GraphEmsRuntimeCapabilities::compilerContract()
            << "\",\"executesEditorSource\":"
            << (GraphEmsRuntimeCapabilities::executesEditorSource() ? "true" : "false")
            << "}"
            << ",\"message\":\"OTA jobs can be started from an artifact URL with the maintenance password\"}";
    return payload.str();
}

void requestStop() {
    g_running = false;
}

bool credentialProvisioned(const SystemMonitorConfig::DirectMaintenanceConfig& config) {
    return credentialProvisionedFor(config);
}

bool verifyPasswordSha256(
    const SystemMonitorConfig::DirectMaintenanceConfig& config,
    const std::string& passwordSha256
) {
    return verifyPasswordSha256For(config, passwordSha256);
}

std::string passwordSha256Hex(const std::string& password) {
    std::string digest;
    if (!MaintenanceCrypto::instance().sha256(password, &digest)) {
        return std::string();
    }
    return toHex(digest);
}

bool provisionCredential(
    const SystemMonitorConfig::DirectMaintenanceConfig& config,
    const std::string& password,
    std::string* error
) {
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (config.credentialFile.empty()) {
        return fail("directMaintenance.credentialFile is empty");
    }
    if (password.size() < 8) {
        return fail("maintenance password must contain at least 8 characters");
    }
    const auto& crypto = MaintenanceCrypto::instance();
    if (!crypto.available()) {
        return fail("libcrypto with PKCS5_PBKDF2_HMAC is not available");
    }
    const auto passwordSha256 = passwordSha256Hex(password);
    std::string salt(16, '\0');
    {
        std::ifstream random("/dev/urandom", std::ios::in | std::ios::binary);
        if (!random.read(&salt[0], static_cast<std::streamsize>(salt.size()))) {
            return fail("cannot read /dev/urandom");
        }
    }
    std::string derived;
    if (passwordSha256.empty() || !crypto.pbkdf2(passwordSha256, salt, kCredentialDefaultIterations, &derived)) {
        return fail("PBKDF2 derivation failed");
    }
    std::ostringstream credential;
    credential << "{\"schema\":\"edge-maintenance-credential-v1\""
               << ",\"kdf\":\"pbkdf2-hmac-sha256\""
               << ",\"input\":\"passwordSha256\""
               << ",\"iterations\":" << kCredentialDefaultIterations
               << ",\"salt\":\"" << toHex(salt) << "\""
               << ",\"hash\":\"" << toHex(derived) << "\""
               << ",\"updatedAtMs\":" << nowMs() << "}\n";
    std::ostringstream authState;
    authState << "{\"paired\":true,\"usingDefaultPassword\":false,\"bootstrapMode\":false"
              << ",\"sensitiveApiEnabled\":true,\"updatedAtMs\":" << nowMs() << "}\n";
    try {
#ifndef _WIN32
        const auto previousMask = ::umask(077);
#endif
        writeTextFileAtomically(config.credentialFile, credential.str());
#ifndef _WIN32
        (void)::chmod(config.credentialFile.c_str(), 0600);
        ::umask(previousMask);
#endif
        if (!config.authStateFile.empty()) {
            writeTextFileAtomically(config.authStateFile, authState.str());
        }
    } catch (const std::exception& ex) {
        return fail(ex.what());
    }
    return true;
}

void validateListenerConfig(const SystemMonitorConfig::DirectMaintenanceConfig& config) {
#ifndef _WIN32
    validateServerConfig(config);
#else
    (void)config;
#endif
}

std::string handleHttpRequest(
    const SystemMonitorConfig::DirectMaintenanceConfig& config,
    const std::string& method,
    const std::string& path,
    const std::string& query,
    const std::string& headers,
    const std::string& body,
    const std::string& clientKey
) {
    return handleRequest(config, method, path, query, headers, body, clientKey);
}

int runFromConfig(const SystemMonitorConfig::DirectMaintenanceConfig& config) {
    try {
        if (!config.enabled) {
            std::cerr << "SystemMonitor direct maintenance is disabled by monitor-service config" << std::endl;
            return 3;
        }
        g_running = true;
        return runServer(config);
    } catch (const std::exception& ex) {
        std::cerr << "ERROR: embedded SystemMonitor direct maintenance failed: " << ex.what() << std::endl;
        return 1;
    }
}


// ---------------------------------------------------------------- v2 bridge
// Shared building blocks for the maintenance v2 channel (src/maintenance_v2).
namespace bridge {

Identity identity(const Config& config) {
    const auto loaded = loadIdentity(config.identityConfigFile);
    Identity out;
    out.machineCode = loaded.machineCode;
    out.imei = loaded.imei;
    out.serialNumber = loaded.serialNumber;
    out.model = loaded.model;
    out.hardwareVersion = loaded.hardwareVersion;
    out.firmwareVersion = loaded.firmwareVersion;
    return out;
}

std::string machineCode(const Config& config) {
    auto code = loadIdentity(config.identityConfigFile).machineCode;
    if (code.empty()) {
        try {
            code = edge_gateway::ConfigLoader::loadAppConfigFromFile(config.appConfigFile).mqtt.clientId;
        } catch (...) {
        }
    }
    return code;
}

AuthStateInfo authState(const Config& config) {
    const auto state = loadAuthState(config);
    AuthStateInfo out;
    out.paired = state.paired;
    out.usingDefaultPassword = state.usingDefaultPassword;
    out.bootstrapMode = state.bootstrapMode;
    out.sensitiveApiEnabled = state.sensitiveApiEnabled;
    return out;
}

LoginResult authenticate(const Config& config, const std::string& passwordSha256, const std::string& clientKey) {
    const auto now = nowMs();
    if (clientLockedOut(config, clientKey, now)) {
        return LoginResult::LockedOut;
    }
    const bool legacyAccepted = config.allowLegacyFixedPassword &&
        constantTimeEquals(normalizedPasswordSha256(passwordSha256), kFixedMaintenancePasswordSha256);
    if (!legacyAccepted && !credentialProvisionedFor(config)) {
        return LoginResult::NotProvisioned;
    }
    if (!verifyPasswordSha256For(config, passwordSha256)) {
        recordAuthResult(config, clientKey, false, now);
        return LoginResult::Invalid;
    }
    recordAuthResult(config, clientKey, true, now);
    return LoginResult::Ok;
}

bool clientAllowed(const Config& config, std::uint32_t ipv4HostOrder) {
#ifndef _WIN32
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(ipv4HostOrder);
    return isClientAllowed(config, addr);
#else
    (void)config;
    (void)ipv4HostOrder;
    return false;
#endif
}

Metrics metrics() {
    Metrics out;
    out.cpuUsage = cpuUsagePercent();
    out.memUsage = memUsagePercent();
    out.diskUsage = diskUsagePercent();
    out.load1 = load1Value();
    out.processCount = countProcesses();
    return out;
}

std::string serviceState(const std::string& unit) {
    return ::serviceState(unit);
}

std::string configSnapshotJson(const Config& config, const std::string& body) {
    return ::configSnapshotJson(config, body);
}

int diagExecute(const Config& config, const std::string& body, std::string* responseBody) {
    // The v2 caller has already authenticated the session token.
    struct Authorized {
        Authorized() { tl_requestAuthorized = true; }
        ~Authorized() { tl_requestAuthorized = false; }
    } authorized;
    const auto result = diagResponseJson(config, body);
    *responseBody = result.body;
    return result.status;
}

#ifdef HAL_OWNER_TEST
// 仅集成测试模拟通过认证的直维会话，使用实际任务解析和异步入口。
std::string submitForTest(const Config& config, const std::string& body) {
    struct Authorized {
        Authorized() { tl_requestAuthorized = true; }
        ~Authorized() { tl_requestAuthorized = false; }
    } authorized;
    return ::startOtaJob(config, body);
}
#endif

std::string otaStatusJson(const Config& config) {
    return ::otaStatusJson(config);
}

std::vector<std::string> configFiles(const Config& config) {
    return collectConfigSnapshotFiles(config);
}

bool isAllowedExistingConfigPath(const Config& config, const std::string& path) {
    return isAllowedConfigPath(config, path);
}

void validateConfigContent(const Config& config, const std::string& path, const std::string& content) {
    validateConfigContentForPath(config, path, content);
}

std::string runShell(const std::string& command, int* exitCode, std::size_t maxOutputBytes) {
    return runShellCommand(command, exitCode, maxOutputBytes);
}

struct Realtime::Impl {
    std::unique_ptr<RealtimeContext> context;
    std::string machineCode;
};

Realtime::Realtime(const Config& config) : impl_(new Impl()) {
    impl_->context = createRealtimeContext(config);
    impl_->machineCode = resolveMachineCode(config, impl_->context->appConfig);
}

Realtime::~Realtime() = default;

PointStoreRouter& Realtime::router() {
    return impl_->context->router;
}

const AppConfig& Realtime::app() const {
    return impl_->context->appConfig;
}

int Realtime::controlResultWaitMs() const {
    return effectiveControlResultWaitMs(app().mqttDriver, impl_->context->deviceConfigs);
}

std::string Realtime::machineCode() const {
    return impl_->machineCode;
}

Optional<WritebackResultRecord> waitForWriteback(
    const PointStoreRouter& router,
    const PointStoreRoute& route,
    const std::string& cmdId,
    std::int64_t acceptedAt,
    int timeoutMs
) {
    return waitForWritebackResult(router, route, cmdId, acceptedAt, timeoutMs);
}

}  // namespace bridge

}  // namespace system_monitor_direct_maintenance
}  // namespace edge_gateway
