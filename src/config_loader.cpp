#include "edge_gateway/config_loader.hpp"
#include "edge_gateway/station_role_policy.hpp"
#include "edge_gateway/device_config_validation.hpp"
#include "edge_gateway/modbus_codec.hpp"
#include "edge_gateway/dlt645_point_rules.hpp"
#include "edge_gateway/json_value.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace edge_gateway {

namespace {

constexpr std::size_t kMqttMinPayloadBytes = 4U * 1024U;
constexpr std::size_t kMqttMaxPayloadBytes = 1U * 1024U * 1024U;
constexpr std::uint64_t kMqttMinRealtimeFileBytes = 16ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kMqttMaxRealtimeFileBytes = 1ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMqttMinRealtimeMessageBytes = 1U * 1024U * 1024U;
constexpr std::size_t kMqttMaxRealtimeMessageBytes = 4U * 1024U * 1024U;
constexpr std::size_t kMqttMinDiskBytes = 1U * 1024U * 1024U;
constexpr std::size_t kMqttMaxDiskBytes = 256U * 1024U * 1024U;
constexpr std::size_t kMqttMaxMemoryMessages = 1000U;
constexpr std::size_t kMqttMaxBatchSize = 1000U;
constexpr int kMqttMaxFlushIntervalMs = 60000;
constexpr int kMqttMaxRetentionMonths = 24;
constexpr int kMqttMaxCleanupIntervalHours = 168;
constexpr std::size_t kMqttForwardEventMinReplayBytes = 1U;
constexpr std::size_t kMqttForwardEventMaxReplayBytes = 64U * 1024U * 1024U;
// Untrusted config text (config apply, OTA) must not be able to exhaust the stack.
constexpr std::size_t kConfigJsonMaxDepth = 64U;
constexpr std::size_t kConfigJsonMaxNodes = 4000000U;

bool isAbsolutePath(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    if (path.front() == '/' || path.front() == '\\') {
        return true;
    }
    return path.size() > 1 && path[1] == ':';
}

std::string directoryOf(const std::string& path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? std::string() : path.substr(0, pos);
}

std::string joinPath(const std::string& base, const std::string& child) {
    if (base.empty()) {
        return child;
    }
    const char last = base.back();
    if (last == '/' || last == '\\') {
        return base + child;
    }
    return base + "/" + child;
}

bool fileExists(const std::string& path) {
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    return input.good();
}

std::string normalizedJsonFormat(std::string value, const std::string& fallback) {
    if (value.empty()) {
        value = fallback;
    }
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if (value == "object") {
        return "object";
    }
    if (value == "array" || value == "compactarray" || value == "compact_array") {
        return "compactArray";
    }
    return fallback.empty() ? "compactArray" : fallback;
}

std::string normalizedDeliveryMode(std::string value) {
    std::string normalized;
    normalized.reserve(value.size());
    for (const auto ch : value) {
        if (ch == '_' || ch == '-' || std::isspace(static_cast<unsigned char>(ch))) {
            continue;
        }
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (normalized == "onchange") return "onChange";
    if (normalized == "periodic") return "periodic";
    if (normalized == "hybrid" || normalized.empty()) return "hybrid";
    throw std::invalid_argument("deliveryMode must be onChange, periodic, or hybrid");
}

int validatedDeliveryMaxLatency(int value) {
    if (value == -1 || value >= 10) {
        return value;
    }
    throw std::invalid_argument("deliveryMaxLatencyMs must be -1 or at least 10ms");
}

std::string resolveRelativeToConfig(const std::string& configPath, const std::string& value) {
    if (value.empty() || isAbsolutePath(value) || fileExists(value)) {
        return value;
    }

    const auto configDir = directoryOf(configPath);
    const auto configParent = directoryOf(configDir);
    const auto configGrandParent = directoryOf(configParent);

    const std::vector<std::string> candidates = {
        joinPath(configDir, value),
        joinPath(configParent, value),
        joinPath(configGrandParent, value)
    };
    for (const auto& candidate : candidates) {
        if (fileExists(candidate)) {
            return candidate;
        }
    }
    return value;
}

void resolveConfigRelativePaths(DeviceConfig& config, const std::string& configPath) {
    if (!config.protocol.standardPointsFile.empty()) {
        config.protocol.standardPointsFile = resolveRelativeToConfig(configPath, config.protocol.standardPointsFile);
    }
}

std::string discoverIdentityConfigFile(const std::string& configPath) {
    const char* envPath = std::getenv("GATEWAY_IDENTITY_CONFIG");
    if (envPath != nullptr && fileExists(envPath)) {
        return envPath;
    }

    const auto configDir = directoryOf(configPath);
    const auto configParent = directoryOf(configDir);
    const auto configGrandParent = directoryOf(configParent);
    const std::vector<std::string> candidates = {
        joinPath(configDir, "device_identity.json"),
        joinPath(configParent, "device_identity.json"),
        joinPath(configGrandParent, "runtime/device_identity.json"),
        "config/runtime/device_identity.json",
        "/opt/modbus-gateway/config/runtime/device_identity.json"
    };
    for (const auto& candidate : candidates) {
        if (fileExists(candidate)) {
            return candidate;
        }
    }
    return std::string();
}

void resolveAppConfigRelativePaths(AppConfig& config, const std::string& configPath) {
    if (config.nodeDeployment.station()) {
        // A station instance is admitted under config/runtime/apps. Never consult the legacy
        // environment, current directory, or a sibling override for an enrolled device identity.
        config.identityConfigFile = joinPath(directoryOf(directoryOf(configPath)), "device_identity.json");
    } else if (!config.identityConfigFile.empty()) {
        config.identityConfigFile = resolveRelativeToConfig(configPath, config.identityConfigFile);
    } else {
        config.identityConfigFile = discoverIdentityConfigFile(configPath);
    }

    for (auto& file : config.deviceConfigFiles) {
        file = resolveRelativeToConfig(configPath, file);
    }

    if (config.computeEngine.pointMappingFile.empty()) {
        // <runtime>/apps/<app>.json -> <runtime>/logic/point-mapping.json
        config.computeEngine.pointMappingFile = joinPath(directoryOf(directoryOf(configPath)), "logic/point-mapping.json");
    } else {
        config.computeEngine.pointMappingFile = resolveRelativeToConfig(configPath, config.computeEngine.pointMappingFile);
    }
    for (auto& rule : config.computeEngine.rules) {
        if (!rule.script.legacyGlListFile.empty()) {
            rule.script.legacyGlListFile = resolveRelativeToConfig(configPath, rule.script.legacyGlListFile);
        }
        if (!rule.script.legacyVarListFile.empty()) {
            rule.script.legacyVarListFile = resolveRelativeToConfig(configPath, rule.script.legacyVarListFile);
        }
        if (!rule.script.graphFile.empty()) {
            rule.script.graphFile = resolveRelativeToConfig(configPath, rule.script.graphFile);
        }
        if (!rule.script.graphStateFile.empty()) {
            rule.script.graphStateFile = resolveRelativeToConfig(configPath, rule.script.graphStateFile);
        }
    }

    auto& maintenance = config.systemMonitor.directMaintenance;
    if (maintenance.identityConfigFile.empty()) {
        maintenance.identityConfigFile = config.identityConfigFile;
    } else {
        maintenance.identityConfigFile = resolveRelativeToConfig(configPath, maintenance.identityConfigFile);
    }
    if (maintenance.appConfigFile.empty()) {
        maintenance.appConfigFile = configPath;
    } else {
        maintenance.appConfigFile = resolveRelativeToConfig(configPath, maintenance.appConfigFile);
    }
    if (!maintenance.otaAppConfigFile.empty()) {
        maintenance.otaAppConfigFile = resolveRelativeToConfig(configPath, maintenance.otaAppConfigFile);
    }
    if (!maintenance.authStateFile.empty()) {
        maintenance.authStateFile = resolveRelativeToConfig(configPath, maintenance.authStateFile);
    }
    if (!maintenance.otaStatusFile.empty()) {
        maintenance.otaStatusFile = resolveRelativeToConfig(configPath, maintenance.otaStatusFile);
    }
    if (!maintenance.credentialFile.empty()) {
        maintenance.credentialFile = resolveRelativeToConfig(configPath, maintenance.credentialFile);
    }
}

using json::JsonValue;
using json::JsonMember;
using json::JsonObject;
using json::JsonArray;
using json::JsonParser;

const JsonValue* findValue(const JsonValue::Object& object, const char* key) {
    for (const auto& entry : object.values) {
        if (entry.key == key) {
            return entry.value.get();
        }
    }
    return nullptr;
}

std::string requireString(const JsonValue::Object& object, const char* key, const std::string& defaultValue = "") {
    const auto* value = findValue(object, key);
    if (value == nullptr || value->isNull()) {
        return defaultValue;
    }
    return value->asString();
}

std::string topicWithSuffix(const std::string& base, const std::string& suffix) {
    if (base.empty()) {
        return base;
    }
    const std::string targetSuffix = "/" + suffix;
    if (base.size() >= targetSuffix.size() &&
        base.compare(base.size() - targetSuffix.size(), targetSuffix.size(), targetSuffix) == 0) {
        return base;
    }
    return base + targetSuffix;
}

bool requireBool(const JsonValue::Object& object, const char* key, bool defaultValue = false) {
    const auto* value = findValue(object, key);
    if (value == nullptr || value->isNull()) {
        return defaultValue;
    }
    return value->asBool();
}

int requireInt(const JsonValue::Object& object, const char* key, int defaultValue = 0) {
    const auto* value = findValue(object, key);
    if (value == nullptr || value->isNull()) {
        return defaultValue;
    }
    const auto number = value->asNumber();
    // Out-of-range double->int conversion is undefined behaviour; reject it explicitly.
    if (!std::isfinite(number) ||
        number < static_cast<double>(std::numeric_limits<int>::min()) ||
        number > static_cast<double>(std::numeric_limits<int>::max())) {
        throw std::invalid_argument(std::string("integer config value out of range: ") + key);
    }
    return static_cast<int>(number);
}

std::size_t requireSize(const JsonValue::Object& object, const char* key, std::size_t defaultValue = 0) {
    const auto* value = findValue(object, key);
    if (value == nullptr || value->isNull()) {
        return defaultValue;
    }
    return static_cast<std::size_t>(value->asNumber());
}

std::int64_t requireInt64(const JsonValue::Object& object, const char* key, std::int64_t defaultValue = 0) {
    const auto* value = findValue(object, key);
    if (value == nullptr || value->isNull()) {
        return defaultValue;
    }
    return static_cast<std::int64_t>(value->asNumber());
}

std::size_t boundedSize(std::size_t value, std::size_t minValue, std::size_t maxValue) {
    return std::min(maxValue, std::max(minValue, value));
}

std::uint64_t boundedUInt64(std::uint64_t value, std::uint64_t minValue, std::uint64_t maxValue) {
    return std::min(maxValue, std::max(minValue, value));
}

int boundedInt(int value, int minValue, int maxValue) {
    return std::min(maxValue, std::max(minValue, value));
}

void normalizeCollectConfig(CollectConfig& config) {
    if (config.maxRequestRegisters <= 0) {
        config.maxRequestRegisters = config.maxBatchRegisters;
    }
    config.maxRequestRegisters = boundedInt(config.maxRequestRegisters, 1, 125);
    config.maxBatchRegisters = boundedInt(config.maxBatchRegisters, 1, config.maxRequestRegisters);
    config.offlineFailureThreshold = std::max(1, config.offlineFailureThreshold);
    config.recoverySuccessThreshold = std::max(1, config.recoverySuccessThreshold);
    config.slaveFailureBackoffThreshold = std::max(1, config.slaveFailureBackoffThreshold);
    config.slaveFailureBackoffCycles = std::max(0, config.slaveFailureBackoffCycles);
    config.slaveFailureBackoffMs = std::max(0, config.slaveFailureBackoffMs);
    config.taskFailureBackoffThreshold = std::max(1, config.taskFailureBackoffThreshold);
    config.taskFailureBackoffCycles = std::max(0, config.taskFailureBackoffCycles);
    config.taskFailureBackoffMaxCycles = std::max(config.taskFailureBackoffCycles, config.taskFailureBackoffMaxCycles);
    config.taskFailureBackoffMs = std::max(0, config.taskFailureBackoffMs);
    config.taskFailureBackoffMaxMs = std::max(config.taskFailureBackoffMs, config.taskFailureBackoffMaxMs);
    config.realtimeTaskFailureBackoffCycles = std::max(0, config.realtimeTaskFailureBackoffCycles);
    config.realtimeTaskFailureBackoffMaxCycles = std::max(
        config.realtimeTaskFailureBackoffCycles,
        config.realtimeTaskFailureBackoffMaxCycles
    );
    config.realtimeTaskFailureBackoffMs = std::max(0, config.realtimeTaskFailureBackoffMs);
    config.realtimeTaskFailureBackoffMaxMs = std::max(
        config.realtimeTaskFailureBackoffMs,
        config.realtimeTaskFailureBackoffMaxMs
    );
    config.failureGoodValueGraceMs = std::max(0, config.failureGoodValueGraceMs);
    config.failureBadQualityThreshold = std::max(1, config.failureBadQualityThreshold);
    config.staleAfterIntervals = std::max(0, config.staleAfterIntervals);
    config.staleAfterMinMs = std::max(0, config.staleAfterMinMs);
    config.adaptiveSplitMaxRegisters = std::max(1, config.adaptiveSplitMaxRegisters);
    config.adaptiveSplitMaxDepth = std::max(1, config.adaptiveSplitMaxDepth);
    config.adaptiveSplitLeafProbeBudget = std::max(0, config.adaptiveSplitLeafProbeBudget);
    config.offlineProbeTaskCount = std::max(1, config.offlineProbeTaskCount);
    config.offlineProbeIntervalMs = std::max(0, config.offlineProbeIntervalMs);
    config.runtimeMeterBatchSize = std::max(1, config.runtimeMeterBatchSize);
    config.maxTasksPerMeterPerCycle = std::max(1, config.maxTasksPerMeterPerCycle);
    config.realtimeMaxTasksPerMeterPerCycle = std::max(
        config.maxTasksPerMeterPerCycle,
        config.realtimeMaxTasksPerMeterPerCycle
    );
    config.maxGapRegisters = boundedInt(config.maxGapRegisters, 0, config.maxBatchRegisters - 1);
    config.backgroundTaskIntervalMs = std::max(0, config.backgroundTaskIntervalMs);
    config.realtimeAdaptiveSplitLeafProbeBudget = std::max(
        config.adaptiveSplitLeafProbeBudget,
        config.realtimeAdaptiveSplitLeafProbeBudget
    );
}

double requireDouble(const JsonValue::Object& object, const char* key, double defaultValue = 0.0) {
    const auto* value = findValue(object, key);
    if (value == nullptr || value->isNull()) {
        return defaultValue;
    }
    return value->asNumber();
}

std::vector<std::string> parseStringArray(const JsonValue* value) {
    std::vector<std::string> result;
    if (value == nullptr || value->isNull()) {
        return result;
    }
    for (const auto& item : value->asArray().values) {
        result.push_back(item->asString());
    }
    return result;
}

std::vector<double> parseDoubleArray(const JsonValue* value) {
    std::vector<double> result;
    if (value == nullptr || value->isNull()) {
        return result;
    }
    for (const auto& item : value->asArray().values) {
        result.push_back(item->asNumber());
    }
    return result;
}

std::unordered_map<std::string, std::string> parseStringMap(const JsonValue* value) {
    std::unordered_map<std::string, std::string> result;
    if (value == nullptr || value->isNull()) {
        return result;
    }
    for (const auto& entry : value->asObject().values) {
        result[entry.key] = entry.value->asString();
    }
    return result;
}

std::string jsonScalarToString(const JsonValue& value) {
    if (value.isString()) {
        return value.asString();
    }
    if (value.isNumber()) {
        std::ostringstream out;
        out << value.asNumber();
        return out.str();
    }
    if (value.isBool()) {
        return value.asBool() ? "true" : "false";
    }
    return {};
}

CachePolicy parseCachePolicy(const JsonValue* value) {
    CachePolicy policy;
    if (value == nullptr || value->isNull()) {
        return policy;
    }
    const auto& object = value->asObject();
    policy.ttlExplicit = value->find("ttlMs") != nullptr;
    policy.storeLatest = requireBool(object, "storeLatest", policy.storeLatest);
    policy.storeHistory = requireBool(object, "storeHistory", policy.storeHistory);
    policy.historySize = requireSize(object, "historySize", policy.historySize);
    policy.ttlMs = requireInt64(object, "ttlMs", policy.ttlMs);
    return policy;
}

// read.can.invalidRawValues entry: a non-negative integer or a "0x..." hex string (for 64-bit patterns).
std::uint64_t parseCanRawValue(const JsonValue& item) {
    if (item.isString()) {
        const auto& text = item.asString();
        std::size_t used = 0;
        if (text.size() < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X') ||
            text.find_first_not_of("0123456789abcdefABCDEF", 2) != std::string::npos || text.size() > 18) {
            throw std::invalid_argument("read.can.invalidRawValues entry must be an integer or 0x hex: " + text);
        }
        return std::stoull(text.substr(2), &used, 16);
    }
    const auto number = item.asNumber();
    if (!(number >= 0.0) || number > 9007199254740992.0 || number != std::floor(number)) {
        throw std::invalid_argument("read.can.invalidRawValues entry must be a non-negative integer");
    }
    return static_cast<std::uint64_t>(number);
}

CanSignalSpec parseCanSignalSpec(const JsonValue* value) {
    CanSignalSpec spec;
    if (value == nullptr || value->isNull()) {
        return spec;
    }
    const auto& object = value->asObject();
    spec.receiveTimeoutExplicit = value->find("receiveTimeoutMs") != nullptr;
    spec.frameId = requireString(object, "frameId", spec.frameId);
    spec.extended = requireBool(object, "extended", spec.extended);
    spec.dlc = requireInt(object, "dlc", spec.dlc);
    spec.byteOffset = requireInt(object, "byteOffset", spec.byteOffset);
    spec.bitOffset = requireInt(object, "bitOffset", spec.bitOffset);
    spec.bitLength = requireInt(object, "bitLength", spec.bitLength);
    spec.bitOrder = requireString(object, "bitOrder", spec.bitOrder);
    spec.endian = requireString(object, "endian", spec.endian);
    spec.receiveTimeoutMs = requireInt(object, "receiveTimeoutMs", spec.receiveTimeoutMs);
    spec.remoteRequest = requireBool(object, "remoteRequest", spec.remoteRequest);
    spec.payloadTemplate = requireString(object, "payloadTemplate", spec.payloadTemplate);
    spec.fd = requireBool(object, "fd", spec.fd);
    spec.pulse = requireBool(object, "pulse", spec.pulse);
    spec.pulseIdleValue = requireDouble(object, "pulseIdleValue", spec.pulseIdleValue);
    spec.templateSafe = requireBool(object, "templateSafe", spec.templateSafe);
    if (const auto* invalid = value->find("invalidRawValues")) {
        if (!invalid->isNull()) {
            for (const auto& item : invalid->asArray().values) {
                spec.invalidRawValues.push_back(parseCanRawValue(*item));
            }
        }
    }
    return spec;
}

IecPointSpec parseIecPointSpec(const JsonValue* value) {
    IecPointSpec spec;
    if (value == nullptr || value->isNull()) {
        return spec;
    }
    const auto& object = value->asObject();
    spec.ioa = requireInt(object, "ioa", spec.ioa);
    spec.typeId = requireInt(object, "typeId", spec.typeId);
    spec.cause = requireInt(object, "cause", spec.cause);
    spec.commonAddress = requireInt(object, "commonAddress", spec.commonAddress);
    spec.functionType = requireInt(object, "functionType", spec.functionType);
    spec.informationNumber = requireInt(object, "informationNumber", spec.informationNumber);
    spec.elementIndex = requireInt(object, "elementIndex", spec.elementIndex);
    spec.valueKind = requireString(object, "valueKind", spec.valueKind);
    spec.selectBeforeExecute = requireBool(object, "selectBeforeExecute", spec.selectBeforeExecute);
    spec.waitActivationTermination = requireBool(object, "waitActivationTermination", spec.waitActivationTermination);
    spec.qualifier = requireInt(object, "qualifier", spec.qualifier);
    spec.timeoutMs = boundedInt(requireInt(object, "timeoutMs", spec.timeoutMs), 100, 60000);
    return spec;
}

ReadSpec parseReadSpec(const JsonValue* value) {
    ReadSpec spec;
    if (value == nullptr || value->isNull()) {
        return spec;
    }
    const auto& object = value->asObject();
    spec.intervalExplicit = value->find("intervalMs") != nullptr;
    spec.enable = requireBool(object, "enable", spec.enable);
    spec.function = requireInt(object, "function", spec.function);
    spec.length = requireInt(object, "length", spec.length);
    spec.dataType = requireString(object, "dataType", spec.dataType);
    if (const auto* words = value->find("invalidRawWords")) {
        for (const auto& word : words->asArray().values) {
            const auto number = word->asNumber();
            if (!std::isfinite(number) || number < 0 || number > 65535 || std::floor(number) != number) {
                throw std::invalid_argument("read.invalidRawWords must contain uint16 integers");
            }
            spec.invalidRawWords.push_back(static_cast<std::uint16_t>(number));
        }
        if (!spec.invalidRawWords.empty() && spec.function != 3 && spec.function != 4) {
            throw std::invalid_argument("read.invalidRawWords requires register reads");
        }
    }
    spec.scale = requireDouble(object, "scale", spec.scale);
    spec.offset = requireDouble(object, "offset", spec.offset);
    spec.byteOrder = requireString(object, "byteOrder", spec.byteOrder);
    spec.signedFlag = requireBool(object, "signed", spec.signedFlag);
    spec.unit = requireString(object, "unit", spec.unit);
    spec.intervalMs = requireInt(object, "intervalMs", spec.intervalMs);
    spec.bit = requireInt(object, "bit", spec.bit);
    spec.gpio = requireInt(object, "gpio", spec.gpio);
    spec.activeHigh = requireBool(object, "activeHigh", spec.activeHigh);
    spec.debounceMs = requireInt(object, "debounceMs", spec.debounceMs);
    if (const auto* dlt645 = value->find("dlt645")) {
        const auto& dlt645Object = dlt645->asObject();
        // scale/decoder are not read.dlt645 fields: reject instead of silently ignoring them.
        for (const char* misplaced : {"scale", "decoder"}) {
            if (dlt645->find(misplaced) != nullptr) {
                throw std::invalid_argument(std::string("read.dlt645.") + misplaced +
                    " is not supported; use read.scale / read.dataType");
            }
        }
        spec.dlt645Di = requireString(dlt645Object, "di", spec.dlt645Di);
        spec.dlt645ByteCount = requireInt(dlt645Object, "byteCount", spec.dlt645ByteCount);
        spec.dlt645Offset = requireInt(dlt645Object, "offset", spec.dlt645Offset);
        if (spec.dlt645ByteCount > 0 && spec.length <= 1) {
            spec.length = spec.dlt645ByteCount;
        }
    }
    spec.can = parseCanSignalSpec(value->find("can"));
    spec.iec = parseIecPointSpec(value->find("iec"));
    spec.cachePolicy = parseCachePolicy(value->find("cachePolicy"));
    if (value->find("byteOrder") == nullptr || spec.byteOrder.empty()) {
        // Unset: the type's natural big-endian order (ABCD for 32-bit), never a 16-bit "AB" that
        // cannot decode a 32-bit value.
        const auto canonical = spec.dataType == "uint32_base10000" ? std::string("ABCD")
            : ModbusCodec::canonicalByteOrder(spec.dataType);
        if (!canonical.empty()) spec.byteOrder = canonical;
    }
    return spec;
}

WriteSpec parseWriteSpec(const JsonValue* value) {
    WriteSpec spec;
    if (value == nullptr || value->isNull()) {
        return spec;
    }
    const auto& object = value->asObject();
    spec.enable = requireBool(object, "enable", spec.enable);
    spec.address = requireInt(object, "address", spec.address);
    spec.function = requireInt(object, "function", spec.function);
    spec.length = requireInt(object, "length", spec.length);
    spec.dataType = requireString(object, "dataType", spec.dataType);
    spec.scale = requireDouble(object, "scale", spec.scale);
    spec.offset = requireDouble(object, "offset", spec.offset);
    spec.byteOrder = requireString(object, "byteOrder", spec.byteOrder);
    if (const auto* minValue = value->find("min")) {
        if (!minValue->isNull()) {
            spec.minValue = minValue->asNumber();
        }
    }
    if (const auto* maxValue = value->find("max")) {
        if (!maxValue->isNull()) {
            spec.maxValue = maxValue->asNumber();
        }
    }
    if (const auto* startupValue = value->find("startupValue")) {
        if (!startupValue->isNull()) {
            spec.startupValue = startupValue->asNumber();
        }
    }
    spec.step = requireDouble(object, "step", spec.step);
    spec.allowedValues = parseDoubleArray(value->find("allowedValues"));
    spec.verifyAfterWrite = requireBool(object, "verifyAfterWrite", spec.verifyAfterWrite);
    spec.verifyDelayMs = requireInt(object, "verifyDelayMs", spec.verifyDelayMs);
    spec.verifyByRead = requireBool(object, "verifyByRead", spec.verifyByRead);
    {
        const auto verifyIndex = requireInt(object, "verifyIndex", 0);
        if (verifyIndex < 0) {
            throw std::invalid_argument("write.verifyIndex must be a point index");
        }
        spec.verifyIndex = static_cast<std::uint32_t>(verifyIndex);
    }
    if (const auto* verifyValue = value->find("verifyValue")) {
        if (!verifyValue->isNull()) {
            spec.verifyValue = verifyValue->asNumber();
        }
    }
    spec.verifyTimeoutMs = requireInt(object, "verifyTimeoutMs", spec.verifyTimeoutMs);
    spec.feedbackAlarmDelayMs = requireInt(object, "feedbackAlarmDelayMs", spec.feedbackAlarmDelayMs);
    spec.feedbackRecoveryMs = requireInt(object, "feedbackRecoveryMs", spec.feedbackRecoveryMs);
    {
        const auto alarmIndex = requireInt(object, "feedbackAlarmIndex", 0);
        if (alarmIndex < 0) {
            throw std::invalid_argument("write.feedbackAlarmIndex must be a point index");
        }
        spec.feedbackAlarmIndex = static_cast<std::uint32_t>(alarmIndex);
    }
    if (const auto* dlt645 = value->find("dlt645")) {
        const auto& dlt645Object = dlt645->asObject();
        spec.dlt645.di = requireString(dlt645Object, "di", spec.dlt645.di);
        spec.dlt645.dataType = requireString(dlt645Object, "dataType", spec.dataType);
        spec.dlt645.byteCount = requireInt(dlt645Object, "byteCount", spec.dlt645.byteCount);
        spec.dlt645.unit = requireInt(dlt645Object, "unit", spec.dlt645.unit);
        spec.dlt645.fixedDataHex = requireString(
            dlt645Object,
            "fixedDataHex",
            spec.dlt645.fixedDataHex
        );
        spec.dlt645.verifyPointCode = requireString(dlt645Object, "verifyPointCode", spec.dlt645.verifyPointCode);
        {
            const auto verifyIndex = requireInt(dlt645Object, "verifyIndex", 0);
            if (verifyIndex < 0) throw std::invalid_argument("write.dlt645.verifyIndex must be a point index");
            spec.dlt645.verifyIndex = static_cast<std::uint32_t>(verifyIndex);
        }
        if (const auto* verifyValue = dlt645->find("verifyValue")) {
            if (!verifyValue->isNull()) spec.dlt645.verifyValue = verifyValue->asNumber();
        }
        spec.dlt645.verifyTimeoutMs = requireInt(dlt645Object, "verifyTimeoutMs", spec.dlt645.verifyTimeoutMs);
        spec.dlt645.controlType = requireString(dlt645Object, "controlType", spec.dlt645.controlType);
        spec.dlt645.validitySeconds = requireInt(dlt645Object, "validitySeconds", spec.dlt645.validitySeconds);
    }
    spec.can = parseCanSignalSpec(value->find("can"));
    spec.iec = parseIecPointSpec(value->find("iec"));
    if (value->find("byteOrder") == nullptr || spec.byteOrder.empty()) {
        // Unset: the type's natural order. The old "AB" default silently wrote only the high word of
        // 32-bit values.
        const auto canonical = ModbusCodec::canonicalByteOrder(spec.dataType);
        if (!canonical.empty()) spec.byteOrder = canonical;
    }
    return spec;
}

int normalizeNorthboundReadFunction(const std::string& area, int configuredFunction) {
    if (configuredFunction == 1 || configuredFunction == 2 ||
        configuredFunction == 3 || configuredFunction == 4) {
        return configuredFunction;
    }
    if (area == "coil" || area == "coils") {
        return 1;
    }
    if (area == "discrete_input" || area == "discrete_inputs") {
        return 2;
    }
    if (area == "input_register" || area == "input_registers") {
        return 4;
    }
    return 3;
}

ModbusNorthboundMappingConfig parseNorthboundMapping(const JsonValue* value, const ReadSpec& read) {
    ModbusNorthboundMappingConfig mapping;
    mapping.length = std::max(1, read.length);
    mapping.dataType = read.dataType.empty() ? "uint16" : read.dataType;
    mapping.scale = read.scale;
    mapping.offset = read.offset;
    mapping.byteOrder = read.byteOrder;
    if (value == nullptr || value->isNull()) {
        return mapping;
    }
    const auto& object = value->asObject();
    mapping.enabled = requireBool(object, "enabled", mapping.enabled);
    mapping.unitId = requireInt(object, "unitId", mapping.unitId);
    mapping.area = requireString(object, "area", mapping.area);
    const bool hasReadFunction = value->find("readFunction") != nullptr;
    mapping.readFunction = hasReadFunction
        ? requireInt(object, "readFunction", mapping.readFunction)
        : normalizeNorthboundReadFunction(mapping.area, 0);
    mapping.address = requireInt(object, "address", mapping.address);
    mapping.length = requireInt(object, "length", mapping.length);
    mapping.dataType = requireString(object, "dataType", mapping.dataType);
    mapping.scale = requireDouble(object, "scale", mapping.scale);
    mapping.offset = requireDouble(object, "offset", mapping.offset);
    mapping.byteOrder = requireString(object, "byteOrder", mapping.byteOrder);
    mapping.writeEnabled = requireBool(object, "writeEnabled", mapping.writeEnabled);
    mapping.writeFunction = requireInt(object, "writeFunction", mapping.writeFunction);
    mapping.onInvalid = requireString(object, "onInvalid", mapping.onInvalid);
    const auto* sentinel = value->find("sentinel");
    if (sentinel != nullptr && !sentinel->isNull()) {
        mapping.sentinel = sentinel->asNumber();
    }
    mapping.readFunction = normalizeNorthboundReadFunction(mapping.area, mapping.readFunction);
    mapping.unitId = boundedInt(mapping.unitId, 0, 255);
    mapping.length = std::max(1, mapping.length);
    return mapping;
}

AlarmRuleConfig parseAlarmRule(const JsonValue& value) {
    AlarmRuleConfig rule;
    const auto& object = value.asObject();
    rule.type = requireString(object, "type");
    rule.threshold = requireDouble(object, "threshold", rule.threshold);
    rule.reportRecovery = requireBool(object, "reportRecovery", rule.reportRecovery);
    rule.persistValue = requireString(object, "persistValue", rule.persistValue);
    return rule;
}

ValueNormalizeMapping parseNormalizeMapping(const JsonValue& value) {
    ValueNormalizeMapping mapping;
    const auto& object = value.asObject();
    if (const auto* rawValue = findValue(object, "rawValue")) {
        mapping.rawValue = jsonScalarToString(*rawValue);
    }
    mapping.rawLabel = requireString(object, "rawLabel", mapping.rawLabel);
    mapping.standardValue = requireDouble(object, "standardValue", mapping.standardValue);
    mapping.standardLabel = requireString(object, "standardLabel", mapping.standardLabel);
    return mapping;
}

ValueNormalizeFaultRule parseNormalizeFaultRule(const JsonValue& value) {
    ValueNormalizeFaultRule rule;
    const auto& object = value.asObject();
    rule.sourcePointCode = requireString(object, "sourcePointCode", rule.sourcePointCode);
    if (const auto* triggerValue = findValue(object, "triggerValue")) {
        rule.triggerValue = jsonScalarToString(*triggerValue);
    }
    rule.standardValue = requireDouble(object, "standardValue", rule.standardValue);
    rule.standardLabel = requireString(object, "standardLabel", rule.standardLabel);
    return rule;
}

ValueNormalizeConfig parseValueNormalizeConfig(const JsonValue* value) {
    ValueNormalizeConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.type = requireString(object, "type", config.type);
    config.targetIndex = static_cast<std::uint32_t>(std::max(0, requireInt(object, "targetIndex", 0)));
    config.targetPointCode = requireString(object, "targetPointCode", config.targetPointCode);
    config.targetSemanticRole = requireString(object, "targetSemanticRole", config.targetSemanticRole);
    config.targetName = requireString(object, "targetName", config.targetName);
    config.unknownValue = requireDouble(object, "unknownValue", config.unknownValue);
    config.unknownLabel = requireString(object, "unknownLabel", config.unknownLabel);

    if (const auto* mappings = value->find("mappings")) {
        for (const auto& item : mappings->asArray().values) {
            auto mapping = parseNormalizeMapping(*item);
            if (!mapping.rawValue.empty()) {
                config.mappings.push_back(std::move(mapping));
            }
        }
    }
    if (config.mappings.empty()) {
        if (const auto* map = value->find("map")) {
            for (const auto& entry : map->asObject().values) {
                ValueNormalizeMapping mapping;
                mapping.rawValue = entry.key;
                if (entry.value->isObject()) {
                    const auto& mapValue = entry.value->asObject();
                    mapping.rawLabel = requireString(mapValue, "rawLabel", mapping.rawLabel);
                    mapping.standardValue = requireDouble(mapValue, "standardValue", mapping.standardValue);
                    mapping.standardLabel = requireString(mapValue, "standardLabel", mapping.standardLabel);
                } else if (entry.value->isNumber()) {
                    mapping.standardValue = entry.value->asNumber();
                } else if (entry.value->isString()) {
                    mapping.standardLabel = entry.value->asString();
                }
                config.mappings.push_back(std::move(mapping));
            }
        }
    }

    if (const auto* rules = value->find("faultRules")) {
        for (const auto& item : rules->asArray().values) {
            auto rule = parseNormalizeFaultRule(*item);
            if (!rule.sourcePointCode.empty() && !rule.triggerValue.empty()) {
                config.faultRules.push_back(std::move(rule));
            }
        }
    }
    return config;
}

PointDefinition parsePointDefinition(const JsonValue& value) {
    PointDefinition point;
    const auto& object = value.asObject();
    point.index = static_cast<std::uint32_t>(requireInt(object, "index", 0));
    point.pointCode = requireString(object, "pointCode");
    point.name = requireString(object, "name");
    point.desc = requireString(object, "desc");
    point.category = requireString(object, "category");
    point.address = requireInt(object, "address", point.address);
    point.enabled = requireBool(object, "enabled", point.enabled);
    point.isStore = requireBool(object, "isStore", point.isStore);
    point.fullUpload = requireBool(object, "fullUpload", point.fullUpload);
    point.reportOnChange = requireBool(object, "reportOnChange", point.reportOnChange);
    point.persistOnChange = requireBool(object, "persistOnChange", point.persistOnChange);
    point.persistIntervalSec = requireInt(object, "persistIntervalSec", point.persistIntervalSec);
    point.collectPriority = std::max(0, requireInt(object, "collectPriority", point.collectPriority));
    if (const auto* initialValue = value.find("initialValue")) {
        if (!initialValue->isNull()) {
            point.initialValue = initialValue->asNumber();
        }
    }
    point.retain = requireBool(object, "retain", point.retain);
    point.tags = parseStringArray(value.find("tags"));
    point.read = parseReadSpec(value.find("read"));
    point.write = parseWriteSpec(value.find("write"));
    const auto topLevelDataType = requireString(object, "dataType", "");
    if (!topLevelDataType.empty()) {
        if (point.read.dataType.empty()) {
            point.read.dataType = topLevelDataType;
        }
        if (point.write.dataType.empty()) {
            point.write.dataType = topLevelDataType;
        }
    }
    const auto topLevelUnit = requireString(object, "unit", "");
    if (!topLevelUnit.empty() && point.read.unit.empty()) {
        point.read.unit = topLevelUnit;
    }
    if (const auto* scale = value.find("scale")) {
        const auto parsedScale = scale->asNumber();
        if (std::abs(point.read.scale - 1.0) < 1e-12) {
            point.read.scale = parsedScale;
        }
        if (std::abs(point.write.scale - 1.0) < 1e-12) {
            point.write.scale = parsedScale;
        }
    }
    if (const auto* offset = value.find("offset")) {
        const auto parsedOffset = offset->asNumber();
        if (std::abs(point.read.offset) < 1e-12) {
            point.read.offset = parsedOffset;
        }
        if (std::abs(point.write.offset) < 1e-12) {
            point.write.offset = parsedOffset;
        }
    }
    point.northbound = parseNorthboundMapping(value.find("northbound"), point.read);
    if (const auto* forward = value.find("forward")) {
        point.northbound = parseNorthboundMapping(forward, point.read);
    }
    if (const auto* alarms = value.find("alarms")) {
        for (const auto& item : alarms->asArray().values) {
            point.alarms.push_back(parseAlarmRule(*item));
        }
    }
    point.valueMap = parseStringMap(value.find("valueMap"));
    point.normalize = parseValueNormalizeConfig(value.find("normalize"));
    return point;
}

StartupWriteConfig parseStartupWriteConfig(const JsonValue& value) {
    StartupWriteConfig config;
    const auto& object = value.asObject();
    config.pointCode = requireString(object, "pointCode", config.pointCode);
    config.meterCode = requireString(object, "meterCode", config.meterCode);
    config.value = requireDouble(object, "value", config.value);
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.delayMs = std::max(0, requireInt(object, "delayMs", config.delayMs));
    config.repeat = std::max(1, requireInt(object, "repeat", config.repeat));
    config.repeatIntervalMs = std::max(0, requireInt(object, "repeatIntervalMs", config.repeatIntervalMs));
    config.reason = requireString(object, "reason", config.reason);
    return config;
}

std::string canonicalFourRemoteCategory(const std::string& key) {
    std::string normalized;
    normalized.reserve(key.size());
    for (const auto ch : key) {
        if (std::isalnum(static_cast<unsigned char>(ch)) != 0) {
            normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }

    if (normalized == "yx" ||
        normalized == "status" ||
        normalized == "signal" ||
        normalized == "signals" ||
        normalized == "teleindication" ||
        normalized == "remoteindication" ||
        normalized == "remotesignal" ||
        normalized == "remotesignals") {
        return "teleindication";
    }
    if (normalized == "yc" ||
        normalized == "telemetry" ||
        normalized == "measurement" ||
        normalized == "measurements" ||
        normalized == "telemetering" ||
        normalized == "remotemeasurement" ||
        normalized == "remotemeasurements") {
        return "telemetry";
    }
    if (normalized == "yk" ||
        normalized == "control" ||
        normalized == "controls" ||
        normalized == "telecontrol" ||
        normalized == "remotecontrol" ||
        normalized == "remotecontrols") {
        return "telecontrol";
    }
    if (normalized == "yt" ||
        normalized == "setting" ||
        normalized == "settings" ||
        normalized == "setpoint" ||
        normalized == "setpoints" ||
        normalized == "telesetting" ||
        normalized == "teleadjust" ||
        normalized == "remoteadjust" ||
        normalized == "remoteadjustment" ||
        normalized == "remoteregulation") {
        return "telesetting";
    }

    return key;
}

void appendPointArray(
    const JsonValue& value,
    const std::string& groupKey,
    std::vector<PointDefinition>& points
) {
    if (value.isNull()) {
        return;
    }

    const JsonValue* arrayValue = &value;
    if (value.isObject()) {
        if (const auto* nested = value.find("points")) {
            arrayValue = nested;
        }
    }
    if (arrayValue == nullptr || !arrayValue->isArray()) {
        return;
    }

    const auto category = canonicalFourRemoteCategory(groupKey);
    for (const auto& item : arrayValue->asArray().values) {
        auto point = parsePointDefinition(*item);
        if (point.category.empty()) {
            point.category = category;
        }
        points.push_back(std::move(point));
    }
}

void appendGroupedPoints(const JsonValue* value, std::vector<PointDefinition>& points) {
    if (value == nullptr || value->isNull()) {
        return;
    }
    if (value->isArray()) {
        appendPointArray(*value, "telemetry", points);
        return;
    }

    const auto& object = value->asObject();
    for (const auto& entry : object.values) {
        appendPointArray(*entry.value, entry.key, points);
    }
}

void appendPointGroups(const JsonValue& owner, std::vector<PointDefinition>& points) {
    static const char* const kGroupFields[] = {
        "pointGroups",
        "iecPointGroups",
        "fourRemote",
        "fourRemotePoints",
        "pointsByType",
        "pointsByCategory"
    };

    for (const auto* field : kGroupFields) {
        appendGroupedPoints(owner.find(field), points);
    }
}

LogicalDeviceConfig parseLogicalDevice(const JsonValue& value, int defaultSlave) {
    LogicalDeviceConfig device;
    const auto& object = value.asObject();
    device.meterCode = requireString(object, "meterCode");
    device.deviceName = requireString(object, "deviceName");
    device.enabled = requireBool(object, "enabled", device.enabled);
    device.slave = requireInt(object, "slave", defaultSlave);
    device.address = requireString(object, "address", device.address);
    device.onlineTimeoutExplicit = value.find("onlineTimeoutMs") != nullptr;
    device.onlineTimeoutMs = requireInt(object, "onlineTimeoutMs", device.onlineTimeoutMs);
    device.onlineFrameIds = parseStringArray(value.find("onlineFrameIds"));
    {
        const auto positionIndex = requireInt(object, "positionReadBackIndex", 0);
        if (positionIndex < 0) throw std::invalid_argument("meters[].positionReadBackIndex must be a point index");
        device.positionReadBackIndex = static_cast<std::uint32_t>(positionIndex);
    }
    if (const auto* points = value.find("points")) {
        device.points.reserve(points->asArray().values.size());
        for (const auto& item : points->asArray().values) {
            device.points.push_back(parsePointDefinition(*item));
        }
    }
    appendPointGroups(value, device.points);
    return device;
}

SerialRs485Config parseRs485(const JsonValue* value) {
    SerialRs485Config rs485;
    if (value == nullptr) {
        return rs485;
    }
    if (!value->isObject()) {
        throw std::invalid_argument("transport.rs485 must be an object");
    }
    const auto& object = value->asObject();
    for (const auto& member : object.values) {
        if (member.key != "enabled" && member.key != "rtsOnSend" && member.key != "rtsAfterSend" &&
            member.key != "delayRtsBeforeSendMs" && member.key != "delayRtsAfterSendMs") {
            throw std::invalid_argument("transport.rs485." + member.key + " is not a known field");
        }
    }
    // Present fields must have the exact type: a string "true" or a fractional delay is a typo, not a value.
    const auto flag = [&object](const char* key, bool fallback) {
        const auto* item = findValue(object, key);
        if (item == nullptr) return fallback;
        if (!item->isBool()) throw std::invalid_argument(std::string("transport.rs485.") + key + " must be true or false");
        return item->asBool();
    };
    const auto delay = [&object](const char* key) {
        const auto* item = findValue(object, key);
        if (item == nullptr) return 0;
        // The kernel clamps delays above 100 ms; reject them so the read-back check never has to explain it.
        if (!item->isNumber() || std::floor(item->asNumber()) != item->asNumber() || item->asNumber() < 0 ||
            item->asNumber() > 100) {
            throw std::invalid_argument(std::string("transport.rs485.") + key + " must be an integer between 0 and 100 (ms)");
        }
        return static_cast<int>(item->asNumber());
    };
    rs485.enabled = flag("enabled", rs485.enabled);
    rs485.rtsOnSend = flag("rtsOnSend", rs485.rtsOnSend);
    rs485.rtsAfterSend = flag("rtsAfterSend", rs485.rtsAfterSend);
    rs485.delayRtsBeforeSendMs = delay("delayRtsBeforeSendMs");
    rs485.delayRtsAfterSendMs = delay("delayRtsAfterSendMs");
    // The kernel rewrites equal RTS levels; the two must differ.
    if (rs485.rtsOnSend == rs485.rtsAfterSend) {
        throw std::invalid_argument("transport.rs485.rtsOnSend and rtsAfterSend must differ");
    }
    return rs485;
}

SerialTransportConfig parseTransport(const JsonValue* value) {
    SerialTransportConfig transport;
    if (value == nullptr || value->isNull()) {
        return transport;
    }
    const auto& object = value->asObject();
    transport.serialPort = requireString(object, "serialPort", transport.serialPort);
    transport.baudRate = requireInt(object, "baudRate", transport.baudRate);
    transport.dataBits = requireInt(object, "dataBits", transport.dataBits);
    transport.stopBits = requireInt(object, "stopBits", transport.stopBits);
    transport.parity = requireString(object, "parity", transport.parity);
    transport.timeoutMs = requireInt(object, "timeoutMs", transport.timeoutMs);
    transport.frameIntervalMs = requireInt(
        object,
        "frameIntervalMs",
        transport.frameIntervalMs
    );
    transport.frameIntervalMs = requireInt(object, "interRequestDelayMs", transport.frameIntervalMs);
    transport.readRetryCount = requireInt(object, "readRetryCount", transport.readRetryCount);
    transport.wakeupBytes = requireInt(object, "wakeupBytes", transport.wakeupBytes);
    transport.localEcho = requireBool(object, "localEcho", transport.localEcho);
    transport.rs485 = parseRs485(value->find("rs485"));
    if (transport.wakeupBytes < 0 || transport.wakeupBytes > 16) {
        throw std::invalid_argument("transport.wakeupBytes must be between 0 and 16");
    }
    if (transport.timeoutMs <= 0) {
        throw std::invalid_argument("transport.timeoutMs must be positive");
    }
    if (transport.readRetryCount < 0) {
        throw std::invalid_argument("transport.readRetryCount must not be negative");
    }
    return transport;
}

TcpTransportConfig parseTcpTransport(const JsonValue* value) {
    TcpTransportConfig transport;
    if (value == nullptr || value->isNull()) {
        return transport;
    }
    const auto& object = value->asObject();
    transport.host = requireString(object, "host", transport.host);
    transport.port = requireInt(object, "port", transport.port);
    transport.connectTimeoutMs = requireInt(object, "connectTimeoutMs", transport.connectTimeoutMs);
    transport.timeoutMs = requireInt(object, "timeoutMs", transport.timeoutMs);
    return transport;
}

void validateTcpTransport(const TcpTransportConfig& transport) {
    if (transport.host.empty()) {
        throw std::invalid_argument("tcp.host is required");
    }
    if (transport.port <= 0 || transport.port > 65535) {
        throw std::invalid_argument("tcp.port must be between 1 and 65535");
    }
    if (transport.connectTimeoutMs <= 0) {
        throw std::invalid_argument("tcp.connectTimeoutMs must be positive");
    }
    if (transport.timeoutMs <= 0) {
        throw std::invalid_argument("tcp.timeoutMs must be positive");
    }
}

CanProtocolConfig parseCanProtocol(const JsonValue* value) {
    CanProtocolConfig can;
    if (value == nullptr || value->isNull()) {
        return can;
    }
    const auto& object = value->asObject();
    can.transportMode = requireString(object, "transportMode", can.transportMode);
    can.interfaceName = requireString(object, "interfaceName", can.interfaceName);
    can.interfaceCode = requireString(object, "interfaceCode", can.interfaceCode);
    can.bitrate = requireInt(object, "bitrate", can.bitrate);
    can.samplePoint = requireDouble(object, "samplePoint", can.samplePoint);
    can.restartMs = requireInt(object, "restartMs", can.restartMs);
    can.listenOnly = requireBool(object, "listenOnly", can.listenOnly);
    can.loopback = requireBool(object, "loopback", can.loopback);
    can.fdEnabled = requireBool(object, "fdEnabled", can.fdEnabled);
    can.dataBitrate = requireInt(object, "dataBitrate", can.dataBitrate);
    can.manageInterface = requireBool(object, "manageInterface", can.manageInterface);
    can.rxQueueSize = requireSize(object, "rxQueueSize", can.rxQueueSize);
    can.txQueueSize = requireSize(object, "txQueueSize", can.txQueueSize);
    can.udpBindAddress = requireString(object, "udpBindAddress", can.udpBindAddress);
    can.udpListenPort = requireInt(object, "udpListenPort", can.udpListenPort);
    can.udpPeerAddress = requireString(object, "udpPeerAddress", can.udpPeerAddress);
    can.udpPeerPort = requireInt(object, "udpPeerPort", can.udpPeerPort);
    can.frameStateFile = requireString(object, "frameStateFile", can.frameStateFile);
    return can;
}

IecProtocolConfig parseIecProtocol(const JsonValue* value) {
    IecProtocolConfig iec;
    if (value == nullptr || value->isNull()) {
        return iec;
    }
    const auto& object = value->asObject();
    iec.transportMode = requireString(object, "transportMode", iec.transportMode);
    if (const auto* soe = value->find("soe")) {
        const auto& settings = soe->asObject();
        iec.soe.enabled = requireBool(settings, "enabled", false);
        iec.soe.sqlitePath = requireString(settings, "sqlitePath", iec.soe.sqlitePath);
        iec.soe.utcOffsetMinutes = requireInt(settings, "utcOffsetMinutes", 480);
        if (const auto* recording = soe->find("recordings")) {
            const auto& options = recording->asObject();
            iec.soe.recordingLinkEnabled = requireBool(options, "enabled", false);
            iec.soe.recordingRefreshIntervalMs = requireInt(options, "refreshIntervalMs", 30000);
            iec.soe.recordingDirectoryTimeoutMs = requireInt(options, "directoryTimeoutMs", 2000);
            iec.soe.recordingMatchWindowMs = requireInt(options, "matchWindowMs", 1000);
            if (iec.soe.recordingRefreshIntervalMs < 10000 || iec.soe.recordingRefreshIntervalMs > 600000 ||
                iec.soe.recordingDirectoryTimeoutMs < 500 || iec.soe.recordingDirectoryTimeoutMs > 10000 ||
                iec.soe.recordingMatchWindowMs < 0 || iec.soe.recordingMatchWindowMs > 5000 ||
                (iec.soe.recordingLinkEnabled && !iec.soe.enabled))
                throw std::invalid_argument("invalid IEC103 SOE recording association settings");
        }
        if (iec.soe.sqlitePath.empty() || iec.soe.utcOffsetMinutes < -720 || iec.soe.utcOffsetMinutes > 840)
            throw std::invalid_argument("invalid IEC103 SOE path/timezone");
        if (iec.soe.enabled && iec.transportMode != "am5se_active_tcp" && iec.transportMode != "am5se_passive_tcp")
            throw std::invalid_argument("SOE currently requires the AM5SE IEC103 transport");
        if (const auto* mappings = soe->find("mappings")) {
            for (const auto& item : mappings->asArray().values) {
                const auto& entry = item->asObject();
                Iec103SoeMapping m;
                m.commonAddress = requireInt(entry, "commonAddress", -1);
                m.typeId = requireInt(entry, "typeId", -1);
                m.functionType = requireInt(entry, "functionType", -1);
                m.informationNumber = requireInt(entry, "informationNumber", -1);
                m.name = requireString(entry, "name", "");
                m.state1 = requireString(entry, "state1", "");
                m.state2 = requireString(entry, "state2", "");
                if (!requireBool(entry, "confirmed", false) || m.commonAddress < 0 || m.commonAddress > 255 ||
                    (m.typeId != 1 && m.typeId != 2) || m.functionType < 0 || m.functionType > 255 ||
                    m.informationNumber < 0 || m.informationNumber > 255 || m.name.empty() || m.name.size() > 256 ||
                    m.state1.empty() || m.state2.empty() || m.state1.size() > 128 || m.state2.size() > 128)
                    throw std::invalid_argument("IEC103 SOE mapping must be explicit and firmware-confirmed");
                for (const auto& old : iec.soe.mappings)
                    if (old.commonAddress == m.commonAddress && old.typeId == m.typeId && old.functionType == m.functionType &&
                        old.informationNumber == m.informationNumber) throw std::invalid_argument("duplicate IEC103 SOE mapping");
                iec.soe.mappings.push_back(std::move(m));
                if (iec.soe.mappings.size() > 4096) throw std::invalid_argument("too many IEC103 SOE mappings");
            }
        }
    }
    iec.commonAddress = requireInt(object, "commonAddress", iec.commonAddress);
    iec.originatorAddress = requireInt(object, "originatorAddress", iec.originatorAddress);
    iec.cotSize = requireInt(object, "cotSize", iec.cotSize);
    iec.caSize = requireInt(object, "caSize", iec.caSize);
    iec.ioaSize = requireInt(object, "ioaSize", iec.ioaSize);
    iec.linkAddress = requireInt(object, "linkAddress", iec.linkAddress);
    iec.linkAddressSize = requireInt(object, "linkAddressSize", iec.linkAddressSize);
    iec.interrogationQualifier = requireInt(object, "interrogationQualifier", iec.interrogationQualifier);
    iec.activationTerminationCot = requireInt(object, "activationTerminationCot", iec.activationTerminationCot);
    iec.pollTimeoutMs = requireInt(object, "pollTimeoutMs", iec.pollTimeoutMs);
    iec.idleReadTimeoutMs = requireInt(object, "idleReadTimeoutMs", iec.idleReadTimeoutMs);
    iec.maxPollFrames = requireInt(object, "maxPollFrames", iec.maxPollFrames);
    iec.pollOnCollect = requireBool(object, "pollOnCollect", iec.pollOnCollect);
    iec.interrogationIntervalMs = requireInt(object, "interrogationIntervalMs", iec.interrogationIntervalMs);
    iec.counterInterrogation = requireBool(object, "counterInterrogation", iec.counterInterrogation);
    iec.counterInterrogationIntervalMs = requireInt(
        object,
        "counterInterrogationIntervalMs",
        iec.counterInterrogationIntervalMs
    );
    iec.counterInterrogationQualifier = requireInt(
        object,
        "counterInterrogationQualifier",
        iec.counterInterrogationQualifier
    );
    iec.balanced = requireBool(object, "balanced", iec.balanced);
    iec.timestampZone = requireString(object, "timestampZone", iec.timestampZone);
    iec.t0Ms = requireInt(object, "t0Ms", iec.t0Ms);
    iec.t1Ms = requireInt(object, "t1Ms", iec.t1Ms);
    iec.t2Ms = requireInt(object, "t2Ms", iec.t2Ms);
    iec.t3Ms = requireInt(object, "t3Ms", iec.t3Ms);
    iec.kWindow = requireInt(object, "kWindow", iec.kWindow);
    iec.wAck = requireInt(object, "wAck", iec.wAck);
    iec.backgroundReceive = requireBool(object, "backgroundReceive", iec.backgroundReceive);
    iec.sendSFrameAck = requireBool(object, "sendSFrameAck", iec.sendSFrameAck);
    iec.clockSyncIntervalSec = requireInt(object, "clockSyncIntervalSec", iec.clockSyncIntervalSec);
    iec.returnInformationIdentifier = requireInt(
        object,
        "returnInformationIdentifier",
        iec.returnInformationIdentifier
    );
    iec.deviceFunctionType = requireInt(object, "deviceFunctionType", iec.deviceFunctionType);
    iec.listenAddress = requireString(object, "listenAddress", iec.listenAddress);
    iec.listenPort = requireInt(object, "listenPort", iec.listenPort);
    iec.allowedDeviceIp = requireString(object, "allowedDeviceIp", iec.allowedDeviceIp);
    iec.udpBindAddress = requireString(object, "udpBindAddress", iec.udpBindAddress);
    iec.udpBroadcastAddress = requireString(
        object,
        "udpBroadcastAddress",
        iec.udpBroadcastAddress
    );
    iec.udpPort = requireInt(object, "udpPort", iec.udpPort);
    iec.udpBroadcastIntervalSec = requireInt(
        object,
        "udpBroadcastIntervalSec",
        iec.udpBroadcastIntervalSec
    );
    iec.stationName = requireString(object, "stationName", iec.stationName);
    iec.recordingDirectory = requireString(object, "recordingDirectory", iec.recordingDirectory);
    iec.recordingCommandSocket = requireString(object, "recordingCommandSocket", iec.recordingCommandSocket);
    iec.recordingTimeoutMs = requireInt(object, "recordingTimeoutMs", iec.recordingTimeoutMs);
    iec.recordingMaxFileBytes = requireSize(
        object,
        "recordingMaxFileBytes",
        iec.recordingMaxFileBytes
    );
    // cotSize/caSize/ioaSize/linkAddressSize are checked by validateIecDeviceConfig, not clamped.
    iec.pollTimeoutMs = std::max(100, iec.pollTimeoutMs);
    iec.idleReadTimeoutMs = std::max(10, iec.idleReadTimeoutMs);
    iec.maxPollFrames = std::max(1, iec.maxPollFrames);
    iec.interrogationIntervalMs = std::max(0, iec.interrogationIntervalMs);
    iec.counterInterrogationIntervalMs = std::max(0, iec.counterInterrogationIntervalMs);
    iec.t0Ms = boundedInt(iec.t0Ms, 1000, 120000);
    iec.t1Ms = boundedInt(iec.t1Ms, 1000, 120000);
    iec.t2Ms = boundedInt(iec.t2Ms, 1000, 120000);
    iec.t3Ms = boundedInt(iec.t3Ms, 1000, 300000);
    iec.kWindow = boundedInt(iec.kWindow, 1, 32767);
    iec.wAck = boundedInt(iec.wAck, 1, iec.kWindow);
    iec.clockSyncIntervalSec = std::max(0, iec.clockSyncIntervalSec);
    iec.returnInformationIdentifier = boundedInt(iec.returnInformationIdentifier, 0, 255);
    iec.deviceFunctionType = boundedInt(iec.deviceFunctionType, 0, 255);
    iec.listenPort = boundedInt(iec.listenPort, 1, 65535);
    iec.udpPort = boundedInt(iec.udpPort, 1, 65535);
    iec.udpBroadcastIntervalSec = boundedInt(iec.udpBroadcastIntervalSec, 1, 3600);
    iec.recordingTimeoutMs = boundedInt(iec.recordingTimeoutMs, 1000, 600000);
    iec.recordingMaxFileBytes = std::max<std::size_t>(1024U, iec.recordingMaxFileBytes);
    return iec;
}

ProtocolConfig parseProtocol(const JsonValue* value) {
    ProtocolConfig protocol;
    if (value == nullptr || value->isNull()) {
        return protocol;
    }
    const auto& object = value->asObject();
    protocol.type = requireString(object, "type", protocol.type);
    protocol.slave = requireInt(object, "slave", protocol.slave);
    protocol.backend = requireString(object, "backend", protocol.backend);
    protocol.gpioBasePath = requireString(object, "gpioBasePath", protocol.gpioBasePath);
    protocol.standardPointsFile = requireString(object, "standardPointsFile", protocol.standardPointsFile);
    protocol.standardPointsVersion = requireString(object, "standardPointsVersion", protocol.standardPointsVersion);
    protocol.transport = parseTransport(value->find("transport"));
    protocol.tcp = parseTcpTransport(value->find("tcp"));
    protocol.can = parseCanProtocol(value->find("can"));
    protocol.iec = parseIecProtocol(value->find("iec"));
    if (protocol.iec.transportMode.empty()) {
        if (protocol.type == "iec104" || protocol.type == "iec103_tcp") {
            protocol.iec.transportMode = "tcp";
        } else {
            protocol.iec.transportMode = "serial";
        }
    }
    if (protocol.type == "iec104" && protocol.tcp.port == 502) {
        protocol.tcp.port = 2404;
    }
    if ((protocol.type == "iec103_tcp" || protocol.type == "iec103") &&
        protocol.iec.transportMode == "tcp" && protocol.tcp.port == 502) {
        protocol.tcp.port = 2404;
    }
    const bool usesTcp = protocol.type == "modbus_tcp" ||
        protocol.type == "iec104" ||
        protocol.type == "iec103_tcp" ||
        (protocol.type == "iec103" && protocol.iec.transportMode == "tcp");
    if (usesTcp) {
        validateTcpTransport(protocol.tcp);
    }
    // Kernel RS-485 direction control belongs to a local serial port only.
    const bool usesSerialLine = protocol.type == "modbus_rtu" || protocol.type == "dlt645_2007" ||
        protocol.type == "dlt645_1997" ||
        ((protocol.type == "iec101" || protocol.type == "iec103" || protocol.type == "iec103_serial") &&
         protocol.iec.transportMode == "serial");
    if (protocol.transport.rs485.enabled && !usesSerialLine) {
        const bool iec = protocol.type.compare(0, 3, "iec") == 0;
        throw std::invalid_argument("transport.rs485.enabled needs a serial line; protocol.type=" + protocol.type +
                                    (iec ? " with protocol.iec.transportMode=" + protocol.iec.transportMode : std::string()) +
                                    " does not use transport.serialPort");
    }
    return protocol;
}

void parseDlt645Config(const JsonValue* value, ProtocolConfig& protocol) {
    if (value == nullptr || value->isNull()) {
        return;
    }
    const auto& object = value->asObject();
    protocol.standardPointsFile = requireString(object, "standardPointsFile", protocol.standardPointsFile);
    protocol.standardPointsVersion = requireString(object, "standardPointsVersion", protocol.standardPointsVersion);
    if (const auto* write = value->find("write")) {
        const auto& writeObject = write->asObject();
        protocol.dlt645.write.enabled = requireBool(
            writeObject,
            "enabled",
            protocol.dlt645.write.enabled
        );
        protocol.dlt645.write.password = requireString(
            writeObject,
            "password",
            protocol.dlt645.write.password
        );
        protocol.dlt645.write.operatorCode = requireString(
            writeObject,
            "operatorCode",
            protocol.dlt645.write.operatorCode
        );

        const auto validHex32 = [](const std::string& text) {
            return text.size() == 8U && std::all_of(text.begin(), text.end(), [](char ch) {
                return std::isxdigit(static_cast<unsigned char>(ch)) != 0;
            });
        };
        if (!protocol.dlt645.write.password.empty() &&
            !validHex32(protocol.dlt645.write.password)) {
            throw std::invalid_argument("dlt645.write.password must be exactly 8 hex characters");
        }
        if (protocol.dlt645.write.enabled && protocol.dlt645.write.password.empty()) {
            throw std::invalid_argument("dlt645.write.password is required when write is enabled");
        }
        if (!protocol.dlt645.write.operatorCode.empty() &&
            !validHex32(protocol.dlt645.write.operatorCode)) {
            throw std::invalid_argument("dlt645.write.operatorCode must be exactly 8 hex characters");
        }
        // DL/T 645-1997 writes carry no operator code.
        if (protocol.dlt645.write.enabled && protocol.dlt645.write.operatorCode.empty() &&
            protocol.type != "dlt645_1997") {
            throw std::invalid_argument("dlt645.write.operatorCode is required when write is enabled");
        }
    }
    {
        const auto base = requireInt64(object, "autoIndexBase", protocol.dlt645.autoIndexBase);
        if (base < 1 || base > 0xFFFFFFFFLL) {
            throw std::invalid_argument("dlt645.autoIndexBase must be a point index (1..4294967295)");
        }
        protocol.dlt645.autoIndexBase = static_cast<std::uint32_t>(base);
    }
    if (const auto* timeSync = value->find("timeSync")) {
        const auto& timeSyncObject = timeSync->asObject();
        protocol.dlt645.timeSync.enabled = requireBool(timeSyncObject, "enabled", protocol.dlt645.timeSync.enabled);
        protocol.dlt645.timeSync.intervalMs = requireInt(timeSyncObject, "intervalMs", protocol.dlt645.timeSync.intervalMs);
    }
}

CollectConfig parseCollect(const JsonValue* value) {
    CollectConfig config;
    if (value == nullptr || value->isNull()) {
        normalizeCollectConfig(config);
        return config;
    }
    const auto& object = value->asObject();
    config.defaultIntervalMs = requireInt(object, "defaultIntervalMs", config.defaultIntervalMs);
    config.batchOptimize = requireBool(object, "batchOptimize", config.batchOptimize);
    config.maxBatchRegisters = requireInt(object, "maxBatchRegisters", config.maxBatchRegisters);
    config.maxRequestRegisters = requireInt(object, "maxRequestRegisters", config.maxRequestRegisters);
    config.offlineFailureThreshold = requireInt(object, "offlineFailureThreshold", config.offlineFailureThreshold);
    config.recoverySuccessThreshold = requireInt(object, "recoverySuccessThreshold", config.recoverySuccessThreshold);
    config.slaveFailureBackoffThreshold = requireInt(
        object,
        "slaveFailureBackoffThreshold",
        config.slaveFailureBackoffThreshold
    );
    config.cycleBackoffEnabled = requireBool(object, "cycleBackoffEnabled", config.cycleBackoffEnabled);
    config.slaveFailureBackoffCycles = requireInt(
        object,
        "slaveFailureBackoffCycles",
        config.slaveFailureBackoffCycles
    );
    config.slaveFailureBackoffMs = requireInt(object, "slaveFailureBackoffMs", config.slaveFailureBackoffMs);
    config.taskFailureBackoffThreshold = requireInt(
        object,
        "taskFailureBackoffThreshold",
        config.taskFailureBackoffThreshold
    );
    config.taskFailureBackoffCycles = requireInt(
        object,
        "taskFailureBackoffCycles",
        config.taskFailureBackoffCycles
    );
    config.taskFailureBackoffMaxCycles = requireInt(
        object,
        "taskFailureBackoffMaxCycles",
        config.taskFailureBackoffMaxCycles
    );
    config.taskFailureBackoffMs = requireInt(object, "taskFailureBackoffMs", config.taskFailureBackoffMs);
    config.taskFailureBackoffMaxMs = requireInt(
        object,
        "taskFailureBackoffMaxMs",
        config.taskFailureBackoffMaxMs
    );
    config.realtimeTaskFailureBackoffCycles = requireInt(
        object,
        "realtimeTaskFailureBackoffCycles",
        config.realtimeTaskFailureBackoffCycles
    );
    config.realtimeTaskFailureBackoffMaxCycles = requireInt(
        object,
        "realtimeTaskFailureBackoffMaxCycles",
        config.realtimeTaskFailureBackoffMaxCycles
    );
    config.realtimeTaskFailureBackoffMs = requireInt(
        object,
        "realtimeTaskFailureBackoffMs",
        config.realtimeTaskFailureBackoffMs
    );
    config.realtimeTaskFailureBackoffMaxMs = requireInt(
        object,
        "realtimeTaskFailureBackoffMaxMs",
        config.realtimeTaskFailureBackoffMaxMs
    );
    config.failureGoodValueGraceMs = requireInt(
        object,
        "failureGoodValueGraceMs",
        config.failureGoodValueGraceMs
    );
    config.failureBadQualityThreshold = requireInt(
        object,
        "failureBadQualityThreshold",
        config.failureBadQualityThreshold
    );
    config.staleAfterIntervals = requireInt(object, "staleAfterIntervals", config.staleAfterIntervals);
    config.staleAfterMinMs = requireInt(object, "staleAfterMinMs", config.staleAfterMinMs);
    config.adaptiveSplitOnFailure = requireBool(
        object,
        "adaptiveSplitOnFailure",
        config.adaptiveSplitOnFailure
    );
    config.adaptiveSplitMaxRegisters = requireInt(
        object,
        "adaptiveSplitMaxRegisters",
        config.adaptiveSplitMaxRegisters
    );
    config.adaptiveSplitMaxDepth = requireInt(
        object,
        "adaptiveSplitMaxDepth",
        config.adaptiveSplitMaxDepth
    );
    config.adaptiveSplitLeafProbeBudget = requireInt(
        object,
        "adaptiveSplitLeafProbeBudget",
        config.adaptiveSplitLeafProbeBudget
    );
    config.logAdaptiveSplitParentFailures = requireBool(
        object,
        "logAdaptiveSplitParentFailures",
        config.logAdaptiveSplitParentFailures
    );
    config.offlineProbeOnly = requireBool(object, "offlineProbeOnly", config.offlineProbeOnly);
    config.offlineProbeTaskCount = requireInt(object, "offlineProbeTaskCount", config.offlineProbeTaskCount);
    config.offlineProbeIntervalMs = requireInt(
        object,
        "offlineProbeIntervalMs",
        config.offlineProbeIntervalMs
    );
    config.runtimeMeterBatchSize = requireInt(object, "runtimeMeterBatchSize", config.runtimeMeterBatchSize);
    config.maxTasksPerMeterPerCycle = requireInt(
        object,
        "maxTasksPerMeterPerCycle",
        config.maxTasksPerMeterPerCycle
    );
    config.realtimeMaxTasksPerMeterPerCycle = requireInt(
        object,
        "realtimeMaxTasksPerMeterPerCycle",
        config.realtimeMaxTasksPerMeterPerCycle
    );
    config.maxGapRegisters = requireInt(object, "maxGapRegisters", config.maxGapRegisters);
    config.backgroundTaskIntervalMs = requireInt(object, "backgroundTaskIntervalMs", config.backgroundTaskIntervalMs);
    config.realtimeAdaptiveSplitLeafProbeBudget = requireInt(
        object,
        "realtimeAdaptiveSplitLeafProbeBudget",
        config.realtimeAdaptiveSplitLeafProbeBudget
    );
    config.writebackIntervalMs = requireInt(object, "writebackIntervalMs", config.writebackIntervalMs);
    config.interfaceCheckIntervalMs = requireInt(object, "interfaceCheckIntervalMs", config.interfaceCheckIntervalMs);
    config.receiveWaitMs = requireInt(object, "receiveWaitMs", config.receiveWaitMs);
    normalizeCollectConfig(config);
    return config;
}

TimingPolicyConfig parseTimingPolicy(const JsonValue* value) {
    TimingPolicyConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.configured = true;
    config.profile = requireString(object, "profile", config.profile);

    if (const auto* acquisition = value->find("acquisition")) {
        const auto& acquisitionObject = acquisition->asObject();
        config.acquisition.targetFreshnessMs = requireInt(
            acquisitionObject,
            "targetFreshnessMs",
            config.acquisition.targetFreshnessMs
        );
        config.acquisition.maxAgeMs = requireInt(
            acquisitionObject,
            "maxAgeMs",
            config.acquisition.maxAgeMs
        );
    }
    if (const auto* delivery = value->find("delivery")) {
        const auto& deliveryObject = delivery->asObject();
        config.delivery.mode = requireString(deliveryObject, "mode", config.delivery.mode);
        config.delivery.maxLatencyMs = requireInt(
            deliveryObject,
            "maxLatencyMs",
            config.delivery.maxLatencyMs
        );
        config.delivery.batchWindowMs = requireInt(
            deliveryObject,
            "batchWindowMs",
            config.delivery.batchWindowMs
        );
        config.delivery.heartbeatMs = requireInt(
            deliveryObject,
            "heartbeatMs",
            config.delivery.heartbeatMs
        );
    }
    if (const auto* overrides = value->find("overrides")) {
        const auto& overrideObject = overrides->asObject();
        config.overrides.pollIntervalMs = requireInt(
            overrideObject,
            "pollIntervalMs",
            config.overrides.pollIntervalMs
        );
        config.overrides.requestGapMs = requireInt(
            overrideObject,
            "requestGapMs",
            config.overrides.requestGapMs
        );
        config.overrides.responseTimeoutMs = requireInt(
            overrideObject,
            "responseTimeoutMs",
            config.overrides.responseTimeoutMs
        );
        config.overrides.retryCount = requireInt(
            overrideObject,
            "retryCount",
            config.overrides.retryCount
        );
        config.overrides.interfaceCheckIntervalMs = requireInt(
            overrideObject,
            "interfaceCheckIntervalMs",
            config.overrides.interfaceCheckIntervalMs
        );
        config.overrides.receiveWaitMs = requireInt(
            overrideObject,
            "receiveWaitMs",
            config.overrides.receiveWaitMs
        );
        config.overrides.mqttScanIntervalMs = requireInt(
            overrideObject,
            "mqttScanIntervalMs",
            config.overrides.mqttScanIntervalMs
        );
    }
    return config;
}

MemoryStoreConfig parseMemoryStore(const JsonValue* value) {
    MemoryStoreConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.backend = requireString(object, "backend", config.backend);
    config.keepHistory = requireSize(object, "keepHistory", config.keepHistory);
    config.defaultTtlMs = requireInt64(object, "defaultTtlMs", config.defaultTtlMs);
    config.indexBy = parseStringArray(value->find("indexBy"));
    config.sharedMemoryName = requireString(object, "sharedMemoryName", config.sharedMemoryName);
    config.sharedMemoryCreateVersion = boundedInt(
        requireInt(object, "sharedMemoryCreateVersion", config.sharedMemoryCreateVersion),
        8,
        11
    );
    config.maxLatestPoints = requireSize(object, "maxLatestPoints", config.maxLatestPoints);
    config.maxPendingWrites = requireSize(object, "maxPendingWrites", config.maxPendingWrites);
    config.maxPersistentSamples = requireSize(object, "maxPersistentSamples", config.maxPersistentSamples);
    config.sqlitePath = requireString(object, "sqlitePath", config.sqlitePath);
    config.sqliteLibraryPath = requireString(object, "sqliteLibraryPath", config.sqliteLibraryPath);
    config.controlDedupPath = requireString(object, "controlDedupPath", config.controlDedupPath);
    config.emsControlModeFile = requireString(object, "emsControlModeFile", config.emsControlModeFile);
    config.persistFlushIntervalMs = requireInt(object, "persistFlushIntervalMs", config.persistFlushIntervalMs);
    config.writebackIntervalMs = requireInt(object, "writebackIntervalMs", config.writebackIntervalMs);
    config.writebackBatchSize = requireSize(object, "writebackBatchSize", config.writebackBatchSize);
    config.pendingWriteMaxAgeMs = requireInt64(object, "pendingWriteMaxAgeMs", config.pendingWriteMaxAgeMs);
    // The age is measured on a 32-bit monotonic stamp in the shared queue; one day is far below its range.
    if (config.pendingWriteMaxAgeMs < 0 || config.pendingWriteMaxAgeMs > 86400000) {
        throw std::invalid_argument("memoryStore.pendingWriteMaxAgeMs must be 0..86400000 (0 disables expiry)");
    }
    config.persistFlushBatchSize = requireSize(object, "persistFlushBatchSize", config.persistFlushBatchSize);
    config.allowDuplicateIndexAcrossSegments = requireBool(
        object, "allowDuplicateIndexAcrossSegments", config.allowDuplicateIndexAcrossSegments);
    if (config.persistFlushBatchSize == 0) {
        throw std::invalid_argument("memoryStore.persistFlushBatchSize must be positive");
    }
    return config;
}

PointHistoryConfig parsePointHistoryConfig(const JsonValue* value) {
    PointHistoryConfig config;
    if (value == nullptr || value->isNull()) return config;
    const auto* days = findValue(value->asObject(), "retentionDays");
    if (days != nullptr && !days->isNull()) {
        // Clamp before converting to int, including numeric inputs outside the int range.
        config.retentionDays = static_cast<int>(std::min(std::max(days->asNumber(), 1.0), 3650.0));
    }
    return config;
}

NorthboundServerConfig parseNorthboundServerConfig(const JsonValue* value) {
    NorthboundServerConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.mode = requireString(object, "mode", config.mode);
    config.protocol = requireString(object, "protocol", config.protocol);
    config.bindHost = requireString(object, "bindHost", config.bindHost);
    config.port = requireInt(object, "port", config.port);
    config.requestTimeoutMs = requireInt(object, "requestTimeoutMs", config.requestTimeoutMs);
    config.maxClients = requireInt(object, "maxClients", config.maxClients);
    config.writesEnabled = requireBool(object, "writesEnabled", config.writesEnabled);
    config.maxReadRegisters = requireInt(object, "maxReadRegisters", config.maxReadRegisters);
    config.maxReadBits = requireInt(object, "maxReadBits", config.maxReadBits);
    config.allowedClientCidrs = parseStringArray(value->find("allowedClientCidrs"));
    config.idleTimeoutMs = requireInt(object, "idleTimeoutMs", config.idleTimeoutMs);
    config.allowUnrestrictedClients = requireBool(
        object, "allowUnrestrictedClients", config.allowUnrestrictedClients);
    config.bindRetryIntervalMs = boundedInt(
        requireInt(object, "bindRetryIntervalMs", config.bindRetryIntervalMs), 100, 600000);
    config.idleTimeoutMs = boundedInt(config.idleTimeoutMs, 1000, 3600000);
    config.port = boundedInt(config.port, 1, 65535);
    config.requestTimeoutMs = boundedInt(config.requestTimeoutMs, 100, 60000);
    config.maxClients = boundedInt(config.maxClients, 1, 64);
    config.maxReadRegisters = boundedInt(config.maxReadRegisters, 1, 125);
    config.maxReadBits = boundedInt(config.maxReadBits, 1, 2000);
    return config;
}

std::vector<LegacyTelemetryPointMapping> parseLegacyTelemetryPointMappings(const JsonValue* value) {
    std::vector<LegacyTelemetryPointMapping> mappings;
    if (value == nullptr || value->isNull()) {
        return mappings;
    }
    for (const auto& item : value->asArray().values) {
        const auto& object = item->asObject();
        LegacyTelemetryPointMapping mapping;
        mapping.index = static_cast<std::uint32_t>(requireSize(object, "index", 0));
        mapping.meterCode = requireString(object, "meterCode", mapping.meterCode);
        mapping.pointCode = requireString(object, "pointCode", mapping.pointCode);
        if (mapping.index > 0 && !mapping.meterCode.empty() && !mapping.pointCode.empty()) {
            mappings.push_back(std::move(mapping));
        }
    }
    return mappings;
}

MqttConfig parseMqttConfig(const JsonValue* value) {
    MqttConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.protocolVersion = requireString(object, "protocolVersion", config.protocolVersion);
    config.broker = requireString(object, "broker", config.broker);
    config.clientId = requireString(object, "clientId", config.clientId);
    config.username = requireString(object, "username", config.username);
    config.password = requireString(object, "password", config.password);
    config.telemetryTopic = requireString(object, "telemetryTopic", config.telemetryTopic);
    config.realtimeTelemetryTopic = requireString(
        object,
        "realtimeTelemetryTopic",
        topicWithSuffix(config.telemetryTopic, "realtime")
    );
    config.fullTelemetryTopic = requireString(
        object,
        "fullTelemetryTopic",
        topicWithSuffix(config.telemetryTopic, "full")
    );
    config.legacyTelemetryEnabled = requireBool(object, "legacyTelemetryEnabled", config.legacyTelemetryEnabled);
    config.legacyTelemetryTopic = requireString(object, "legacyTelemetryTopic", config.legacyTelemetryTopic);
    config.legacyTopicMachineCode = requireString(object, "legacyTopicMachineCode", config.legacyTopicMachineCode);
    config.legacyTelemetryIntervalMs = boundedInt(
        requireInt(object, "legacyTelemetryIntervalMs", config.legacyTelemetryIntervalMs),
        1000,
        24 * 60 * 60 * 1000
    );
    config.legacyTelemetryMappedOnly = requireBool(
        object,
        "legacyTelemetryMappedOnly",
        config.legacyTelemetryMappedOnly
    );
    config.legacyTelemetryPointMappings = parseLegacyTelemetryPointMappings(
        value->find("legacyTelemetryPointMappings")
    );
    config.realtimeRequestTopic = requireString(
        object,
        "realtimeRequestTopic",
        topicWithSuffix(config.realtimeTelemetryTopic, "request")
    );
    config.changeEventTopic = requireString(object, "changeEventTopic", config.changeEventTopic);
    config.changeEventTopicMachineScoped = requireBool(
        object,
        "changeEventTopicMachineScoped",
        config.changeEventTopicMachineScoped
    );
    config.alarmTopic = requireString(object, "alarmTopic", config.alarmTopic);
    config.alarmTopicMachineScoped = requireBool(
        object,
        "alarmTopicMachineScoped",
        config.alarmTopicMachineScoped
    );
    config.statusTopic = requireString(object, "statusTopic", config.statusTopic);
    config.commandRequestTopic = requireString(object, "commandRequestTopic", config.commandRequestTopic);
    config.commandReplyTopic = requireString(object, "commandReplyTopic", config.commandReplyTopic);
    config.otaRequestTopic = requireString(object, "otaRequestTopic", config.otaRequestTopic);
    config.otaReplyTopic = requireString(object, "otaReplyTopic", config.otaReplyTopic);
    config.otaStatusTopic = requireString(object, "otaStatusTopic", config.otaStatusTopic);
    config.otaQueryRequestTopic = requireString(object, "otaQueryRequestTopic", config.otaQueryRequestTopic);
    config.otaQueryReplyTopic = requireString(object, "otaQueryReplyTopic", config.otaQueryReplyTopic);
    config.systemMonitorRequestTopic = requireString(object, "systemMonitorRequestTopic", config.systemMonitorRequestTopic);
    config.systemMonitorReplyTopic = requireString(object, "systemMonitorReplyTopic", config.systemMonitorReplyTopic);
    config.systemMonitorTelemetryTopic = requireString(object, "systemMonitorTelemetryTopic", config.systemMonitorTelemetryTopic);
    config.systemMonitorAlertTopic = requireString(object, "systemMonitorAlertTopic", config.systemMonitorAlertTopic);
    config.systemMonitorPointTopic = requireString(object, "systemMonitorPointTopic", config.systemMonitorPointTopic);
    config.diagRequestTopic = requireString(object, "diagRequestTopic", config.diagRequestTopic);
    config.diagReplyTopic = requireString(object, "diagReplyTopic", config.diagReplyTopic);
    config.configPullRequestTopic = requireString(object, "configPullRequestTopic", config.configPullRequestTopic);
    config.configPullReplyTopic = requireString(object, "configPullReplyTopic", config.configPullReplyTopic);
    config.configApplyRequestTopic = requireString(object, "configApplyRequestTopic", config.configApplyRequestTopic);
    config.configApplyReplyTopic = requireString(object, "configApplyReplyTopic", config.configApplyReplyTopic);
    config.configDeleteRequestTopic = requireString(object, "configDeleteRequestTopic", config.configDeleteRequestTopic);
    config.configDeleteReplyTopic = requireString(object, "configDeleteReplyTopic", config.configDeleteReplyTopic);
    config.configRestoreRequestTopic = requireString(object, "configRestoreRequestTopic", config.configRestoreRequestTopic);
    config.configRestoreReplyTopic = requireString(object, "configRestoreReplyTopic", config.configRestoreReplyTopic);
    config.recordingRequestTopic = requireString(object, "recordingRequestTopic", config.recordingRequestTopic);
    config.recordingReplyTopic = requireString(object, "recordingReplyTopic", config.recordingReplyTopic);
    config.recordingStatusTopic = requireString(object, "recordingStatusTopic", config.recordingStatusTopic);
    config.recordingAckTopic = requireString(object, "recordingAckTopic", config.recordingAckTopic);
    config.qos = requireInt(object, "qos", config.qos);
    config.controlQos = boundedInt(requireInt(object, "controlQos", config.controlQos), 0, 2);
    config.cleanSession = requireBool(object, "cleanSession", config.cleanSession);
    config.keepAliveSec = requireInt(object, "keepAliveSec", config.keepAliveSec);
    config.connectTimeoutMs = boundedInt(
        requireInt(object, "connectTimeoutMs", config.connectTimeoutMs),
        100,
        60000
    );
    config.reconnectBackoffMinMs = boundedInt(
        requireInt(object, "reconnectBackoffMinMs", config.reconnectBackoffMinMs),
        0,
        600000
    );
    config.reconnectBackoffMaxMs = boundedInt(
        requireInt(object, "reconnectBackoffMaxMs", config.reconnectBackoffMaxMs),
        config.reconnectBackoffMinMs,
        3600000
    );
    config.sessionExpirySec = requireInt(object, "sessionExpirySec", config.sessionExpirySec);
    if (const auto* tls = value->find("tls")) {
        const auto& tlsObject = tls->asObject();
        config.tls.enabled = requireBool(tlsObject, "enabled", config.tls.enabled);
        config.tls.caFile = requireString(tlsObject, "caFile", config.tls.caFile);
        config.tls.certFile = requireString(tlsObject, "certFile", config.tls.certFile);
        config.tls.keyFile = requireString(tlsObject, "keyFile", config.tls.keyFile);
        config.tls.insecureSkipVerify = requireBool(tlsObject, "insecureSkipVerify", config.tls.insecureSkipVerify);
    }
    config.allowInsecurePlaintext = requireBool(object, "allowInsecurePlaintext", config.allowInsecurePlaintext);
    config.maxPayloadBytes = boundedSize(
        requireSize(object, "maxPayloadBytes", config.maxPayloadBytes),
        kMqttMinPayloadBytes,
        kMqttMaxPayloadBytes
    );
    if (const auto* offline = value->find("offlineBuffer")) {
        const auto& offlineObject = offline->asObject();
        config.offlineBufferEnabled = requireBool(offlineObject, "enabled", config.offlineBufferEnabled);
        config.offlineBufferMode = requireString(offlineObject, "mode", config.offlineBufferMode);
        config.offlineBufferDir = requireString(offlineObject, "dir", config.offlineBufferDir);
        config.offlineRealtimeFile = requireString(offlineObject, "realtimeFile", config.offlineRealtimeFile);
        config.offlineRealtimeFileSizeBytes = boundedUInt64(
            static_cast<std::uint64_t>(requireSize(
                offlineObject,
                "realtimeFileSizeBytes",
                static_cast<std::size_t>(config.offlineRealtimeFileSizeBytes)
            )),
            kMqttMinRealtimeFileBytes,
            kMqttMaxRealtimeFileBytes
        );
        config.offlineMaxRealtimeMessageBytes = static_cast<std::uint32_t>(boundedSize(
            requireSize(offlineObject, "maxRealtimeMessageBytes", config.offlineMaxRealtimeMessageBytes),
            kMqttMinRealtimeMessageBytes,
            kMqttMaxRealtimeMessageBytes
        ));
        config.offlineBufferMaxMemoryMessages = boundedSize(
            requireSize(offlineObject, "maxMemoryMessages", config.offlineBufferMaxMemoryMessages),
            1U,
            kMqttMaxMemoryMessages
        );
        config.offlineBufferFlushBatchSize = boundedSize(
            requireSize(offlineObject, "flushBatchSize", config.offlineBufferFlushBatchSize),
            1U,
            kMqttMaxBatchSize
        );
        config.offlineBufferFlushIntervalMs = boundedInt(
            requireInt(offlineObject, "flushIntervalMs", config.offlineBufferFlushIntervalMs),
            1000,
            kMqttMaxFlushIntervalMs
        );
        config.offlineBufferReplayBatchSize = boundedSize(
            requireSize(offlineObject, "replayBatchSize", config.offlineBufferReplayBatchSize),
            1U,
            kMqttMaxBatchSize
        );
        config.offlineBufferMaxDiskBytes = boundedSize(
            requireSize(offlineObject, "maxDiskBytes", config.offlineBufferMaxDiskBytes),
            kMqttMinDiskBytes,
            kMqttMaxDiskBytes
        );
        if (const auto* outbox = offline->find("eventOutbox")) {
            const auto& outboxObject = outbox->asObject();
            config.eventOutboxSqlitePath = requireString(outboxObject, "sqlitePath", config.eventOutboxSqlitePath);
            config.eventOutboxSqliteLibraryPath = requireString(outboxObject, "sqliteLibraryPath", config.eventOutboxSqliteLibraryPath);
            config.eventOutboxRetentionMonths = boundedInt(
                requireInt(outboxObject, "retentionMonths", config.eventOutboxRetentionMonths),
                1,
                kMqttMaxRetentionMonths
            );
            config.eventOutboxCleanupIntervalHours = boundedInt(
                requireInt(outboxObject, "cleanupIntervalHours", config.eventOutboxCleanupIntervalHours),
                1,
                kMqttMaxCleanupIntervalHours
            );
            config.eventOutboxReplayBatchSize = boundedSize(
                requireSize(outboxObject, "replayBatchSize", config.eventOutboxReplayBatchSize),
                1U,
                kMqttMaxBatchSize
            );
            config.eventOutboxMaxDiskBytes = boundedSize(
                requireSize(outboxObject, "maxDiskBytes", config.eventOutboxMaxDiskBytes),
                kMqttMinDiskBytes,
                kMqttMaxDiskBytes
            );
            config.eventOutboxMinFreeBytes = static_cast<std::uint64_t>(
                requireSize(outboxObject, "minFreeBytes", static_cast<std::size_t>(config.eventOutboxMinFreeBytes)));
        } else {
            config.eventOutboxMaxDiskBytes = config.offlineBufferMaxDiskBytes;
        }
    }
    return config;
}

void rejectMqttForwardKey(const std::string& key) {
    throw std::invalid_argument("mqttForward must not include " + key);
}

std::uint32_t parsePositiveUint32(const JsonValue& value, const std::string& field) {
    if (!value.isNumber()) {
        throw std::invalid_argument(field + " must be a positive uint32 integer");
    }
    const double number = value.asNumber();
    if (!std::isfinite(number) ||
        number < 1.0 ||
        number > static_cast<double>(std::numeric_limits<std::uint32_t>::max()) ||
        std::floor(number) != number) {
        throw std::invalid_argument(field + " must be a positive uint32 integer");
    }
    return static_cast<std::uint32_t>(number);
}

std::vector<std::uint32_t> parseMqttForwardPointIndexes(
    const JsonValue* value,
    const std::string& field
) {
    std::vector<std::uint32_t> indexes;
    if (value == nullptr || value->isNull()) {
        return indexes;
    }
    if (!value->isArray()) {
        throw std::invalid_argument(field + " must be a JSON uint32 array");
    }
    for (const auto& item : value->asArray().values) {
        if (!item->isNumber()) {
            throw std::invalid_argument(field + " entries must be uint32 integers");
        }
        const double number = item->asNumber();
        if (!std::isfinite(number) ||
            number < 0.0 ||
            number > static_cast<double>(std::numeric_limits<std::uint32_t>::max()) ||
            std::floor(number) != number) {
            throw std::invalid_argument(field + " entries must be uint32 integers");
        }
        const auto index = static_cast<std::uint32_t>(number);
        if (std::find(indexes.begin(), indexes.end(), index) != indexes.end()) {
            throw std::invalid_argument(
                field + " must not contain duplicate index " + std::to_string(index)
            );
        }
        indexes.push_back(index);
    }
    return indexes;
}

bool isBlank(const std::string& value) {
    return std::find_if(
        value.begin(),
        value.end(),
        [](unsigned char ch) { return !std::isspace(ch); }
    ) == value.end();
}

bool isReservedMainTargetId(const std::string& value) {
    const auto first = std::find_if(
        value.begin(),
        value.end(),
        [](unsigned char ch) { return !std::isspace(ch); }
    );
    const auto last = std::find_if(
        value.rbegin(),
        value.rend(),
        [](unsigned char ch) { return !std::isspace(ch); }
    ).base();
    if (first == value.end()) {
        return false;
    }
    std::string normalized(first, last);
    std::transform(
        normalized.begin(),
        normalized.end(),
        normalized.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); }
    );
    return normalized == "main";
}

MqttForwardEventConfig parseMqttForwardEventConfig(const JsonValue* value) {
    MqttForwardEventConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    if (!value->isObject()) {
        throw std::invalid_argument("mqttForward.events must be an object");
    }
    const auto& object = value->asObject();
    static const char* allowedKeys[] = {
        "enabled",
        "targetId",
        "changeTopic",
        "alarmTopic",
        "changeTopicMachineScoped",
        "alarmTopicMachineScoped",
        "pointIndexes",
        "replayIntervalMs",
        "replayMaxBytes"
    };
    for (const auto& entry : object.values) {
        bool allowed = false;
        for (const auto* key : allowedKeys) {
            if (entry.key == key) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            throw std::invalid_argument(
                "mqttForward.events has unsupported key " + entry.key
            );
        }
    }

    config.enabled = requireBool(object, "enabled", config.enabled);
    config.targetId = requireString(object, "targetId", config.targetId);
    config.changeTopic = requireString(object, "changeTopic", config.changeTopic);
    config.alarmTopic = requireString(object, "alarmTopic", config.alarmTopic);
    config.changeTopicMachineScoped = requireBool(
        object,
        "changeTopicMachineScoped",
        config.changeTopicMachineScoped
    );
    config.alarmTopicMachineScoped = requireBool(
        object,
        "alarmTopicMachineScoped",
        config.alarmTopicMachineScoped
    );
    config.pointIndexes = parseMqttForwardPointIndexes(
        value->find("pointIndexes"),
        "mqttForward.events.pointIndexes"
    );

    if (const auto* replayInterval = value->find("replayIntervalMs")) {
        if (!replayInterval->isNumber() ||
            !std::isfinite(replayInterval->asNumber()) ||
            std::floor(replayInterval->asNumber()) != replayInterval->asNumber() ||
            replayInterval->asNumber() < 10.0 ||
            replayInterval->asNumber() > 60000.0) {
            throw std::invalid_argument(
                "mqttForward.events.replayIntervalMs must be an integer between 10 and 60000"
            );
        }
        config.replayIntervalMs = static_cast<int>(replayInterval->asNumber());
    }
    if (const auto* replayMaxBytes = value->find("replayMaxBytes")) {
        if (!replayMaxBytes->isNumber() ||
            !std::isfinite(replayMaxBytes->asNumber()) ||
            std::floor(replayMaxBytes->asNumber()) != replayMaxBytes->asNumber() ||
            replayMaxBytes->asNumber() <
                static_cast<double>(kMqttForwardEventMinReplayBytes) ||
            replayMaxBytes->asNumber() >
                static_cast<double>(kMqttForwardEventMaxReplayBytes)) {
            throw std::invalid_argument(
                "mqttForward.events.replayMaxBytes must be an integer between 1 and 67108864"
            );
        }
        config.replayMaxBytes = static_cast<std::size_t>(replayMaxBytes->asNumber());
    }
    return config;
}

MqttForwardControlConfig parseMqttForwardControlConfig(const JsonValue* value) {
    MqttForwardControlConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    if (!value->isObject()) {
        throw std::invalid_argument("mqttForward.control must be an object");
    }
    const auto& object = value->asObject();
    config.emsControlModeFile = requireString(object, "emsControlModeFile", config.emsControlModeFile);
    static const char* allowedKeys[] = {
        "emsControlModeFile",
        "enabled",
        "commandTopic",
        "replyTopic",
        "ownershipFile",
        "scope",
        "sessionId",
        "leaseTtlMs",
        "pollIntervalMs",
        "minTargetKw",
        "maxTargetKw",
        "ownershipIndexes",
        "targets"
    };
    for (const auto& entry : object.values) {
        bool allowed = false;
        for (const auto* key : allowedKeys) {
            if (entry.key == key) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            throw std::invalid_argument("mqttForward.control has unsupported key " + entry.key);
        }
    }

    config.enabled = requireBool(object, "enabled", config.enabled);
    config.commandTopic = requireString(object, "commandTopic", config.commandTopic);
    config.replyTopic = requireString(object, "replyTopic", config.replyTopic);
    config.ownershipFile = requireString(object, "ownershipFile", config.ownershipFile);
    config.scope = requireString(object, "scope", config.scope);
    config.sessionId = requireString(object, "sessionId", config.sessionId);
    config.leaseTtlMs = requireInt(object, "leaseTtlMs", config.leaseTtlMs);
    config.pollIntervalMs = requireInt(object, "pollIntervalMs", config.pollIntervalMs);
    if (const auto* minTargetKw = value->find("minTargetKw")) {
        if (!minTargetKw->isNumber() || !std::isfinite(minTargetKw->asNumber())) {
            throw std::invalid_argument("mqttForward.control.minTargetKw must be a finite number");
        }
        config.minTargetKw = minTargetKw->asNumber();
    }
    if (const auto* maxTargetKw = value->find("maxTargetKw")) {
        if (!maxTargetKw->isNumber() || !std::isfinite(maxTargetKw->asNumber())) {
            throw std::invalid_argument("mqttForward.control.maxTargetKw must be a finite number");
        }
        config.maxTargetKw = maxTargetKw->asNumber();
    }
    if (const auto* indexes = value->find("ownershipIndexes")) {
        if (!indexes->isArray()) {
            throw std::invalid_argument("mqttForward.control.ownershipIndexes must be an array");
        }
        for (const auto& item : indexes->asArray().values) {
            const auto index = parsePositiveUint32(
                *item,
                "mqttForward.control.ownershipIndexes entry"
            );
            if (std::find(config.ownershipIndexes.begin(), config.ownershipIndexes.end(), index) !=
                config.ownershipIndexes.end()) {
                throw std::invalid_argument(
                    "mqttForward.control.ownershipIndexes must not contain duplicate index " +
                    std::to_string(index)
                );
            }
            config.ownershipIndexes.push_back(index);
        }
    }
    if (const auto* targets = value->find("targets")) {
        if (!targets->isArray()) {
            throw std::invalid_argument("mqttForward.control.targets must be an array");
        }
        for (const auto& item : targets->asArray().values) {
            if (!item->isObject()) {
                throw std::invalid_argument("mqttForward.control.targets entries must be objects");
            }
            const auto& targetObject = item->asObject();
            static const char* allowedTargetKeys[] = {"index", "scale", "offset"};
            for (const auto& entry : targetObject.values) {
                bool allowed = false;
                for (const auto* key : allowedTargetKeys) {
                    if (entry.key == key) {
                        allowed = true;
                        break;
                    }
                }
                if (!allowed) {
                    throw std::invalid_argument(
                        "mqttForward.control.targets has unsupported key " + entry.key
                    );
                }
            }

            const auto* indexValue = item->find("index");
            if (indexValue == nullptr) {
                throw std::invalid_argument("mqttForward.control.targets.index is required");
            }
            MqttForwardControlTargetConfig target;
            target.index = parsePositiveUint32(
                *indexValue,
                "mqttForward.control.targets.index"
            );
            if (std::find_if(
                    config.targets.begin(),
                    config.targets.end(),
                    [&target](const MqttForwardControlTargetConfig& existing) {
                        return existing.index == target.index;
                    }
                ) != config.targets.end()) {
                throw std::invalid_argument(
                    "mqttForward.control.targets must not contain duplicate index " +
                    std::to_string(target.index)
                );
            }
            if (const auto* scale = item->find("scale")) {
                if (!scale->isNumber()) {
                    throw std::invalid_argument(
                        "mqttForward.control.targets.scale must be a finite nonzero number"
                    );
                }
                target.scale = scale->asNumber();
            }
            if (!std::isfinite(target.scale) || target.scale == 0.0) {
                throw std::invalid_argument(
                    "mqttForward.control.targets.scale must be a finite nonzero number"
                );
            }
            if (const auto* offset = item->find("offset")) {
                if (!offset->isNumber()) {
                    throw std::invalid_argument(
                        "mqttForward.control.targets.offset must be a finite number"
                    );
                }
                target.offset = offset->asNumber();
            }
            if (!std::isfinite(target.offset)) {
                throw std::invalid_argument(
                    "mqttForward.control.targets.offset must be a finite number"
                );
            }
            config.targets.push_back(target);
        }
    }

    if (config.leaseTtlMs < 1000 || config.leaseTtlMs > 60000) {
        throw std::invalid_argument(
            "mqttForward.control.leaseTtlMs must be between 1000 and 60000"
        );
    }
    if (config.pollIntervalMs < 10 || config.pollIntervalMs > 1000) {
        throw std::invalid_argument(
            "mqttForward.control.pollIntervalMs must be between 10 and 1000"
        );
    }
    if (config.minTargetKw > config.maxTargetKw) {
        throw std::invalid_argument(
            "mqttForward.control.minTargetKw must be less than or equal to maxTargetKw"
        );
    }
    if (config.enabled && config.ownershipIndexes.empty()) {
        for (const auto& target : config.targets) {
            config.ownershipIndexes.push_back(target.index);
        }
    }
    for (const auto& target : config.targets) {
        if (!config.ownershipIndexes.empty() &&
            std::find(
                config.ownershipIndexes.begin(),
                config.ownershipIndexes.end(),
                target.index
            ) == config.ownershipIndexes.end()) {
            throw std::invalid_argument(
                "mqttForward.control.ownershipIndexes must include target index " +
                std::to_string(target.index)
            );
        }
    }
    if (config.enabled) {
        if (config.commandTopic.empty()) {
            throw std::invalid_argument(
                "mqttForward.control.commandTopic is required when enabled"
            );
        }
        if (config.scope.empty()) {
            throw std::invalid_argument("mqttForward.control.scope is required when enabled");
        }
        if (config.sessionId.empty()) {
            throw std::invalid_argument("mqttForward.control.sessionId is required when enabled");
        }
        if (config.targets.empty()) {
            throw std::invalid_argument(
                "mqttForward.control.targets must not be empty when enabled"
            );
        }
        if (config.ownershipIndexes.empty()) {
            throw std::invalid_argument(
                "mqttForward.control.ownershipIndexes must not be empty when enabled"
            );
        }
    }
    return config;
}

MqttForwardConfig parseMqttForwardConfig(const JsonValue* value) {
    MqttForwardConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    static const char* forbiddenKeys[] = {
        "subscribe",
        "allowControlTopics",
        "allowControl",
        "telemetryTopic",
        "realtimeTelemetryTopic",
        "realtimeRequestTopic",
        "changeEventTopic",
        "alarmTopic",
        "statusTopic",
        "commandRequestTopic",
        "commandReplyTopic",
        "otaRequestTopic",
        "otaReplyTopic",
        "otaStatusTopic",
        "otaQueryRequestTopic",
        "otaQueryReplyTopic",
        "systemMonitorRequestTopic",
        "systemMonitorReplyTopic",
        "diagRequestTopic",
        "diagReplyTopic",
        "configPullRequestTopic",
        "configApplyRequestTopic",
        "configDeleteRequestTopic",
        "configRestoreRequestTopic",
        "recordingRequestTopic",
        "recordingReplyTopic",
        "recordingAckTopic",
        "offlineBuffer"
    };
    static const char* allowedKeys[] = {
        "enabled",
        "protocolVersion",
        "broker",
        "clientId",
        "fullTelemetryTopic",
        "fullTelemetryTopicMachineScoped",
        "pointIndexes",
        "payloadFormat",
        "legacyTelemetryMappedOnly",
        "legacyTelemetryPointMappings",
        "username",
        "password",
        "qos",
        "intervalMs",
        "retryMinMs",
        "retryMaxMs",
        "healthHeartbeatMs",
        "failOnStoreError",
        "tls",
        "allowInsecurePlaintext",
        "events",
        "control"
    };
    for (const auto& entry : object.values) {
        bool allowed = false;
        for (const auto* key : allowedKeys) {
            if (entry.key == key) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            for (const auto* key : forbiddenKeys) {
                if (entry.key == key) {
                    rejectMqttForwardKey(entry.key);
                }
            }
            throw std::invalid_argument("mqttForward has unsupported key " + entry.key);
        }
    }

    config.enabled = requireBool(object, "enabled", config.enabled);
    config.protocolVersion = requireString(object, "protocolVersion", config.protocolVersion);
    config.broker = requireString(object, "broker", config.broker);
    config.clientId = requireString(object, "clientId", config.clientId);
    config.fullTelemetryTopic = requireString(object, "fullTelemetryTopic", config.fullTelemetryTopic);
    config.fullTelemetryTopicMachineScoped = requireBool(
        object,
        "fullTelemetryTopicMachineScoped",
        config.fullTelemetryTopicMachineScoped
    );
    config.pointIndexes = parseMqttForwardPointIndexes(
        value->find("pointIndexes"),
        "mqttForward.pointIndexes"
    );
    if (const auto* payloadFormat = value->find("payloadFormat")) {
        if (!payloadFormat->isString()) {
            throw std::invalid_argument("mqttForward.payloadFormat must be compactArray, object or legacy");
        }
        config.payloadFormat = payloadFormat->asString();
        if (config.payloadFormat != "compactArray" &&
            config.payloadFormat != "object" &&
            config.payloadFormat != "legacy") {
            throw std::invalid_argument("mqttForward.payloadFormat must be compactArray, object or legacy");
        }
    }
    config.legacyTelemetryMappedOnly = requireBool(
        object,
        "legacyTelemetryMappedOnly",
        config.legacyTelemetryMappedOnly
    );
    config.legacyTelemetryPointMappings = parseLegacyTelemetryPointMappings(
        value->find("legacyTelemetryPointMappings")
    );
    config.username = requireString(object, "username", config.username);
    config.password = requireString(object, "password", config.password);
    config.qos = requireInt(object, "qos", config.qos);
    config.intervalMs = requireInt(object, "intervalMs", config.intervalMs);
    config.retryMinMs = requireInt(object, "retryMinMs", config.retryMinMs);
    config.retryMaxMs = requireInt(object, "retryMaxMs", config.retryMaxMs);
    config.healthHeartbeatMs = requireInt(
        object,
        "healthHeartbeatMs",
        config.healthHeartbeatMs
    );
    config.failOnStoreError = requireBool(
        object,
        "failOnStoreError",
        config.failOnStoreError
    );
    if (const auto* tls = value->find("tls")) {
        const auto& tlsObject = tls->asObject();
        static const char* allowedTlsKeys[] = {
            "enabled",
            "caFile",
            "certFile",
            "keyFile",
            "insecureSkipVerify"
        };
        for (const auto& entry : tlsObject.values) {
            bool allowed = false;
            for (const auto* key : allowedTlsKeys) {
                if (entry.key == key) {
                    allowed = true;
                    break;
                }
            }
            if (!allowed) {
                throw std::invalid_argument("mqttForward.tls has unsupported key " + entry.key);
            }
        }
        config.tls.enabled = requireBool(tlsObject, "enabled", config.tls.enabled);
        config.tls.caFile = requireString(tlsObject, "caFile", config.tls.caFile);
        config.tls.certFile = requireString(tlsObject, "certFile", config.tls.certFile);
        config.tls.keyFile = requireString(tlsObject, "keyFile", config.tls.keyFile);
        config.tls.insecureSkipVerify = requireBool(
            tlsObject,
            "insecureSkipVerify",
            config.tls.insecureSkipVerify
        );
    }
    config.allowInsecurePlaintext = requireBool(
        object,
        "allowInsecurePlaintext",
        config.allowInsecurePlaintext
    );

    config.events = parseMqttForwardEventConfig(value->find("events"));
    config.control = parseMqttForwardControlConfig(value->find("control"));
    if (config.events.enabled && !config.enabled) {
        throw std::invalid_argument("mqttForward.events.enabled requires mqttForward.enabled");
    }
    if (config.control.enabled && !config.enabled) {
        throw std::invalid_argument("mqttForward.control.enabled requires mqttForward.enabled");
    }
    if (config.events.enabled &&
        isBlank(config.events.changeTopic) &&
        isBlank(config.events.alarmTopic)) {
        throw std::invalid_argument(
            "mqttForward.events requires changeTopic or alarmTopic when enabled"
        );
    }
    if (config.events.enabled && isBlank(config.events.targetId)) {
        throw std::invalid_argument(
            "mqttForward.events.targetId must not be empty when enabled"
        );
    }
    if (config.events.enabled && isReservedMainTargetId(config.events.targetId)) {
        throw std::invalid_argument(
            "mqttForward.events.targetId must not use reserved value main"
        );
    }
    if (!config.events.pointIndexes.empty()) {
        const std::unordered_set<std::uint32_t> parentIndexes(
            config.pointIndexes.begin(),
            config.pointIndexes.end()
        );
        for (const auto index : config.events.pointIndexes) {
            if (parentIndexes.find(index) == parentIndexes.end()) {
                throw std::invalid_argument(
                    "mqttForward.events.pointIndexes index is missing from "
                    "mqttForward.pointIndexes: " + std::to_string(index)
                );
            }
        }
    }

    if (findValue(object, "protocolVersion") != nullptr &&
        config.protocolVersion != "mqtt3" &&
        config.protocolVersion != "mqtt5") {
        throw std::invalid_argument("mqttForward.protocolVersion must be mqtt3 or mqtt5");
    }
    if (findValue(object, "qos") != nullptr && (config.qos < 0 || config.qos > 2)) {
        throw std::invalid_argument("mqttForward.qos must be 0, 1 or 2");
    }
    if (findValue(object, "intervalMs") != nullptr && config.intervalMs <= 0) {
        throw std::invalid_argument("mqttForward.intervalMs must be greater than 0");
    }
    if (config.retryMinMs < 100 || config.retryMinMs > 60000) {
        throw std::invalid_argument("mqttForward.retryMinMs must be between 100 and 60000");
    }
    if (config.retryMaxMs < config.retryMinMs || config.retryMaxMs > 300000) {
        throw std::invalid_argument(
            "mqttForward.retryMaxMs must be between retryMinMs and 300000"
        );
    }
    if (config.healthHeartbeatMs < 100 || config.healthHeartbeatMs > 60000) {
        throw std::invalid_argument(
            "mqttForward.healthHeartbeatMs must be between 100 and 60000"
        );
    }
    if (config.tls.certFile.empty() != config.tls.keyFile.empty()) {
        throw std::invalid_argument("mqttForward.tls certFile and keyFile must be provided together");
    }
    const bool brokerEnablesTls =
        config.broker.compare(0, 6, "ssl://") == 0 ||
        config.broker.compare(0, 6, "tls://") == 0 ||
        config.broker.compare(0, 8, "mqtts://") == 0;
    if ((config.tls.enabled || brokerEnablesTls) && config.tls.caFile.empty()) {
        throw std::invalid_argument("mqttForward.tls.caFile is required when TLS is enabled");
    }
    if (!config.enabled) {
        return config;
    }
    if (config.protocolVersion != "mqtt3" && config.protocolVersion != "mqtt5") {
        throw std::invalid_argument("mqttForward.protocolVersion must be mqtt3 or mqtt5");
    }
    if (config.broker.empty()) {
        throw std::invalid_argument("mqttForward.broker is required when enabled");
    }
    if (config.fullTelemetryTopic.empty()) {
        throw std::invalid_argument("mqttForward.fullTelemetryTopic is required when enabled");
    }
    if (config.qos < 0 || config.qos > 2) {
        throw std::invalid_argument("mqttForward.qos must be 0, 1 or 2");
    }
    if (config.intervalMs <= 0) {
        throw std::invalid_argument("mqttForward.intervalMs must be greater than 0");
    }
    if (config.pointIndexes.empty()) {
        throw std::invalid_argument("mqttForward.pointIndexes must not be empty when enabled");
    }
    if (config.payloadFormat != "legacy" &&
        (config.legacyTelemetryMappedOnly ||
         !config.legacyTelemetryPointMappings.empty())) {
        throw std::invalid_argument(
            "mqttForward legacy mapping options require payloadFormat=legacy"
        );
    }
    if (config.payloadFormat == "legacy" &&
        config.legacyTelemetryMappedOnly &&
        config.legacyTelemetryPointMappings.empty()) {
        throw std::invalid_argument(
            "mqttForward.legacyTelemetryPointMappings must not be empty when legacyTelemetryMappedOnly=true"
        );
    }
    std::unordered_set<std::uint32_t> mappedIndexes;
    const std::unordered_set<std::uint32_t> configuredIndexes(
        config.pointIndexes.begin(),
        config.pointIndexes.end()
    );
    for (const auto& mapping : config.legacyTelemetryPointMappings) {
        if (!mappedIndexes.insert(mapping.index).second) {
            throw std::invalid_argument(
                "mqttForward.legacyTelemetryPointMappings must not contain duplicate index " +
                std::to_string(mapping.index)
            );
        }
        if (configuredIndexes.find(mapping.index) == configuredIndexes.end()) {
            throw std::invalid_argument(
                "mqttForward.legacyTelemetryPointMappings index is missing from pointIndexes: " +
                std::to_string(mapping.index)
            );
        }
    }
    return config;
}

MqttFullUploadWorkerConfig parseMqttFullUploadWorkerConfig(const JsonValue* value) {
    MqttFullUploadWorkerConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    if (!value->isObject()) {
        throw std::invalid_argument("mqttDriver.fullUploadWorker must be an object");
    }
    const auto& object = value->asObject();
    static const char* allowedKeys[] = {
        "mode",
        "clientIdSuffix",
        "healthFile",
        "publishLockFile",
        "healthHeartbeatMs",
        "failoverTimeoutMs",
        "retryMinMs",
        "retryMaxMs",
        "eventForwardingEnabled",
        "eventReplayLockFile",
        "eventDelegationReadyFile"
    };
    for (const auto& entry : object.values) {
        bool allowed = false;
        for (const auto* key : allowedKeys) {
            if (entry.key == key) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            throw std::invalid_argument(
                "mqttDriver.fullUploadWorker has unsupported key " + entry.key
            );
        }
    }

    config.mode = requireString(object, "mode", config.mode);
    config.clientIdSuffix = requireString(object, "clientIdSuffix", config.clientIdSuffix);
    config.healthFile = requireString(object, "healthFile", config.healthFile);
    config.publishLockFile = requireString(
        object,
        "publishLockFile",
        config.publishLockFile
    );
    config.healthHeartbeatMs = requireInt(
        object,
        "healthHeartbeatMs",
        config.healthHeartbeatMs
    );
    config.failoverTimeoutMs = requireInt(
        object,
        "failoverTimeoutMs",
        config.failoverTimeoutMs
    );
    config.retryMinMs = requireInt(object, "retryMinMs", config.retryMinMs);
    config.retryMaxMs = requireInt(object, "retryMaxMs", config.retryMaxMs);
    config.eventForwardingEnabled = requireBool(
        object,
        "eventForwardingEnabled",
        config.eventForwardingEnabled
    );
    config.eventReplayLockFile = requireString(
        object,
        "eventReplayLockFile",
        config.eventReplayLockFile
    );
    config.eventDelegationReadyFile = requireString(
        object,
        "eventDelegationReadyFile",
        config.eventDelegationReadyFile
    );

    if (config.mode != "inline" && config.mode != "isolated") {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.mode must be inline or isolated"
        );
    }
    if (config.healthHeartbeatMs < 100 || config.healthHeartbeatMs > 60000) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.healthHeartbeatMs must be between 100 and 60000"
        );
    }
    if (config.failoverTimeoutMs < config.healthHeartbeatMs * 2 ||
        config.failoverTimeoutMs > 300000) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.failoverTimeoutMs must cover at least two heartbeats"
        );
    }
    if (config.retryMinMs < 100 || config.retryMinMs > 60000) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.retryMinMs must be between 100 and 60000"
        );
    }
    if (config.retryMaxMs < config.retryMinMs || config.retryMaxMs > 300000) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.retryMaxMs must be between retryMinMs and 300000"
        );
    }
    if (config.mode == "isolated" && config.clientIdSuffix.empty()) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.clientIdSuffix is required in isolated mode"
        );
    }
    if (config.mode == "isolated" && config.healthFile.empty()) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.healthFile is required in isolated mode"
        );
    }
    if (config.mode == "isolated" && config.publishLockFile.empty()) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.publishLockFile is required in isolated mode"
        );
    }
    if (config.eventForwardingEnabled && config.mode != "isolated") {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.eventForwardingEnabled requires isolated mode"
        );
    }
    if (config.eventForwardingEnabled && isBlank(config.eventReplayLockFile)) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.eventReplayLockFile is required when event forwarding is enabled"
        );
    }
    if (config.eventForwardingEnabled && isBlank(config.eventDelegationReadyFile)) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker.eventDelegationReadyFile is required when event forwarding is enabled"
        );
    }
    return config;
}

MqttAlarmRule parseMqttAlarmRule(const JsonValue& value) {
    MqttAlarmRule rule;
    const auto& object = value.asObject();
    rule.index = static_cast<std::uint32_t>(requireInt(object, "index", 0));
    if (const auto* high = value.find("high")) {
        if (!high->isNull()) {
            rule.high = high->asNumber();
        }
    }
    if (const auto* low = value.find("low")) {
        if (!low->isNull()) {
            rule.low = low->asNumber();
        }
    }
    rule.reportRecovery = requireBool(object, "reportRecovery", rule.reportRecovery);
    return rule;
}

MqttDriverConfig parseMqttDriverConfig(const JsonValue* value) {
    MqttDriverConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.emsControlModeFile = requireString(object, "emsControlModeFile", config.emsControlModeFile);
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.sharedMemoryName = requireString(object, "sharedMemoryName", config.sharedMemoryName);
    if (const auto* names = value->find("sharedMemoryNames")) {
        for (const auto& item : names->asArray().values) {
            const auto name = item->asString();
            if (!name.empty()) {
                config.sharedMemoryNames.push_back(name);
            }
        }
    }
    if (config.sharedMemoryNames.empty() && !config.sharedMemoryName.empty()) {
        config.sharedMemoryNames.push_back(config.sharedMemoryName);
    }
    config.deliveryMode = normalizedDeliveryMode(
        requireString(object, "deliveryMode", config.deliveryMode)
    );
    config.deliveryMaxLatencyMs = validatedDeliveryMaxLatency(
        requireInt(object, "deliveryMaxLatencyMs", config.deliveryMaxLatencyMs)
    );
    config.scanIntervalMs = requireInt(object, "scanIntervalMs", config.scanIntervalMs);
    config.fullUploadIntervalMs = requireInt(object, "fullUploadIntervalMs", config.fullUploadIntervalMs);
    config.snapshotBacklogThreshold = requireSize(object, "snapshotBacklogThreshold", config.snapshotBacklogThreshold);
    config.snapshotBackoffIntervalMs = requireInt(object, "snapshotBackoffIntervalMs", config.snapshotBackoffIntervalMs);
    config.eventReplayMaxBytes = requireSize(object, "eventReplayMaxBytes", config.eventReplayMaxBytes);
    config.publishFullOnStart = requireBool(object, "publishFullOnStart", config.publishFullOnStart);
    config.publishAllOnFull = requireBool(object, "publishAllOnFull", config.publishAllOnFull);
    config.fullUploadJsonFormat = normalizedJsonFormat(
        requireString(object, "fullUploadJsonFormat", config.fullUploadJsonFormat),
        config.fullUploadJsonFormat
    );
    if (const auto* indexes = value->find("fullUploadIndexes")) {
        for (const auto& item : indexes->asArray().values) {
            config.fullUploadIndexes.push_back(static_cast<std::uint32_t>(item->asNumber()));
        }
    }
    config.fullUploadWorker = parseMqttFullUploadWorkerConfig(
        value->find("fullUploadWorker")
    );
    if (const auto* rules = value->find("alarmRules")) {
        for (const auto& item : rules->asArray().values) {
            config.alarmRules.push_back(parseMqttAlarmRule(*item));
        }
    }
    config.priorityControlLeaseFile = requireString(
        object,
        "priorityControlLeaseFile",
        config.priorityControlLeaseFile
    );
    config.powerControlOwnershipFile = requireString(
        object,
        "powerControlOwnershipFile",
        config.powerControlOwnershipFile
    );
    config.priorityControlLeaseTtlMs = boundedInt(
        requireInt(object, "priorityControlLeaseTtlMs", config.priorityControlLeaseTtlMs),
        1000,
        300000
    );
    config.commandRateWindowMs = boundedInt(
        requireInt(object, "commandRateWindowMs", config.commandRateWindowMs),
        100,
        600000
    );
    config.commandRateMaxPerWindow = boundedInt(
        requireInt(object, "commandRateMaxPerWindow", config.commandRateMaxPerWindow),
        0,
        100000
    );
    config.commandDedupTtlMs = boundedInt(
        requireInt(object, "commandDedupTtlMs", config.commandDedupTtlMs),
        0,
        3600000
    );
    config.healthFile = requireString(object, "healthFile", config.healthFile);
    config.healthPublishIntervalMs = boundedInt(
        requireInt(object, "healthPublishIntervalMs", config.healthPublishIntervalMs),
        100,
        60000
    );
    config.healthWindowCycles = requireSize(object, "healthWindowCycles", config.healthWindowCycles);
    config.controlResultWaitTimeoutMs = boundedInt(
        requireInt(object, "controlResultWaitTimeoutMs", config.controlResultWaitTimeoutMs),
        0,
        60000
    );
    config.allowRemoteHighPriority = requireBool(object, "allowRemoteHighPriority", config.allowRemoteHighPriority);
    config.rejectRetainedCommands = requireBool(object, "rejectRetainedCommands", config.rejectRetainedCommands);
    config.commandMaxSkewMs = boundedInt(
        requireInt(object, "commandMaxSkewMs", config.commandMaxSkewMs),
        0,
        86400000
    );
    config.requireCommandTimestamp = requireBool(object, "requireCommandTimestamp", config.requireCommandTimestamp);
    config.mailboxRateLimitPerWindow = boundedInt(
        requireInt(object, "mailboxRateLimitPerWindow", config.mailboxRateLimitPerWindow),
        0,
        1000000
    );
    return config;
}

AlarmStoreConfig parseAlarmStoreConfig(const JsonValue* value) {
    AlarmStoreConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.sqlitePath = requireString(object, "sqlitePath", config.sqlitePath);
    config.sqliteLibraryPath = requireString(object, "sqliteLibraryPath", config.sqliteLibraryPath);
    return config;
}

EventStoreConnectionConfig parseEventStoreConnectionConfig(const JsonValue* value) {
    EventStoreConnectionConfig config;
    if (!value || value->isNull()) return config;
    const auto& object = value->asObject();
    config.backend = requireString(object, "backend", config.backend);
    config.storageProfile = requireString(object, "storageProfile", config.storageProfile);
    if (config.storageProfile != "wal-full" && config.storageProfile != "delete-full")
        throw std::invalid_argument("eventStore.storageProfile requires FULL durability");
    if (config.backend != "legacy" && config.backend != "ipc-lab")
        throw std::invalid_argument("eventStore.backend must be legacy or ipc-lab (production IPC not yet accepted)");
    config.storeId = requireString(object, "storeId", config.storeId);
    config.configGeneration = requireString(object, "configGeneration", config.configGeneration);
    config.socketPath = requireString(object, "socketPath", config.socketPath);
    config.detectorProducerId = requireString(object, "detectorProducerId", config.detectorProducerId);
    config.producerHealthFile = requireString(object, "producerHealthFile", config.producerHealthFile);
    if (!config.producerHealthFile.empty() && (config.producerHealthFile.front() != '/' ||
        config.producerHealthFile.find('\0') != std::string::npos))
        throw std::invalid_argument("eventStore.producerHealthFile must be an absolute path");
    config.managementProducerId = requireString(object, "managementProducerId", config.managementProducerId);
    config.businessSenderId = requireString(object, "businessSenderId", config.businessSenderId);
    config.managementSenderId = requireString(object, "managementSenderId", config.managementSenderId);
    config.thirdPartySenderId = requireString(object, "thirdPartySenderId", config.thirdPartySenderId);
    config.queueItems = requireSize(object, "queueItems", config.queueItems);
    config.queueBytes = requireSize(object, "queueBytes", config.queueBytes);
    config.timeoutMs = requireInt(object, "timeoutMs", config.timeoutMs);
    if (config.backend == "ipc-lab") {
        const auto identifier = [](const std::string& text) {
            return !text.empty() && text.size() <= 96 &&
                std::all_of(text.begin(), text.end(), [](unsigned char ch) {
                    return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
                });
        };
        for (const auto& id : {config.storeId, config.configGeneration, config.detectorProducerId,
                config.managementProducerId, config.businessSenderId, config.managementSenderId,
                config.thirdPartySenderId})
            if (!identifier(id)) throw std::invalid_argument("invalid eventStore actor/store identity");
        if (config.detectorProducerId == config.managementProducerId ||
            config.businessSenderId == config.managementSenderId ||
            config.businessSenderId == config.thirdPartySenderId ||
            config.managementSenderId == config.thirdPartySenderId)
            throw std::invalid_argument("eventStore actors with different roles must have distinct ids");
        if (config.socketPath.empty() || config.socketPath.front() != '/' || config.socketPath.size() > 100 ||
            config.socketPath.find('\0') != std::string::npos || config.queueItems < 1 ||
            config.queueItems > 4096 || config.queueBytes < 256 * 1024 ||
            config.queueBytes > 16 * 1024 * 1024 || config.timeoutMs < 100 || config.timeoutMs > 30000)
            throw std::invalid_argument("invalid eventStore endpoint or bounded queue options");
    }
    return config;
}

EventEngineConfig parseEventEngineConfig(const JsonValue* value) {
    EventEngineConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.deliveryMode = normalizedDeliveryMode(
        requireString(object, "deliveryMode", config.deliveryMode)
    );
    config.deliveryMaxLatencyMs = validatedDeliveryMaxLatency(
        requireInt(object, "deliveryMaxLatencyMs", config.deliveryMaxLatencyMs)
    );
    config.scanIntervalMs = requireInt(object, "scanIntervalMs", config.scanIntervalMs);
    config.scanFallbackIntervalMs = requireInt(object, "scanFallbackIntervalMs", config.scanFallbackIntervalMs);
    config.updateDrainBatchSize = requireSize(object, "updateDrainBatchSize", config.updateDrainBatchSize);
    config.evaluateInvalidValues = requireBool(object, "evaluateInvalidValues", config.evaluateInvalidValues);
    config.publishMode = requireString(object, "publishMode", config.publishMode);
    config.mqttClientIdSuffix = requireString(object, "mqttClientIdSuffix", config.mqttClientIdSuffix);
    return config;
}

ComputeInputConfig parseComputeInputConfig(const JsonValue& value) {
    ComputeInputConfig config;
    const auto& object = value.asObject();
    config.name = requireString(object, "name", config.name);
    config.index = static_cast<std::uint32_t>(requireInt(object, "index", static_cast<int>(config.index)));
    config.required = requireBool(object, "required", config.required);
    return config;
}

ComputeOutputConfig parseComputeOutputConfig(const JsonValue& value, const ComputeEngineConfig& engineConfig) {
    ComputeOutputConfig config;
    const auto& object = value.asObject();
    config.name = requireString(object, "name", config.name);
    config.index = static_cast<std::uint32_t>(requireInt(object, "index", static_cast<int>(config.index)));
    config.mode = requireString(object, "mode", config.mode);
    config.sharedMemoryName = requireString(object, "sharedMemoryName", config.sharedMemoryName);
    config.ttlMs = requireInt64(object, "ttlMs", engineConfig.defaultOutputTtlMs);
    config.qualityPolicy = requireString(object, "qualityPolicy", config.qualityPolicy);
    config.minIntervalMs = requireInt(object, "minIntervalMs", config.minIntervalMs);
    config.deadband = requireDouble(object, "deadband", config.deadband);
    return config;
}

ComputeTriggerConfig parseComputeTriggerConfig(const JsonValue* value) {
    ComputeTriggerConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.type = requireString(object, "type", config.type);
    config.intervalMs = requireInt(object, "intervalMs", config.intervalMs);
    config.minIntervalMs = requireInt(object, "minIntervalMs", config.minIntervalMs);
    config.deadband = requireDouble(object, "deadband", config.deadband);
    return config;
}

ComputeScriptConfig parseComputeScriptConfig(const JsonValue* value) {
    ComputeScriptConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.type = requireString(object, "type", config.type);
    config.expression = requireString(object, "expression", config.expression);
    config.legacyGlListFile = requireString(object, "legacyGlListFile", config.legacyGlListFile);
    config.legacyVarListFile = requireString(object, "legacyVarListFile", config.legacyVarListFile);
    config.legacyEncoding = requireString(object, "legacyEncoding", config.legacyEncoding);
    config.legacyProfile = parseStringMap(value->find("legacyProfile"));
    config.graphFile = requireString(object, "graphFile", config.graphFile);
    config.graphStateFile = requireString(object, "graphStateFile", config.graphStateFile);
    config.graphProfile = parseStringMap(value->find("graphProfile"));
    return config;
}

ComputeRuleConfig parseComputeRuleConfig(const JsonValue& value, const ComputeEngineConfig& engineConfig) {
    ComputeRuleConfig config;
    const auto& object = value.asObject();
    config.ruleCode = requireString(object, "ruleCode", config.ruleCode);
    config.name = requireString(object, "name", config.name);
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.trigger = parseComputeTriggerConfig(value.find("trigger"));
    if (const auto* inputs = value.find("inputs")) {
        for (const auto& item : inputs->asArray().values) {
            config.inputs.push_back(parseComputeInputConfig(*item));
        }
    }
    if (const auto* outputs = value.find("outputs")) {
        for (const auto& item : outputs->asArray().values) {
            config.outputs.push_back(parseComputeOutputConfig(*item, engineConfig));
        }
    }
    config.script = parseComputeScriptConfig(value.find("script"));
    return config;
}

AgcAvcPointRefConfig parseAgcAvcPointRef(
    const JsonValue* value,
    const std::string& defaultSource = "sharedLatest",
    bool defaultRequired = false
) {
    AgcAvcPointRefConfig config;
    config.source = defaultSource;
    config.required = defaultRequired;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    if (value->isNumber()) {
        config.index = static_cast<std::uint32_t>(value->asNumber());
        return config;
    }
    const auto& object = value->asObject();
    config.source = requireString(object, "source", config.source);
    config.semanticRole = requireString(object, "semanticRole", config.semanticRole);
    config.machineCode = requireString(object, "machineCode", config.machineCode);
    config.meterCode = requireString(object, "meterCode", config.meterCode);
    config.pointCode = requireString(object, "pointCode", config.pointCode);
    config.index = static_cast<std::uint32_t>(requireSize(object, "index", config.index));
    config.required = requireBool(object, "required", config.required);
    return config;
}

std::vector<AgcAvcPointRefConfig> parseAgcAvcPointRefs(
    const JsonValue* value,
    const std::string& defaultSource
) {
    std::vector<AgcAvcPointRefConfig> result;
    if (value == nullptr || value->isNull()) {
        return result;
    }
    for (const auto& item : value->asArray().values) {
        result.push_back(parseAgcAvcPointRef(item.get(), defaultSource));
    }
    return result;
}

AgcAvcCapabilityValueConfig parseAgcAvcCapabilityValue(const JsonValue* value) {
    AgcAvcCapabilityValueConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    if (value->isNumber()) {
        config.commissionedLimit = value->asNumber();
        return config;
    }
    const auto& object = value->asObject();
    config.commissionedLimit = requireDouble(object, "commissionedLimit", config.commissionedLimit);
    if (const auto* sourcePoint = value->find("sourcePoint")) {
        config.sourcePoint = parseAgcAvcPointRef(sourcePoint, "sharedLatest");
        config.hasSourcePoint = config.sourcePoint.index != 0;
    }
    config.combinePolicy = requireString(object, "combinePolicy", config.combinePolicy);
    config.stalePolicy = requireString(object, "stalePolicy", config.stalePolicy);
    return config;
}

AgcAvcConfig parseAgcAvcConfig(const JsonValue* value) {
    AgcAvcConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.shadowMode = requireBool(object, "shadowMode", config.shadowMode);
    config.submitWrites = requireBool(object, "submitWrites", config.submitWrites);
    if (const auto* mailbox = value->find("commandMailbox")) {
        if (!mailbox->isNull()) {
            const auto& mailboxObject = mailbox->asObject();
            config.commandMailbox.platformDispatch =
                requireBool(mailboxObject, "platformDispatch", config.commandMailbox.platformDispatch);
            config.commandMailbox.maintenanceShadowTest =
                requireBool(mailboxObject, "maintenanceShadowTest", config.commandMailbox.maintenanceShadowTest);
        }
    }
    if (const auto* v = value->find("stationRt")) {
        auto& rt = config.stationRt;
        const auto& o = v->asObject();
        rt.lockMemory = requireBool(o, "lockMemory", false);
        rt.priority = requireInt(o, "priority", 1);
        rt.cpu = requireInt(o, "cpu", -1);
        rt.missLimit = requireInt(o, "missLimit", 2);
        if (rt.missLimit < 1 || rt.missLimit > 1000) throw std::invalid_argument("invalid station missLimit");
        rt.sampleRing = requireString(o, "sampleRing", "");
        rt.authenticatedNode = requireString(o, "authenticatedNode", "");
        rt.logicalDevice = requireString(o, "logicalDevice", "");
        if (const auto* cpus = v->find("protectedCpus")) for (const auto& item : cpus->asArray().values) {
            double cpu = item->asNumber();
            if (!(cpu >= 0 && cpu < 1024 && cpu == std::floor(cpu))) throw std::invalid_argument("invalid protected CPU");
            rt.protectedCpus.push_back(static_cast<int>(cpu));
        }
    }
    config.cycleMs = requireInt(object, "cycleMs", config.cycleMs);
    config.avcCycleMs = requireInt(object, "avcCycleMs", config.avcCycleMs);
    config.commandTimeoutMs = requireInt(object, "commandTimeoutMs", config.commandTimeoutMs);
    config.inputMaxAgeMs = requireInt(object, "inputMaxAgeMs", config.inputMaxAgeMs);
    config.resumeDelayMs = requireInt(object, "resumeDelayMs", config.resumeDelayMs);
    config.writeResultTimeoutMs = requireInt(object, "writeResultTimeoutMs", config.writeResultTimeoutMs);
    config.maxConsecutiveWriteFailures = requireInt(
        object,
        "maxConsecutiveWriteFailures",
        config.maxConsecutiveWriteFailures
    );
    config.zeroUnavailablePcs = requireBool(object, "zeroUnavailablePcs", config.zeroUnavailablePcs);
    config.rateLimitMaxGapMs = requireInt(object, "rateLimitMaxGapMs", config.rateLimitMaxGapMs);
    config.inputMaxFutureSkewMs = requireInt(object, "inputMaxFutureSkewMs", config.inputMaxFutureSkewMs);
    config.signConvention = requireString(object, "signConvention", config.signConvention);
    config.reactiveSignConvention = requireString(object, "reactiveSignConvention", config.reactiveSignConvention);
    config.pqPriority = requireString(object, "pqPriority", config.pqPriority);
    config.activeResourcePriority = requireString(
        object,
        "activeResourcePriority",
        config.activeResourcePriority
    );
    config.sharedMemoryNames = parseStringArray(value->find("sharedMemoryNames"));
    config.outputSharedMemoryName = requireString(object, "outputSharedMemoryName", config.outputSharedMemoryName);
    config.priorityControlLeaseFile = requireString(
        object,
        "priorityControlLeaseFile",
        config.priorityControlLeaseFile
    );
    if (const auto* stationLimits = value->find("stationLimits")) {
        const auto& limits = stationLimits->asObject();
        config.stationLimits.ratedActivePowerKw = requireDouble(limits, "ratedActivePowerKw", 0.0);
        config.stationLimits.ratedApparentPowerKva = requireDouble(limits, "ratedApparentPowerKva", 0.0);
        config.stationLimits.maxImportPowerKw = requireDouble(limits, "maxImportPowerKw", 0.0);
        config.stationLimits.maxExportPowerKw = requireDouble(limits, "maxExportPowerKw", 0.0);
        config.stationLimits.maxReactivePowerKvar = requireDouble(limits, "maxReactivePowerKvar", 0.0);
        config.stationLimits.transformerRatedKva = requireDouble(limits, "transformerRatedKva", 0.0);
    }

    if (const auto* ownership = value->find("ownership")) {
        const auto& ownershipObject = ownership->asObject();
        config.ownership.scope = requireString(ownershipObject, "scope", config.ownership.scope);
        config.ownership.leaseFile = requireString(ownershipObject, "leaseFile", config.ownership.leaseFile);
        config.ownership.ttlMs = requireInt(ownershipObject, "ttlMs", config.ownership.ttlMs);
        config.ownership.heartbeatMs = requireInt(ownershipObject, "heartbeatMs", config.ownership.heartbeatMs);
    }

    if (const auto* interlocks = value->find("interlocks")) {
        config.interlocks.remoteEnable = parseAgcAvcPointRef(interlocks->find("remoteEnable"), "sharedLatest", true);
        config.interlocks.emergencyStop = parseAgcAvcPointRef(interlocks->find("emergencyStop"), "sharedLatest", true);
        config.interlocks.fireAlarm = parseAgcAvcPointRef(interlocks->find("fireAlarm"), "sharedLatest", true);
    }

    if (const auto* agc = value->find("agc")) {
        const auto& agcObject = agc->asObject();
        config.agc.enabled = requireBool(agcObject, "enabled", config.agc.enabled);
        config.agc.mode = requireString(agcObject, "mode", config.agc.mode);
        config.agc.target = parseAgcAvcPointRef(agc->find("target"), "sharedCommand", true);
        config.agc.commandSequence = parseAgcAvcPointRef(agc->find("commandSequence"), "sharedCommand", true);
        config.agc.commandTimestamp = parseAgcAvcPointRef(agc->find("commandTimestamp"), "sharedCommand", true);
        config.agc.pccActivePower = parseAgcAvcPointRef(agc->find("pccActivePower"), "sharedLatest", true);
        config.agc.frequency = parseAgcAvcPointRef(agc->find("frequency"), "sharedLatest", false);
        config.agc.deadbandKw = requireDouble(agcObject, "deadbandKw", config.agc.deadbandKw);
        config.agc.kp = requireDouble(agcObject, "kp", config.agc.kp);
        config.agc.ki = requireDouble(agcObject, "ki", config.agc.ki);
        config.agc.integralMinKw = requireDouble(agcObject, "integralMinKw", config.agc.integralMinKw);
        config.agc.integralMaxKw = requireDouble(agcObject, "integralMaxKw", config.agc.integralMaxKw);
        config.agc.minKw = requireDouble(agcObject, "minKw", config.agc.minKw);
        config.agc.maxKw = requireDouble(agcObject, "maxKw", config.agc.maxKw);
        config.agc.riseKwPerSec = requireDouble(agcObject, "riseKwPerSec", config.agc.riseKwPerSec);
        config.agc.fallKwPerSec = requireDouble(agcObject, "fallKwPerSec", config.agc.fallKwPerSec);
        if (const auto* droop = agc->find("frequencyDroop")) {
            const auto& droopObject = droop->asObject();
            config.agc.frequencyDroopEnabled = requireBool(droopObject, "enabled", false);
            config.agc.nominalHz = requireDouble(droopObject, "nominalHz", config.agc.nominalHz);
            config.agc.kwPerHz = requireDouble(droopObject, "kwPerHz", config.agc.kwPerHz);
            config.agc.droopLimitKw = requireDouble(droopObject, "limitKw", config.agc.droopLimitKw);
        }
    }

    if (const auto* avc = value->find("avc")) {
        const auto& avcObject = avc->asObject();
        config.avc.enabled = requireBool(avcObject, "enabled", config.avc.enabled);
        config.avc.defaultMode = requireString(avcObject, "defaultMode", config.avc.defaultMode);
        config.avc.mode = parseAgcAvcPointRef(avc->find("mode"), "sharedCommand", false);
        config.avc.targetQ = parseAgcAvcPointRef(avc->find("targetQ"), "sharedCommand", false);
        config.avc.targetVoltage = parseAgcAvcPointRef(avc->find("targetVoltage"), "sharedCommand", false);
        config.avc.targetPowerFactor = parseAgcAvcPointRef(avc->find("targetPowerFactor"), "sharedCommand", false);
        config.avc.pccReactivePower = parseAgcAvcPointRef(avc->find("pccReactivePower"), "sharedLatest", true);
        config.avc.pccVoltage = parseAgcAvcPointRef(avc->find("pccVoltage"), "sharedLatest", false);
        config.avc.pccPowerFactor = parseAgcAvcPointRef(avc->find("pccPowerFactor"), "sharedLatest", false);
        config.avc.deadbandKvar = requireDouble(avcObject, "deadbandKvar", config.avc.deadbandKvar);
        config.avc.voltageDeadbandV = requireDouble(avcObject, "voltageDeadbandV", config.avc.voltageDeadbandV);
        config.avc.kpQ = requireDouble(avcObject, "kpQ", config.avc.kpQ);
        config.avc.kiQ = requireDouble(avcObject, "kiQ", config.avc.kiQ);
        config.avc.integralMinKvar = requireDouble(avcObject, "integralMinKvar", config.avc.integralMinKvar);
        config.avc.integralMaxKvar = requireDouble(avcObject, "integralMaxKvar", config.avc.integralMaxKvar);
        config.avc.kpV = requireDouble(avcObject, "kpV", config.avc.kpV);
        config.avc.kiV = requireDouble(avcObject, "kiV", config.avc.kiV);
        config.avc.minKvar = requireDouble(avcObject, "minKvar", config.avc.minKvar);
        config.avc.maxKvar = requireDouble(avcObject, "maxKvar", config.avc.maxKvar);
        config.avc.riseKvarPerSec = requireDouble(avcObject, "riseKvarPerSec", config.avc.riseKvarPerSec);
        config.avc.fallKvarPerSec = requireDouble(avcObject, "fallKvarPerSec", config.avc.fallKvarPerSec);
    }

    if (const auto* pcsValues = value->find("pcs")) {
        for (const auto& item : pcsValues->asArray().values) {
            const auto& pcsObject = item->asObject();
            AgcAvcPcsConfig pcs;
            pcs.machineCode = requireString(pcsObject, "machineCode", pcs.machineCode);
            pcs.meterCode = requireString(pcsObject, "meterCode", pcs.meterCode);
            pcs.enabled = requireBool(pcsObject, "enabled", pcs.enabled);
            pcs.deviceType = requireString(pcsObject, "deviceType", pcs.deviceType);
            pcs.activeResourceTier = requireString(
                pcsObject,
                "activeResourceTier",
                pcs.activeResourceTier
            );
            pcs.weight = requireDouble(pcsObject, "weight", pcs.weight);
            pcs.capacityScope = requireString(pcsObject, "capacityScope", pcs.capacityScope);
            pcs.ratedActivePowerKw = parseAgcAvcCapabilityValue(item->find("ratedActivePowerKw"));
            pcs.ratedApparentPowerKva = parseAgcAvcCapabilityValue(item->find("ratedApparentPowerKva"));
            pcs.ratedReactivePowerKvar = requireDouble(pcsObject, "ratedReactivePowerKvar", pcs.ratedReactivePowerKvar);
            pcs.maxChargePowerKw = requireDouble(pcsObject, "maxChargePowerKw", pcs.maxChargePowerKw);
            pcs.maxDischargePowerKw = requireDouble(pcsObject, "maxDischargePowerKw", pcs.maxDischargePowerKw);
            pcs.minStableChargePowerKw = requireDouble(pcsObject, "minStableChargePowerKw", pcs.minStableChargePowerKw);
            pcs.minStableDischargePowerKw = requireDouble(pcsObject, "minStableDischargePowerKw", pcs.minStableDischargePowerKw);
            pcs.socDischargeStopPercent = requireDouble(pcsObject, "socDischargeStopPercent", pcs.socDischargeStopPercent);
            pcs.socDischargeDeratePercent = requireDouble(pcsObject, "socDischargeDeratePercent", pcs.socDischargeDeratePercent);
            pcs.socChargeDeratePercent = requireDouble(pcsObject, "socChargeDeratePercent", pcs.socChargeDeratePercent);
            pcs.socChargeStopPercent = requireDouble(pcsObject, "socChargeStopPercent", pcs.socChargeStopPercent);
            pcs.temperatureDerateStartC = requireDouble(pcsObject, "temperatureDerateStartC", pcs.temperatureDerateStartC);
            pcs.temperatureStopC = requireDouble(pcsObject, "temperatureStopC", pcs.temperatureStopC);
            pcs.currentDerateStartPercent = requireDouble(pcsObject, "currentDerateStartPercent", pcs.currentDerateStartPercent);
            pcs.currentStopPercent = requireDouble(pcsObject, "currentStopPercent", pcs.currentStopPercent);
            pcs.ratedAcVoltageV = requireDouble(pcsObject, "ratedAcVoltageV", pcs.ratedAcVoltageV);
            pcs.ratedAcCurrentA = requireDouble(pcsObject, "ratedAcCurrentA", pcs.ratedAcCurrentA);
            pcs.phaseCount = requireInt(pcsObject, "phaseCount", pcs.phaseCount);
            pcs.setpointType = requireString(pcsObject, "setpointType", pcs.setpointType);
            pcs.riseKwPerSec = requireDouble(pcsObject, "riseKwPerSec", pcs.riseKwPerSec);
            pcs.fallKwPerSec = requireDouble(pcsObject, "fallKwPerSec", pcs.fallKwPerSec);
            pcs.riseKvarPerSec = requireDouble(pcsObject, "riseKvarPerSec", pcs.riseKvarPerSec);
            pcs.fallKvarPerSec = requireDouble(pcsObject, "fallKvarPerSec", pcs.fallKvarPerSec);
            pcs.fallbackToStaticLimit = requireBool(pcsObject, "fallbackToStaticLimit", pcs.fallbackToStaticLimit);
            pcs.writeDeadbandKw = requireDouble(pcsObject, "writeDeadbandKw", pcs.writeDeadbandKw);
            pcs.writeDeadbandKvar = requireDouble(pcsObject, "writeDeadbandKvar", pcs.writeDeadbandKvar);
            pcs.minWriteIntervalMs = requireInt(pcsObject, "minWriteIntervalMs", pcs.minWriteIntervalMs);
            pcs.feedbackTimeoutMs = requireInt(pcsObject, "feedbackTimeoutMs", pcs.feedbackTimeoutMs);
            pcs.feedbackToleranceKw = requireDouble(pcsObject, "feedbackToleranceKw", pcs.feedbackToleranceKw);
            pcs.feedbackToleranceKvar = requireDouble(pcsObject, "feedbackToleranceKvar", pcs.feedbackToleranceKvar);
            if (const auto* points = item->find("points")) {
                pcs.points.online = parseAgcAvcPointRef(points->find("online"), "sharedLatest", true);
                pcs.points.ready = parseAgcAvcPointRef(points->find("ready"), "sharedLatest", true);
                pcs.points.soc = parseAgcAvcPointRef(points->find("soc"), "sharedLatest", pcs.deviceType != "gridTieInverter");
                pcs.points.actualP = parseAgcAvcPointRef(points->find("actualP"), "sharedLatest", true);
                pcs.points.actualQ = parseAgcAvcPointRef(points->find("actualQ"), "sharedLatest", true);
                pcs.points.chargeAllowed = parseAgcAvcPointRef(points->find("chargeAllowed"), "sharedLatest", pcs.deviceType != "gridTieInverter");
                pcs.points.dischargeAllowed = parseAgcAvcPointRef(points->find("dischargeAllowed"), "sharedLatest", pcs.deviceType != "gridTieInverter");
                pcs.points.availableChargeKw = parseAgcAvcPointRef(points->find("availableChargeKw"), "sharedLatest", false);
                pcs.points.availableDischargeKw = parseAgcAvcPointRef(points->find("availableDischargeKw"), "sharedLatest", false);
                pcs.points.dynamicReactiveLimitKvar = parseAgcAvcPointRef(points->find("dynamicReactiveLimitKvar"), "sharedLatest", false);
                pcs.points.temperature = parseAgcAvcPointRef(points->find("temperature"), "sharedLatest", false);
                pcs.points.acVoltage = parseAgcAvcPointRefs(points->find("acVoltage"), "sharedLatest");
                pcs.points.acCurrent = parseAgcAvcPointRefs(points->find("acCurrent"), "sharedLatest");
                pcs.points.activeTargets = parseAgcAvcPointRefs(points->find("activeTargets"), "sharedWriteback");
                pcs.points.reactiveTargets = parseAgcAvcPointRefs(points->find("reactiveTargets"), "sharedWriteback");
            }
            config.pcs.push_back(std::move(pcs));
        }
    }

    if (const auto* outputs = value->find("outputs")) {
        config.outputs.state = parseAgcAvcPointRef(outputs->find("state"), "sharedVirtual");
        config.outputs.ownershipState = parseAgcAvcPointRef(outputs->find("ownershipState"), "sharedVirtual");
        config.outputs.agcEffectiveTarget = parseAgcAvcPointRef(outputs->find("agcEffectiveTarget"), "sharedVirtual");
        config.outputs.agcError = parseAgcAvcPointRef(outputs->find("agcError"), "sharedVirtual");
        config.outputs.avcEffectiveTarget = parseAgcAvcPointRef(outputs->find("avcEffectiveTarget"), "sharedVirtual");
        config.outputs.avcError = parseAgcAvcPointRef(outputs->find("avcError"), "sharedVirtual");
        config.outputs.availableActivePower = parseAgcAvcPointRef(outputs->find("availableActivePower"), "sharedVirtual");
        config.outputs.availableReactivePower = parseAgcAvcPointRef(outputs->find("availableReactivePower"), "sharedVirtual");
        config.outputs.unservedActivePower = parseAgcAvcPointRef(outputs->find("unservedActivePower"), "sharedVirtual");
        config.outputs.unservedReactivePower = parseAgcAvcPointRef(outputs->find("unservedReactivePower"), "sharedVirtual");
        config.outputs.primaryActivePower = parseAgcAvcPointRef(outputs->find("primaryActivePower"), "sharedVirtual");
        config.outputs.batteryActivePower = parseAgcAvcPointRef(outputs->find("batteryActivePower"), "sharedVirtual");
        config.outputs.limitationFlags = parseAgcAvcPointRef(outputs->find("limitationFlags"), "sharedVirtual");
        config.outputs.lastCommandStatus = parseAgcAvcPointRef(outputs->find("lastCommandStatus"), "sharedVirtual");
        config.outputs.lastWriteStatus = parseAgcAvcPointRef(outputs->find("lastWriteStatus"), "sharedVirtual");
        config.outputs.consecutiveWriteFailures = parseAgcAvcPointRef(
            outputs->find("consecutiveWriteFailures"),
            "sharedVirtual"
        );
    }
    return config;
}

EmsClusterConfig parseEmsClusterConfig(const JsonValue* value) {
    EmsClusterConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.clusterId = requireString(object, "clusterId", config.clusterId);
    config.transport = requireString(object, "transport", config.transport);
    config.clusterInterface = requireString(object, "clusterInterface", config.clusterInterface);
    config.ipMode = requireString(object, "ipMode", config.ipMode);
    config.staticAddress = requireString(object, "staticAddress", config.staticAddress);
    config.prefixLength = requireInt(object, "prefixLength", config.prefixLength);
    config.autoConfigureAddress = requireBool(object, "autoConfigureAddress", config.autoConfigureAddress);
    config.multicastAddress = requireString(object, "multicastAddress", config.multicastAddress);
    config.discoveryPort = requireInt(object, "discoveryPort", config.discoveryPort);
    config.tcpPort = requireInt(object, "tcpPort", config.tcpPort);
    config.seedPeers = parseStringArray(value->find("seedPeers"));
    config.securityMode = requireString(object, "securityMode", config.securityMode);
    config.psk = requireString(object, "psk", config.psk);
    config.expectedMembers = requireInt(object, "expectedMembers", config.expectedMembers);
    config.maxMembers = requireInt(object, "maxMembers", config.maxMembers);
    config.minimumQuorum = requireInt(object, "minimumQuorum", config.minimumQuorum);
    config.lockedCabinetNo = requireInt(object, "lockedCabinetNo", config.lockedCabinetNo);
    config.electionPriority = requireInt(object, "electionPriority", config.electionPriority);
    config.discoveryIntervalMs = requireInt(object, "discoveryIntervalMs", config.discoveryIntervalMs);
    config.heartbeatMs = requireInt(object, "heartbeatMs", config.heartbeatMs);
    config.leaderLeaseMs = requireInt(object, "leaderLeaseMs", config.leaderLeaseMs);
    config.electionTimeoutMinMs = requireInt(object, "electionTimeoutMinMs", config.electionTimeoutMinMs);
    config.electionTimeoutMaxMs = requireInt(object, "electionTimeoutMaxMs", config.electionTimeoutMaxMs);
    config.memberTimeoutMs = requireInt(object, "memberTimeoutMs", config.memberTimeoutMs);
    config.membershipRetentionSec = requireInt(
        object,
        "membershipRetentionSec",
        config.membershipRetentionSec
    );
    config.statusIntervalMs = requireInt(object, "statusIntervalMs", config.statusIntervalMs);
    config.controlEnabled = requireBool(object, "controlEnabled", config.controlEnabled);
    config.controlTargetIndexes = parseMqttForwardPointIndexes(
        value->find("controlTargetIndexes"), "emsCluster.controlTargetIndexes");
    if (config.controlTargetIndexes.size() > 256 ||
        std::find(config.controlTargetIndexes.begin(), config.controlTargetIndexes.end(), 0) != config.controlTargetIndexes.end())
        throw std::invalid_argument("emsCluster.controlTargetIndexes requires at most 256 positive unique indexes");
    config.dispatchCycleMs = requireInt(object, "dispatchCycleMs", config.dispatchCycleMs);
    config.dispatchTtlMs = requireInt(object, "dispatchTtlMs", config.dispatchTtlMs);
    config.capabilityTtlMs = requireInt(object, "capabilityTtlMs", config.capabilityTtlMs);
    config.stationTargetTtlMs = requireInt(
        object,
        "stationTargetTtlMs",
        config.stationTargetTtlMs
    );
    config.zeroTargetOnLoss = requireBool(object, "zeroTargetOnLoss", config.zeroTargetOnLoss);
    config.allowZeroWriteWithoutAuthority = requireBool(
        object,
        "allowZeroWriteWithoutAuthority",
        config.allowZeroWriteWithoutAuthority
    );
    config.virtualSharedMemoryName = requireString(
        object,
        "virtualSharedMemoryName",
        config.virtualSharedMemoryName
    );
    config.virtualPointBaseIndex = static_cast<std::uint32_t>(requireSize(
        object,
        "virtualPointBaseIndex",
        config.virtualPointBaseIndex
    ));
    config.factoryAddress = requireString(object, "factoryAddress", config.factoryAddress);
    if (config.enabled && (config.virtualSharedMemoryName.empty() || config.virtualSharedMemoryName.size() >= 64 ||
        config.virtualSharedMemoryName.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos))
        throw std::invalid_argument("emsCluster.virtualSharedMemoryName must be 1..63 letters, digits, underscores or hyphens");
    config.consensusStateFile = requireString(
        object,
        "consensusStateFile",
        config.consensusStateFile
    );
    config.membershipFile = requireString(object, "membershipFile", config.membershipFile);
    config.statusFile = requireString(object, "statusFile", config.statusFile);
    config.networkStateFile = requireString(object, "networkStateFile", config.networkStateFile);
    config.computeHealthFile = requireString(object, "computeHealthFile", config.computeHealthFile);
    return config;
}

ComputeEngineConfig parseComputeEngineConfig(const JsonValue* value) {
    ComputeEngineConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.sharedMemoryNames = parseStringArray(value->find("sharedMemoryNames"));
    config.outputDefaultSharedMemoryName = requireString(
        object,
        "outputDefaultSharedMemoryName",
        config.outputDefaultSharedMemoryName
    );
    config.scanIntervalMs = requireInt(object, "scanIntervalMs", config.scanIntervalMs);
    config.maxRuleEvalPerScan = requireSize(object, "maxRuleEvalPerScan", config.maxRuleEvalPerScan);
    config.badQuality = requireInt(object, "badQuality", config.badQuality);
    config.defaultOutputTtlMs = requireInt64(object, "defaultOutputTtlMs", config.defaultOutputTtlMs);
    config.graphOutputTtlMs = requireInt64(object, "graphOutputTtlMs", config.graphOutputTtlMs);
    if (config.graphOutputTtlMs < 0) {
        throw std::invalid_argument("computeEngine.graphOutputTtlMs must be >= 0 (0 = defaultOutputTtlMs)");
    }
    config.graphRestoreSetpointOutputs = requireBool(
        object,
        "graphRestoreSetpointOutputs",
        config.graphRestoreSetpointOutputs
    );
    config.inputMaxFutureSkewMs = requireInt64(object, "inputMaxFutureSkewMs", config.inputMaxFutureSkewMs);
    config.graphRateLimitMaxGapMs = requireInt64(object, "graphRateLimitMaxGapMs", config.graphRateLimitMaxGapMs);
    if (config.graphRateLimitMaxGapMs < 0) {
        throw std::invalid_argument("computeEngine.graphRateLimitMaxGapMs must be >= 0 (0 = unbounded)");
    }
    config.graphNodeErrorsUnhealthy = requireBool(object, "graphNodeErrorsUnhealthy", config.graphNodeErrorsUnhealthy);
    config.maxWritesPerScan = requireSize(object, "maxWritesPerScan", config.maxWritesPerScan);
    config.healthFile = requireString(object, "healthFile", config.healthFile);
    config.healthPublishIntervalMs = requireInt(
        object,
        "healthPublishIntervalMs",
        config.healthPublishIntervalMs
    );
    config.healthWindowCycles = requireSize(object, "healthWindowCycles", config.healthWindowCycles);
    config.pointMappingFile = requireString(object, "pointMappingFile", config.pointMappingFile);
    config.pointMappingStatusFile = requireString(object, "pointMappingStatusFile", config.pointMappingStatusFile);
    if (const auto* rules = value->find("rules")) {
        for (const auto& item : rules->asArray().values) {
            config.rules.push_back(parseComputeRuleConfig(*item, config));
        }
    }
    return config;
}

OtaStorageMinioConfig parseOtaStorageMinioConfig(const JsonValue* value) {
    OtaStorageMinioConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.endpoint = requireString(object, "endpoint", config.endpoint);
    config.accessKey = requireString(object, "accessKey", config.accessKey);
    config.secretKey = requireString(object, "secretKey", config.secretKey);
    config.bucket = requireString(object, "bucket", config.bucket);
    config.basePath = requireString(object, "basePath", config.basePath);
    config.publicBaseUrl = requireString(object, "publicBaseUrl", config.publicBaseUrl);
    return config;
}

OtaStorageConfig parseOtaStorageConfig(const JsonValue* value) {
    OtaStorageConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.provider = requireString(object, "provider", config.provider);
    config.presignExpireMinutes = requireInt(object, "presignExpireMinutes", config.presignExpireMinutes);
    config.minio = parseOtaStorageMinioConfig(value->find("minio"));
    return config;
}

OtaConfig parseOtaConfig(const JsonValue* value) {
    OtaConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.currentVersion = requireString(object, "currentVersion", config.currentVersion);
    config.artifactBaseUrl = requireString(object, "artifactBaseUrl", config.artifactBaseUrl);
    config.downloadDir = requireString(object, "downloadDir", config.downloadDir);
    config.stagingDir = requireString(object, "stagingDir", config.stagingDir);
    config.backupDir = requireString(object, "backupDir", config.backupDir);
    config.packageType = requireString(object, "packageType", config.packageType);
    config.applyScript = requireString(object, "applyScript", config.applyScript);
    config.rollbackScript = requireString(object, "rollbackScript", config.rollbackScript);
    config.checksumRequired = requireBool(object, "checksumRequired", config.checksumRequired);
    config.requireSignature = requireBool(object, "requireSignature", config.requireSignature);
    config.signaturePublicKeyPath = requireString(object, "signaturePublicKeyPath", config.signaturePublicKeyPath);
    config.querySigningPrivateKeyPath = requireString(object, "querySigningPrivateKeyPath", config.querySigningPrivateKeyPath);
    config.allowInsecureHttp = requireBool(object, "allowInsecureHttp", config.allowInsecureHttp);
    config.autoReboot = requireBool(object, "autoReboot", config.autoReboot);
    config.retentionCount = requireInt(object, "retentionCount", config.retentionCount);
    config.statusReportIntervalSec = requireInt(object, "statusReportIntervalSec", config.statusReportIntervalSec);
    config.upgradeTimeoutSec = requireInt(object, "upgradeTimeoutSec", config.upgradeTimeoutSec);
    config.downloadRetryCount = requireInt(object, "downloadRetryCount", config.downloadRetryCount);
    config.downloadRetryBackoffMs = requireInt(object, "downloadRetryBackoffMs", config.downloadRetryBackoffMs);
    config.maxPendingStatusBytes = requireSize(object, "maxPendingStatusBytes", config.maxPendingStatusBytes);
    config.maxArtifactBytes = static_cast<std::uint64_t>(requireSize(object, "maxArtifactBytes", static_cast<std::size_t>(config.maxArtifactBytes)));
    config.minFreeBytes = static_cast<std::uint64_t>(requireSize(object, "minFreeBytes", static_cast<std::size_t>(config.minFreeBytes)));
    config.storage = parseOtaStorageConfig(value->find("storage"));
    return config;
}

RealtimeConfig parseRealtimeConfig(const JsonValue* value) {
    RealtimeConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.telemetryTopic = requireString(object, "telemetryTopic", config.telemetryTopic);
    config.fullTelemetryTopic = requireString(object, "fullTelemetryTopic", config.fullTelemetryTopic);
    config.alarmTopic = requireString(object, "alarmTopic", config.alarmTopic);
    config.statusTopic = requireString(object, "statusTopic", config.statusTopic);
    config.maxLatestPoints = requireSize(object, "maxLatestPoints", config.maxLatestPoints);
    config.trendBufferSize = requireSize(object, "trendBufferSize", config.trendBufferSize);
    config.pushThrottleMs = requireInt(object, "pushThrottleMs", config.pushThrottleMs);
    return config;
}

SystemMonitorConfig::DirectMaintenanceConfig parseDirectMaintenanceConfig(
    const JsonValue* value,
    const JsonValue* legacyRoot
) {
    SystemMonitorConfig::DirectMaintenanceConfig config;
    const JsonValue* source = value;
    if (source == nullptr || source->isNull()) {
        if (legacyRoot != nullptr &&
            (legacyRoot->find("listenHost") != nullptr ||
             legacyRoot->find("listenHosts") != nullptr ||
             legacyRoot->find("listenPort") != nullptr ||
             legacyRoot->find("allowedClientCidrs") != nullptr ||
             legacyRoot->find("maxRealtimePoints") != nullptr)) {
            source = legacyRoot;
        }
    }
    if (source == nullptr || source->isNull()) {
        return config;
    }
    const auto& object = source->asObject();
    config.configFile = requireString(object, "configFile", config.configFile);
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.listenHost = requireString(object, "listenHost", config.listenHost);
    config.listenHosts = parseStringArray(source->find("listenHosts"));
    if (config.listenHosts.empty() && !config.listenHost.empty()) {
        config.listenHosts.push_back(config.listenHost);
    }
    if (!config.listenHosts.empty()) {
        config.listenHost = config.listenHosts.front();
    }
    config.listenPort = requireInt(object, "listenPort", config.listenPort);
    config.allowedClientCidrs = parseStringArray(source->find("allowedClientCidrs"));
    config.identityConfigFile = requireString(object, "identityConfigFile", config.identityConfigFile);
    config.appConfigFile = requireString(object, "appConfigFile", config.appConfigFile);
    config.otaAppConfigFile = requireString(object, "otaAppConfigFile", config.otaAppConfigFile);
    config.authStateFile = requireString(object, "authStateFile", config.authStateFile);
    config.otaStatusFile = requireString(object, "otaStatusFile", config.otaStatusFile);
    config.scadaUpperComputerLeaseFile = requireString(
        object,
        "scadaUpperComputerLeaseFile",
        config.scadaUpperComputerLeaseFile
    );
    config.scadaUpperComputerSafetyEnabled = requireBool(
        object,
        "scadaUpperComputerSafetyEnabled",
        config.scadaUpperComputerSafetyEnabled
    );
    config.scadaUpperComputerProjectDirectory = requireString(
        object,
        "scadaUpperComputerProjectDirectory",
        config.scadaUpperComputerProjectDirectory
    );
    config.maxRealtimePoints = requireInt(object, "maxRealtimePoints", config.maxRealtimePoints);
    config.credentialFile = requireString(object, "credentialFile", config.credentialFile);
    config.allowLegacyFixedPassword = requireBool(object, "allowLegacyFixedPassword", config.allowLegacyFixedPassword);
    config.allowAnyClient = requireBool(object, "allowAnyClient", config.allowAnyClient);
    config.requireSensitiveApiEnabled = requireBool(
        object,
        "requireSensitiveApiEnabled",
        config.requireSensitiveApiEnabled
    );
    config.maxAuthFailures = boundedInt(requireInt(object, "maxAuthFailures", config.maxAuthFailures), 1, 100);
    config.authLockoutSec = boundedInt(requireInt(object, "authLockoutSec", config.authLockoutSec), 1, 86400);
    config.maxRequestBytes = boundedSize(
        requireSize(object, "maxRequestBytes", config.maxRequestBytes),
        64U * 1024U,
        96U * 1024U * 1024U
    );
    config.maxHeaderBytes = boundedSize(
        requireSize(object, "maxHeaderBytes", config.maxHeaderBytes),
        1024U,
        256U * 1024U
    );
    config.requestTimeoutMs = boundedInt(requireInt(object, "requestTimeoutMs", config.requestTimeoutMs), 1000, 600000);
    config.realtimeHeartbeatRequiresAuth = requireBool(
        object,
        "realtimeHeartbeatRequiresAuth",
        config.realtimeHeartbeatRequiresAuth
    );
    if (config.listenPort <= 0 || config.listenPort > 65535) {
        throw std::invalid_argument("systemMonitor.directMaintenance.listenPort must be between 1 and 65535");
    }
    const auto* v2 = source->find("v2");
    if (v2 != nullptr && !v2->isNull()) {
        const auto& v2Object = v2->asObject();
        auto& out = config.v2;
        out.enabled = requireBool(v2Object, "enabled", out.enabled);
        out.listenHosts = parseStringArray(v2->find("listenHosts"));
        out.listenPort = requireInt(v2Object, "listenPort", out.listenPort);
        out.v1ReadOnly = requireBool(v2Object, "v1ReadOnly", out.v1ReadOnly);
        out.sessionTtlSec = boundedInt(requireInt(v2Object, "sessionTtlSec", out.sessionTtlSec), 60, 86400);
        out.sessionMaxSec = boundedInt(requireInt(v2Object, "sessionMaxSec", out.sessionMaxSec), out.sessionTtlSec, 7 * 86400);
        out.debugIdleSec = boundedInt(requireInt(v2Object, "debugIdleSec", out.debugIdleSec), 60, 86400);
        out.healthTimeoutSec = boundedInt(requireInt(v2Object, "healthTimeoutSec", out.healthTimeoutSec), 10, 1800);
        out.healthStableSec = boundedInt(requireInt(v2Object, "healthStableSec", out.healthStableSec), 0, 300);
        out.maxConnections = boundedInt(requireInt(v2Object, "maxConnections", out.maxConnections), 1, 64);
        if (out.listenPort <= 0 || out.listenPort > 65535) {
            throw std::invalid_argument("systemMonitor.directMaintenance.v2.listenPort must be between 1 and 65535");
        }
    }
    return config;
}

SystemMonitorConfig parseSystemMonitorConfig(const JsonValue* value) {
    SystemMonitorConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.defaultIntervalMs = requireInt(object, "defaultIntervalMs", config.defaultIntervalMs);
    config.minIntervalMs = boundedInt(requireInt(object, "minIntervalMs", config.minIntervalMs), 50, 3600000);
    config.defaultIntervalMs = boundedInt(config.defaultIntervalMs, config.minIntervalMs, 3600000);
    config.subscriptionTtlSec = boundedInt(requireInt(object, "subscriptionTtlSec", config.subscriptionTtlSec), 1, 86400);
    config.cpuAlertThreshold = std::max(
        1.0,
        std::min(100.0, requireDouble(object, "cpuAlertThreshold", config.cpuAlertThreshold))
    );
    config.cpuAlertRecoveryThreshold = std::max(
        0.0,
        std::min(
            100.0,
            requireDouble(object, "cpuAlertRecoveryThreshold", config.cpuAlertRecoveryThreshold)
        )
    );
    if (config.cpuAlertRecoveryThreshold >= config.cpuAlertThreshold) {
        config.cpuAlertRecoveryThreshold = std::max(0.0, config.cpuAlertThreshold - 10.0);
    }
    config.cpuAlertConsecutiveSamples = boundedInt(
        requireInt(object, "cpuAlertConsecutiveSamples", config.cpuAlertConsecutiveSamples),
        1,
        60
    );
    config.cpuRecoveryConsecutiveSamples = boundedInt(
        requireInt(object, "cpuRecoveryConsecutiveSamples", config.cpuRecoveryConsecutiveSamples),
        1,
        60
    );
    config.memAlertThreshold = requireDouble(object, "memAlertThreshold", config.memAlertThreshold);
    config.diskAlertThreshold = requireDouble(object, "diskAlertThreshold", config.diskAlertThreshold);
    config.alertRepeatIntervalSec = requireInt(object, "alertRepeatIntervalSec", config.alertRepeatIntervalSec);
    config.diagEnabled = requireBool(object, "diagEnabled", config.diagEnabled);
    // 0 used to mean "unbounded"; keep diagnostic replies bounded.
    config.maxDiagOutputBytes = boundedSize(
        requireSize(object, "maxDiagOutputBytes", config.maxDiagOutputBytes),
        256U,
        1024U * 1024U
    );
    config.configPullRedactSecrets = requireBool(object, "configPullRedactSecrets", config.configPullRedactSecrets);
    config.configPullChunkBytes = std::max<std::size_t>(
        16 * 1024,
        std::min<std::size_t>(
            requireSize(object, "configPullChunkBytes", config.configPullChunkBytes),
            256 * 1024
        )
    );
    config.realtimeMeterLeaseFile = requireString(
        object,
        "realtimeMeterLeaseFile",
        config.realtimeMeterLeaseFile
    );
    if (const auto* safety = value->find("scadaUpperComputerSafety")) {
        const auto& safetyObject = safety->asObject();
        config.scadaUpperComputerSafety.enabled = requireBool(
            safetyObject,
            "enabled",
            config.scadaUpperComputerSafety.enabled
        );
        config.scadaUpperComputerSafety.projectDirectory = requireString(
            safetyObject,
            "projectDirectory",
            config.scadaUpperComputerSafety.projectDirectory
        );
        config.scadaUpperComputerSafety.leaseFile = requireString(
            safetyObject,
            "leaseFile",
            config.scadaUpperComputerSafety.leaseFile
        );
        config.scadaUpperComputerSafety.reloadIntervalMs = boundedInt(
            requireInt(safetyObject, "reloadIntervalMs", config.scadaUpperComputerSafety.reloadIntervalMs),
            1000,
            60000
        );
        config.scadaUpperComputerSafety.heartbeatSessionPrefix = requireString(
            safetyObject,
            "heartbeatSessionPrefix",
            config.scadaUpperComputerSafety.heartbeatSessionPrefix
        );
        config.scadaUpperComputerSafety.clockStepToleranceMs = boundedInt(
            requireInt(safetyObject, "clockStepToleranceMs", config.scadaUpperComputerSafety.clockStepToleranceMs),
            0,
            3600000
        );
    }
    config.allowedCommands = parseStringArray(value->find("allowedCommands"));
    if (config.allowedCommands.empty()) {
        config.allowedCommands = SystemMonitorConfig().allowedCommands;
    }
    if (const auto* cellular = value->find("cellular")) {
        const auto& cellularObject = cellular->asObject();
        config.cellular.enabled = requireBool(cellularObject, "enabled", config.cellular.enabled);
        config.cellular.probeIntervalMs = requireInt(cellularObject, "probeIntervalMs", config.cellular.probeIntervalMs);
        config.cellular.commandTimeoutMs = requireInt(cellularObject, "commandTimeoutMs", config.cellular.commandTimeoutMs);
        config.cellular.atBaudRate = requireInt(cellularObject, "atBaudRate", config.cellular.atBaudRate);
        config.cellular.signalAlertThresholdPercent = requireDouble(
            cellularObject,
            "signalAlertThresholdPercent",
            config.cellular.signalAlertThresholdPercent
        );
        config.cellular.maskSensitiveFields = requireBool(cellularObject, "maskSensitiveFields", config.cellular.maskSensitiveFields);
        if (const auto* routeFailover = cellular->find("routeFailover")) {
            const auto& routeFailoverObject = routeFailover->asObject();
            config.cellular.routeFailoverStateFile = requireString(
                routeFailoverObject,
                "stateFile",
                config.cellular.routeFailoverStateFile
            );
        }
        const auto interfacePatterns = parseStringArray(cellular->find("interfacePatterns"));
        if (!interfacePatterns.empty()) {
            config.cellular.interfacePatterns = interfacePatterns;
        }
        const auto modemDevicePatterns = parseStringArray(cellular->find("modemDevicePatterns"));
        if (!modemDevicePatterns.empty()) {
            config.cellular.modemDevicePatterns = modemDevicePatterns;
        }
        config.cellular.excludedDevices = parseStringArray(cellular->find("excludedDevices"));
        config.cellular.commandTimeoutMs = boundedInt(config.cellular.commandTimeoutMs, 200, 10000);
    }
    if (const auto* recording = value->find("recordingTransfer")) {
        const auto& recordingObject = recording->asObject();
        config.recordingTransfer.enabled = requireBool(
            recordingObject, "enabled", config.recordingTransfer.enabled);
        config.recordingTransfer.queueFile = requireString(
            recordingObject, "queueFile", config.recordingTransfer.queueFile);
        config.recordingTransfer.workDirectory = requireString(
            recordingObject, "workDirectory", config.recordingTransfer.workDirectory);
        config.recordingTransfer.curlExecutable = requireString(
            recordingObject, "curlExecutable", config.recordingTransfer.curlExecutable);
        config.recordingTransfer.allowInsecureHttp = requireBool(
            recordingObject, "allowInsecureHttp", config.recordingTransfer.allowInsecureHttp);
        config.recordingTransfer.requestTimeoutSec = boundedInt(
            requireInt(recordingObject, "requestTimeoutSec", config.recordingTransfer.requestTimeoutSec),
            10,
            3600
        );
        config.recordingTransfer.retryBaseSec = boundedInt(
            requireInt(recordingObject, "retryBaseSec", config.recordingTransfer.retryBaseSec),
            1,
            3600
        );
        config.recordingTransfer.retryMaxSec = boundedInt(
            requireInt(recordingObject, "retryMaxSec", config.recordingTransfer.retryMaxSec),
            config.recordingTransfer.retryBaseSec,
            86400
        );
    }
    config.directMaintenance = parseDirectMaintenanceConfig(value->find("directMaintenance"), value);
    config.directMaintenance.scadaUpperComputerLeaseFile = config.scadaUpperComputerSafety.leaseFile;
    config.directMaintenance.scadaUpperComputerProjectDirectory = config.scadaUpperComputerSafety.projectDirectory;
    config.directMaintenance.scadaUpperComputerSafetyEnabled = config.scadaUpperComputerSafety.enabled;
    return config;
}

LocalDisplayGroupConfig parseLocalDisplayGroupConfig(const JsonValue& value) {
    LocalDisplayGroupConfig config;
    const auto& object = value.asObject();
    config.title = requireString(object, "title", config.title);
    if (const auto* indexes = value.find("pointIndexes")) {
        for (const auto& item : indexes->asArray().values) {
            config.pointIndexes.push_back(static_cast<std::uint32_t>(item->asNumber()));
        }
    }
    return config;
}

LocalDisplayPageConfig parseLocalDisplayPageConfig(const JsonValue& value) {
    LocalDisplayPageConfig config;
    const auto& object = value.asObject();
    config.pageCode = requireString(object, "pageCode", config.pageCode);
    config.title = requireString(object, "title", config.title);
    if (const auto* groups = value.find("groups")) {
        for (const auto& item : groups->asArray().values) {
            config.groups.push_back(parseLocalDisplayGroupConfig(*item));
        }
    }
    return config;
}

LocalDisplayWidgetGridConfig parseLocalDisplayWidgetGridConfig(const JsonValue* value) {
    LocalDisplayWidgetGridConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.row = requireInt(object, "row", config.row);
    config.col = requireInt(object, "col", config.col);
    config.rowSpan = requireInt(object, "rowSpan", config.rowSpan);
    config.colSpan = requireInt(object, "colSpan", config.colSpan);
    if (config.row < 0) {
        config.row = 0;
    }
    if (config.col < 0) {
        config.col = 0;
    }
    if (config.rowSpan < 1) {
        config.rowSpan = 1;
    }
    if (config.colSpan < 1) {
        config.colSpan = 1;
    }
    return config;
}

LocalDisplayWidgetGridConfig parseLocalDisplayWidgetPositionConfig(const JsonValue* value) {
    LocalDisplayWidgetGridConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.col = requireInt(object, "x", config.col);
    config.row = requireInt(object, "y", config.row);
    config.colSpan = requireInt(object, "w", config.colSpan);
    config.rowSpan = requireInt(object, "h", config.rowSpan);
    if (config.row < 0) {
        config.row = 0;
    }
    if (config.col < 0) {
        config.col = 0;
    }
    if (config.rowSpan < 1) {
        config.rowSpan = 1;
    }
    if (config.colSpan < 1) {
        config.colSpan = 1;
    }
    return config;
}

std::vector<std::uint32_t> parseUInt32Array(const JsonValue* value) {
    std::vector<std::uint32_t> result;
    if (value == nullptr || value->isNull()) {
        return result;
    }
    for (const auto& item : value->asArray().values) {
        const auto numeric = item->asNumber();
        if (numeric > 0) {
            result.push_back(static_cast<std::uint32_t>(numeric));
        }
    }
    return result;
}

LocalDisplayStateVisualConfig parseLocalDisplayStateVisualConfig(const JsonValue* value) {
    LocalDisplayStateVisualConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.code = requireString(object, "code", config.code);
    config.label = requireString(object, "label", config.label);
    config.color = requireString(object, "color", config.color);
    config.image = requireString(object, "image", config.image);
    return config;
}

LocalDisplayStateConditionConfig parseLocalDisplayStateConditionConfig(const JsonValue& value) {
    LocalDisplayStateConditionConfig config;
    const auto& object = value.asObject();
    config.meterCode = requireString(object, "meterCode", config.meterCode);
    config.pointCode = requireString(object, "pointCode", config.pointCode);
    config.pointName = requireString(object, "pointName", config.pointName);
    config.index = static_cast<std::uint32_t>(requireSize(object, "index", config.index));
    if (config.index == 0) {
        config.index = static_cast<std::uint32_t>(requireSize(object, "indexFallback", config.index));
    }
    config.semanticRole = requireString(object, "semanticRole", config.semanticRole);
    config.comparison = requireString(object, "operator", config.comparison);
    config.value = requireString(object, "value", config.value);
    return config;
}

LocalDisplayStateBindingConfig parseLocalDisplayStateBindingConfig(const JsonValue* value) {
    LocalDisplayStateBindingConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.labelWidget = requireString(object, "labelWidget", config.labelWidget);
    config.defaultState = parseLocalDisplayStateVisualConfig(value->find("defaultState"));
    if (const auto* states = value->find("states")) {
        for (const auto& item : states->asArray().values) {
            LocalDisplayStateRuleConfig state;
            const auto& stateObject = item->asObject();
            state.code = requireString(stateObject, "code", state.code);
            state.label = requireString(stateObject, "label", state.label);
            state.color = requireString(stateObject, "color", state.color);
            state.image = requireString(stateObject, "image", state.image);
            state.priority = requireInt(stateObject, "priority", state.priority);
            state.match = requireString(stateObject, "match", state.match);
            if (const auto* conditions = item->find("conditions")) {
                for (const auto& condition : conditions->asArray().values) {
                    state.conditions.push_back(parseLocalDisplayStateConditionConfig(*condition));
                }
            }
            config.states.push_back(std::move(state));
        }
    }
    std::stable_sort(config.states.begin(), config.states.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.priority > rhs.priority;
    });
    return config;
}

LocalDisplayWidgetConfig parseLocalDisplayWidgetConfig(const JsonValue& value) {
    LocalDisplayWidgetConfig config;
    const auto& object = value.asObject();
    config.id = requireString(object, "id", config.id);
    config.type = requireString(object, "type", config.type);
    config.title = requireString(object, "title", config.title);
    config.text = requireString(object, "text", config.text);
    config.pointIndex = static_cast<std::uint32_t>(requireSize(object, "pointIndex", config.pointIndex));
    config.pointIndexes = parseUInt32Array(value.find("pointIndexes"));
    if (const auto* bind = value.find("bind")) {
        const auto& bindObject = bind->asObject();
        config.pointIndex = static_cast<std::uint32_t>(requireSize(bindObject, "index", config.pointIndex));
        const auto bindIndexes = parseUInt32Array(bind->find("indexes"));
        if (!bindIndexes.empty()) {
            config.pointIndexes = bindIndexes;
        }
    }
    config.columns = parseStringArray(value.find("columns"));
    config.valueFormat = requireString(object, "valueFormat", config.valueFormat);
    config.progressMaxValue = requireDouble(object, "progressMaxValue", config.progressMaxValue);
    if (const auto* progress = value.find("progress")) {
        config.progressMaxValue = requireDouble(progress->asObject(), "maxValue", config.progressMaxValue);
    }
    config.stateBinding = parseLocalDisplayStateBindingConfig(value.find("stateBinding"));
    for (const auto& state : config.stateBinding.states) {
        for (const auto& condition : state.conditions) {
            if (condition.index > 0 &&
                std::find(config.pointIndexes.begin(), config.pointIndexes.end(), condition.index) == config.pointIndexes.end()) {
                config.pointIndexes.push_back(condition.index);
            }
        }
    }
    if (const auto* position = value.find("position")) {
        config.grid = parseLocalDisplayWidgetPositionConfig(position);
    } else {
        config.grid = parseLocalDisplayWidgetGridConfig(value.find("grid"));
    }
    return config;
}

LocalDisplayScreenLayoutConfig parseLocalDisplayScreenLayoutConfig(const JsonValue* value) {
    LocalDisplayScreenLayoutConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.type = requireString(object, "type", config.type);
    config.columns = requireInt(object, "columns", config.columns);
    config.rowHeight = requireInt(object, "rowHeight", config.rowHeight);
    config.gap = requireInt(object, "gap", config.gap);
    if (config.columns < 1) {
        config.columns = 12;
    }
    if (config.rowHeight < 24) {
        config.rowHeight = 64;
    }
    if (config.gap < 0) {
        config.gap = 12;
    }
    return config;
}

LocalDisplayScreenConfig parseLocalDisplayScreenConfig(const JsonValue& value) {
    LocalDisplayScreenConfig config;
    const auto& object = value.asObject();
    config.screenCode = requireString(object, "screenCode", config.screenCode);
    config.title = requireString(object, "title", config.title);
    config.layout = parseLocalDisplayScreenLayoutConfig(value.find("layout"));
    if (const auto* widgets = value.find("widgets")) {
        for (const auto& item : widgets->asArray().values) {
            config.widgets.push_back(parseLocalDisplayWidgetConfig(*item));
        }
    }
    return config;
}

LocalDisplayLayoutPageConfig parseLocalDisplayLayoutPageConfig(const JsonValue& value) {
    LocalDisplayLayoutPageConfig config;
    const auto& object = value.asObject();
    config.pageCode = requireString(object, "pageCode", config.pageCode);
    config.title = requireString(object, "title", config.title);
    if (const auto* widgets = value.find("widgets")) {
        for (const auto& item : widgets->asArray().values) {
            config.widgets.push_back(parseLocalDisplayWidgetConfig(*item));
        }
    }
    return config;
}

LocalDisplayLayoutConfig parseLocalDisplayLayoutConfig(const JsonValue* value) {
    LocalDisplayLayoutConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.version = requireInt(object, "version", config.version);
    config.theme = requireString(object, "theme", config.theme);
    config.columns = requireInt(object, "columns", config.columns);
    if (config.columns < 1) {
        config.columns = 12;
    }
    if (const auto* pages = value->find("pages")) {
        for (const auto& item : pages->asArray().values) {
            config.pages.push_back(parseLocalDisplayLayoutPageConfig(*item));
        }
    }
    return config;
}

LocalDisplayViewTemplateConfig parseLocalDisplayViewTemplateConfig(const JsonValue* value) {
    LocalDisplayViewTemplateConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.html = requireString(object, "html", config.html);
    config.css = requireString(object, "css", config.css);
    config.refreshIntervalMs = requireInt(object, "refreshIntervalMs", config.refreshIntervalMs);
    return config;
}

LocalDisplayScadaConfig parseLocalDisplayScadaConfig(const JsonValue* value) {
    LocalDisplayScadaConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.projectDirectory = requireString(object, "projectDirectory", config.projectDirectory);
    config.packageFile = requireString(object, "packageFile", config.packageFile);
    config.nodeId = requireString(object, "nodeId", config.nodeId);
    config.autoReload = requireBool(object, "autoReload", config.autoReload);
    return config;
}

LocalDisplayConfig parseLocalDisplayConfig(const JsonValue* value) {
    LocalDisplayConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.bindHost = requireString(object, "bindHost", config.bindHost);
    config.port = requireInt(object, "port", config.port);
    config.refreshIntervalMs = requireInt(object, "refreshIntervalMs", config.refreshIntervalMs);
    config.maxPointsPerFrame = requireSize(object, "maxPointsPerFrame", config.maxPointsPerFrame);
    config.showOnlyConfiguredPoints = requireBool(
        object,
        "showOnlyConfiguredPoints",
        config.showOnlyConfiguredPoints
    );
    config.sharedMemoryNames = parseStringArray(value->find("sharedMemoryNames"));
    if (const auto* pages = value->find("pages")) {
        for (const auto& item : pages->asArray().values) {
            config.pages.push_back(parseLocalDisplayPageConfig(*item));
        }
    }
    if (const auto* screens = value->find("screens")) {
        for (const auto& item : screens->asArray().values) {
            config.screens.push_back(parseLocalDisplayScreenConfig(*item));
        }
    }
    config.layout = parseLocalDisplayLayoutConfig(value->find("layout"));
    config.viewTemplate = parseLocalDisplayViewTemplateConfig(value->find("viewTemplate"));
    config.scada = parseLocalDisplayScadaConfig(value->find("scada"));
    return config;
}

CameraAuthConfig parseCameraAuthConfig(const JsonValue* value) {
    CameraAuthConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.mode = requireString(object, "mode", config.mode);
    config.username = requireString(object, "username", config.username);
    config.password = requireString(object, "password", config.password);
    config.token = requireString(object, "token", config.token);
    config.tokenParam = requireString(object, "tokenParam", config.tokenParam);
    config.hideCredentialsInStatus = requireBool(
        object,
        "hideCredentialsInStatus",
        config.hideCredentialsInStatus
    );
    if (config.tokenParam.empty()) {
        config.tokenParam = "token";
    }
    if (config.enabled) {
        std::string mode = config.mode;
        std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (mode == "basic" || mode == "url_userinfo" || mode == "userinfo") {
            if (config.username.empty() || config.password.empty()) {
                throw std::invalid_argument(
                    "enabled camera basic authentication requires injected username and password"
                );
            }
        } else if (mode == "token_query" || mode == "query_token") {
            if (config.token.empty()) {
                throw std::invalid_argument(
                    "enabled camera token authentication requires an injected token"
                );
            }
        } else {
            throw std::invalid_argument("unsupported enabled camera authentication mode");
        }
    }
    return config;
}

CameraMediaConfig parseCameraMediaConfig(const JsonValue* value) {
    CameraMediaConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.type = requireString(object, "type", config.type);
    config.serverUrl = requireString(object, "serverUrl", config.serverUrl);
    config.transport = requireString(object, "transport", config.transport);
    config.reconnectIntervalMs = requireInt(object, "reconnectIntervalMs", config.reconnectIntervalMs);
    config.auth = parseCameraAuthConfig(value->find("auth"));
    if (config.reconnectIntervalMs < 1000) {
        config.reconnectIntervalMs = 1000;
    }
    return config;
}

CameraVideoConfig parseCameraVideoConfig(const JsonValue* value) {
    CameraVideoConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.width = requireInt(object, "width", config.width);
    config.height = requireInt(object, "height", config.height);
    config.fps = requireInt(object, "fps", config.fps);
    config.codec = requireString(object, "codec", config.codec);
    config.bitrateKbps = requireInt(object, "bitrateKbps", config.bitrateKbps);
    if (config.width <= 0) {
        config.width = 1280;
    }
    if (config.height <= 0) {
        config.height = 720;
    }
    if (config.fps <= 0) {
        config.fps = 15;
    }
    if (config.bitrateKbps <= 0) {
        config.bitrateKbps = 1500;
    }
    return config;
}

CameraStreamConfig parseCameraStreamConfig(const JsonValue* value) {
    CameraStreamConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.path = requireString(object, "path", config.path);
    config.publishUrl = requireString(object, "publishUrl", config.publishUrl);
    return config;
}

CameraStatusPointIndexes parseCameraStatusPointIndexes(const JsonValue* value) {
    CameraStatusPointIndexes config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.online = static_cast<std::uint32_t>(requireSize(object, "online", config.online));
    config.fps = static_cast<std::uint32_t>(requireSize(object, "fps", config.fps));
    config.bitrateKbps = static_cast<std::uint32_t>(requireSize(object, "bitrateKbps", config.bitrateKbps));
    config.errorCode = static_cast<std::uint32_t>(requireSize(object, "errorCode", config.errorCode));
    return config;
}

CameraConfig parseCameraConfig(const JsonValue& value) {
    CameraConfig config;
    const auto& object = value.asObject();
    config.cameraCode = requireString(object, "cameraCode", config.cameraCode);
    config.name = requireString(object, "name", config.name);
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.sourceType = requireString(object, "sourceType", config.sourceType);
    config.source = requireString(object, "source", config.source);
    config.sourceAuth = parseCameraAuthConfig(value.find("sourceAuth"));
    config.command = requireString(object, "command", config.command);
    config.video = parseCameraVideoConfig(value.find("video"));
    config.stream = parseCameraStreamConfig(value.find("stream"));
    config.statusPointIndexes = parseCameraStatusPointIndexes(value.find("statusPointIndexes"));
    return config;
}

CameraServiceConfig parseCameraServiceConfig(const JsonValue* value) {
    CameraServiceConfig config;
    if (value == nullptr || value->isNull()) {
        return config;
    }
    const auto& object = value->asObject();
    config.enabled = requireBool(object, "enabled", config.enabled);
    config.statusIntervalMs = requireInt(object, "statusIntervalMs", config.statusIntervalMs);
    config.sharedMemoryName = requireString(object, "sharedMemoryName", config.sharedMemoryName);
    config.statusTopic = requireString(object, "statusTopic", config.statusTopic);
    config.eventTopic = requireString(object, "eventTopic", config.eventTopic);
    config.allowCustomCommand = requireBool(object, "allowCustomCommand", config.allowCustomCommand);
    config.media = parseCameraMediaConfig(value->find("media"));
    if (const auto* cameras = value->find("cameras")) {
        std::unordered_set<std::string> cameraCodes;
        for (const auto& item : cameras->asArray().values) {
            config.cameras.push_back(parseCameraConfig(*item));
            const auto& code = config.cameras.back().cameraCode;
            if (!code.empty() && !cameraCodes.insert(code).second) {
                throw std::invalid_argument("cameraService.cameras has duplicate cameraCode: " + code);
            }
        }
    }
    if (config.statusIntervalMs < 1000) {
        config.statusIntervalMs = 1000;
    }
    return config;
}

AppConfig buildBuiltinExampleAppConfig() {
    AppConfig config;
    config.runtimeMode = "gateway";
    config.identityConfigFile = "config/runtime/device_identity.json";
    config.deviceConfigFiles = {"config/runtime/devices/device_slave_ttySP1.json"};
    config.mqtt.enabled = false;
    config.mqtt.protocolVersion = "mqtt3";
    config.mqtt.broker = "tcp://127.0.0.1:1883";
    config.mqtt.clientId = "GW0001";
    config.mqtt.telemetryTopic = "edge/telemetry";
    config.mqtt.realtimeTelemetryTopic = "edge/telemetry/realtime";
    config.mqtt.fullTelemetryTopic = "edge/telemetry/full";
    config.mqtt.realtimeRequestTopic = "edge/telemetry/realtime/request";
    config.mqtt.changeEventTopic = "edge/event/change";
    config.mqtt.alarmTopic = "edge/alarm";
    config.mqtt.statusTopic = "edge/status";
    config.mqtt.commandRequestTopic = "edge/command/request";
    config.mqtt.commandReplyTopic = "edge/command/reply";
    config.mqtt.otaRequestTopic = "edge/ota/request";
    config.mqtt.otaReplyTopic = "edge/ota/reply";
    config.mqtt.otaStatusTopic = "edge/ota/status";
    config.mqtt.otaQueryRequestTopic = "edge/ota/query/request";
    config.mqtt.otaQueryReplyTopic = "edge/ota/query/reply";
    config.mqtt.systemMonitorRequestTopic = "edge/system/monitor/request";
    config.mqtt.systemMonitorReplyTopic = "edge/system/monitor/reply";
    config.mqtt.systemMonitorTelemetryTopic = "edge/system/monitor/telemetry";
    config.mqtt.systemMonitorAlertTopic = "edge/system/monitor/alert";
    config.mqtt.systemMonitorPointTopic = "edge/system/monitor/points";
    config.mqtt.diagRequestTopic = "edge/system/diag/request";
    config.mqtt.diagReplyTopic = "edge/system/diag/reply";
    config.mqtt.configPullRequestTopic = "edge/config/pull/request";
    config.mqtt.configPullReplyTopic = "edge/config/pull/reply";
    config.mqtt.configApplyRequestTopic = "edge/config/apply/request";
    config.mqtt.configApplyReplyTopic = "edge/config/apply/reply";
    config.mqtt.configDeleteRequestTopic = "edge/config/delete/request";
    config.mqtt.configDeleteReplyTopic = "edge/config/delete/reply";
    config.mqtt.configRestoreRequestTopic = "edge/config/restore/request";
    config.mqtt.configRestoreReplyTopic = "edge/config/restore/reply";
    config.mqtt.recordingRequestTopic = "edge/recording/request";
    config.mqtt.recordingReplyTopic = "edge/recording/reply";
    config.mqtt.recordingStatusTopic = "edge/recording/status";
    config.mqtt.recordingAckTopic = "edge/recording/ack";
    config.mqtt.qos = 1;
    config.mqtt.controlQos = 2;
    config.mqtt.cleanSession = true;
    config.mqtt.keepAliveSec = 60;
    config.mqtt.connectTimeoutMs = 1000;
    config.mqtt.sessionExpirySec = 0;
    config.mqttDriver.enabled = false;
    config.mqttDriver.sharedMemoryName = "gateway_point_store";
    config.mqttDriver.scanIntervalMs = 1000;
    config.mqttDriver.fullUploadIntervalMs = 60000;
    config.mqttDriver.snapshotBacklogThreshold = 0;
    config.mqttDriver.snapshotBackoffIntervalMs = 0;
    config.mqttDriver.eventReplayMaxBytes = 256 * 1024;
    config.mqttDriver.publishFullOnStart = false;
    config.mqttDriver.publishAllOnFull = true;
    config.mqttDriver.fullUploadJsonFormat = "compactArray";
    config.mqttDriver.priorityControlLeaseFile = "/opt/modbus-gateway/run/priority-control.json";
    config.mqttDriver.priorityControlLeaseTtlMs = 30000;
    config.alarmStore.enabled = false;
    config.alarmStore.sqlitePath = "alarm_events.db";
    config.eventEngine.enabled = true;
    config.eventEngine.scanIntervalMs = 100;
    config.eventEngine.scanFallbackIntervalMs = 5000;
    config.eventEngine.updateDrainBatchSize = 4096;
    config.eventEngine.publishMode = "mqtt_driver_outbox";
    config.eventEngine.mqttClientIdSuffix = "event_engine";
    config.computeEngine.enabled = false;
    config.computeEngine.sharedMemoryNames = {"gateway_point_store"};
    config.computeEngine.outputDefaultSharedMemoryName = "gateway_point_store";
    config.computeEngine.scanIntervalMs = 200;
    config.computeEngine.maxRuleEvalPerScan = 1000;
    config.computeEngine.defaultOutputTtlMs = 600000;
    config.computeEngine.maxWritesPerScan = 100;
    config.ota.enabled = true;
    config.ota.currentVersion = "1.0.0";
    config.ota.artifactBaseUrl = "https://example.com/releases";
    config.ota.downloadDir = "/opt/modbus-gateway/ota/downloads";
    config.ota.stagingDir = "/opt/modbus-gateway/ota/staging";
    config.ota.backupDir = "/opt/modbus-gateway/ota/backup";
    config.ota.packageType = "tar.gz";
    config.ota.applyScript = "/opt/modbus-gateway/bin/ota-apply.sh";
    config.ota.rollbackScript = "/opt/modbus-gateway/bin/ota-rollback.sh";
    config.ota.checksumRequired = true;
    config.ota.requireSignature = true;
    config.ota.signaturePublicKeyPath = "/etc/modbus-gateway/ota.pub";
    config.ota.allowInsecureHttp = false;
    config.ota.autoReboot = true;
    config.ota.retentionCount = 3;
    config.ota.statusReportIntervalSec = 5;
    config.ota.upgradeTimeoutSec = 900;
    config.ota.maxArtifactBytes = 512ULL * 1024ULL * 1024ULL;
    config.ota.minFreeBytes = 256ULL * 1024ULL * 1024ULL;
    config.ota.storage.provider = "local";
    config.ota.storage.presignExpireMinutes = 60;
    config.ota.storage.minio.endpoint = "http://127.0.0.1:9000";
    config.ota.storage.minio.accessKey.clear();
    config.ota.storage.minio.secretKey.clear();
    config.ota.storage.minio.bucket = "edge-ota";
    config.ota.storage.minio.basePath = "packages";
    config.realtime.enabled = true;
    config.realtime.telemetryTopic = "edge/telemetry/realtime";
    config.realtime.fullTelemetryTopic = "edge/telemetry/full";
    config.realtime.alarmTopic = "edge/alarm";
    config.realtime.statusTopic = "edge/status";
    config.realtime.maxLatestPoints = 100000;
    config.realtime.trendBufferSize = 300;
    config.realtime.pushThrottleMs = 200;
    config.systemMonitor.enabled = false;
    config.systemMonitor.defaultIntervalMs = 5000;
    config.systemMonitor.minIntervalMs = 500;
    config.systemMonitor.subscriptionTtlSec = 30;
    config.systemMonitor.cpuAlertThreshold = 90.0;
    config.systemMonitor.cpuAlertRecoveryThreshold = 80.0;
    config.systemMonitor.cpuAlertConsecutiveSamples = 3;
    config.systemMonitor.cpuRecoveryConsecutiveSamples = 3;
    config.systemMonitor.memAlertThreshold = 90.0;
    config.systemMonitor.diskAlertThreshold = 90.0;
    config.systemMonitor.alertRepeatIntervalSec = 60;
    config.systemMonitor.diagEnabled = true;
    config.localDisplay.enabled = false;
    config.localDisplay.bindHost = "127.0.0.1";
    config.localDisplay.port = 18080;
    config.localDisplay.refreshIntervalMs = 500;
    config.localDisplay.maxPointsPerFrame = 500;
    config.localDisplay.showOnlyConfiguredPoints = true;
    config.localDisplay.sharedMemoryNames = {"gateway_point_store"};
    LocalDisplayScreenConfig screen;
    screen.screenCode = "overview";
    screen.title = "设备总览";
    LocalDisplayWidgetConfig titleWidget;
    titleWidget.id = "title_overview";
    titleWidget.type = "groupTitle";
    titleWidget.title = "网关总览";
    titleWidget.text = "Gateway Local Display";
    titleWidget.grid.colSpan = 12;
    LocalDisplayWidgetConfig tableWidget;
    tableWidget.id = "key_points";
    tableWidget.type = "pointTable";
    tableWidget.title = "关键点表";
    tableWidget.pointIndexes = {11000, 11001, 11002, 11003, 11004, 11005, 11006, 11007, 11008, 11009};
    tableWidget.columns = {"index", "meterCode", "pointCode", "name", "value", "unit", "quality", "time"};
    tableWidget.grid.row = 1;
    tableWidget.grid.colSpan = 12;
    tableWidget.grid.rowSpan = 6;
    screen.widgets = {titleWidget, tableWidget};
    config.localDisplay.screens = {screen};
    return config;
}

DeviceConfig buildBuiltinExampleDeviceConfig() {
    DeviceConfig config;
    config.schemaVersion = "1.0.0";
    config.machineCode = "";
    config.meterCode = "METER0001";
    config.deviceName = "1号储能电表";
    config.protocol.type = "modbus_rtu";
    config.protocol.slave = 1;
    config.protocol.transport.serialPort = "/dev/ttyS1";
    config.protocol.transport.baudRate = 9600;
    config.protocol.transport.dataBits = 8;
    config.protocol.transport.stopBits = 1;
    config.protocol.transport.parity = "N";
    config.protocol.transport.timeoutMs = 1000;
    config.protocol.transport.frameIntervalMs = -1;
    config.protocol.transport.readRetryCount = 1;
    config.protocol.tcp.host = "127.0.0.1";
    config.protocol.tcp.port = 502;
    config.protocol.tcp.connectTimeoutMs = 1000;
    config.protocol.tcp.timeoutMs = 1000;
    config.collect.defaultIntervalMs = 5000;
    config.collect.batchOptimize = true;
    config.collect.maxBatchRegisters = 120;
    config.memoryStore.enabled = true;
    config.memoryStore.backend = "memory";
    config.memoryStore.keepHistory = 100;
    config.memoryStore.defaultTtlMs = 600000;
    config.memoryStore.indexBy = {"machineCode", "meterCode", "pointCode"};
    config.memoryStore.sharedMemoryName = "gateway_point_store";
    config.memoryStore.maxLatestPoints = 100000;
    config.memoryStore.maxPendingWrites = 4096;
    config.memoryStore.maxPersistentSamples = 20000;
    config.memoryStore.sqlitePath = "point_samples.db";
    config.memoryStore.sqliteLibraryPath = "";
    config.memoryStore.persistFlushIntervalMs = 60000;
    config.memoryStore.writebackIntervalMs = 500;
    config.memoryStore.writebackBatchSize = 100;

    PointDefinition voltage;
    voltage.index = 10001;
    voltage.pointCode = "voltage_a";
    voltage.name = "A相电压";
    voltage.desc = "电表A相电压";
    voltage.category = "telemetry";
    voltage.address = 0;
    voltage.enabled = true;
    voltage.isStore = false;
    voltage.persistIntervalSec = 60;
    voltage.read.enable = true;
    voltage.read.function = 3;
    voltage.read.length = 1;
    voltage.read.dataType = "uint16";
    voltage.read.scale = 0.1;
    voltage.read.offset = 0.0;
    voltage.read.byteOrder = "AB";
    voltage.read.signedFlag = false;
    voltage.read.unit = "V";
    voltage.read.intervalMs = 5000;
    voltage.read.cachePolicy.storeLatest = true;
    voltage.read.cachePolicy.storeHistory = true;
    voltage.read.cachePolicy.historySize = 100;
    voltage.read.cachePolicy.ttlMs = 600000;
    voltage.write.enable = false;

    PointDefinition runMode;
    runMode.index = 10002;
    runMode.pointCode = "run_mode";
    runMode.name = "运行模式";
    runMode.desc = "设备运行模式";
    runMode.category = "setting";
    runMode.address = 120;
    runMode.enabled = true;
    runMode.isStore = true;
    runMode.persistIntervalSec = 60;
    runMode.read.enable = true;
    runMode.read.function = 3;
    runMode.read.length = 1;
    runMode.read.dataType = "uint16";
    runMode.read.scale = 1.0;
    runMode.read.offset = 0.0;
    runMode.read.byteOrder = "AB";
    runMode.read.signedFlag = false;
    runMode.read.unit = "";
    runMode.read.intervalMs = 2000;
    runMode.read.cachePolicy.storeLatest = true;
    runMode.read.cachePolicy.storeHistory = true;
    runMode.read.cachePolicy.historySize = 50;
    runMode.read.cachePolicy.ttlMs = 600000;
    runMode.write.enable = true;
    runMode.write.function = 6;
    runMode.write.length = 1;
    runMode.write.dataType = "uint16";
    runMode.write.scale = 1.0;
    runMode.write.offset = 0.0;
    runMode.write.byteOrder = "AB";
    runMode.write.minValue = 0.0;
    runMode.write.maxValue = 2.0;
    runMode.write.step = 1.0;
    runMode.write.allowedValues = {0.0, 1.0, 2.0};
    runMode.write.verifyAfterWrite = true;
    runMode.write.verifyDelayMs = 200;
    runMode.write.verifyByRead = true;
    runMode.valueMap = {
        {"0", "停止"},
        {"1", "自动"},
        {"2", "手动"}
    };

    config.points = {voltage, runMode};
    return config;
}

DeviceConfig parseDeviceConfig(const std::string& text) {
    const auto root = JsonParser(text, kConfigJsonMaxDepth, kConfigJsonMaxNodes).parse();
    const auto& object = root.asObject();

    DeviceConfig config;
    config.schemaVersion = requireString(object, "schemaVersion", config.schemaVersion);
    config.machineCode = requireString(object, "machineCode", config.machineCode);
    config.meterCode = requireString(object, "meterCode", config.meterCode);
    config.deviceName = requireString(object, "deviceName", config.deviceName);
    config.timingPolicy = parseTimingPolicy(root.find("timingPolicy"));
    config.protocol = parseProtocol(root.find("protocol"));
    parseDlt645Config(root.find("dlt645"), config.protocol);
    config.collect = parseCollect(root.find("collect"));
    config.memoryStore = parseMemoryStore(root.find("memoryStore"));
    config.northboundServer = parseNorthboundServerConfig(root.find("northboundServer"));
    if (const auto* server = root.find("server")) {
        config.northboundServer = parseNorthboundServerConfig(server);
    }

    if (const auto* meters = root.find("meters")) {
        config.meters.reserve(meters->asArray().values.size());
        for (const auto& item : meters->asArray().values) {
            config.meters.push_back(parseLogicalDevice(*item, config.protocol.slave));
        }
    } else {
        throw std::invalid_argument("device config missing required top-level field: meters");
    }

    if (const auto* points = root.find("points")) {
        config.points.reserve(points->asArray().values.size());
        for (const auto& item : points->asArray().values) {
            config.points.push_back(parsePointDefinition(*item));
        }
    }
    appendPointGroups(root, config.points);
    if (const auto* startupWrites = root.find("startupWrites")) {
        for (const auto& item : startupWrites->asArray().values) {
            config.startupWrites.push_back(parseStartupWriteConfig(*item));
        }
    }
    validateDeviceConfig(config);
    return config;
}

std::vector<PointDefinition> parseDlt645StandardPoints(const std::string& text) {
    const auto root = JsonParser(text, kConfigJsonMaxDepth, kConfigJsonMaxNodes).parse();
    if (!root.isObject()) {
        throw std::invalid_argument("DLT645 standard points root must be object");
    }
    const auto* points = root.find("points");
    if (points == nullptr || !points->isArray()) {
        throw std::invalid_argument("DLT645 standard points missing required points array");
    }

    const auto* protocolName = root.find("protocol");
    if (protocolName == nullptr || !protocolName->isString() || !isDlt645Protocol(protocolName->asString())) {
        throw std::invalid_argument("DLT645 standard points need \"protocol\": \"dlt645_2007\" or \"dlt645_1997\"");
    }
    const auto version = dlt645VersionOf(protocolName->asString());

    std::vector<PointDefinition> result;
    result.reserve(points->asArray().values.size());
    std::uint32_t generatedIndex = 1;
    for (const auto& item : points->asArray().values) {
        const auto& object = item->asObject();
        const auto access = requireString(object, "access", "read");
        PointDefinition point;
        point.index = generatedIndex++;
        point.pointCode = requireString(object, "pointCode");
        point.name = requireString(object, "name");
        point.desc = requireString(object, "desc");
        point.category = requireString(object, "category", access == "write" ? "command" : "telemetry");
        point.address = requireInt(object, "address", point.address);
        point.enabled = requireBool(object, "enabledByDefault", true);
        point.isStore = requireBool(object, "storeHistory", true);
        point.fullUpload = requireBool(object, "fullUpload", true);
        point.reportOnChange = requireBool(object, "reportOnChange", false);
        point.persistOnChange = requireBool(object, "persistOnChange", false);
        point.persistIntervalSec = 60;

        point.read.enable = point.enabled && access != "write";
        point.read.dataType = requireString(object, "dataType");
        point.read.scale = requireDouble(object, "scale", 1.0);
        point.read.offset = 0.0;
        point.read.unit = requireString(object, "unit");
        point.read.intervalMs = requireInt(object, "defaultIntervalMs", 1000);
        point.read.dlt645Di = requireString(object, "di");
        point.read.dlt645ByteCount = requireInt(object, "byteCount", 0);
        point.read.dlt645Offset = requireInt(object, "offset", 0);
        point.collectPriority = std::max(0, requireInt(object, "collectPriority", 0));
        point.read.bit = requireInt(object, "bit", point.read.bit);
        point.read.length = point.read.dlt645ByteCount > 0 ? point.read.dlt645ByteCount : point.read.length;
        point.read.cachePolicy.storeLatest = requireBool(object, "storeLatest", true);
        point.read.cachePolicy.storeHistory = requireBool(object, "storeHistory", true);
        point.read.cachePolicy.historySize = 100;
        point.read.cachePolicy.ttlMs = 600000;
        point.write = parseWriteSpec(item->find("write"));
        point.valueMap = parseStringMap(item->find("valueMap"));

        result.push_back(std::move(point));
    }
    // The read-back target of trip/close points is per meter (meters[].positionReadBackIndex), so the
    // template itself is checked without it; the expanded meters are checked when the driver starts.
    validateDlt645PointList(result, "DLT645 standard points", version, true);
    return result;
}

AppConfig parseAppConfig(const std::string& text) {
    const auto root = JsonParser(text, kConfigJsonMaxDepth, kConfigJsonMaxNodes).parse();
    AppConfig config;
    config.runtimeMode = requireString(root.asObject(), "runtimeMode", config.runtimeMode);
    if (config.runtimeMode != "gateway" &&
        config.runtimeMode != "ems" &&
        config.runtimeMode != "agc_avc") {
        throw std::invalid_argument("app config runtimeMode must be gateway, ems or agc_avc");
    }
    config.identityConfigFile = requireString(root.asObject(), "identityConfigFile", config.identityConfigFile);
    config.deviceConfigFiles = parseStringArray(root.find("deviceConfigFiles"));
    config.pointHistory = parsePointHistoryConfig(root.find("pointHistory"));
    config.timingPolicy = parseTimingPolicy(root.find("timingPolicy"));
    config.mqtt = parseMqttConfig(root.find("mqtt"));
    config.mqtt.eventOutboxRetentionDays = config.pointHistory.retentionDays;
    config.mqttForward = parseMqttForwardConfig(root.find("mqttForward"));
    config.mqttDriver = parseMqttDriverConfig(root.find("mqttDriver"));
    config.eventEngine = parseEventEngineConfig(root.find("eventEngine"));
    config.eventStore = parseEventStoreConnectionConfig(root.find("eventStore"));
    if (config.mqttDriver.fullUploadWorker.mode == "isolated" &&
        (!config.mqtt.enabled || !config.mqttDriver.enabled ||
         config.mqttDriver.fullUploadIntervalMs <= 0)) {
        throw std::invalid_argument(
            "mqttDriver.fullUploadWorker isolated mode requires enabled mqtt, "
            "enabled mqttDriver and fullUploadIntervalMs greater than 0"
        );
    }
    if (config.mqttDriver.fullUploadWorker.eventForwardingEnabled && config.mqtt.qos < 1) {
        throw std::invalid_argument(
            "mqtt.qos must be 1 or 2 when primary event forwarding is enabled"
        );
    }
    if (config.mqtt.enabled && config.eventEngine.enabled &&
        config.eventEngine.publishMode == "mqtt_driver_outbox" && config.mqtt.qos < 1) {
        throw std::invalid_argument(
            "mqtt.qos must be 1 or 2 when eventEngine.publishMode=mqtt_driver_outbox"
        );
    }
    if (config.mqttForward.events.enabled && config.mqttForward.qos < 1) {
        throw std::invalid_argument(
            "mqttForward.qos must be 1 or 2 when event forwarding is enabled"
        );
    }
    if (config.mqttForward.control.enabled && config.mqttForward.qos < 1) {
        throw std::invalid_argument(
            "mqttForward.qos must be 1 or 2 when control is enabled"
        );
    }
    config.alarmStore = parseAlarmStoreConfig(root.find("alarmStore"));
    config.computeEngine = parseComputeEngineConfig(root.find("computeEngine"));
    config.agcAvc = parseAgcAvcConfig(root.find("agcAvc"));
    const JsonValue* mqttForwardControl = nullptr;
    if (const auto* mqttForward = root.find("mqttForward")) {
        if (mqttForward->isObject()) mqttForwardControl = mqttForward->find("control");
    }
    const bool mqttForwardOwnershipExplicit = mqttForwardControl != nullptr &&
        mqttForwardControl->isObject() && mqttForwardControl->find("ownershipFile") != nullptr;
    if (!mqttForwardOwnershipExplicit) {
        config.mqttForward.control.ownershipFile = config.mqttDriver.powerControlOwnershipFile;
    } else if (config.mqttForward.control.ownershipFile !=
               config.mqttDriver.powerControlOwnershipFile) {
        throw std::invalid_argument(
            "mqttForward.control.ownershipFile must match mqttDriver.powerControlOwnershipFile"
        );
    }

    if (config.agcAvc.enabled) {
        const JsonValue* agcOwnership = nullptr;
        if (const auto* agcAvc = root.find("agcAvc")) {
            if (agcAvc->isObject()) agcOwnership = agcAvc->find("ownership");
        }
        const bool agcOwnershipExplicit = agcOwnership != nullptr &&
            agcOwnership->isObject() && agcOwnership->find("leaseFile") != nullptr;
        if (!agcOwnershipExplicit) {
            config.agcAvc.ownership.leaseFile = config.mqttDriver.powerControlOwnershipFile;
        } else if (config.agcAvc.ownership.leaseFile !=
                   config.mqttDriver.powerControlOwnershipFile) {
            throw std::invalid_argument(
                "agcAvc.ownership.leaseFile must match mqttDriver.powerControlOwnershipFile"
            );
        }
    }
    config.emsCluster = parseEmsClusterConfig(root.find("emsCluster"));
    if (config.emsCluster.enabled && config.emsCluster.controlEnabled &&
        !config.emsCluster.zeroTargetOnLoss) {
        throw std::invalid_argument(
            "emsCluster.zeroTargetOnLoss must be true when production cluster control is enabled"
        );
    }
    config.ota = parseOtaConfig(root.find("ota"));
    config.realtime = parseRealtimeConfig(root.find("realtime"));
    config.systemMonitor = parseSystemMonitorConfig(root.find("systemMonitor"));
    config.localDisplay = parseLocalDisplayConfig(root.find("localDisplay"));
    config.cameraService = parseCameraServiceConfig(root.find("cameraService"));
    validateStationApp(root, config);
    return config;
}

DeviceIdentity parseDeviceIdentity(const std::string& text) {
    const auto root = JsonParser(text, kConfigJsonMaxDepth, kConfigJsonMaxNodes).parse();
    const auto& object = root.asObject();
    DeviceIdentity identity;
    identity.schemaVersion = requireString(object, "schemaVersion", identity.schemaVersion);
    identity.machineCode = requireString(object, "machineCode", identity.machineCode);
    identity.imei = requireString(object, "imei", identity.imei);
    identity.imei = requireString(object, "immei", identity.imei);
    identity.serialNumber = requireString(object, "serialNumber", identity.serialNumber);
    identity.model = requireString(object, "model", identity.model);
    identity.hardwareVersion = requireString(object, "hardwareVersion", identity.hardwareVersion);
    identity.firmwareVersion = requireString(object, "firmwareVersion", identity.firmwareVersion);
    if (identity.machineCode.empty()) {
        throw std::invalid_argument("device identity missing required field: machineCode");
    }
    return identity;
}

}  // namespace

DeviceConfig ConfigLoader::loadFromText(const std::string& text) {
    auto config = parseDeviceConfig(text);
    return config;
}

DeviceConfig ConfigLoader::loadFromFile(const std::string& filePath) {
    std::ifstream input(filePath);
    if (input.is_open()) {
        std::stringstream buffer;
        buffer << input.rdbuf();
        try {
            auto config = parseDeviceConfig(buffer.str());
            resolveConfigRelativePaths(config, filePath);
            const auto identityPath = discoverIdentityConfigFile(filePath);
            if (!identityPath.empty()) {
                applyIdentity(config, loadDeviceIdentityFromFile(identityPath));
            }
            return config;
        } catch (const std::exception& ex) {
            throw std::runtime_error("failed to parse config file: " + filePath + ": " + ex.what());
        }
    }

    if (filePath == "config/runtime/devices/device_slave_ttySP1.json" ||
        filePath == ".\\config\\runtime\\devices\\device_slave_ttySP1.json") {
        auto config = buildBuiltinExampleDeviceConfig();
        const auto identityPath = discoverIdentityConfigFile(filePath);
        if (!identityPath.empty()) {
            applyIdentity(config, loadDeviceIdentityFromFile(identityPath));
        }
        return config;
    }

    throw std::runtime_error("failed to open config file: " + filePath);
}

DeviceConfig ConfigLoader::loadFromFile(const std::string& filePath, const DeviceIdentity& identity) {
    auto config = loadFromFile(filePath);
    applyIdentity(config, identity);
    return config;
}

std::vector<DeviceConfig> ConfigLoader::loadMany(const std::vector<std::string>& filePaths) {
    std::vector<DeviceConfig> configs;
    configs.reserve(filePaths.size());
    for (const auto& filePath : filePaths) {
        configs.push_back(loadFromFile(filePath));
    }
    return configs;
}

std::vector<DeviceConfig> ConfigLoader::loadMany(
    const std::vector<std::string>& filePaths,
    const DeviceIdentity& identity
) {
    std::vector<DeviceConfig> configs;
    configs.reserve(filePaths.size());
    for (const auto& filePath : filePaths) {
        configs.push_back(loadFromFile(filePath, identity));
    }
    return configs;
}

AppConfig ConfigLoader::loadAppConfigFromFile(const std::string& filePath) {
    std::ifstream input(filePath);
    if (input.is_open()) {
        std::stringstream buffer;
        buffer << input.rdbuf();
        try {
            auto config = parseAppConfig(buffer.str());
            resolveAppConfigRelativePaths(config, filePath);
            return config;
        } catch (const std::exception& ex) {
            throw std::runtime_error("failed to parse app config file: " + filePath + ": " + ex.what());
        }
    }

    if (filePath == "config/runtime/apps/mqtt-service.json" ||
        filePath == ".\\config\\runtime\\apps\\mqtt-service.json") {
        return buildBuiltinExampleAppConfig();
    }

    throw std::runtime_error("failed to open app config file: " + filePath);
}

AppConfig ConfigLoader::loadAppConfigFromText(const std::string& text, const std::string& filePath) {
    try {
        auto config = parseAppConfig(text);
        resolveAppConfigRelativePaths(config, filePath);
        return config;
    } catch (const std::exception& ex) {
        throw std::runtime_error("failed to parse app config file: " + filePath + ": " + ex.what());
    }
}

DeviceIdentity ConfigLoader::loadDeviceIdentityFromFile(const std::string& filePath) {
    if (filePath.empty()) {
        return DeviceIdentity();
    }
    std::ifstream input(filePath);
    if (!input.is_open()) {
        throw std::runtime_error("failed to open device identity file: " + filePath);
    }
    std::stringstream buffer;
    buffer << input.rdbuf();
    try {
        return parseDeviceIdentity(buffer.str());
    } catch (const std::exception& ex) {
        throw std::runtime_error("failed to parse device identity file: " + filePath + ": " + ex.what());
    }
}

void ConfigLoader::applyIdentity(DeviceConfig& config, const DeviceIdentity& identity) {
    if (identity.machineCode.empty()) {
        return;
    }
    if (!config.machineCode.empty() && config.machineCode != identity.machineCode) {
        throw std::invalid_argument(
            "device config machineCode mismatch identity file: config=" + config.machineCode +
            " identity=" + identity.machineCode
        );
    }
    config.machineCode = identity.machineCode;
}

MqttDriverConfig ConfigLoader::loadMqttDriverConfigFromFile(const std::string& filePath) {
    return loadAppConfigFromFile(filePath).mqttDriver;
}

std::vector<PointDefinition> ConfigLoader::loadDlt645StandardPointsFromFile(const std::string& filePath) {
    std::ifstream input(filePath);
    if (!input.is_open()) {
        throw std::runtime_error("failed to open DLT645 standard points file: " + filePath);
    }

    std::stringstream buffer;
    buffer << input.rdbuf();
    try {
        return parseDlt645StandardPoints(buffer.str());
    } catch (const std::exception& ex) {
        throw std::runtime_error("failed to parse DLT645 standard points file: " + filePath + ": " + ex.what());
    }
}

}  // namespace edge_gateway
