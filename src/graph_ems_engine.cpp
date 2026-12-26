#include "edge_gateway/graph_ems_engine.hpp"
#include "ota_query_sha256.hpp"
#include <cstdlib>

#include "edge_gateway/flexible_phase_balance.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <locale>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "edge_gateway/ems_cluster.hpp"

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <sys/file.h>
#endif

namespace edge_gateway {

namespace {

class JsonValue;

struct JsonMember {
    std::string key;
    std::shared_ptr<JsonValue> value;
};

struct JsonObject {
    std::vector<JsonMember> values;
};

struct JsonArray {
    std::vector<std::shared_ptr<JsonValue>> values;
};

std::string directoryOf(const std::string& path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? std::string() : path.substr(0, pos);
}

std::string base36(std::uint64_t value) {
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    std::string result;
    do {
        result.push_back(digits[value % 36]);
        value /= 36;
    } while (value != 0);
    std::reverse(result.begin(), result.end());
    return result;
}

std::uint32_t commandTokenHash(const std::string& value) {
    std::uint32_t hash = 2166136261U;
    for (const auto ch : value) {
        hash ^= static_cast<unsigned char>(ch);
        hash *= 16777619U;
    }
    return hash;
}

std::string commandToken(std::string value) {
    if (value.empty()) {
        value = "unknown";
    }
    for (auto& ch : value) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) == 0 && ch != '_' && ch != '-') {
            ch = '_';
        }
    }
    return value;
}

std::string hex32(std::uint32_t value) {
    static const char digits[] = "0123456789abcdef";
    std::string result(8, '0');
    for (int i = 7; i >= 0; --i) {
        result[static_cast<std::size_t>(i)] = digits[value & 0x0fU];
        value >>= 4U;
    }
    return result;
}

std::string graphCmdId(
    const std::string& ruleCode,
    const std::string& nodeId,
    std::uint32_t index,
    std::int64_t nowMs,
    std::uint64_t sequence
) {
    auto rule = commandToken(ruleCode);
    auto node = commandToken(nodeId);
    const auto identityHash = hex32(commandTokenHash(ruleCode + "\x1f" + nodeId));
    const auto suffix = "_" + identityHash + "_" + base36(index) + "_" +
        base36(nowMs > 0 ? static_cast<std::uint64_t>(nowMs) : 0U) + "_" + base36(sequence);
    constexpr std::size_t maxStoredLength = 63;
    const std::string prefix = "GRAPH_EMS_";
    const std::size_t fixedLength = prefix.size() + 1 + suffix.size();
    const std::size_t tokenBudget = fixedLength < maxStoredLength ? maxStoredLength - fixedLength : 2;
    const std::size_t ruleLength = std::max<std::size_t>(1, (tokenBudget + 1) / 2);
    const std::size_t nodeLength = std::max<std::size_t>(1, tokenBudget - std::min(tokenBudget, ruleLength));
    rule.resize(std::min(rule.size(), ruleLength));
    node.resize(std::min(node.size(), nodeLength));
    return prefix + rule + "_" + node + suffix;
}

bool directoryExists(const std::string& path) {
    if (path.empty()) {
        return true;
    }
#ifdef _WIN32
    return _access(path.c_str(), 0) == 0;
#else
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool valueMatches(double actual, double target, double tolerance = 0.5) {
    return std::abs(actual - target) <= tolerance;
}

void makeDirectory(const std::string& path) {
    if (path.empty() || directoryExists(path)) {
        return;
    }
    makeDirectory(directoryOf(path));
#ifdef _WIN32
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
}

class JsonValue {
public:
    enum class Type {
        Null,
        Bool,
        Number,
        String,
        Object,
        Array
    };

    static JsonValue makeNull() {
        return JsonValue();
    }

    static JsonValue makeBool(bool value) {
        JsonValue result;
        result.type_ = Type::Bool;
        result.boolValue_ = value;
        return result;
    }

    static JsonValue makeNumber(double value) {
        JsonValue result;
        result.type_ = Type::Number;
        result.numberValue_ = value;
        return result;
    }

    static JsonValue makeString(std::string value) {
        JsonValue result;
        result.type_ = Type::String;
        result.stringValue_ = std::move(value);
        return result;
    }

    static JsonValue makeObject(JsonObject value) {
        JsonValue result;
        result.type_ = Type::Object;
        result.objectValue_.reset(new JsonObject(std::move(value)));
        return result;
    }

    static JsonValue makeArray(JsonArray value) {
        JsonValue result;
        result.type_ = Type::Array;
        result.arrayValue_.reset(new JsonArray(std::move(value)));
        return result;
    }

    bool isNull() const {
        return type_ == Type::Null;
    }

    bool isBool() const {
        return type_ == Type::Bool;
    }

    bool isNumber() const {
        return type_ == Type::Number;
    }

    bool isString() const {
        return type_ == Type::String;
    }

    bool isObject() const {
        return type_ == Type::Object;
    }

    bool isArray() const {
        return type_ == Type::Array;
    }

    bool asBool() const {
        if (!isBool()) {
            throw std::runtime_error("json value is not bool");
        }
        return boolValue_;
    }

    double asNumber() const {
        if (!isNumber()) {
            throw std::runtime_error("json value is not number");
        }
        return numberValue_;
    }

    const std::string& asString() const {
        if (!isString()) {
            throw std::runtime_error("json value is not string");
        }
        return stringValue_;
    }

    const JsonObject& asObject() const {
        if (!isObject()) {
            throw std::runtime_error("json value is not object");
        }
        return *objectValue_;
    }

    const JsonArray& asArray() const {
        if (!isArray()) {
            throw std::runtime_error("json value is not array");
        }
        return *arrayValue_;
    }

    const JsonValue* find(const std::string& key) const {
        if (!isObject()) {
            return nullptr;
        }
        for (const auto& entry : objectValue_->values) {
            if (entry.key == key) {
                return entry.value.get();
            }
        }
        return nullptr;
    }

private:
    Type type_ = Type::Null;
    bool boolValue_ = false;
    double numberValue_ = 0.0;
    std::string stringValue_;
    std::shared_ptr<JsonObject> objectValue_;
    std::shared_ptr<JsonArray> arrayValue_;
};

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : text_(text) {
    }

    JsonValue parse() {
        skipWhitespace();
        auto value = parseValue();
        skipWhitespace();
        if (!isEnd()) {
            fail("unexpected trailing characters in json");
        }
        return value;
    }

private:
    [[noreturn]] void fail(const std::string& message) const {
        throw std::runtime_error(message);
    }

    JsonValue parseValue() {
        skipWhitespace();
        if (isEnd()) {
            fail("unexpected end of json");
        }

        const char ch = peek();
        if (ch == '{') {
            return parseObject();
        }
        if (ch == '[') {
            return parseArray();
        }
        if (ch == '"') {
            return JsonValue::makeString(parseString());
        }
        if (ch == 't') {
            consumeLiteral("true");
            return JsonValue::makeBool(true);
        }
        if (ch == 'f') {
            consumeLiteral("false");
            return JsonValue::makeBool(false);
        }
        if (ch == 'n') {
            consumeLiteral("null");
            return JsonValue::makeNull();
        }
        if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch)) != 0) {
            return JsonValue::makeNumber(parseNumber());
        }
        fail("unexpected json token");
    }

    JsonValue parseObject() {
        consume('{');
        JsonObject object;
        skipWhitespace();
        if (tryConsume('}')) {
            return JsonValue::makeObject(std::move(object));
        }
        while (true) {
            skipWhitespace();
            const auto key = parseString();
            skipWhitespace();
            consume(':');
            auto value = parseValue();
            object.values.push_back(JsonMember{key, std::make_shared<JsonValue>(std::move(value))});
            skipWhitespace();
            if (tryConsume('}')) {
                break;
            }
            consume(',');
        }
        return JsonValue::makeObject(std::move(object));
    }

    JsonValue parseArray() {
        consume('[');
        JsonArray array;
        skipWhitespace();
        if (tryConsume(']')) {
            return JsonValue::makeArray(std::move(array));
        }
        while (true) {
            auto value = parseValue();
            array.values.push_back(std::make_shared<JsonValue>(std::move(value)));
            skipWhitespace();
            if (tryConsume(']')) {
                break;
            }
            consume(',');
        }
        return JsonValue::makeArray(std::move(array));
    }

    std::string parseString() {
        consume('"');
        std::string result;
        while (!isEnd()) {
            const char ch = get();
            if (ch == '"') {
                return result;
            }
            if (ch == '\\') {
                if (isEnd()) {
                    fail("unterminated json escape");
                }
                const char escaped = get();
                switch (escaped) {
                    case '"':
                    case '\\':
                    case '/':
                        result.push_back(escaped);
                        break;
                    case 'b':
                        result.push_back('\b');
                        break;
                    case 'f':
                        result.push_back('\f');
                        break;
                    case 'n':
                        result.push_back('\n');
                        break;
                    case 'r':
                        result.push_back('\r');
                        break;
                    case 't':
                        result.push_back('\t');
                        break;
                    default:
                        fail("unsupported json escape");
                }
            } else {
                result.push_back(ch);
            }
        }
        fail("unterminated json string");
    }

    double parseNumber() {
        const auto start = pos_;
        if (peek() == '-') {
            ++pos_;
        }
        while (!isEnd() && std::isdigit(static_cast<unsigned char>(peek())) != 0) {
            ++pos_;
        }
        if (!isEnd() && peek() == '.') {
            ++pos_;
            while (!isEnd() && std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                ++pos_;
            }
        }
        if (!isEnd() && (peek() == 'e' || peek() == 'E')) {
            ++pos_;
            if (!isEnd() && (peek() == '-' || peek() == '+')) {
                ++pos_;
            }
            while (!isEnd() && std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                ++pos_;
            }
        }
        return std::stod(text_.substr(start, pos_ - start));
    }

    void consumeLiteral(const char* literal) {
        for (const char* ch = literal; *ch != '\0'; ++ch) {
            consume(*ch);
        }
    }

    void consume(char expected) {
        if (isEnd() || get() != expected) {
            fail("unexpected json character");
        }
    }

    bool tryConsume(char expected) {
        if (!isEnd() && peek() == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    char get() {
        return text_[pos_++];
    }

    char peek() const {
        return text_[pos_];
    }

    bool isEnd() const {
        return pos_ >= text_.size();
    }

    void skipWhitespace() {
        while (!isEnd() && std::isspace(static_cast<unsigned char>(peek())) != 0) {
            ++pos_;
        }
    }

    const std::string& text_;
    std::size_t pos_ = 0;
};

std::string stringValue(const JsonObject& object, const char* key, const std::string& defaultValue = "") {
    for (const auto& entry : object.values) {
        if (entry.key == key) {
            if (entry.value->isNull()) {
                return defaultValue;
            }
            return entry.value->asString();
        }
    }
    return defaultValue;
}

bool boolValue(const JsonObject& object, const char* key, bool defaultValue) {
    for (const auto& entry : object.values) {
        if (entry.key == key) {
            if (entry.value->isNull()) {
                return defaultValue;
            }
            return entry.value->asBool();
        }
    }
    return defaultValue;
}

std::uint32_t uint32Value(const JsonObject& object, const char* key, std::uint32_t defaultValue = 0) {
    for (const auto& entry : object.values) {
        if (entry.key == key) {
            if (entry.value->isNull()) {
                return defaultValue;
            }
            return static_cast<std::uint32_t>(entry.value->asNumber());
        }
    }
    return defaultValue;
}

double numberValue(const JsonObject& object, const char* key, double defaultValue = 0.0) {
    for (const auto& entry : object.values) {
        if (entry.key == key) {
            if (entry.value->isNull()) {
                return defaultValue;
            }
            return entry.value->asNumber();
        }
    }
    return defaultValue;
}

std::int64_t restoredTimestamp(std::int64_t nowMs, double ageMs) {
    if (!std::isfinite(ageMs) || ageMs <= 0.0) {
        return nowMs;
    }
    const auto maxAge = static_cast<double>(std::numeric_limits<std::int64_t>::max());
    const auto boundedAge = static_cast<std::int64_t>(std::min(ageMs, maxAge));
    return boundedAge > nowMs ? 0 : nowMs - boundedAge;
}

std::int64_t elapsedAt(std::int64_t nowMs, std::int64_t startedAt) {
    return startedAt > 0 && nowMs >= startedAt ? nowMs - startedAt : 0;
}

std::uint32_t paramIndex(const GraphEmsNodeConfig& node, const std::string& key, std::uint32_t defaultValue = 0) {
    const auto it = node.params.find(key);
    if (it == node.params.end() || it->second.empty()) {
        return defaultValue;
    }
    return static_cast<std::uint32_t>(std::stoul(it->second));
}

bool paramBool(const GraphEmsNodeConfig& node, const std::string& key, bool defaultValue = false) {
    const auto it = node.params.find(key);
    if (it == node.params.end() || it->second.empty()) {
        return defaultValue;
    }
    return it->second == "1" || it->second == "true" || it->second == "TRUE";
}

Optional<double> paramDouble(const GraphEmsNodeConfig& node, const std::string& key) {
    const auto it = node.params.find(key);
    if (it == node.params.end() || it->second.empty()) {
        return NullOpt;
    }
    return std::stod(it->second);
}

std::string normalizedToken(const std::string& value) {
    std::string normalized;
    normalized.reserve(value.size());
    for (const auto ch : value) {
        if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
            normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    return normalized;
}

std::size_t paramCount(const GraphEmsNodeConfig& node, const std::string& key) {
    const auto it = node.params.find(key + ".count");
    if (it == node.params.end() || it->second.empty()) {
        return 0;
    }
    return static_cast<std::size_t>(std::stoul(it->second));
}

std::vector<std::uint32_t> paramIndexes(const GraphEmsNodeConfig& node, const std::string& key) {
    std::vector<std::uint32_t> indexes;
    const auto count = paramCount(node, key);
    indexes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        indexes.push_back(paramIndex(node, key + "." + std::to_string(i), 0));
    }
    return indexes;
}

Optional<double> paramOrLatestValue(
    const GraphEmsNodeConfig& node,
    const std::string& valueKey,
    const std::string& indexKey,
    const std::function<Optional<double>(std::uint32_t)>& latestByIndex
) {
    const auto literal = paramDouble(node, valueKey);
    if (literal) {
        return literal;
    }
    const auto index = paramIndex(node, indexKey, 0);
    if (index == 0) {
        return NullOpt;
    }
    return latestByIndex(index);
}

const JsonValue* findValue(const JsonObject& object, const char* key) {
    for (const auto& entry : object.values) {
        if (entry.key == key) {
            return entry.value.get();
        }
    }
    return nullptr;
}

std::tm localTimeFromEpochMs(std::int64_t nowMs) {
    std::time_t seconds = static_cast<std::time_t>(nowMs / 1000LL);
    std::tm localTime{};
#if defined(_WIN32)
    localtime_s(&localTime, &seconds);
#else
    localtime_r(&seconds, &localTime);
#endif
    return localTime;
}

int localHourFromEpochMs(std::int64_t nowMs) {
    const auto localTime = localTimeFromEpochMs(nowMs);
    if (localTime.tm_hour < 0 || localTime.tm_hour > 23) {
        return 0;
    }
    return localTime.tm_hour;
}

int localTimeComponentFromEpochMs(std::int64_t nowMs, const std::string& component) {
    const auto localTime = localTimeFromEpochMs(nowMs);
    if (component == "dayofmonth" || component == "day") {
        return localTime.tm_mday;
    }
    if (component == "minute") {
        return localTime.tm_min;
    }
    if (component == "second") {
        return localTime.tm_sec;
    }
    if (component == "minuteofday") {
        return localTime.tm_hour * 60 + localTime.tm_min;
    }
    if (component == "weekday") {
        return localTime.tm_wday == 0 ? 7 : localTime.tm_wday;
    }
    return localTime.tm_hour;
}

int voltageQualityDayKey(std::int64_t minuteKey) {
    const auto localTime = localTimeFromEpochMs(minuteKey * 60000LL);
    const auto year = localTime.tm_year + 1900;
    const auto month = localTime.tm_mon + 1;
    return year * 10000 + month * 100 + localTime.tm_mday;
}

std::pair<double, double> voltageQualityLimits(double nominalVoltage) {
    if (std::abs(nominalVoltage - 220.0) < 0.5) {
        return std::make_pair(198.0, 235.4);
    }
    if (std::abs(nominalVoltage - 380.0) < 0.5) {
        return std::make_pair(353.4, 406.6);
    }
    throw std::runtime_error("voltageQualification nominal voltage must be 220V or 380V");
}

bool isFiniteNonZero(double value) {
    return std::isfinite(value) && value != 0.0;
}

double apparentPower(double p, double q) {
    return std::sqrt(p * p + q * q);
}

double powerFactor(double p, double s) {
    if (!isFiniteNonZero(s)) {
        return 0.0;
    }
    return std::abs(p) / s;
}

bool stringEnabled(const std::string& value) {
    std::string normalized;
    normalized.reserve(value.size());
    for (const auto ch : value) {
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    const auto first = std::find_if(normalized.begin(), normalized.end(), [](unsigned char ch) {
        return !std::isspace(ch);
    });
    const auto last = std::find_if(normalized.rbegin(), normalized.rend(), [](unsigned char ch) {
        return !std::isspace(ch);
    }).base();
    if (first >= last) {
        return false;
    }
    normalized = std::string(first, last);
    if (normalized == "true" || normalized == "yes" || normalized == "on") {
        return true;
    }
    if (normalized == "false" || normalized == "no" || normalized == "off" || normalized.empty()) {
        return false;
    }
    try {
        return std::stod(normalized) != 0.0;
    } catch (...) {
        return false;
    }
}

std::string jsonEscape(const std::string& value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (const auto ch : value) {
        switch (ch) {
            case '"':
                result += "\\\"";
                break;
            case '\\':
                result += "\\\\";
                break;
            case '\n':
                result += "\\n";
                break;
            case '\r':
                result += "\\r";
                break;
            case '\t':
                result += "\\t";
                break;
            default:
                result.push_back(ch);
                break;
        }
    }
    return result;
}

std::string scalarToString(const JsonValue& value) {
    if (value.isString()) {
        return value.asString();
    }
    if (value.isBool()) {
        return value.asBool() ? "true" : "false";
    }
    if (value.isNumber()) {
        const auto number = value.asNumber();
        const auto integer = static_cast<long long>(number);
        if (static_cast<double>(integer) == number) {
            return std::to_string(integer);
        }
        return std::to_string(number);
    }
    return "";
}

std::unordered_map<std::string, std::string> parseParams(const JsonObject& nodeObject) {
    std::unordered_map<std::string, std::string> params;
    const auto* paramsValue = findValue(nodeObject, "params");
    if (paramsValue == nullptr || paramsValue->isNull()) {
        return params;
    }

    const auto& paramsObject = paramsValue->asObject();
    for (const auto& entry : paramsObject.values) {
        if (entry.value->isObject() || entry.value->isArray()) {
            continue;
        }
        params[entry.key] = scalarToString(*entry.value);
    }

    const auto flattenNumberArray = [&](const std::string& name) {
        const auto* value = paramsValue->find(name);
        if (value == nullptr || value->isNull()) {
            return;
        }
        const auto& values = value->asArray().values;
        params[name + ".count"] = std::to_string(values.size());
        for (std::size_t i = 0; i < values.size(); ++i) {
            params[name + "." + std::to_string(i)] = scalarToString(*values[i]);
        }
    };
    const char* numberArrays[] = {
        "activeBaseIndexes", "reactiveBaseIndexes",
        "activeInputIndexes", "reactiveInputIndexes",
        "activeOutputIndexes", "reactiveOutputIndexes",
        "loadIndexes", "lowStateClearIndexes", "highStateClearIndexes",
        "inputIndexes", "nominalVoltages", "minuteAverageOutputIndexes",
        "enableMaskIndexes", "dispatchActiveIndexes", "dispatchReactiveIndexes"
    };
    for (const auto* name : numberArrays) {
        flattenNumberArray(name);
    }

    if (const auto* candidatesValue = paramsValue->find("candidates")) {
        const auto& candidates = candidatesValue->asArray().values;
        params["candidates.count"] = std::to_string(candidates.size());
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            const auto prefix = "candidates." + std::to_string(i) + ".";
            const auto& candidate = candidates[i]->asObject();
            const char* fields[] = {
                "name", "target", "merge", "direction", "enableIndex", "enableValue",
                "totalIndex", "defaultValue", "runOutputIndex"
            };
            for (const auto* field : fields) {
                if (const auto* value = findValue(candidate, field)) {
                    params[prefix + field] = scalarToString(*value);
                }
            }
            if (const auto* indexesValue = findValue(candidate, "indexes")) {
                const auto& indexes = indexesValue->asArray().values;
                params[prefix + "indexes.count"] = std::to_string(indexes.size());
                for (std::size_t j = 0; j < indexes.size(); ++j) {
                    params[prefix + "indexes." + std::to_string(j)] = scalarToString(*indexes[j]);
                }
            }
        }
    }

    if (const auto* overrideValue = paramsValue->find("override")) {
        const auto& overrideObject = overrideValue->asObject();
        const char* fields[] = {
            "enableIndex", "enableValue", "activeTotalIndex", "reactiveTotalIndex"
        };
        for (const auto* field : fields) {
            if (const auto* value = findValue(overrideObject, field)) {
                params[std::string("override.") + field] = scalarToString(*value);
            }
        }
    }

    if (const auto* mappingsValue = paramsValue->find("mappings")) {
        const auto& mappings = mappingsValue->asArray().values;
        params["mappings.count"] = std::to_string(mappings.size());
        for (std::size_t i = 0; i < mappings.size(); ++i) {
            const auto& mappingObject = mappings[i]->asObject();
            params["mappings." + std::to_string(i) + ".input"] =
                std::to_string(uint32Value(mappingObject, "input"));
            params["mappings." + std::to_string(i) + ".output"] =
                std::to_string(uint32Value(mappingObject, "output"));
        }
    }

    if (const auto* scheduleValue = paramsValue->find("scheduleCurve")) {
        const auto& schedule = scheduleValue->asArray().values;
        params["scheduleCurve.count"] = std::to_string(schedule.size());
        for (std::size_t i = 0; i < schedule.size(); ++i) {
            const auto& itemObject = schedule[i]->asObject();
            params["scheduleCurve." + std::to_string(i) + ".hour"] =
                std::to_string(uint32Value(itemObject, "hour", static_cast<std::uint32_t>(i)));
            if (const auto* power = findValue(itemObject, "power")) {
                params["scheduleCurve." + std::to_string(i) + ".power"] = scalarToString(*power);
            }
            if (const auto* soc = findValue(itemObject, "soc")) {
                params["scheduleCurve." + std::to_string(i) + ".soc"] = scalarToString(*soc);
            }
            if (const auto* mode = findValue(itemObject, "mode")) {
                params["scheduleCurve." + std::to_string(i) + ".mode"] = scalarToString(*mode);
            }
            if (const auto* chargePower = findValue(itemObject, "chargePower")) {
                params["scheduleCurve." + std::to_string(i) + ".chargePower"] = scalarToString(*chargePower);
            }
            if (const auto* dischargePower = findValue(itemObject, "dischargePower")) {
                params["scheduleCurve." + std::to_string(i) + ".dischargePower"] = scalarToString(*dischargePower);
            }
            if (const auto* targetSoc = findValue(itemObject, "targetSoc")) {
                params["scheduleCurve." + std::to_string(i) + ".targetSoc"] = scalarToString(*targetSoc);
            }
            const char* indexFields[] = {"powerIndex", "targetSocIndex", "modeIndex"};
            for (const auto* field : indexFields) {
                if (const auto* value = findValue(itemObject, field)) {
                    params["scheduleCurve." + std::to_string(i) + "." + field] = scalarToString(*value);
                }
            }
        }
    }

    if (const auto* inputsValue = paramsValue->find("inputs")) {
        const auto& inputs = inputsValue->asArray().values;
        params["inputs.count"] = std::to_string(inputs.size());
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto prefix = "inputs." + std::to_string(i) + ".";
            const auto& input = *inputs[i];
            if (input.isObject()) {
                const auto& inputObject = input.asObject();
                if (const auto* index = findValue(inputObject, "index")) {
                    params[prefix + "index"] = scalarToString(*index);
                }
                if (const auto* value = findValue(inputObject, "value")) {
                    params[prefix + "value"] = scalarToString(*value);
                }
                if (const auto* defaultValue = findValue(inputObject, "defaultValue")) {
                    params[prefix + "defaultValue"] = scalarToString(*defaultValue);
                }
            } else if (!input.isNull()) {
                params[prefix + "value"] = scalarToString(input);
            }
        }
    }

    if (const auto* conditionsValue = paramsValue->find("conditions")) {
        const auto& conditions = conditionsValue->asArray().values;
        params["conditions.count"] = std::to_string(conditions.size());
        for (std::size_t i = 0; i < conditions.size(); ++i) {
            const auto prefix = "conditions." + std::to_string(i) + ".";
            const auto& conditionObject = conditions[i]->asObject();
            const char* fields[] = {
                "index",
                "operator",
                "value",
                "valueIndex",
                "tolerance",
                "invert",
                "name"
            };
            for (const auto* field : fields) {
                if (const auto* value = findValue(conditionObject, field)) {
                    params[prefix + field] = scalarToString(*value);
                }
            }
        }
    }

    if (const auto* statesValue = paramsValue->find("states")) {
        const auto& states = statesValue->asArray().values;
        params["states.count"] = std::to_string(states.size());
        for (std::size_t i = 0; i < states.size(); ++i) {
            const auto prefix = "states." + std::to_string(i) + ".";
            const auto& stateObject = states[i]->asObject();
            if (const auto* id = findValue(stateObject, "id")) {
                params[prefix + "id"] = scalarToString(*id);
            }
            if (const auto* name = findValue(stateObject, "name")) {
                params[prefix + "name"] = scalarToString(*name);
            }
        }
    }

    if (const auto* transitionsValue = paramsValue->find("transitions")) {
        const auto& transitions = transitionsValue->asArray().values;
        params["transitions.count"] = std::to_string(transitions.size());
        for (std::size_t i = 0; i < transitions.size(); ++i) {
            const auto prefix = "transitions." + std::to_string(i) + ".";
            const auto& transitionObject = transitions[i]->asObject();
            const char* fields[] = {"from", "to", "name", "combine", "minDurationMs"};
            for (const auto* field : fields) {
                if (const auto* value = findValue(transitionObject, field)) {
                    params[prefix + field] = scalarToString(*value);
                }
            }
            if (const auto* transitionConditions = findValue(transitionObject, "conditions")) {
                const auto& conditions = transitionConditions->asArray().values;
                params[prefix + "conditions.count"] = std::to_string(conditions.size());
                for (std::size_t j = 0; j < conditions.size(); ++j) {
                    const auto conditionPrefix = prefix + "conditions." + std::to_string(j) + ".";
                    const auto& conditionObject = conditions[j]->asObject();
                    const char* conditionFields[] = {
                        "index", "operator", "value", "valueIndex", "tolerance", "invert", "name"
                    };
                    for (const auto* field : conditionFields) {
                        if (const auto* value = findValue(conditionObject, field)) {
                            params[conditionPrefix + field] = scalarToString(*value);
                        }
                    }
                }
            }
        }
    }

    return params;
}

bool isKnownFormulaOperation(const std::string& operation) {
    static const std::set<std::string> known = {
        "add",
        "sum",
        "subtract",
        "multiply",
        "divide",
        "safedivide",
        "min",
        "max",
        "average",
        "abs",
        "negate",
        "square",
        "sqrt",
        "acos",
        "tan",
        "sin",
        "cos",
        "clamp"
    };
    return known.find(normalizedToken(operation)) != known.end();
}

bool isKnownSwitchOperator(const std::string& operation) {
    static const std::set<std::string> known = {
        "gt", ">",
        "gte", ">=",
        "lt", "<",
        "lte", "<=",
        "eq", "==",
        "ne", "!="
    };
    return known.find(normalizedToken(operation)) != known.end();
}

bool evaluateComparison(double left, double right, const std::string& operation, double tolerance) {
    const auto normalized = normalizedToken(operation);
    if (normalized == "gt" || normalized == ">") {
        return left > right;
    }
    if (normalized == "gte" || normalized == ">=") {
        return left >= right;
    }
    if (normalized == "lt" || normalized == "<") {
        return left < right;
    }
    if (normalized == "lte" || normalized == "<=") {
        return left <= right;
    }
    if (normalized == "eq" || normalized == "==") {
        return std::abs(left - right) <= tolerance;
    }
    if (normalized == "ne" || normalized == "!=") {
        return std::abs(left - right) > tolerance;
    }
    throw std::runtime_error("unsupported comparison operator");
}

bool hasParam(const GraphEmsNodeConfig& node, const std::string& key) {
    const auto it = node.params.find(key);
    return it != node.params.end() && !it->second.empty();
}

void validatePositiveIndex(const GraphEmsNodeConfig& node, const std::string& key) {
    const auto it = node.params.find(key);
    if (it == node.params.end() || it->second.empty()) {
        return;
    }
    try {
        std::size_t consumed = 0;
        const auto value = std::stoll(it->second, &consumed);
        if (consumed != it->second.size() || value <= 0 ||
            static_cast<unsigned long long>(value) > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error("out of range");
        }
    } catch (...) {
        throw std::runtime_error("generic node " + key + " must be a positive uint32 index");
    }
}

void validateIndexArray(
    const GraphEmsNodeConfig& node,
    const std::string& key,
    std::size_t minCount = 1,
    std::size_t maxCount = 16
) {
    const auto count = paramCount(node, key);
    if (count < minCount || count > maxCount) {
        throw std::runtime_error(key + " requires " + std::to_string(minCount) + " to " +
            std::to_string(maxCount) + " indexes");
    }
    for (std::size_t i = 0; i < count; ++i) {
        validatePositiveIndex(node, key + "." + std::to_string(i));
    }
}

const char* const policyDiagnostics[] = {
    "activeOutput", "versionOutput", "inferenceUsOutput", "clipDeltaKwOutput",
    "fallbackReasonOutput", "rollbackReasonOutput"
};

const char* const policyActions[] = {
    "commandAOutput", "commandBOutput", "commandCOutput",
    "controlPermitOutput", "startEligibleOutput", "stopRequestOutput"
};

bool controlledPolicy(const GraphEmsNodeConfig& node) {
    const auto mode=node.params.find("mode");
    return mode!=node.params.end() && mode->second=="controlled";
}

void validateGenericNode(const GraphEmsNodeConfig& node,const GraphEmsConfig& config) {
    if (node.type == "policyModel") {
        const auto mode = node.params.find("mode");
        if (mode != node.params.end() && mode->second != "shadow" && !controlledPolicy(node))
            throw std::runtime_error("policyModel mode must be shadow or controlled");
        const bool site = node.params.count("siteInputs.count") != 0;
        if (site) {
            if (node.params.count("featureIndexes.count") ||
                !paramIndex(node, "bindingVersion") || node.params.at("siteId").empty() ||
                node.params.at("siteContract") != "ABC-import-charge-kW-kvar-kVA-V-A-percent-auxA-v1")
                throw std::runtime_error("invalid siteInputs binding");
            validateIndexArray(node, "siteInputs", SitePointCount, SitePointCount);
        } else {
            const auto rated = paramDouble(node, "ratedKw");
            if (!rated || !std::isfinite(*rated) || *rated <= 0)
                throw std::runtime_error("policyModel requires positive ratedKw");
            validateIndexArray(node, "featureIndexes", 48, 48);
        }
        std::set<std::uint32_t> outputs;
        for (const auto* key : policyDiagnostics) {
            validatePositiveIndex(node, key);
            if (!paramIndex(node, key) || !outputs.insert(paramIndex(node, key)).second)
                throw std::runtime_error("policyModel requires six distinct diagnostic outputs");
        }
        for (const auto* key:policyActions) {
            if (controlledPolicy(node)) {
                validatePositiveIndex(node,key);
                if (!site || !paramIndex(node,key) || !outputs.insert(paramIndex(node,key)).second)
                    throw std::runtime_error("controlled policy requires six unique site outputs");
            } else if (hasParam(node,key)) throw std::runtime_error("shadow policy cannot expose actions");
        }
        if (hasParam(node,"operatorPauseIndex")!=hasParam(node,"operatorRemotePermitIndex"))
            throw std::runtime_error("policy pause requires a device remote permit point");
        for (auto key:{"manualResetIndex","operatorPauseIndex","operatorRemotePermitIndex"}) {
            if (!hasParam(node,key)) continue;
            validatePositiveIndex(node,key);
            if (!site || !paramIndex(node,key) || !outputs.insert(paramIndex(node,key)).second)
                throw std::runtime_error("invalid policy operator point");
        }
        for (auto index : paramIndexes(node, site ? "siteInputs" : "featureIndexes"))
            if (!index || outputs.count(index)) throw std::runtime_error("invalid policyModel input");
        return;
    }
    if (node.type == "gridReserve") {
        for (const auto* key : {"modeIndex", "socIndex", "gridConnectedIndex", "safetyPermitIndex",
                               "chargePermitIndex", "paOutput", "pbOutput", "pcOutput", "statusOutput",
                               "standbyOutput"}) {
            if (!hasParam(node, key)) throw std::runtime_error(std::string("gridReserve requires ") + key);
            validatePositiveIndex(node, key);
        }
        for (const auto* key : {"fullIndex", "phasePowerIndex"}) validatePositiveIndex(node, key);
        std::set<std::uint32_t> outputs;
        for (const auto* key : {"paOutput", "pbOutput", "pcOutput", "statusOutput", "standbyOutput"}) {
            if (!outputs.insert(paramIndex(node, key)).second)
                throw std::runtime_error("gridReserve output indexes must be distinct");
        }
        for (const auto* key : {"modeIndex", "socIndex", "gridConnectedIndex", "safetyPermitIndex",
                               "chargePermitIndex", "fullIndex", "phasePowerIndex"}) {
            if (hasParam(node, key) && outputs.count(paramIndex(node, key)))
                throw std::runtime_error("gridReserve inputs must not overlap outputs");
        }
        const auto lower = paramDouble(node, "restartSoc").value_or(99.0);
        const auto upper = paramDouble(node, "fullSoc").value_or(100.0);
        const auto limit = paramDouble(node, "maxPhaseKw").value_or(0.0);
        const auto power = paramDouble(node, "phasePowerKw").value_or(1.0);
        if (!std::isfinite(lower) || !std::isfinite(upper) || lower < 0 || lower >= upper || upper > 100 ||
            !std::isfinite(limit) || limit <= 0 || !std::isfinite(power) || power <= 0 || power > limit)
            throw std::runtime_error("gridReserve invalid SOC thresholds or phase rating");
        const auto mode = paramDouble(node, "reserveMode").value_or(3.0);
        if (!std::isfinite(mode) || mode < 1 || std::floor(mode) != mode)
            throw std::runtime_error("gridReserve invalid reserveMode");
    }
    if (node.type == "flexiblePhaseBalance") {
        static const char* requiredIndexes[] = {
            "phaseAIndex", "phaseBIndex", "phaseCIndex",
            "paOutput", "pbOutput", "pcOutput", "modeOutput", "runOutput"
        };
        for (const auto* key : requiredIndexes) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("flexiblePhaseBalance ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }

        static const char* optionalIndexes[] = {
            "pcsMaxChargeKwIndex", "pcsMaxChargeKwAIndex", "pcsMaxChargeKwBIndex", "pcsMaxChargeKwCIndex",
            "pcsMaxDischargeKwIndex", "pcsMaxDischargeKwAIndex", "pcsMaxDischargeKwBIndex", "pcsMaxDischargeKwCIndex",
            "allowedSpreadKwIndex", "allowedSpreadPercentIndex",
            "batteryMaxChargeKwIndex", "batteryMaxDischargeKwIndex", "socIndex",
            "pcsTransferPaOutput", "pcsTransferPbOutput", "pcsTransferPcOutput",
            "batteryAssistPaOutput", "batteryAssistPbOutput", "batteryAssistPcOutput",
            "inputSpreadOutput", "pcsOnlySpreadOutput", "finalSpreadOutput",
            "unservedSpreadOutput", "batteryNetPowerOutput", "targetGridPhasePowerOutput"
        };
        for (const auto* key : optionalIndexes) {
            validatePositiveIndex(node, key);
        }

        const auto hasSource = [&](const std::string& base, const char* phase) {
            return hasParam(node, base) || hasParam(node, base + "Index") ||
                hasParam(node, base + phase) || hasParam(node, base + phase + "Index");
        };
        const char* phases[] = {"A", "B", "C"};
        for (const auto* phase : phases) {
            if (!hasSource("pcsMaxChargeKw", phase) || !hasSource("pcsMaxDischargeKw", phase)) {
                throw std::runtime_error(
                    std::string("flexiblePhaseBalance PCS charge/discharge limit is missing for phase ") + phase
                );
            }
        }
        const bool hasAllowedKw = hasParam(node, "allowedSpreadKw") || hasParam(node, "allowedSpreadKwIndex");
        const bool hasAllowedPercent = hasParam(node, "allowedSpreadPercent") ||
            hasParam(node, "allowedSpreadPercentIndex");
        if (hasAllowedKw == hasAllowedPercent) {
            throw std::runtime_error(
                "flexiblePhaseBalance requires exactly one allowedSpreadKw or allowedSpreadPercent source"
            );
        }

        static const char* nonNegativeValues[] = {
            "pcsMaxChargeKw", "pcsMaxChargeKwA", "pcsMaxChargeKwB", "pcsMaxChargeKwC",
            "pcsMaxDischargeKw", "pcsMaxDischargeKwA", "pcsMaxDischargeKwB", "pcsMaxDischargeKwC",
            "allowedSpreadKw", "allowedSpreadPercent", "batteryMaxChargeKw", "batteryMaxDischargeKw"
        };
        for (const auto* key : nonNegativeValues) {
            const auto value = paramDouble(node, key);
            if (value && (!std::isfinite(*value) || *value < 0.0)) {
                throw std::runtime_error(std::string("flexiblePhaseBalance ") + key + " must be non-negative");
            }
        }
        const double commandSign = paramDouble(node, "commandSign").value_or(1.0);
        if (std::abs(std::abs(commandSign) - 1.0) > 1e-9) {
            throw std::runtime_error("flexiblePhaseBalance commandSign must be 1 or -1");
        }
        const double socMin = paramDouble(node, "socMin").value_or(0.0);
        const double socMax = paramDouble(node, "socMax").value_or(100.0);
        if (!std::isfinite(socMin) || !std::isfinite(socMax) || socMin < 0.0 || socMax > 100.0 ||
            socMin >= socMax) {
            throw std::runtime_error("flexiblePhaseBalance SOC range must satisfy 0 <= socMin < socMax <= 100");
        }
        return;
    }

    if (node.type == "timeSource") {
        const auto component = normalizedToken(
            node.params.count("component") ? node.params.at("component") : "hour"
        );
        static const std::set<std::string> supportedComponents = {
            "dayofmonth", "day", "hour", "minute", "second", "minuteofday", "weekday"
        };
        if (supportedComponents.find(component) == supportedComponents.end()) {
            throw std::runtime_error(
                "timeSource component must be dayOfMonth, hour, minute, second, minuteOfDay, or weekday"
            );
        }
        if (!hasParam(node, "outputIndex")) {
            throw std::runtime_error("timeSource outputIndex is required");
        }
        validatePositiveIndex(node, "outputIndex");
        return;
    }

    if (node.type == "formula") {
        const auto operationIt = node.params.find("operation");
        if (operationIt == node.params.end() || !isKnownFormulaOperation(operationIt->second)) {
            throw std::runtime_error("formula node has unsupported operation");
        }
        const auto count = paramCount(node, "inputs");
        if (count == 0) {
            throw std::runtime_error("formula node requires inputs");
        }
        const auto operation = normalizedToken(operationIt->second);
        if ((operation == "abs" || operation == "negate" || operation == "square" ||
             operation == "sqrt" || operation == "acos" || operation == "tan" ||
             operation == "sin" || operation == "cos" || operation == "clamp") && count != 1) {
            throw std::runtime_error("formula unary operation requires exactly one input");
        }
        if ((operation == "subtract" || operation == "divide" || operation == "safedivide") && count < 2) {
            throw std::runtime_error("formula operation requires at least two inputs");
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto prefix = "inputs." + std::to_string(i) + ".";
            const auto hasIndex = hasParam(node, prefix + "index");
            const auto hasValue = hasParam(node, prefix + "value");
            if (hasIndex == hasValue) {
                throw std::runtime_error("formula input requires exactly one index or value");
            }
            validatePositiveIndex(node, prefix + "index");
        }
        if (operation == "clamp") {
            const auto hasLower = hasParam(node, "lower") != hasParam(node, "lowerIndex");
            const auto hasUpper = hasParam(node, "upper") != hasParam(node, "upperIndex");
            if (!hasLower || !hasUpper) {
                throw std::runtime_error("formula clamp requires lower and upper bounds");
            }
            validatePositiveIndex(node, "lowerIndex");
            validatePositiveIndex(node, "upperIndex");
        }
        if (!hasParam(node, "outputIndex")) {
            throw std::runtime_error("formula node outputIndex is required");
        }
        validatePositiveIndex(node, "outputIndex");
        return;
    }

    if (node.type == "voltageQualification") {
        validateIndexArray(node, "inputIndexes", 1, 16);
        validateIndexArray(node, "minuteAverageOutputIndexes", 1, 16);
        const auto inputCount = paramCount(node, "inputIndexes");
        if (paramCount(node, "nominalVoltages") != inputCount ||
            paramCount(node, "minuteAverageOutputIndexes") != inputCount) {
            throw std::runtime_error(
                "voltageQualification inputIndexes, nominalVoltages, and minuteAverageOutputIndexes must have equal counts"
            );
        }
        for (std::size_t i = 0; i < inputCount; ++i) {
            const auto nominal = paramDouble(node, "nominalVoltages." + std::to_string(i));
            if (!nominal || !std::isfinite(*nominal)) {
                throw std::runtime_error("voltageQualification nominalVoltages must be finite numbers");
            }
            voltageQualityLimits(*nominal);
        }
        const auto sampleIntervalMs = paramDouble(node, "sampleIntervalMs").value_or(200.0);
        if (!std::isfinite(sampleIntervalMs) || sampleIntervalMs != 200.0) {
            throw std::runtime_error("voltageQualification sampleIntervalMs must be 200 for GB/T 12325 statistics");
        }
        const auto minimumCoverage = paramDouble(node, "minimumCoveragePercent").value_or(90.0);
        if (!std::isfinite(minimumCoverage) || minimumCoverage <= 0.0 || minimumCoverage > 100.0) {
            throw std::runtime_error("voltageQualification minimumCoveragePercent must be in (0, 100]");
        }
        const auto passThreshold = paramDouble(node, "passThresholdPercent").value_or(95.0);
        if (!std::isfinite(passThreshold) || passThreshold < 0.0 || passThreshold > 100.0) {
            throw std::runtime_error("voltageQualification passThresholdPercent must be in [0, 100]");
        }

        static const char* scalarOutputs[] = {
            "minuteStatusOutputIndex", "minuteSampleCoverageOutputIndex",
            "dayKeyOutputIndex", "dayMonitoredMinutesOutputIndex",
            "dayOverlimitMinutesOutputIndex", "dayInvalidMinutesOutputIndex",
            "dayQualifiedRateOutputIndex", "dayAvailabilityRateOutputIndex",
            "dayPassOutputIndex", "completedDayKeyOutputIndex",
            "completedDayMonitoredMinutesOutputIndex", "completedDayOverlimitMinutesOutputIndex",
            "completedDayInvalidMinutesOutputIndex", "completedDayQualifiedRateOutputIndex",
            "completedDayAvailabilityRateOutputIndex", "completedDayPassOutputIndex"
        };
        std::set<std::uint32_t> outputIndexes;
        for (const auto index : paramIndexes(node, "minuteAverageOutputIndexes")) {
            if (!outputIndexes.insert(index).second) {
                throw std::runtime_error("voltageQualification output indexes must be unique");
            }
        }
        for (const auto* key : scalarOutputs) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("voltageQualification ") + key + " is required");
            }
            validatePositiveIndex(node, key);
            if (!outputIndexes.insert(paramIndex(node, key)).second) {
                throw std::runtime_error("voltageQualification output indexes must be unique");
            }
        }
        for (const auto input : paramIndexes(node, "inputIndexes")) {
            if (outputIndexes.find(input) != outputIndexes.end()) {
                throw std::runtime_error("voltageQualification input and output indexes must differ");
            }
        }
        return;
    }

    if (node.type == "windowAggregate") {
        if (!hasParam(node, "inputIndex") || !hasParam(node, "outputIndex")) {
            throw std::runtime_error("windowAggregate inputIndex and outputIndex are required");
        }
        validatePositiveIndex(node, "inputIndex");
        validatePositiveIndex(node, "outputIndex");
        if (paramIndex(node, "inputIndex") == paramIndex(node, "outputIndex")) {
            throw std::runtime_error("windowAggregate inputIndex and outputIndex must differ");
        }
        const auto operationIt = node.params.find("operation");
        const auto operation = operationIt == node.params.end() ? std::string("average") : normalizedToken(operationIt->second);
        if (operation != "average" && operation != "sum" && operation != "min" && operation != "max") {
            throw std::runtime_error("windowAggregate has unsupported operation");
        }
        if (hasParam(node, "windowSize") && hasParam(node, "windowSizeIndex")) {
            throw std::runtime_error("windowAggregate requires only one window size source");
        }
        validatePositiveIndex(node, "windowSizeIndex");
        const auto windowSize = paramDouble(node, "windowSize").value_or(10.0);
        if (!std::isfinite(windowSize) || windowSize < 1.0 || windowSize > 4096.0 || std::floor(windowSize) != windowSize) {
            throw std::runtime_error("windowAggregate windowSize must be an integer from 1 to 4096");
        }
        return;
    }

    if (node.type == "scheduleSelect") {
        const auto count = paramCount(node, "scheduleCurve");
        if (count == 0 || count > 24) {
            throw std::runtime_error("scheduleSelect requires 1 to 24 schedule entries");
        }
        std::set<int> hours;
        for (std::size_t i = 0; i < count; ++i) {
            const auto prefix = "scheduleCurve." + std::to_string(i) + ".";
            const auto hour = paramDouble(node, prefix + "hour");
            if (!hour || !std::isfinite(*hour) || *hour < 0.0 || *hour > 23.0 || std::floor(*hour) != *hour) {
                throw std::runtime_error("scheduleSelect hour must be an integer from 0 to 23");
            }
            if (!hours.insert(static_cast<int>(*hour)).second) {
                throw std::runtime_error("scheduleSelect hours must be unique");
            }
            const char* values[] = {"power", "targetSoc", "soc", "mode"};
            for (const auto* field : values) {
                const auto value = paramDouble(node, prefix + field);
                if (value && !std::isfinite(*value)) {
                    throw std::runtime_error(std::string("scheduleSelect ") + field + " must be finite");
                }
            }
            validatePositiveIndex(node, prefix + "powerIndex");
            validatePositiveIndex(node, prefix + "targetSocIndex");
            validatePositiveIndex(node, prefix + "modeIndex");
        }
        const bool hasPowerOutput = hasParam(node, "powerOutputIndex");
        const bool hasSocOutput = hasParam(node, "socOutputIndex");
        const bool hasModeOutput = hasParam(node, "modeOutputIndex");
        const bool hasEnableOutput = hasParam(node, "enableOutputIndex");
        if (!hasPowerOutput && !hasSocOutput && !hasModeOutput && !hasEnableOutput) {
            throw std::runtime_error("scheduleSelect requires at least one output index");
        }
        validatePositiveIndex(node, "powerOutputIndex");
        validatePositiveIndex(node, "socOutputIndex");
        validatePositiveIndex(node, "modeOutputIndex");
        validatePositiveIndex(node, "enableOutputIndex");
        const auto enableMaskCount = paramCount(node, "enableMaskIndexes");
        if (enableMaskCount > 2) {
            throw std::runtime_error("scheduleSelect supports at most two 16-bit enable masks");
        }
        if (enableMaskCount > 0) {
            validateIndexArray(node, "enableMaskIndexes");
            if (!hasEnableOutput) {
                throw std::runtime_error("scheduleSelect enable masks require enableOutputIndex");
            }
        }
        return;
    }

    if (node.type == "clusterDispatch") {
        const char* requiredInputs[] = {
            "enableIndex", "roleIndex", "quorumIndex", "dispatchValidIndex",
            "dispatchReasonIndex", "stationStrategyActiveIndex"
        };
        const char* requiredOutputs[] = {
            "validOutputIndex", "stationLeaderOutputIndex", "reasonOutputIndex"
        };
        for (const auto* key : requiredInputs) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("clusterDispatch ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }
        for (const auto* key : requiredOutputs) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("clusterDispatch ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }
        validateIndexArray(node, "dispatchActiveIndexes", 3, 3);
        validateIndexArray(node, "dispatchReactiveIndexes", 3, 3);
        validateIndexArray(node, "activeOutputIndexes", 3, 3);
        validateIndexArray(node, "reactiveOutputIndexes", 3, 3);

        std::set<std::uint32_t> inputs;
        std::set<std::uint32_t> outputs;
        const auto addInput = [&](std::uint32_t index) {
            if (index == 0) {
                throw std::runtime_error("clusterDispatch input indexes must be positive");
            }
            if (!inputs.insert(index).second) {
                throw std::runtime_error("clusterDispatch input indexes must be unique");
            }
        };
        for (const auto* key : requiredInputs) addInput(paramIndex(node, key));
        for (const auto index : paramIndexes(node, "dispatchActiveIndexes")) addInput(index);
        for (const auto index : paramIndexes(node, "dispatchReactiveIndexes")) addInput(index);
        for (const auto* key : requiredOutputs) {
            if (!outputs.insert(paramIndex(node, key)).second) {
                throw std::runtime_error("clusterDispatch output indexes must be unique");
            }
        }
        for (const auto index : paramIndexes(node, "activeOutputIndexes")) {
            if (index == 0) {
                throw std::runtime_error("clusterDispatch output indexes must be positive");
            }
            if (!outputs.insert(index).second) {
                throw std::runtime_error("clusterDispatch output indexes must be unique");
            }
        }
        for (const auto index : paramIndexes(node, "reactiveOutputIndexes")) {
            if (index == 0) {
                throw std::runtime_error("clusterDispatch output indexes must be positive");
            }
            if (!outputs.insert(index).second) {
                throw std::runtime_error("clusterDispatch output indexes must be unique");
            }
        }
        for (const auto index : outputs) {
            if (inputs.find(index) != inputs.end()) {
                throw std::runtime_error("clusterDispatch input and output indexes must differ");
            }
        }
        const auto maxTargetAgeMs = paramDouble(node, "maxTargetAgeMs").value_or(3000.0);
        if (!std::isfinite(maxTargetAgeMs) || maxTargetAgeMs < 100.0 ||
            maxTargetAgeMs > 60000.0 || std::floor(maxTargetAgeMs) != maxTargetAgeMs) {
            throw std::runtime_error("clusterDispatch maxTargetAgeMs must be an integer from 100 to 60000");
        }
        const auto sign = node.params.find("commandSign");
        if (sign == node.params.end() || (sign->second != "1" && sign->second != "-1"))
            throw std::runtime_error("clusterDispatch commandSign must be explicitly set to 1 or -1");
        return;
    }

    if (node.type == "phaseArbiter") {
        validateIndexArray(node, "activeOutputIndexes");
        validateIndexArray(node, "reactiveOutputIndexes");
        const auto phaseCount = paramCount(node, "activeOutputIndexes");
        if (paramCount(node, "reactiveOutputIndexes") != phaseCount) {
            throw std::runtime_error("phaseArbiter active/reactive output counts must match");
        }
        const auto validateOptionalPhases = [&](const std::string& key) {
            const auto count = paramCount(node, key);
            if (count == 0) {
                return;
            }
            validateIndexArray(node, key);
            if (count != phaseCount) {
                throw std::runtime_error("phaseArbiter " + key + " count must match outputs");
            }
        };
        validateOptionalPhases("activeBaseIndexes");
        validateOptionalPhases("reactiveBaseIndexes");
        const auto candidateCount = paramCount(node, "candidates");
        if (candidateCount > 64) {
            throw std::runtime_error("phaseArbiter supports at most 64 candidates");
        }
        static const std::set<std::string> targets = {"active", "reactive"};
        static const std::set<std::string> merges = {"max", "min", "add", "override", "stronger"};
        static const std::set<std::string> directions = {"any", "positive", "negative"};
        for (std::size_t i = 0; i < candidateCount; ++i) {
            const auto prefix = "candidates." + std::to_string(i) + ".";
            const auto target = normalizedToken(node.params.count(prefix + "target") ? node.params.at(prefix + "target") : "active");
            const auto merge = normalizedToken(node.params.count(prefix + "merge") ? node.params.at(prefix + "merge") : "stronger");
            const auto direction = normalizedToken(node.params.count(prefix + "direction") ? node.params.at(prefix + "direction") : "any");
            if (targets.find(target) == targets.end() || merges.find(merge) == merges.end() || directions.find(direction) == directions.end()) {
                throw std::runtime_error("phaseArbiter candidate has unsupported target, merge or direction");
            }
            validatePositiveIndex(node, prefix + "enableIndex");
            validatePositiveIndex(node, prefix + "totalIndex");
            validatePositiveIndex(node, prefix + "runOutputIndex");
            const auto indexesCount = paramCount(node, prefix + "indexes");
            const bool hasTotal = hasParam(node, prefix + "totalIndex");
            if (hasTotal == (indexesCount > 0)) {
                throw std::runtime_error("phaseArbiter candidate requires one totalIndex or indexes array");
            }
            if (indexesCount > 0) {
                validateIndexArray(node, prefix + "indexes");
                if (indexesCount != phaseCount) {
                    throw std::runtime_error("phaseArbiter candidate index count must match outputs");
                }
            }
        }
        validatePositiveIndex(node, "override.enableIndex");
        validatePositiveIndex(node, "override.activeTotalIndex");
        validatePositiveIndex(node, "override.reactiveTotalIndex");
        return;
    }

    if (node.type == "powerConstraint") {
        validateIndexArray(node, "activeInputIndexes");
        validateIndexArray(node, "reactiveInputIndexes");
        validateIndexArray(node, "activeOutputIndexes");
        validateIndexArray(node, "reactiveOutputIndexes");
        const auto phaseCount = paramCount(node, "activeInputIndexes");
        if (paramCount(node, "reactiveInputIndexes") != phaseCount ||
            paramCount(node, "activeOutputIndexes") != phaseCount ||
            paramCount(node, "reactiveOutputIndexes") != phaseCount) {
            throw std::runtime_error("powerConstraint input/output phase counts must match");
        }
        if (paramCount(node, "loadIndexes") > 0) {
            validateIndexArray(node, "loadIndexes");
            if (paramCount(node, "loadIndexes") != phaseCount) {
                throw std::runtime_error("powerConstraint loadIndexes count must match phases");
            }
        }
        const char* optionalIndexes[] = {
            "positiveLimitEnableIndex", "positiveLimitIndex",
            "negativeLimitEnableIndex", "negativeLimitIndex",
            "reserveEnableIndex", "reserveMarginIndex", "reserveRunOutputIndex",
            "activeAbsLimitIndex", "reactiveAbsLimitIndex", "apparentTotalLimitIndex",
            "positiveTotalLimitIndex", "negativeTotalLimitIndex",
            "stateIndex", "stateUpperIndex", "stateLowerIndex",
            "requestedActiveTotalOutputIndex", "requestedReactiveTotalOutputIndex",
            "deliveredActiveTotalOutputIndex", "deliveredReactiveTotalOutputIndex",
            "unservedActiveTotalOutputIndex", "unservedReactiveTotalOutputIndex",
            "limitationFlagsOutputIndex"
        };
        for (const auto* key : optionalIndexes) {
            validatePositiveIndex(node, key);
        }
        const auto validateClearIndexes = [&](const std::string& key) {
            const auto count = paramCount(node, key);
            if (count > 32) {
                throw std::runtime_error("powerConstraint " + key + " supports at most 32 indexes");
            }
            for (std::size_t i = 0; i < count; ++i) {
                validatePositiveIndex(node, key + "." + std::to_string(i));
            }
        };
        validateClearIndexes("lowStateClearIndexes");
        validateClearIndexes("highStateClearIndexes");
        const auto validateOptionalPhaseOutputs = [&](const std::string& key) {
            const auto count = paramCount(node, key);
            if (count == 0) return;
            validateIndexArray(node, key);
            if (count != phaseCount) {
                throw std::runtime_error("powerConstraint " + key + " count must match phases");
            }
        };
        validateOptionalPhaseOutputs("unservedActiveOutputIndexes");
        validateOptionalPhaseOutputs("unservedReactiveOutputIndexes");
        if (hasParam(node, "pqPriority")) {
            const auto priority = normalizedToken(node.params.at("pqPriority"));
            if (priority != "activepowerfirst" && priority != "reactivepowerfirst" && priority != "proportional") {
                throw std::runtime_error("powerConstraint pqPriority is unsupported");
            }
        }
        return;
    }

    if (node.type == "switch") {
        const auto hasConditionIndex = hasParam(node, "conditionIndex");
        validatePositiveIndex(node, "conditionIndex");
        if (!hasConditionIndex) {
            const auto operationIt = node.params.find("operator");
            if (operationIt == node.params.end() || !isKnownSwitchOperator(operationIt->second)) {
                throw std::runtime_error("switch node has unsupported operator");
            }
            if (hasParam(node, "leftIndex") == hasParam(node, "leftValue") ||
                hasParam(node, "rightIndex") == hasParam(node, "rightValue")) {
                throw std::runtime_error("switch comparison requires left and right operands");
            }
            validatePositiveIndex(node, "leftIndex");
            validatePositiveIndex(node, "rightIndex");
        }
        if (hasParam(node, "trueIndex") == hasParam(node, "trueValue") ||
            hasParam(node, "falseIndex") == hasParam(node, "falseValue")) {
            throw std::runtime_error("switch node requires true and false values");
        }
        validatePositiveIndex(node, "trueIndex");
        validatePositiveIndex(node, "falseIndex");
        if (!hasParam(node, "outputIndex")) {
            throw std::runtime_error("switch node outputIndex is required");
        }
        validatePositiveIndex(node, "outputIndex");
        return;
    }

    if (node.type == "controlGate") {
        const auto combineIt = node.params.find("combine");
        const auto combine = combineIt == node.params.end() ? std::string("all") : normalizedToken(combineIt->second);
        if (combine != "all" && combine != "any") {
            throw std::runtime_error("controlGate combine must be all or any");
        }
        const auto count = paramCount(node, "conditions");
        if (count == 0 || count > 64) {
            throw std::runtime_error("controlGate requires 1 to 64 conditions");
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto prefix = "conditions." + std::to_string(i) + ".";
            if (!hasParam(node, prefix + "index")) {
                throw std::runtime_error("controlGate condition index is required");
            }
            validatePositiveIndex(node, prefix + "index");
            const auto operationIt = node.params.find(prefix + "operator");
            if (operationIt == node.params.end() || !isKnownSwitchOperator(operationIt->second)) {
                throw std::runtime_error("controlGate condition has unsupported operator");
            }
            if (hasParam(node, prefix + "value") == hasParam(node, prefix + "valueIndex")) {
                throw std::runtime_error("controlGate condition requires one value or valueIndex");
            }
            validatePositiveIndex(node, prefix + "valueIndex");
            if (const auto tolerance = paramDouble(node, prefix + "tolerance")) {
                if (!std::isfinite(*tolerance) || *tolerance < 0.0) {
                    throw std::runtime_error("controlGate tolerance must be a non-negative number");
                }
            }
        }
        if (!hasParam(node, "outputIndex")) {
            throw std::runtime_error("controlGate outputIndex is required");
        }
        validatePositiveIndex(node, "outputIndex");
        return;
    }

    if (node.type == "manualRecovery" || node.type == "feedbackRecovery") {
        std::set<std::uint32_t> indexes;
        for (const auto* key : {"healthyIndex", "faultIndex", "permitIndex", "stoppedIndex",
                                "resetIndex", "startIndex", "outputIndex", "stateOutputIndex", "reasonOutputIndex"}) {
            if (!hasParam(node, key)) throw std::runtime_error(std::string("manualRecovery requires ") + key);
            validatePositiveIndex(node, key);
            if (!indexes.insert(paramIndex(node, key)).second)
                throw std::runtime_error("manualRecovery roles must use distinct indexes");
        }
        for (const auto* key : {"maxInputAgeMs", "maxGapMs"}) {
            const auto value = paramDouble(node, key);
            if (!value || !std::isfinite(*value) || std::floor(*value) != *value || *value < 1 || *value > 60000)
                throw std::runtime_error(std::string("manualRecovery ") + key + " must be an integer from 1 to 60000");
        }
        if (node.type == "feedbackRecovery") {
            if (!paramBool(node, "sameDirection", false))
                throw std::runtime_error("feedbackRecovery requires explicit sameDirection confirmation");
            for (const auto* key : {"requestIndex", "readbackIndex", "feedbackIndex"}) {
                if (!hasParam(node, key)) throw std::runtime_error(std::string("feedbackRecovery requires ") + key);
                validatePositiveIndex(node, key);
                if (!indexes.insert(paramIndex(node, key)).second)
                    throw std::runtime_error("feedbackRecovery roles must use distinct indexes");
            }
            for (const auto* key : {"requestTolerance", "feedbackTolerance", "stoppedTolerance"}) {
                const auto value = paramDouble(node, key);
                if (!value || !std::isfinite(*value) || *value < 0)
                    throw std::runtime_error(std::string("feedbackRecovery requires nonnegative ") + key);
            }
            for (const auto* key : {"requestTimeoutMs", "feedbackTimeoutMs", "stableMs"}) {
                const auto value = paramDouble(node, key);
                const double minimum = std::string(key) == "stableMs" ? 0 : 1;
                if (!value || !std::isfinite(*value) || std::floor(*value) != *value || *value < minimum || *value > 60000)
                    throw std::runtime_error(std::string("feedbackRecovery invalid ") + key);
            }
            if (paramDouble(node, "stableMs").value() >= std::min(paramDouble(node, "requestTimeoutMs").value(),
                    paramDouble(node, "feedbackTimeoutMs").value()))
                throw std::runtime_error("feedbackRecovery stableMs must be shorter than both timeouts");
        }
        if (hasParam(node, "optionalProfileKey") || hasParam(node, "profileDisabledKey"))
            throw std::runtime_error("manualRecovery cannot be bypassed by profile switches");
        return;
    }

    if (node.type == "feedbackVerify") {
        const char* requiredIndexes[] = {"targetIndex", "feedbackIndex", "outputIndex"};
        for (const auto* key : requiredIndexes) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("feedbackVerify ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }
        const auto tolerance = paramDouble(node, "tolerance").value_or(0.0);
        const auto targetChangeTolerance = paramDouble(node, "targetChangeTolerance").value_or(1e-9);
        const auto timeoutMs = paramDouble(node, "timeoutMs").value_or(5000.0);
        if (!std::isfinite(tolerance) || tolerance < 0.0) {
            throw std::runtime_error("feedbackVerify tolerance must be a non-negative number");
        }
        if (!std::isfinite(targetChangeTolerance) || targetChangeTolerance < 0.0) {
            throw std::runtime_error("feedbackVerify targetChangeTolerance must be a non-negative number");
        }
        if (!std::isfinite(timeoutMs) || timeoutMs < 1.0 || timeoutMs > 86400000.0 ||
            std::floor(timeoutMs) != timeoutMs) {
            throw std::runtime_error("feedbackVerify timeoutMs must be an integer from 1 to 86400000");
        }
        return;
    }

    if (node.type == "controlWrite" || node.type == "confirmedControlWrite") {
        if (node.type == "confirmedControlWrite") {
            std::set<std::uint32_t> roles;
            for (const auto* key : {"inputIndex", "targetIndex", "permitIndex", "resetIndex", "stoppedIndex", "feedbackIndex", "outputIndex"}) {
                if (!hasParam(node, key)) throw std::runtime_error(std::string("confirmedControlWrite requires ") + key);
                validatePositiveIndex(node, key);
                const auto index=paramIndex(node,key);
                if (roles.insert(index).second) continue;
                // 只有受控启停事件允许同一点兼作许可，其他写入仍须独立授权。
                if (std::strcmp(key,"permitIndex") || index!=paramIndex(node,"inputIndex") ||
                    !std::any_of(config.nodes.begin(),config.nodes.end(),[&](const GraphEmsNodeConfig& policy) {
                        return policy.type=="policyModel" && controlledPolicy(policy) &&
                            (index==paramIndex(policy,"startEligibleOutput") || index==paramIndex(policy,"stopRequestOutput"));
                    })) throw std::runtime_error("confirmedControlWrite roles must be distinct");
            }
            for (const auto* key : {"receiptTimeoutMs", "maxInputAgeMs", "maxGapMs"}) {
                const auto v = paramDouble(node, key);
                if (!v || !std::isfinite(*v) || std::floor(*v) != *v || *v < 1 || *v > 60000)
                    throw std::runtime_error(std::string("confirmedControlWrite invalid ") + key);
            }
            const auto stop = paramDouble(node, "stoppedTolerance");
            if (!stop || !std::isfinite(*stop) || *stop < 0 || !paramBool(node, "sameDirection", false))
                throw std::runtime_error("confirmedControlWrite requires stopped tolerance and matching power direction");
            if (paramDouble(node, "permitValue").value_or(1) != 1 || paramDouble(node, "permitTolerance").value_or(0) != 0)
                throw std::runtime_error("confirmedControlWrite requires exact binary permission");
            for (const auto& p : node.params)
                if (p.first.find("ProfileKey") != std::string::npos || p.first.find("profile") == 0)
                    throw std::runtime_error("confirmedControlWrite cannot be skipped by profile switches");
        }
        const char* requiredIndexes[] = {"inputIndex", "targetIndex"};
        for (const auto* key : requiredIndexes) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("controlWrite ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }
        if (!hasParam(node, "minValue") || !hasParam(node, "maxValue")) {
            throw std::runtime_error("controlWrite minValue and maxValue are required");
        }
        const auto minValue = paramDouble(node, "minValue").value();
        const auto maxValue = paramDouble(node, "maxValue").value();
        if (!std::isfinite(minValue) || !std::isfinite(maxValue) || minValue > maxValue) {
            throw std::runtime_error("controlWrite bounds must be finite and minValue <= maxValue");
        }
        const auto deadband = paramDouble(node, "deadband").value_or(0.0);
        if (!std::isfinite(deadband) || deadband < 0.0) {
            throw std::runtime_error("controlWrite deadband must be a non-negative number");
        }
        validatePositiveIndex(node, "permitIndex");
        if (const auto permitValue = paramDouble(node, "permitValue")) {
            if (!std::isfinite(*permitValue)) {
                throw std::runtime_error("controlWrite permitValue must be finite");
            }
        }
        if (const auto permitTolerance = paramDouble(node, "permitTolerance")) {
            if (!std::isfinite(*permitTolerance) || *permitTolerance < 0.0) {
                throw std::runtime_error("controlWrite permitTolerance must be a non-negative number");
            }
        }
        const auto valueModeIt = node.params.find("valueMode");
        if (valueModeIt != node.params.end()) {
            const auto valueMode = normalizedToken(valueModeIt->second);
            if (valueMode != "none" && valueMode != "truncate" && valueMode != "round") {
                throw std::runtime_error("controlWrite valueMode must be none, truncate or round");
            }
        }
        return;
    }

    if (node.type == "rateLimit") {
        const char* requiredIndexes[] = {"inputIndex", "outputIndex"};
        for (const auto* key : requiredIndexes) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("rateLimit ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }
        if (paramIndex(node, "inputIndex") == paramIndex(node, "outputIndex")) {
            throw std::runtime_error("rateLimit inputIndex and outputIndex must differ");
        }
        const char* requiredNumbers[] = {"minValue", "maxValue"};
        for (const auto* key : requiredNumbers) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("rateLimit ") + key + " is required");
            }
        }
        const auto validateRate = [&node](const char* valueKey, const char* indexKey) {
            const auto hasValue = hasParam(node, valueKey);
            const auto hasIndex = hasParam(node, indexKey);
            if (!hasValue && !hasIndex) {
                throw std::runtime_error(
                    std::string("rateLimit ") + valueKey + " or " + indexKey + " is required"
                );
            }
            if (hasValue) {
                const auto value = paramDouble(node, valueKey).value();
                if (!std::isfinite(value) || value <= 0.0) {
                    throw std::runtime_error(
                        std::string("rateLimit ") + valueKey + " must be a positive number"
                    );
                }
            }
            if (hasIndex) {
                validatePositiveIndex(node, indexKey);
            }
        };
        validateRate("risePerSecond", "risePerSecondIndex");
        validateRate("fallPerSecond", "fallPerSecondIndex");
        const auto minValue = paramDouble(node, "minValue").value();
        const auto maxValue = paramDouble(node, "maxValue").value();
        const auto initialValue = paramDouble(node, "initialValue").value_or(0.0);
        if (!std::isfinite(minValue) || !std::isfinite(maxValue) || minValue > maxValue) {
            throw std::runtime_error("rateLimit bounds must be finite and minValue <= maxValue");
        }
        if (!std::isfinite(initialValue) || initialValue < minValue || initialValue > maxValue) {
            throw std::runtime_error("rateLimit initialValue must be within configured bounds");
        }
        if (const auto maxGapMs = paramDouble(node, "maxGapMs")) {
            if (!std::isfinite(*maxGapMs) || *maxGapMs < 0.0 || *maxGapMs > 86400000.0 ||
                std::floor(*maxGapMs) != *maxGapMs) {
                throw std::runtime_error("rateLimit maxGapMs must be an integer from 0 to 86400000 (0 = unbounded)");
            }
        }
        return;
    }

    if (node.type == "hysteresis") {
        const char* requiredIndexes[] = {"inputIndex", "outputIndex"};
        for (const auto* key : requiredIndexes) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("hysteresis ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }
        if (!hasParam(node, "lowThreshold") || !hasParam(node, "highThreshold")) {
            throw std::runtime_error("hysteresis lowThreshold and highThreshold are required");
        }
        const auto low = paramDouble(node, "lowThreshold").value();
        const auto high = paramDouble(node, "highThreshold").value();
        if (!std::isfinite(low) || !std::isfinite(high) || low >= high) {
            throw std::runtime_error("hysteresis thresholds must be finite and lowThreshold < highThreshold");
        }
        return;
    }

    if (node.type == "debounce") {
        const char* requiredIndexes[] = {"inputIndex", "outputIndex"};
        for (const auto* key : requiredIndexes) {
            if (!hasParam(node, key)) {
                throw std::runtime_error(std::string("debounce ") + key + " is required");
            }
            validatePositiveIndex(node, key);
        }
        const char* delayKeys[] = {"onDelayMs", "offDelayMs"};
        for (const auto* key : delayKeys) {
            const auto delay = paramDouble(node, key).value_or(0.0);
            if (!std::isfinite(delay) || delay < 0.0 || delay > 86400000.0 || std::floor(delay) != delay) {
                throw std::runtime_error(std::string("debounce ") + key + " must be an integer from 0 to 86400000");
            }
        }
        return;
    }

    if (node.type == "sequence") {
        if (!hasParam(node, "stateOutputIndex")) {
            throw std::runtime_error("sequence stateOutputIndex is required");
        }
        validatePositiveIndex(node, "stateOutputIndex");
        const auto stateCount = paramCount(node, "states");
        if (stateCount == 0 || stateCount > 32) {
            throw std::runtime_error("sequence requires 1 to 32 states");
        }
        std::set<int> stateIds;
        for (std::size_t i = 0; i < stateCount; ++i) {
            const auto key = "states." + std::to_string(i) + ".id";
            if (!hasParam(node, key)) {
                throw std::runtime_error("sequence state id is required");
            }
            const auto raw = paramDouble(node, key).value();
            if (!std::isfinite(raw) || raw < 0.0 || raw > 65535.0 || std::floor(raw) != raw ||
                !stateIds.insert(static_cast<int>(raw)).second) {
                throw std::runtime_error("sequence state ids must be unique integers from 0 to 65535");
            }
        }
        const auto initialRaw = paramDouble(node, "initialState").value_or(static_cast<double>(*stateIds.begin()));
        if (!std::isfinite(initialRaw) || std::floor(initialRaw) != initialRaw ||
            stateIds.find(static_cast<int>(initialRaw)) == stateIds.end()) {
            throw std::runtime_error("sequence initialState must reference a configured state");
        }
        const auto transitionCount = paramCount(node, "transitions");
        if (transitionCount > 128) {
            throw std::runtime_error("sequence supports at most 128 transitions");
        }
        for (std::size_t i = 0; i < transitionCount; ++i) {
            const auto prefix = "transitions." + std::to_string(i) + ".";
            const auto from = paramDouble(node, prefix + "from");
            const auto to = paramDouble(node, prefix + "to");
            if (!from || !to || std::floor(*from) != *from || std::floor(*to) != *to ||
                stateIds.find(static_cast<int>(*from)) == stateIds.end() ||
                stateIds.find(static_cast<int>(*to)) == stateIds.end()) {
                throw std::runtime_error("sequence transition from/to must reference configured states");
            }
            const auto combineIt = node.params.find(prefix + "combine");
            const auto combine = combineIt == node.params.end() ? std::string("all") : normalizedToken(combineIt->second);
            if (combine != "all" && combine != "any") {
                throw std::runtime_error("sequence transition combine must be all or any");
            }
            const auto duration = paramDouble(node, prefix + "minDurationMs").value_or(0.0);
            if (!std::isfinite(duration) || duration < 0.0 || duration > 86400000.0 || std::floor(duration) != duration) {
                throw std::runtime_error("sequence minDurationMs must be an integer from 0 to 86400000");
            }
            const auto conditionCount = paramCount(node, prefix + "conditions");
            if (conditionCount == 0 || conditionCount > 64) {
                throw std::runtime_error("sequence transition requires 1 to 64 conditions");
            }
            for (std::size_t j = 0; j < conditionCount; ++j) {
                const auto conditionPrefix = prefix + "conditions." + std::to_string(j) + ".";
                if (!hasParam(node, conditionPrefix + "index")) {
                    throw std::runtime_error("sequence transition condition index is required");
                }
                validatePositiveIndex(node, conditionPrefix + "index");
                const auto operationIt = node.params.find(conditionPrefix + "operator");
                if (operationIt == node.params.end() || !isKnownSwitchOperator(operationIt->second)) {
                    throw std::runtime_error("sequence transition condition has unsupported operator");
                }
                if (hasParam(node, conditionPrefix + "value") == hasParam(node, conditionPrefix + "valueIndex")) {
                    throw std::runtime_error("sequence transition condition requires one value or valueIndex");
                }
                validatePositiveIndex(node, conditionPrefix + "valueIndex");
                const auto tolerance = paramDouble(node, conditionPrefix + "tolerance").value_or(1e-9);
                if (!std::isfinite(tolerance) || tolerance < 0.0) {
                    throw std::runtime_error("sequence transition tolerance must be non-negative");
                }
            }
        }
        return;
    }

    if (node.type == "pcsWriteback" || node.type == "pcsPowerSolve") {
        validatePositiveIndex(node, "permitIndex");
        if (const auto permitValue = paramDouble(node, "permitValue")) {
            if (!std::isfinite(*permitValue)) {
                throw std::runtime_error("PCS permitValue must be finite");
            }
        }
        if (const auto permitTolerance = paramDouble(node, "permitTolerance")) {
            if (!std::isfinite(*permitTolerance) || *permitTolerance < 0.0) {
                throw std::runtime_error("PCS permitTolerance must be a non-negative number");
            }
        }
    }
}

bool isKnownNodeType(const std::string& type) {
    static const std::set<std::string> known = {
        "pointInput",
        "meterAverage",
        "derivedLoad",
        "bmsDerived",
        "cosCompensation",
        "voltageCompensation",
        "chargeDischarge",
        "chargeDischargeCycleTest",
        "gridReserve",
        "timedChargeDischarge",
        "photovoltaicCharge",
        "phaseBalance",
        "flexiblePhaseBalance",
        "skOverride",
        "reserveCapacity",
        "pcsPowerSolve",
        "pcsWriteback",
        "formula",
        "timeSource",
        "windowAggregate",
        "voltageQualification",
        "scheduleSelect",
        "clusterDispatch",
        "policyModel",
        "phaseArbiter",
        "powerConstraint",
        "switch",
        "controlGate",
        "feedbackVerify",
        "manualRecovery",
        "feedbackRecovery",
        "controlWrite",
        "confirmedControlWrite",
        "rateLimit",
        "hysteresis",
        "debounce",
        "sequence"
    };
    return known.find(type) != known.end();
}

void visitNode(
    const std::string& id,
    const std::unordered_map<std::string, std::vector<std::string>>& adjacency,
    std::unordered_set<std::string>& visiting,
    std::unordered_set<std::string>& visited
) {
    if (visited.find(id) != visited.end()) {
        return;
    }
    if (visiting.find(id) != visiting.end()) {
        throw std::runtime_error("graph contains cycle");
    }
    visiting.insert(id);
    const auto it = adjacency.find(id);
    if (it != adjacency.end()) {
        for (const auto& next : it->second) {
            visitNode(next, adjacency, visiting, visited);
        }
    }
    visiting.erase(id);
    visited.insert(id);
}

std::vector<const GraphEmsNodeConfig*> executionOrder(const GraphEmsConfig& config) {
    std::vector<const GraphEmsNodeConfig*> ordered;
    ordered.reserve(config.nodes.size());
    if (config.edges.empty()) {
        for (const auto& node : config.nodes) {
            ordered.push_back(&node);
        }
        return ordered;
    }

    std::unordered_map<std::string, const GraphEmsNodeConfig*> nodeById;
    std::unordered_map<std::string, std::vector<std::string>> outgoing;
    std::unordered_map<std::string, std::size_t> indegree;
    for (const auto& node : config.nodes) {
        nodeById[node.id] = &node;
        indegree[node.id] = 0;
    }
    for (const auto& edge : config.edges) {
        outgoing[edge.from].push_back(edge.to);
        ++indegree[edge.to];
    }

    std::vector<std::string> ready;
    ready.reserve(config.nodes.size());
    for (const auto& node : config.nodes) {
        if (indegree[node.id] == 0) {
            ready.push_back(node.id);
        }
    }

    std::size_t cursor = 0;
    while (cursor < ready.size()) {
        const auto id = ready[cursor++];
        ordered.push_back(nodeById[id]);
        const auto outgoingIt = outgoing.find(id);
        if (outgoingIt == outgoing.end()) {
            continue;
        }
        for (const auto& next : outgoingIt->second) {
            auto& nextIndegree = indegree[next];
            if (nextIndegree > 0) {
                --nextIndegree;
            }
            if (nextIndegree == 0) {
                ready.push_back(next);
            }
        }
    }

    if (ordered.size() != config.nodes.size()) {
        throw std::runtime_error("graph contains cycle");
    }
    return ordered;
}

bool hasSchemaMajor(const std::string& schemaVersion, const std::string& major) {
    return schemaVersion == major || schemaVersion.rfind(major + ".", 0) == 0;
}

// 旧图可直接填点号，不能只校验新版图中的显式连线。
void validatePolicyRoutes(const GraphEmsConfig& config) {
    for (const auto& policy:config.nodes) {
        if (policy.type!="policyModel") continue;
        const auto order=executionOrder(config);
        std::set<std::uint32_t> diagnostics,actions;
        for (auto key:policyDiagnostics) diagnostics.insert(paramIndex(policy,key));
        if (controlledPolicy(policy)) for (auto key:policyActions) actions.insert(paramIndex(policy,key));
        bool evaluated=false;
        for (const auto* node:order) {
            if (node==&policy) { evaluated=true; continue; }
            const bool writer=node->type=="controlWrite" || node->type=="confirmedControlWrite";
            for (const auto& param:node->params) {
                const auto& key=param.first;
                if (key.find("Index")==std::string::npos && key.find("index")==std::string::npos && key.find("Input")==std::string::npos &&
                    key.find("Output")==std::string::npos && key.find("inputs.")!=0 && key.find("outputs.")!=0 &&
                    key.find(".input")==std::string::npos && key.find(".output")==std::string::npos)
                    continue;
                const bool mapping=node->type=="meterAverage" && key.find("mappings.")==0;
                if (param.second.empty() || (!mapping && param.second.find_first_not_of("0123456789")!=std::string::npos)) continue;
                const auto index=paramIndex(*node,key,0);
                if (diagnostics.count(index))
                    throw std::runtime_error("policy diagnostics cannot feed another node");
                if (!actions.count(index)) continue;
                if (!writer || !evaluated || (key!="inputIndex" && key!="permitIndex"))
                    throw std::runtime_error("invalid policy action consumer or execution order");
                validateGenericNode(*node,config);
                const auto input=paramIndex(*node,"inputIndex"), permit=paramIndex(*node,"permitIndex",0);
                const auto control=paramIndex(policy,"controlPermitOutput");
                const bool event=input==paramIndex(policy,"startEligibleOutput") ||
                                 input==paramIndex(policy,"stopRequestOutput");
                if (!actions.count(input) || input==control || !permit ||
                    (!event && permit!=control) ||
                    (event && (node->type=="confirmedControlWrite" || actions.count(permit)) && permit!=input) ||
                    paramDouble(*node,"permitValue").value_or(1)!=1 ||
                    paramDouble(*node,"permitTolerance").value_or(0)!=0 ||
                    (hasParam(*node,"valueMode") && normalizedToken(node->params.at("valueMode"))!="none"))
                    throw std::runtime_error("policy writes require matching permit and unchanged commands");
            }
        }
    }
}

void validateGraph(const GraphEmsConfig& config, const std::string& expectedMajor) {
    if (!hasSchemaMajor(config.schemaVersion, expectedMajor)) {
        throw std::runtime_error(
            "unsupported graph schemaVersion; expected major version " + expectedMajor
        );
    }
    if (config.maxNodes == 0 || config.maxNodes > 1024 || config.maxEdges == 0 || config.maxEdges > 4096) {
        throw std::runtime_error("graph limits exceed supported range");
    }
    if (config.nodes.size() > config.maxNodes) {
        throw std::runtime_error("graph node count exceeds maxNodes");
    }
    if (config.edges.size() > config.maxEdges) {
        throw std::runtime_error("graph edge count exceeds maxEdges");
    }
    std::unordered_set<std::string> ids;
    for (const auto& node : config.nodes) {
        if (node.id.empty()) {
            throw std::runtime_error("graph node id is required");
        }
        if (!ids.insert(node.id).second) {
            throw std::runtime_error("duplicate graph node id");
        }
        if (!isKnownNodeType(node.type)) {
            throw std::runtime_error("unknown graph node type");
        }
        validateGenericNode(node,config);
    }

    std::unordered_map<std::string, std::vector<std::string>> adjacency;
    for (const auto& edge : config.edges) {
        if (ids.find(edge.from) == ids.end() || ids.find(edge.to) == ids.end()) {
            throw std::runtime_error("graph edge references unknown node");
        }
        adjacency[edge.from].push_back(edge.to);
    }

    std::unordered_set<std::string> visiting;
    std::unordered_set<std::string> visited;
    for (const auto& id : ids) {
        visitNode(id, adjacency, visiting, visited);
    }
    validatePolicyRoutes(config);
}

bool isSafeGraphIdentifier(const std::string& value) {
    if (value.empty() || value.size() > 256 || !std::isalnum(static_cast<unsigned char>(value.front()))) {
        return false;
    }
    for (const auto ch : value) {
        if (std::isalnum(static_cast<unsigned char>(ch)) == 0 && ch != '_' && ch != '-' && ch != '.') {
            return false;
        }
    }
    return true;
}

std::uint32_t strictPositiveIndex(const JsonValue& value, const std::string& context) {
    if (!value.isNumber()) {
        throw std::runtime_error(context + " must be a positive integer index");
    }
    const auto number = value.asNumber();
    if (!std::isfinite(number) || number <= 0.0 || std::floor(number) != number ||
        number > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        throw std::runtime_error(context + " must be a positive integer index");
    }
    return static_cast<std::uint32_t>(number);
}

std::uint32_t strictPositiveIntegerMember(
    const JsonObject& object,
    const char* key,
    std::uint32_t maximum,
    const std::string& context
) {
    const auto* value = findValue(object, key);
    if (value == nullptr || !value->isNumber()) {
        throw std::runtime_error(context + "." + key + " is required and must be an integer");
    }
    const auto number = value->asNumber();
    if (!std::isfinite(number) || number <= 0.0 || std::floor(number) != number ||
        number > static_cast<double>(maximum)) {
        throw std::runtime_error(context + "." + key + " is outside the supported range");
    }
    return static_cast<std::uint32_t>(number);
}

int strictNodeOrder(const JsonObject& object, int defaultValue, const std::string& context) {
    const auto* value = findValue(object, "order");
    if (value == nullptr || value->isNull()) {
        return defaultValue;
    }
    if (!value->isNumber()) {
        throw std::runtime_error(context + ".order must be a non-negative integer");
    }
    const auto number = value->asNumber();
    if (!std::isfinite(number) || number < 0.0 || std::floor(number) != number ||
        number > static_cast<double>(std::numeric_limits<int>::max())) {
        throw std::runtime_error(context + ".order must be a non-negative integer");
    }
    return static_cast<int>(number);
}

std::string decodeJsonPointerSegment(const std::string& encoded, const std::string& context) {
    if (encoded.empty()) {
        throw std::runtime_error(context + " contains an empty JSON pointer segment");
    }
    std::string decoded;
    decoded.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] != '~') {
            decoded.push_back(encoded[i]);
            continue;
        }
        if (i + 1 >= encoded.size() || (encoded[i + 1] != '0' && encoded[i + 1] != '1')) {
            throw std::runtime_error(context + " contains an invalid JSON pointer escape");
        }
        decoded.push_back(encoded[++i] == '0' ? '~' : '/');
    }
    if (decoded.empty() || decoded == "." || decoded == ".." || decoded.find('.') != std::string::npos ||
        decoded.find('\\') != std::string::npos) {
        throw std::runtime_error(context + " contains an unsupported JSON pointer segment");
    }
    return decoded;
}

std::string runtimePathToParamKey(const std::string& runtimePath, const std::string& context) {
    if (runtimePath.size() < 2 || runtimePath.front() != '/') {
        throw std::runtime_error(context + ".runtimePath must be a non-empty JSON pointer");
    }
    std::string result;
    std::size_t begin = 1;
    while (begin <= runtimePath.size()) {
        const auto end = runtimePath.find('/', begin);
        const auto encoded = runtimePath.substr(
            begin,
            end == std::string::npos ? std::string::npos : end - begin
        );
        const auto decoded = decodeJsonPointerSegment(encoded, context + ".runtimePath");
        if (!result.empty()) {
            result.push_back('.');
        }
        result += decoded;
        if (end == std::string::npos) {
            break;
        }
        begin = end + 1;
    }
    return result;
}

void flattenV2Parameter(
    const JsonValue& value,
    const std::string& key,
    std::unordered_map<std::string, std::string>& params,
    const std::string& context
) {
    if (value.isNull()) {
        return;
    }
    if (value.isObject()) {
        for (const auto& member : value.asObject().values) {
            if (member.key.empty() || member.key.find('.') != std::string::npos) {
                throw std::runtime_error(context + " contains an unsupported parameter name");
            }
            flattenV2Parameter(
                *member.value,
                key.empty() ? member.key : key + "." + member.key,
                params,
                context
            );
        }
        return;
    }
    if (value.isArray()) {
        params[key + ".count"] = std::to_string(value.asArray().values.size());
        for (std::size_t i = 0; i < value.asArray().values.size(); ++i) {
            flattenV2Parameter(
                *value.asArray().values[i],
                key + "." + std::to_string(i),
                params,
                context
            );
        }
        return;
    }
    if (key.empty()) {
        throw std::runtime_error(context + " must be a JSON object");
    }
    const auto scalar = scalarToString(value);
    if (scalar.empty() && !value.isString()) {
        throw std::runtime_error(context + " contains an unsupported parameter value");
    }
    params[key] = scalar;
}

std::unordered_map<std::string, std::string> parseV2Parameters(
    const JsonObject& nodeObject,
    const std::string& context
) {
    if (findValue(nodeObject, "params") != nullptr) {
        throw std::runtime_error(context + " uses legacy params; V2 requires parameters");
    }
    std::unordered_map<std::string, std::string> params;
    const auto* parameters = findValue(nodeObject, "parameters");
    if (parameters == nullptr || parameters->isNull()) {
        return params;
    }
    if (!parameters->isObject()) {
        throw std::runtime_error(context + ".parameters must be a JSON object");
    }
    flattenV2Parameter(*parameters, std::string(), params, context + ".parameters");
    return params;
}

void materializeRuntimeParameter(
    std::unordered_map<std::string, std::string>& params,
    const std::string& parameterKey,
    const std::string& value
) {
    params[parameterKey] = value;
    std::size_t segmentBegin = 0;
    std::string prefix;
    while (segmentBegin < parameterKey.size()) {
        const auto segmentEnd = parameterKey.find('.', segmentBegin);
        const auto segment = parameterKey.substr(
            segmentBegin,
            segmentEnd == std::string::npos ? std::string::npos : segmentEnd - segmentBegin
        );
        bool numeric = !segment.empty();
        for (const auto ch : segment) {
            if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
                numeric = false;
                break;
            }
        }
        if (numeric && !prefix.empty()) {
            const auto countKey = prefix + ".count";
            const auto requiredCount = static_cast<std::size_t>(std::stoul(segment)) + 1;
            const auto existing = params.find(countKey);
            const auto currentCount = existing == params.end()
                ? static_cast<std::size_t>(0)
                : static_cast<std::size_t>(std::stoul(existing->second));
            if (requiredCount > currentCount) {
                params[countKey] = std::to_string(requiredCount);
            }
        }
        if (!prefix.empty()) {
            prefix.push_back('.');
        }
        prefix += segment;
        if (segmentEnd == std::string::npos) {
            break;
        }
        segmentBegin = segmentEnd + 1;
    }
}

std::uint32_t strictIndexString(const std::string& value, const std::string& context) {
    try {
        std::size_t consumed = 0;
        const auto parsed = std::stoull(value, &consumed);
        if (consumed != value.size() || parsed == 0 || parsed > std::numeric_limits<std::uint32_t>::max()) {
            throw std::runtime_error(context + " must contain a positive integer index");
        }
        return static_cast<std::uint32_t>(parsed);
    } catch (const std::exception&) {
        throw std::runtime_error(context + " must contain a positive integer index");
    }
}

struct GraphEmsV2Port {
    std::string id;
    std::string direction;
    std::string valueType;
    std::string unit;
    std::string parameterKey;
    bool required = true;
    std::string bindingKind;
    bool hasBinding = false;
    bool hasIndex = false;
    std::uint32_t index = 0;
    bool hasConstant = false;
    std::string constant;
};

struct GraphEmsV2Node {
    GraphEmsNodeConfig runtime;
    int order = 0;
    std::vector<GraphEmsV2Port> ports;
};

std::string graphPortKey(const std::string& nodeId, const std::string& portId) {
    return nodeId + "\x1f" + portId;
}

bool isNumericPortType(const std::string& valueType) {
    return valueType == "number" || valueType == "power" || valueType == "soc";
}

bool isKnownV2ValueType(const std::string& valueType) {
    return valueType == "any" || valueType == "number" || valueType == "boolean" ||
        valueType == "enum" || valueType == "power" || valueType == "soc" || valueType == "state";
}

bool asciiEqualsIgnoreCase(const std::string& left, const std::string& right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        const auto leftByte = static_cast<unsigned char>(left[i]);
        const auto rightByte = static_cast<unsigned char>(right[i]);
        const auto normalizedLeft = leftByte >= 'A' && leftByte <= 'Z' ? leftByte - 'A' + 'a' : leftByte;
        const auto normalizedRight = rightByte >= 'A' && rightByte <= 'Z' ? rightByte - 'A' + 'a' : rightByte;
        if (normalizedLeft != normalizedRight) {
            return false;
        }
    }
    return true;
}

bool compatibleV2Ports(const GraphEmsV2Port& source, const GraphEmsV2Port& target) {
    const auto typeCompatible = source.valueType.empty() || target.valueType.empty() ||
        source.valueType == "any" || target.valueType == "any" || source.valueType == target.valueType ||
        (isNumericPortType(source.valueType) && isNumericPortType(target.valueType));
    const auto unitCompatible = source.unit.empty() || target.unit.empty() ||
        asciiEqualsIgnoreCase(source.unit, target.unit);
    return typeCompatible && unitCompatible;
}

GraphEmsV2Port parseV2Port(
    const JsonObject& portObject,
    const std::string& nodeId,
    const std::unordered_map<std::string, std::string>& params
) {
    GraphEmsV2Port port;
    const auto context = "node " + nodeId + " port " + stringValue(portObject, "id");
    port.id = stringValue(portObject, "id");
    if (!isSafeGraphIdentifier(port.id)) {
        throw std::runtime_error(context + " has an invalid id");
    }
    port.direction = normalizedToken(stringValue(portObject, "direction"));
    if (port.direction != "input" && port.direction != "output" && port.direction != "target") {
        throw std::runtime_error(context + " has an unsupported direction");
    }
    port.valueType = normalizedToken(stringValue(portObject, "valueType", "number"));
    if (!isKnownV2ValueType(port.valueType)) {
        throw std::runtime_error(context + " has an unsupported valueType");
    }
    port.unit = stringValue(portObject, "unit");
    port.required = boolValue(portObject, "required", true);
    port.parameterKey = runtimePathToParamKey(stringValue(portObject, "runtimePath"), context);

    const auto* bindingValue = findValue(portObject, "binding");
    if (bindingValue != nullptr && !bindingValue->isNull()) {
        if (!bindingValue->isObject()) {
            throw std::runtime_error(context + ".binding must be a JSON object");
        }
        port.hasBinding = true;
        const auto& binding = bindingValue->asObject();
        port.bindingKind = normalizedToken(stringValue(binding, "kind"));
        if (port.bindingKind != "point" && port.bindingKind != "automatic" &&
            port.bindingKind != "constant") {
            throw std::runtime_error(context + " has an unsupported binding kind");
        }
        if (const auto* index = findValue(binding, "index")) {
            if (!index->isNull()) {
                port.index = strictPositiveIndex(*index, context + ".binding.index");
                port.hasIndex = true;
            }
        }
        if (const auto* constant = findValue(binding, "constant")) {
            if (constant->isObject() || constant->isArray()) {
                throw std::runtime_error(context + ".binding.constant must be a scalar value");
            }
            if (!constant->isNull()) {
                port.constant = scalarToString(*constant);
                port.hasConstant = true;
            }
        }
        const auto pointCode = stringValue(binding, "pointCode");
        const auto semanticRole = stringValue(binding, "semanticRole");
        if (port.bindingKind == "constant") {
            if (!port.hasConstant || port.hasIndex) {
                throw std::runtime_error(context + " constant binding must contain only a constant value");
            }
        } else {
            if (!port.hasIndex) {
                if (!pointCode.empty() || !semanticRole.empty()) {
                    throw std::runtime_error(
                        context + " has pointCode/semanticRole without a materialized binding.index"
                    );
                }
                throw std::runtime_error(context + " binding.index was not materialized");
            }
            if (port.hasConstant) {
                throw std::runtime_error(context + " index binding cannot also contain a constant");
            }
        }
    }

    const auto existing = params.find(port.parameterKey);
    if (existing != params.end() && port.hasIndex &&
        strictIndexString(existing->second, context + ".parameters." + port.parameterKey) != port.index) {
        throw std::runtime_error(
            context + " binding.index does not match node.parameters at runtimePath"
        );
    }
    if (existing != params.end() && port.hasConstant && existing->second != port.constant) {
        throw std::runtime_error(
            context + " binding.constant does not match node.parameters at runtimePath"
        );
    }
    return port;
}

JsonValue readGraphJson(const std::string& path, std::string* digest = nullptr) {
    std::ifstream input(path.c_str(), std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        throw std::runtime_error("failed to open graph EMS config file: " + path);
    }
    std::stringstream buffer;
    buffer << input.rdbuf();
    if (input.bad()) throw std::runtime_error("failed to read graph EMS config");
    const auto bytes = buffer.str();
    if (digest) *digest = ota_query_detail::sha256Hex(bytes);
    return JsonParser(bytes).parse();
}

GraphEmsConfig parseLegacyV1Graph(const JsonObject& object) {
    GraphEmsConfig config;
    config.schemaVersion = stringValue(object, "schemaVersion", "1.0.0");
    config.graphCode = stringValue(object, "graphCode", config.graphCode);
    if (const auto* limitsValue = findValue(object, "limits")) {
        const auto& limits = limitsValue->asObject();
        config.maxNodes = static_cast<std::size_t>(uint32Value(
            limits,
            "maxNodes",
            static_cast<std::uint32_t>(config.maxNodes)
        ));
        config.maxEdges = static_cast<std::size_t>(uint32Value(
            limits,
            "maxEdges",
            static_cast<std::uint32_t>(config.maxEdges)
        ));
    }
    if (const auto* nodes = findValue(object, "nodes")) {
        for (const auto& item : nodes->asArray().values) {
            const auto& nodeObject = item->asObject();
            GraphEmsNodeConfig node;
            node.id = stringValue(nodeObject, "id");
            node.type = stringValue(nodeObject, "type");
            node.enabled = boolValue(nodeObject, "enabled", node.enabled);
            node.params = parseParams(nodeObject);
            config.nodes.push_back(std::move(node));
        }
    }
    if (const auto* edges = findValue(object, "edges")) {
        for (const auto& item : edges->asArray().values) {
            const auto& edgeObject = item->asObject();
            GraphEmsEdgeConfig edge;
            edge.from = stringValue(edgeObject, "from");
            edge.to = stringValue(edgeObject, "to");
            config.edges.push_back(std::move(edge));
        }
    }
    validateGraph(config, "1");
    return config;
}

GraphEmsConfig parseExecutableV2Graph(const JsonObject& object) {
    GraphEmsConfig config;
    config.schemaVersion = stringValue(object, "schemaVersion", config.schemaVersion);
    if (!hasSchemaMajor(config.schemaVersion, "2")) {
        throw std::runtime_error("production GraphEms loader requires schemaVersion major 2");
    }
    config.graphCode = stringValue(object, "graphCode");
    if (!isSafeGraphIdentifier(config.graphCode)) {
        throw std::runtime_error("V2 graphCode is required and has an invalid format");
    }
    if (findValue(object, "edges") != nullptr) {
        throw std::runtime_error("V2 graph must use typed links instead of legacy edges");
    }

    const auto* compileValue = findValue(object, "compile");
    if (compileValue == nullptr || !compileValue->isObject()) {
        throw std::runtime_error("V2 graph compile object is required");
    }
    const auto& compile = compileValue->asObject();
    config.maxNodes = strictPositiveIntegerMember(compile, "maxNodes", 1024, "compile");
    config.maxEdges = strictPositiveIntegerMember(compile, "maxEdges", 4096, "compile");
    const auto virtualIndexStart = strictPositiveIntegerMember(
        compile,
        "virtualIndexStart",
        std::numeric_limits<std::uint32_t>::max(),
        "compile"
    );
    const auto virtualIndexEnd = strictPositiveIntegerMember(
        compile,
        "virtualIndexEnd",
        std::numeric_limits<std::uint32_t>::max(),
        "compile"
    );
    config.preserveImportedBehavior = boolValue(compile, "preserveImportedBehavior", false);
    if (virtualIndexEnd < virtualIndexStart) {
        throw std::runtime_error("compile.virtualIndexEnd must be greater than or equal to virtualIndexStart");
    }

    std::vector<GraphEmsV2Node> nodes;
    const auto* nodesValue = findValue(object, "nodes");
    if (nodesValue == nullptr || !nodesValue->isArray()) {
        throw std::runtime_error("V2 graph nodes array is required");
    }
    if (nodesValue->asArray().values.size() > config.maxNodes) {
        throw std::runtime_error("V2 source node count exceeds compile.maxNodes");
    }
    std::unordered_set<std::string> nodeIds;
    for (std::size_t i = 0; i < nodesValue->asArray().values.size(); ++i) {
        const auto& nodeObject = nodesValue->asArray().values[i]->asObject();
        GraphEmsV2Node node;
        node.runtime.id = stringValue(nodeObject, "id");
        if (!isSafeGraphIdentifier(node.runtime.id) || !nodeIds.insert(node.runtime.id).second) {
            throw std::runtime_error("V2 graph contains an invalid or duplicate node id");
        }
        node.runtime.type = stringValue(nodeObject, "type");
        node.runtime.enabled = boolValue(nodeObject, "enabled", node.runtime.enabled);
        node.order = strictNodeOrder(nodeObject, static_cast<int>(i), "node " + node.runtime.id);
        node.runtime.params = parseV2Parameters(nodeObject, "node " + node.runtime.id);

        const auto* portsValue = findValue(nodeObject, "ports");
        if (portsValue == nullptr || !portsValue->isArray()) {
            throw std::runtime_error("node " + node.runtime.id + " ports array is required");
        }
        std::unordered_set<std::string> portIds;
        std::unordered_set<std::string> runtimePaths;
        for (const auto& portValue : portsValue->asArray().values) {
            auto port = parseV2Port(portValue->asObject(), node.runtime.id, node.runtime.params);
            if (!portIds.insert(port.id).second) {
                throw std::runtime_error("node " + node.runtime.id + " contains a duplicate port id");
            }
            if (!runtimePaths.insert(port.parameterKey).second) {
                throw std::runtime_error("node " + node.runtime.id + " contains duplicate port runtimePath values");
            }
            if (node.runtime.type == "pointInput" && port.direction != "output") {
                throw std::runtime_error("pointInput node " + node.runtime.id + " may only expose output ports");
            }
            if (port.direction != "input" && port.bindingKind == "constant") {
                throw std::runtime_error("node " + node.runtime.id + " output/target port cannot bind a constant");
            }
            node.ports.push_back(std::move(port));
        }
        if (node.runtime.type == "policyModel") {
            std::set<std::string> outputs(std::begin(policyDiagnostics), std::end(policyDiagnostics));
            if (controlledPolicy(node.runtime)) outputs.insert(std::begin(policyActions),std::end(policyActions));
            for (const auto& port : node.ports) {
                if (port.direction == "input" && (port.parameterKey.find("featureIndexes.") == 0 ||
                    port.parameterKey.find("siteInputs.") == 0 || port.parameterKey=="manualResetIndex" ||
                    port.parameterKey=="operatorPauseIndex" || port.parameterKey=="operatorRemotePermitIndex")) continue;
                if (port.direction != "output" || port.bindingKind != "automatic" ||
                    !outputs.erase(port.parameterKey))
                    throw std::runtime_error("policyModel requires automatic outputs");
            }
            if (!outputs.empty()) throw std::runtime_error("policyModel missing output ports");
        }
        nodes.push_back(std::move(node));
    }

    std::sort(nodes.begin(), nodes.end(), [](const GraphEmsV2Node& left, const GraphEmsV2Node& right) {
        if (left.order != right.order) {
            return left.order < right.order;
        }
        return left.runtime.id < right.runtime.id;
    });

    std::unordered_map<std::string, GraphEmsV2Node*> nodeById;
    std::unordered_map<std::string, GraphEmsV2Port*> portByKey;
    std::unordered_map<std::uint32_t, std::string> producedIndexOwners;
    std::unordered_set<std::uint32_t> targetIndexes;
    for (auto& node : nodes) {
        nodeById[node.runtime.id] = &node;
        for (auto& port : node.ports) {
            portByKey[graphPortKey(node.runtime.id, port.id)] = &port;
            if (port.direction == "output" || port.direction == "target") {
                if (!port.hasIndex) {
                    throw std::runtime_error(
                        "node " + node.runtime.id + " port " + port.id + " requires a materialized binding.index"
                    );
                }
                if (port.bindingKind == "automatic" && node.runtime.type != "pointInput" &&
                    port.direction == "output" &&
                    (port.index < virtualIndexStart || port.index > virtualIndexEnd)) {
                    throw std::runtime_error(
                        "node " + node.runtime.id + " automatic output index is outside compile virtual range"
                    );
                }
                if (node.runtime.type != "pointInput" && port.direction == "output") {
                    const auto currentOwner = node.runtime.id + "." + port.id +
                        " (order=" + std::to_string(node.order) + ")";
                    const auto existingOwner = producedIndexOwners.find(port.index);
                    if (existingOwner != producedIndexOwners.end()) {
                        if (!config.preserveImportedBehavior) {
                            throw std::runtime_error(
                                "V2 graph contains duplicate executable output indexes: " +
                                std::to_string(port.index)
                            );
                        }
                        config.loadWarnings.push_back(
                            "preserveImportedBehavior allowed duplicate executable output index " +
                            std::to_string(port.index) + ": first " + existingOwner->second +
                            ", duplicate " + currentOwner +
                            "; profile misconfiguration may cause same-cycle overwrite"
                        );
                    } else {
                        producedIndexOwners.emplace(port.index, currentOwner);
                    }
                }
                if (port.direction == "target" && !targetIndexes.insert(port.index).second) {
                    if (!config.preserveImportedBehavior) {
                        throw std::runtime_error("V2 graph contains duplicate device target indexes");
                    }
                    config.loadWarnings.push_back(
                        "preserveImportedBehavior allowed duplicate device target index " +
                        std::to_string(port.index) + " at " + node.runtime.id + "." + port.id
                    );
                }
                if (node.runtime.enabled &&
                    (port.direction == "output" || port.direction == "target")) {
                    GraphEmsIndexClaim claim;
                    claim.index = port.index;
                    claim.nodeId = node.runtime.id;
                    claim.portId = port.id;
                    claim.kind = port.direction;
                    claim.order = node.order;
                    config.indexClaims.push_back(std::move(claim));
                }
                materializeRuntimeParameter(node.runtime.params, port.parameterKey, std::to_string(port.index));
            }
        }
    }

    std::set<std::pair<std::string, std::string>> executionEdges;
    std::unordered_set<std::string> linkIds;
    std::unordered_set<std::string> linkedInputs;
    const auto* linksValue = findValue(object, "links");
    if (linksValue == nullptr || !linksValue->isArray()) {
        throw std::runtime_error("V2 graph links array is required");
    }
    if (linksValue->asArray().values.size() > config.maxEdges) {
        throw std::runtime_error("V2 source link count exceeds compile.maxEdges");
    }
    for (const auto& linkValue : linksValue->asArray().values) {
        const auto& link = linkValue->asObject();
        const auto linkId = stringValue(link, "id");
        if (!isSafeGraphIdentifier(linkId) || !linkIds.insert(linkId).second) {
            throw std::runtime_error("V2 graph contains an invalid or duplicate link id");
        }
        const auto kind = normalizedToken(stringValue(link, "kind"));
        const auto fromNodeId = stringValue(link, "fromNodeId");
        const auto toNodeId = stringValue(link, "toNodeId");
        const auto fromNode = nodeById.find(fromNodeId);
        const auto toNode = nodeById.find(toNodeId);
        if (fromNode == nodeById.end() || toNode == nodeById.end()) {
            throw std::runtime_error("link " + linkId + " references an unknown node");
        }
        if (fromNodeId == toNodeId) {
            throw std::runtime_error("link " + linkId + " cannot connect a node to itself");
        }
        if (kind == "dependency") {
            if (fromNode->second->runtime.type != "pointInput" && toNode->second->runtime.type != "pointInput") {
                executionEdges.insert(std::make_pair(fromNodeId, toNodeId));
            }
            continue;
        }
        if (kind != "data") {
            throw std::runtime_error("link " + linkId + " has an unsupported kind");
        }
        const auto fromPortId = stringValue(link, "fromPortId");
        const auto toPortId = stringValue(link, "toPortId");
        const auto source = portByKey.find(graphPortKey(fromNodeId, fromPortId));
        const auto target = portByKey.find(graphPortKey(toNodeId, toPortId));
        if (source == portByKey.end() || target == portByKey.end()) {
            throw std::runtime_error("link " + linkId + " references an unknown port");
        }
        if (fromNode->second->runtime.type == "policyModel") {
            const auto& key=source->second->parameterKey;
            const auto& type=toNode->second->runtime.type;
            const auto& role=target->second->parameterKey;
            if (!controlledPolicy(fromNode->second->runtime) ||
                std::find(std::begin(policyActions),std::end(policyActions),key)==std::end(policyActions) ||
                (type!="controlWrite" && type!="confirmedControlWrite") ||
                (role!="inputIndex" && role!="permitIndex"))
                throw std::runtime_error("invalid policyModel control link");
        }
        if (source->second->direction != "output" || target->second->direction != "input") {
            throw std::runtime_error("link " + linkId + " must connect output to input");
        }
        if (!compatibleV2Ports(*source->second, *target->second)) {
            if (!config.preserveImportedBehavior) {
                throw std::runtime_error("link " + linkId + " connects incompatible port types or units");
            }
            config.loadWarnings.push_back(
                "preserveImportedBehavior allowed weakly typed data link " + linkId + " (" +
                source->second->valueType + " " + source->second->unit + " -> " +
                target->second->valueType + " " + target->second->unit + ")"
            );
        }
        const auto targetKey = graphPortKey(toNodeId, toPortId);
        if (!linkedInputs.insert(targetKey).second) {
            throw std::runtime_error("input port " + toNodeId + "." + toPortId + " has multiple data links");
        }
        if (!source->second->hasIndex) {
            throw std::runtime_error("link " + linkId + " source output has no materialized index");
        }
        if (target->second->hasConstant) {
            throw std::runtime_error("link " + linkId + " target input also has a constant binding");
        }
        if (target->second->hasIndex && target->second->index != source->second->index) {
            throw std::runtime_error("link " + linkId + " target binding.index differs from source index");
        }
        const auto existing = toNode->second->runtime.params.find(target->second->parameterKey);
        if (existing != toNode->second->runtime.params.end() &&
            strictIndexString(existing->second, "link " + linkId + " target parameters") != source->second->index) {
            throw std::runtime_error("link " + linkId + " target parameters differ from source index");
        }
        materializeRuntimeParameter(
            toNode->second->runtime.params,
            target->second->parameterKey,
            std::to_string(source->second->index)
        );
        if (fromNode->second->runtime.type != "pointInput" && toNode->second->runtime.type != "pointInput") {
            executionEdges.insert(std::make_pair(fromNodeId, toNodeId));
        }
    }

    for (auto& node : nodes) {
        for (const auto& port : node.ports) {
            if (port.direction != "input") {
                continue;
            }
            if (linkedInputs.find(graphPortKey(node.runtime.id, port.id)) != linkedInputs.end()) {
                continue;
            }
            if (port.hasConstant) {
                materializeRuntimeParameter(node.runtime.params, port.parameterKey, port.constant);
                continue;
            }
            if (port.hasIndex) {
                materializeRuntimeParameter(node.runtime.params, port.parameterKey, std::to_string(port.index));
                continue;
            }
            if (node.runtime.params.find(port.parameterKey) != node.runtime.params.end()) {
                throw std::runtime_error(
                    "node " + node.runtime.id + " port " + port.id +
                    " has a runtime parameter value without a materialized binding or data link"
                );
            }
            if (port.required) {
                throw std::runtime_error(
                    "node " + node.runtime.id + " required input port " + port.id + " is unbound"
                );
            }
        }
        if (node.runtime.type != "pointInput") {
            config.nodes.push_back(std::move(node.runtime));
        }
    }

    if (executionEdges.size() > config.maxEdges) {
        throw std::runtime_error("V2 executable edge count exceeds compile.maxEdges");
    }
    for (const auto& edgeValue : executionEdges) {
        GraphEmsEdgeConfig edge;
        edge.from = edgeValue.first;
        edge.to = edgeValue.second;
        config.edges.push_back(std::move(edge));
    }
    validateGraph(config, "2");
    for (const auto& node : config.nodes) {
        if (node.type == "clusterDispatch" && !paramBool(node, "zeroOnInvalid", true)) {
            throw std::runtime_error(
                "production clusterDispatch requires zeroOnInvalid=true; "
                "unsafe hold-last behavior is limited to explicit migration/test loaders"
            );
        }

    }
    return config;
}

}  // namespace

GraphEmsConfig GraphEmsConfig::loadFromFile(const std::string& path) {
    std::string digest;
    // ConfigLoader can retain a cwd-relative reference when that file exists.
    // Capture the actual load location; do not resolve it later in the monitor.
    // Avoid std::filesystem: the Allwinner production compiler is GCC 6.3.1.
    std::string sourcePath = path;
#ifdef _WIN32
    std::unique_ptr<char, decltype(&std::free)> absolute(_fullpath(nullptr, path.c_str(), 0), &std::free);
    if (!absolute) throw std::runtime_error("cannot resolve graph load location");
    sourcePath = absolute.get();
#else
    if (path.empty() || path.front() != '/') {
        std::unique_ptr<char, decltype(&std::free)> directory(getcwd(nullptr, 0), &std::free);
        if (!directory) throw std::runtime_error("cannot resolve graph load location");
        sourcePath = std::string(directory.get()) + "/" + path;
    }
#endif
    const auto root = readGraphJson(sourcePath, &digest);
    auto config = parseExecutableV2Graph(root.asObject());
    config.sourceSha256 = std::move(digest);
    config.sourcePath = sourcePath;
    return config;
}

GraphEmsConfig GraphEmsConfig::loadFromText(const std::string& text) {
    const auto root = JsonParser(text).parse();
    if (!root.isObject()) throw std::runtime_error("graph EMS config must be a JSON object");
    return parseExecutableV2Graph(root.asObject());
}

GraphEmsConfig GraphEmsConfig::loadLegacyV1ForMigration(const std::string& path) {
    const auto root = readGraphJson(path);
    return parseLegacyV1Graph(root.asObject());
}

GraphEmsEngine::GraphEmsEngine(
    GraphEmsConfig config,
    PointStoreRouter& router,
    std::int64_t defaultTtlMs,
    std::string stateFile,
    std::unordered_map<std::string, std::string> profile,
    std::string ruleCode
) : config_(std::move(config)),
    router_(router),
    defaultTtlMs_(defaultTtlMs),
    stateFile_(std::move(stateFile)),
    profile_(std::move(profile)),
    ruleCode_(ruleCode.empty() ? config_.graphCode : std::move(ruleCode)) {
    executionOrder_ = executionOrder(config_);
    validatePolicyRoutes(config_);

    for (const auto& node : config_.nodes) {
        if (node.type == "clusterDispatch" || node.type=="confirmedControlWrite") validateGenericNode(node,config_);
        if (node.type == "policyModel") {
            validateGenericNode(node,config_);
            auto& binding = policies_[node.id];
            if (node.params.count("siteInputs.count")) {
                binding.siteId = node.params.at("siteId");
                binding.bindingVersion = paramIndex(node, "bindingVersion");
                const auto inputs = paramIndexes(node, "siteInputs");
                std::set<unsigned> used;
                for (unsigned i=0; i<inputs.size(); ++i) {
                    const auto route = router_.routeByIndex(inputs[i]);
                    if (!route || !used.insert(inputs[i]).second || route->commandMailbox ||
                        route->meterCode + "/" + route->pointCode != node.params.at("siteCodes." + std::to_string(i)))
                        throw std::runtime_error("siteInputs point binding mismatch");
                    binding.siteInputs[i] = inputs[i];
                }
            } else {
                const auto inputs = paramIndexes(node, "featureIndexes");
                std::copy(inputs.begin(), inputs.end(), binding.features.begin());
                binding.ratedKw = *paramDouble(node, "ratedKw");
            }
            binding.operatorPauseIndex=paramIndex(node,"operatorPauseIndex",0);
            binding.operatorRemotePermitIndex=paramIndex(node,"operatorRemotePermitIndex",0);
            if (binding.operatorPauseIndex) {
                const auto command=router_.routeByIndex(binding.operatorPauseIndex);
                const auto permit=router_.routeByIndex(binding.operatorRemotePermitIndex);
                if (!command || command->commandMailbox || command->derived || command->retain ||
                    (command->protocolType!="ems_virtual" && command->interfaceType!="compute") ||
                    !permit || permit->commandMailbox || permit->writable || permit->retain)
                    throw std::runtime_error("invalid policy pause command or remote permit route");
                if (stateFile_.empty())
                    throw std::runtime_error("policy pause requires a persistent graphStateFile");
            }
            binding.manualResetIndex=paramIndex(node,"manualResetIndex",0);
            if (binding.manualResetIndex) {
                const auto route=router_.routeByIndex(binding.manualResetIndex);
                if (!route || route->commandMailbox || (route->protocolType!="ems_virtual" && route->interfaceType!="compute"))
                    throw std::runtime_error("policy reset requires a virtual point");
            }
            if (controlledPolicy(node)) {
                for (unsigned i=0;i<binding.actions.size();++i) {
                    const auto index=paramIndex(node,policyActions[i]);
                    const auto route=router_.routeByIndex(index);
                    if (!route || route->derived || route->writable || route->retain || route->commandMailbox ||
                        (route->protocolType!="ems_virtual" && route->interfaceType!="compute"))
                        throw std::runtime_error("policy actions require non-writable virtual points");
                    binding.actions[i]=index;
                }
            }
            for (unsigned i = 0; i < binding.diagnostics.size(); ++i) {
                const auto index = paramIndex(node, policyDiagnostics[i]);
                const auto route = router_.routeByIndex(index);
                if (!route || route->derived || route->writable || route->retain || route->commandMailbox ||
                    (route->protocolType != "ems_virtual" && route->interfaceType != "compute"))
                    throw std::runtime_error("policyModel requires non-writable virtual diagnostic points");
                binding.diagnostics[i] = index;
            }
        }
        if (node.type != "confirmedControlWrite") continue;
        confirmedControls_.emplace(node.id, ConfirmedControl{});
    }
    const bool controlled=std::any_of(policies_.begin(),policies_.end(),
                                      [](const auto& entry) { return entry.second.controlled() || entry.second.operatorPauseIndex; });
    if (!confirmedControls_.empty() || (controlled && !stateFile_.empty())) {
        if (stateFile_.empty()) throw std::runtime_error("confirmedControlWrite requires a persistent graphStateFile");
        makeDirectory(directoryOf(stateFile_));
        const auto lockPath = stateFile_ + ".commands.lock";
#ifdef _WIN32
        const auto handle = CreateFileA(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("command state already owned or unavailable");
        commandStateLock_ = std::shared_ptr<void>(handle, [](void* p) { CloseHandle(p); });
#else
        const int fd = ::open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) throw std::runtime_error("command state lock unavailable");
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) { ::close(fd); throw std::runtime_error("command state already owned"); }
        commandStateLock_ = std::shared_ptr<void>(new int(fd), [](void* p) { ::close(*static_cast<int*>(p)); delete static_cast<int*>(p); });
#endif
    }

    std::set<std::uint32_t> indexes;
    for (const auto& node : config_.nodes) {
        if (!shouldRunNode(node)) {
            continue;
        }
        for (const auto& param : node.params) {
            try {
                std::size_t consumed = 0;
                const auto candidate = std::stoull(param.second, &consumed);
                if (consumed == param.second.size() && candidate > 0 &&
                    candidate <= std::numeric_limits<std::uint32_t>::max() &&
                    router_.routeByIndex(static_cast<std::uint32_t>(candidate))) {
                    indexes.insert(static_cast<std::uint32_t>(candidate));
                }
            } catch (...) {
            }
        }
    }
    const auto outputIndexes = stateOutputIndexes();
    indexes.insert(outputIndexes.begin(), outputIndexes.end());
    snapshotIndexes_.assign(indexes.begin(), indexes.end());
}

void GraphEmsEngine::setOptions(const GraphEmsEngineOptions& options) {
    for (const auto& policy : policies_)
        for (auto index : policy.second.diagnostics)
            if (options.mappedOutputIndexes.count(index))
                throw std::runtime_error("policyModel diagnostics cannot be mapped to device writes");
    for (const auto& policy:policies_)
        for (auto index:policy.second.actions)
            if (index && options.mappedOutputIndexes.count(index))
                throw std::runtime_error("policy actions require an explicit control node");
    options_ = options;
}

unsigned GraphEmsEngine::PolicyBinding::flags() const noexcept {
    return safety.hardwareLockout | (safety.frozen<<1) | (safety.lockCharge<<2) |
        (safety.lockDischarge<<3) | (safety.waitingForStart<<4) | (safety.voltageStop<<5) |
        (safety.operatorPausing<<6) | (safety.operatorPaused<<7) | (safety.operatorRecovering<<8);
}

SiteObservation GraphEmsEngine::sampleSite(PolicyBinding& binding,const SiteLimits& d,
                                           std::int64_t nowMs,bool& reset) noexcept {
    SiteObservation sample{};
    sample.valid=nowMs>0;
    if (!sample.valid) return sample;
    sample.authorized=!commandStateFault_;
    sample.utcMinute=nowMs>0 ? static_cast<int>((nowMs/60000)%1440) : -1;
    const auto futureSkew=options_.maxInputFutureSkewMs;
    const auto withinFuture=[&](std::int64_t ts) { return futureSkew<=0 || ts-nowMs<=futureSkew; };
    const auto fresh=[&](const PointSnapshot& point,unsigned age) {
        return point.quality==1 && !point.stale && std::isfinite(point.value) && point.ts>0 &&
            withinFuture(point.ts) && nowMs-point.ts<=age;
    };
    std::int64_t fastMs=0, powerOldest=INT64_MAX, powerNewest=0;
    bool fastValid=true;
    // 每组三相一起更新或一起保持，避免把旧的一相拼到新的两相上。保护和写回执从不借用缓存。
    for (unsigned first=0;first<SitePointCount;) {
        const unsigned end=first+(first<GridTotal ? 3 : 1);
        const bool meter=first<PcsP || first==GridTotal || first==Auxiliary ||
                         first==DemandMean || first==DemandSlope;
        const bool battery=first>=BatterySoc && first<=AvailableDischarge;
        const unsigned age=meter ? d.slowMeterMaxAgeMs : (battery ? d.bmsMaxAgeMs : d.fastMaxAgeMs);
        bool valid=true;
        std::int64_t oldest=INT64_MAX,newest=0;
        for (unsigned i=first;i<end;++i) {
            const auto point=snapshotPoints_.find(binding.siteInputs[i]);
            if (point==snapshotPoints_.end() || !fresh(point->second,age)) {
                valid=false;
                continue;
            }
            sample.points[i]=point->second.value;
            oldest=std::min(oldest,point->second.ts);
            newest=std::max(newest,point->second.ts);
        }
        if (valid && newest-oldest<=d.groupMaxSkewMs) {
            // 电压更新不能证明两块有功表也更新了，任一相仍是旧值时禁止腾库增放。
            if (d.headroomRelease.enabled && (first==GridP || first==BranchP)) {
                powerOldest=std::min(powerOldest,oldest);
                powerNewest=std::max(powerNewest,newest);
                for (unsigned i=first;i<end;++i) {
                    auto& previous=binding.powerTimestamps[(first==GridP ? 0 : 3)+i-first];
                    const auto ts=snapshotPoints_.find(binding.siteInputs[i])->second.ts;
                    if (ts<=previous || (!previous && nowMs-ts>d.periodMs)) sample.powerHeld=true;
                    previous=std::max(previous,ts);
                }
            }
            binding.missed[first]=0;
            binding.timestamps[first]=oldest;
            for (unsigned i=first;i<end;++i) binding.lastValues[i]=sample.points[i];
            if (!meter && !battery) fastMs=std::max(fastMs,newest);
            if (first==BranchU) sample.slowMs=sample.slowSequence=binding.lastBranchMs=newest;
        } else if ((meter || battery) && binding.timestamps[first]>0 &&
                   binding.missed[first]<d.slowHoldTicks &&
                   nowMs-binding.timestamps[first]<=age+std::int64_t(d.periodMs)*d.slowHoldTicks &&
                   withinFuture(binding.timestamps[first])) {
            ++binding.missed[first];
            sample.held=true;
            for (unsigned i=first;i<end;++i) sample.points[i]=binding.lastValues[i];
            if (first==BranchU) sample.slowMs=sample.slowSequence=binding.lastBranchMs;
        } else {
            sample.valid=false;
            if (!meter && !battery) fastValid=false;
        }
        first=end;
    }
    // 两块表各自合格也可能相隔过久，不能用不同时刻的差值增加放电。
    if (powerNewest && powerNewest-powerOldest>d.maxSkewMs) sample.powerHeld=true;
    // 校时回拨时只推进确实换过的采样。重复读取同一组快点不能累计恢复次数。
    if (fastValid) {
        sample.sampleMs=fastMs;
        if (futureSkew>0 && fastMs!=binding.lastFastMs && fastMs<=binding.safety.lastSample &&
            binding.safety.lastSample-fastMs<=futureSkew && binding.safety.lastSample<INT64_MAX)
            sample.sampleMs=binding.safety.lastSample+1;
        binding.lastFastMs=fastMs;
        if (sample.sampleMs>0) sample.utcMinute=static_cast<int>((sample.sampleMs/60000)%1440);
    }
    if (binding.operatorPauseIndex) {
        const auto permit=snapshotPoints_.find(binding.operatorRemotePermitIndex);
        sample.authorized=sample.authorized && permit!=snapshotPoints_.end() &&
            fresh(permit->second,d.fastMaxAgeMs) && permit->second.value==1;
        // 暂停可重复采到。只接受本次启动后新写入的恢复指令，拒绝重放和未来时标。
        const bool firstScan=!binding.lastOperatorMs;
        if (firstScan) binding.lastOperatorMs=nowMs;
        const auto command=snapshotPoints_.find(binding.operatorPauseIndex);
        if (command!=snapshotPoints_.end() && fresh(command->second,d.fastMaxAgeMs)) {
            const auto& point=command->second;
            sample.operatorPause=point.value==1;
            if (futureSkew>0 && point.value==0 && point.ts<binding.lastOperatorMs &&
                binding.lastOperatorMs-point.ts<=futureSkew) {
                // 回拨时只接受归零，不降低恢复指令的时间门槛，防止旧的 2 再次生效。
                binding.resumeHeld=false;
            } else if (firstScan || point.ts>binding.lastOperatorMs) {
                sample.operatorResume=point.value==2 && !binding.resumeHeld &&
                    point.ts>binding.lastOperatorMs && point.ts<=nowMs;
                binding.lastOperatorMs=std::max(binding.lastOperatorMs,point.ts);
                binding.resumeHeld=point.value==2;
            }
        }
    }
    if (binding.manualResetIndex) {
        const auto point=snapshotPoints_.find(binding.manualResetIndex);
        if (point==snapshotPoints_.end() || !fresh(point->second,d.fastMaxAgeMs)) binding.resetLow=false;
        else if (point->second.ts>binding.lastResetMs ||
                 (futureSkew>0 && point->second.value==0 && point->second.ts<binding.lastResetMs &&
                  binding.lastResetMs-point->second.ts<=futureSkew)) {
            reset=binding.resetLow && point->second.value==1;
            binding.resetLow=point->second.value==0;
            binding.lastResetMs=point->second.ts;
        }
    }
    return sample;
}

void GraphEmsEngine::runPolicyModel(PolicyBinding& binding, std::int64_t nowMs) noexcept {
    if (binding.bindingVersion) {
        auto& stats = policyObservation_;
        stats.site = true;
        stats.controlled=binding.controlled();
        binding.commands={};
        stats.siteModelVersion = 0;
        stats.clipDeltaKw = stats.inferenceUs = 0;
        stats.fallback = PolicyFallbackReason::InvalidLimits;
        stats.rollback = options_.policyStore ? options_.policyStore->rollbackReason() : PolicyFallbackReason::None;
        stats.version = 0;
        stats.sha.fill(0);
        SiteResult result{};
        result.status = SiteStatus::STOP_REQUIRED;
        result.box.reasons = MissingInput;
        if (options_.siteStore) {
            SiteLimitsStore::Read read(*options_.siteStore);
            const auto* limits = read.get();
            if (limits && limits->bindingVersion == binding.bindingVersion &&
                limits->siteId == binding.siteId && limits->periodMs == options_.sitePeriodMs) {
                stats.version = limits->revision;
                std::copy_n(limits->sha,65,stats.sha.begin());
                bool reset=false;
                const auto sample=sampleSite(binding,*limits,nowMs,reset);
                if (reset && binding.safety.hardwareLockout && sample.valid && !sample.held &&
                    sample.points[DeviceEnabled]==0 && sample.points[DeviceProtection]==0 &&
                    sample.points[ConfirmedP]==0 && sample.points[ConfirmedP+1]==0 &&
                    sample.points[ConfirmedP+2]==0) {
                    // 复位入口消耗本拍，不能再次计入回窗。
                    resetHardwareLockout(*limits,sample,binding.safety);
                    result.box.reasons=binding.safety.hardwareLockout ? HardwareLockout : WaitingForStart;
                    if (binding.safety.operatorPaused) result.box.reasons|=OperatorPaused;
                    if (binding.safety.frozen) result.status=SiteStatus::UNKNOWN_WRITE;
                } else result=binding.shield.applySite(*limits,sample,binding.safety);
                const auto rule=result;
                PolicyV2Result baseline{};
                baseline.steps=rule.steps;
                auto* store = options_.policyStore;
                if (rule.box.physicalOnly) {
                    // 这拍只执行规则，沿用模型代次以免把候选观察窗切断。
                    baseline.generation=binding.universal.generation;
                    stats.fallback=PolicyFallbackReason::None;
                } else if (result.status == SiteStatus::RULE_ONLY && store) {
                    const auto start = std::chrono::steady_clock::now();
                    const auto model = store->inferSite(*limits,sample,binding.safety,result,binding.universal);
                    stats.inferenceUs = std::chrono::duration<double,std::micro>(
                        std::chrono::steady_clock::now()-start).count();
                    baseline=model;
                    stats.siteModelVersion = model.version;
                    stats.clipDeltaKw = model.clipKw;
                    stats.fallback = model.reason;
                    if (model.reason == PolicyFallbackReason::None && !verifySiteSteps(*limits,rule.box,model.steps)) {
                        stats.fallback=PolicyFallbackReason::SevereViolation;
                        baseline.steps=rule.steps;
                        baseline.reason=stats.fallback;
                        store->reportFault(model.generation,stats.fallback,policyClockMs());
                    } else if (model.reason == PolicyFallbackReason::None) {
                        store->recordHealthy(model.generation,policyClockMs());
                        result.status = SiteStatus::MODEL_OK;
                        result.steps = model.steps;
                    } else if (model.generation && model.reason != PolicyFallbackReason::InvalidLimits) {
                        store->reportFault(model.generation,model.reason,policyClockMs());
                    }
                }
                if (result.status==SiteStatus::RULE_ONLY || result.status==SiteStatus::MODEL_OK) {
                    if (verifySiteSteps(*limits,rule.box,result.steps)) {
                        for (unsigned i=0;i<3;++i) binding.commands[i]=result.steps[i]/10.;
                        binding.commands[3]=1;
                    } else {
                        result.status=SiteStatus::STOP_REQUIRED;
                        result.steps={};
                        result.box.reasons|=NoIntegerAction;
                    }
                }
                binding.commands[4]=result.startEligible;
                binding.commands[5]=sample.points[DeviceEnabled]==1 &&
                    (binding.safety.hardwareLockout || (result.box.reasons&(Protection|GridTrip)) ||
                     (result.status==SiteStatus::STOP_REQUIRED && !binding.safety.operatorPaused &&
                      !binding.safety.operatorRecovering));
                if (options_.candidate) {
                    CandidateIdentity identity{baseline.generation,limits->revision,limits->bindingVersion,1,kPolicySchemaV2};
                    options_.candidate->dispatch({*limits,sample,binding.safety,rule,baseline,identity,
                                                  policyClockMs(),nowMs,stats.cycles+1});
                }
            }
        }
        stats.status = result.status;
        stats.steps = result.steps;
        stats.reasons = result.box.reasons;
        ++stats.cycles;
        if (result.status != SiteStatus::RULE_ONLY && result.status != SiteStatus::MODEL_OK &&
            result.status != SiteStatus::PAUSED) ++stats.degradedCycles;
        binding.values = {{0., double(stats.version), double(stats.status), double(stats.reasons),
                           double(binding.safety.lockCharge), double(binding.safety.lockDischarge)}};
        binding.publish = true;
        return;
    }
    // 原样读取 48 个工程量。S1、S2 的每相上限在推理后由 policyLimits 结合电压和负荷换算。
    PolicyFeatureFrame frame{};
    frame.signConvention = PolicySignConvention::PositiveCharge;
    for (unsigned i = 0; i < binding.features.size(); ++i) {
        const auto found = snapshotPoints_.find(binding.features[i]);
        if (found == snapshotPoints_.end() || found->second.quality != 1 || found->second.stale ||
            !(std::abs(found->second.value) <= std::numeric_limits<float>::max()) ||
            (options_.maxInputFutureSkewMs > 0 && found->second.expireAt &&
             found->second.ts > nowMs && found->second.ts - nowMs > options_.maxInputFutureSkewMs)) {
            frame.missingMask |= 1ULL << i;
        } else {
            frame.values[i] = static_cast<float>(found->second.value);
        }
    }
    auto& observation = policyObservation_;
    auto* store = options_.policyStore;
    const auto start = std::chrono::steady_clock::now();
    const auto inference = store ? store->infer(frame) : PolicyInference{};
    observation.inferenceUs = std::chrono::duration<double, std::micro>(
        std::chrono::steady_clock::now() - start).count();
    if (binding.generation != inference.generation) {
        binding.shield = EdgePolicyShield();
        binding.generation = inference.generation;
    }
    PolicyShieldInput input{};
    input.elapsedMs = observation.inferenceUs / 1000;
    input.baseline.signConvention = PolicySignConvention::PositiveCharge;
    input.model = inference.action;
    if (!policyLimits(frame, binding.ratedKw, input)) input.ratedKw = 0;
    const auto guarded = binding.shield.apply(input);
    observation.version = inference.version;
    observation.clipDeltaKw = 0;
    if (inference.valid && guarded.reason == PolicyFallbackReason::None) {
        for (unsigned phase = 0; phase < 3; ++phase)
            observation.clipDeltaKw += std::abs(guarded.action.p[phase].kw - inference.action.p[phase].kw);
    }
    observation.fallback = inference.valid ? guarded.reason : PolicyFallbackReason::InvalidModel;
    ++observation.cycles;
    if (store && observation.fallback == PolicyFallbackReason::None)
        store->recordHealthy(inference.generation,policyClockMs());
    if (observation.fallback != PolicyFallbackReason::None) {
        ++observation.degradedCycles;
        if (store && inference.version)
            store->reportFault(inference.generation, observation.fallback, policyClockMs());
    }
    observation.rollback = store ? store->rollbackReason() : PolicyFallbackReason::None;
    // 这里仅写固定数组。整张图计算完后再发布，避免推理过程中分配内存或进入共享内存锁。
    binding.values = {{inference.valid ? 1.0 : 0.0, double(inference.version), observation.inferenceUs,
                       observation.clipDeltaKw, double(observation.fallback), double(observation.rollback)}};
    binding.publish = true;
}

void GraphEmsEngine::publishPolicyActions(PolicyBinding& binding,std::int64_t nowMs,GraphEmsRunResult& result) {
    if (!binding.controlled()) return;
    // 最后发布许可。任一端口失败时本拍的所有写节点都不得沿用旧值。
    for (unsigned i:{0u,1u,2u,4u,5u,3u}) {
        if (!set(binding.actions[i],binding.commands[i],nowMs,options_.sitePeriodMs).accepted)
            throw std::runtime_error("policy action publication rejected");
        ++result.latestWrites;
    }
    binding.ready=true;
}

bool GraphEmsEngine::currentPolicyAction(const GraphEmsNodeConfig& node,std::int64_t nowMs) const {
    if (policies_.empty()) return true;
    const auto index=paramIndex(node,"inputIndex");
    for (const auto& entry:policies_) {
        const auto& binding=entry.second;
        if (!binding.controlled()) continue;
        for (unsigned i=0;i<binding.actions.size();++i) if (binding.actions[i]==index) {
            if (!binding.ready || (commandStateFault_ && i!=5)) return false;
            const auto point=latestPoint(index,nowMs);
            if (!point || point->ts!=nowMs || point->value!=binding.commands[i]) return false;
            if (i>=4) return node.type=="confirmedControlWrite" || binding.commands[i]==1;
            const auto permit=latestPoint(binding.actions[3],nowMs);
            return permit && permit->ts==nowMs && permit->value==binding.commands[3];
        }
    }
    return true;
}

void GraphEmsEngine::publishPolicyDiagnostics(std::int64_t nowMs, GraphEmsRunResult& result) {
    for (auto& item : policies_) {
        auto& binding = item.second;
        if (!binding.publish) continue;
        binding.publish = false;
        for (unsigned i = 0; i < binding.diagnostics.size(); ++i) {
            if (set(binding.diagnostics[i], binding.values[i], nowMs).accepted) ++result.latestWrites;
            else result.errors.push_back(item.first + ": policyModel diagnostic output rejected");
        }
    }
}

GraphEmsRunResult GraphEmsEngine::runOnce(std::int64_t nowMs) {
    return runOnce(nowMs, std::numeric_limits<std::size_t>::max());
}

GraphEmsRunResult GraphEmsEngine::runOnce(std::int64_t nowMs, std::size_t maxDeviceWrites) {
    return runOnce(nowMs, maxDeviceWrites, {});
}

GraphEmsRunResult GraphEmsEngine::runOnce(std::int64_t nowMs, std::size_t maxDeviceWrites,
                                        const std::function<std::int64_t()>& snapshotClock) {
    GraphEmsRunResult result;
    maxDeviceWritesThisRun_ = maxDeviceWrites;
    for (auto& policy:policies_) policy.second.ready=false;
    if (!stateRestored_) {
        try {
            restoreState(nowMs);
        } catch (const std::exception& ex) {
            if (!confirmedControls_.empty() || !policies_.empty()) commandStateFault_ = true;
            result.errors.push_back(std::string("restoreState: ") + ex.what());
        }
        stateRestored_ = true;
    }
    snapshotPoints_.clear();
    snapshotValues_.clear();
    snapshotResolvedIndexes_.clear();
    const auto snapshot = router_.getLatestByIndexes(snapshotIndexes_, nowMs);
    // Producers can publish during capture; validate the entire snapshot at completion.
    if (snapshotClock) nowMs = snapshotClock();
    snapshotResolvedIndexes_.insert(snapshotIndexes_.begin(), snapshotIndexes_.end());
    for (const auto& value : snapshot) {
        const bool stale = value.stale || (value.expireAt > 0 && nowMs > value.expireAt);
        snapshotPoints_[value.index] = PointSnapshot{value.value, value.quality, value.ts, stale};
        snapshotPoints_[value.index].expireAt = value.expireAt;
        if (value.quality == 1 && !stale && std::isfinite(value.value)) {
            snapshotValues_[value.index] = value.value;
        }
    }
    snapshotActive_ = true;

    for (const auto* nodePtr : executionOrder_) {
        const auto& node = *nodePtr;
        clusterInputAuthorization_ = NullOpt;
        clusterLineageInvalid_ = false;
        propagateClusterLineage_ = node.type == "formula" || node.type == "powerConstraint";
        if (!shouldRunNode(node)) {
            continue;
        }
        try {
            if (node.type == "meterAverage") {
                runMeterAverage(node, nowMs, result);
            } else if (node.type == "derivedLoad") {
                runDerivedLoad(node, nowMs, result);
            } else if (node.type == "bmsDerived") {
                runBmsDerived(node, nowMs, result);
            } else if (node.type == "cosCompensation") {
                runCosCompensation(node, nowMs, result);
            } else if (node.type == "voltageCompensation") {
                runVoltageCompensation(node, nowMs, result);
            } else if (node.type == "chargeDischarge") {
                runChargeDischarge(node, nowMs, result);
            } else if (node.type == "chargeDischargeCycleTest") {
                runChargeDischargeCycleTest(node, nowMs, result);
            } else if (node.type == "gridReserve") {
                runGridReserve(node, nowMs, result);
            } else if (node.type == "timedChargeDischarge") {
                runTimedChargeDischarge(node, nowMs, result);
            } else if (node.type == "photovoltaicCharge") {
                runPhotovoltaicCharge(node, nowMs, result);
            } else if (node.type == "phaseBalance") {
                runPhaseBalance(node, nowMs, result);
            } else if (node.type == "flexiblePhaseBalance") {
                runFlexiblePhaseBalance(node, nowMs, result);
            } else if (node.type == "skOverride") {
                runSkOverride(node, nowMs, result);
            } else if (node.type == "reserveCapacity") {
                runReserveCapacity(node, nowMs, result);
            } else if (node.type == "formula") {
                runFormula(node, nowMs, result);
            } else if (node.type == "timeSource") {
                runTimeSource(node, nowMs, result);
            } else if (node.type == "windowAggregate") {
                runWindowAggregate(node, nowMs, result);
            } else if (node.type == "voltageQualification") {
                runVoltageQualification(node, nowMs, result);
            } else if (node.type == "scheduleSelect") {
                runScheduleSelect(node, nowMs, result);
            } else if (node.type == "policyModel") {
                auto& binding=policies_.at(node.id);
                const unsigned before=binding.flags();
                const bool latched=binding.safety.headroomLatch;
                const auto since=binding.safety.headroomSinceMs;
                const auto revision=binding.safety.headroomRevision;
                runPolicyModel(binding,nowMs);
                if (before!=binding.flags()) {
                    stateSaved_=false;
                    try {
                        saveState(nowMs,true);
                        headroomSavePending_=false;
                    } catch (const std::exception& ex) {
                        commandStateFault_=true;
                        result.errors.push_back(node.id + ": " + ex.what());
                        // 落盘失败仍须撤销旧许可、发布停机。禁止放行功率或启动。
                        if (binding.commands[3] || binding.commands[4]) binding.commands={};
                        if (binding.operatorPauseIndex) {
                            // 磁盘未确认时不能向操作员报告已成功交权。
                            policyObservation_.status=SiteStatus::NO_AUTH;
                            policyObservation_.reasons|=MissingAuthority;
                            policyObservation_.steps={};
                            binding.values[2]=double(policyObservation_.status);
                            binding.values[3]=double(policyObservation_.reasons);
                        }
                    }
                } else if (latched!=binding.safety.headroomLatch || since!=binding.safety.headroomSinceMs ||
                           revision!=binding.safety.headroomRevision) {
                    // 软锁存随本次扫描末尾强制保存，失败后重试，不撤销控制许可。
                    headroomSavePending_=true;
                }
                publishPolicyActions(binding,nowMs,result);
            } else if (node.type == "clusterDispatch") {
                runClusterDispatch(node, nowMs, result);
            } else if (node.type == "phaseArbiter") {
                runPhaseArbiter(node, nowMs, result);
            } else if (node.type == "powerConstraint") {
                runPowerConstraint(node, nowMs, result);
            } else if (node.type == "switch") {
                runSwitch(node, nowMs, result);
            } else if (node.type == "controlGate") {
                runControlGate(node, nowMs, result);
            } else if (node.type == "feedbackVerify") {
                runFeedbackVerify(node, nowMs, result);
            } else if (node.type == "manualRecovery" || node.type == "feedbackRecovery") {
                runManualRecovery(node, nowMs, result);
            } else if (node.type == "controlWrite") {
                if (currentPolicyAction(node,nowMs)) runControlWrite(node, nowMs, result);
            } else if (node.type == "confirmedControlWrite") {
                runConfirmedControlWrite(node, nowMs, result);
            } else if (node.type == "rateLimit") {
                runRateLimit(node, nowMs, result);
            } else if (node.type == "hysteresis") {
                runHysteresis(node, nowMs, result);
            } else if (node.type == "debounce") {
                runDebounce(node, nowMs, result);
            } else if (node.type == "sequence") {
                runSequence(node, nowMs, result);
            } else if (node.type == "pcsPowerSolve") {
                runPcsPowerSolve(node, nowMs, result);
            } else if (node.type == "pcsWriteback") {
                runPcsWriteback(node, nowMs, result);
            }
        } catch (const std::exception& ex) {
            result.errors.push_back(node.id + ": " + ex.what());
        }
    }
    try {
        saveState(nowMs,headroomSavePending_);
        headroomSavePending_=false;
    } catch (const std::exception& ex) {
        // 硬安全位和命令回执仍在各自的写入屏障中处理失败。
        if (!headroomSavePending_ && (!confirmedControls_.empty() || !policies_.empty())) {
            commandStateFault_ = true;
            for (auto& entry : confirmedControls_) entry.second.trip(-3);
        }
        result.errors.push_back(std::string("saveState: ") + ex.what());
    }
    snapshotActive_ = false;
    publishPolicyDiagnostics(nowMs, result);
    return result;
}

void GraphEmsEngine::observeClusterInput(const Optional<PointSnapshot>& point) const {
    if (!snapshotActive_ || !propagateClusterLineage_ || clusterLineageInvalid_) return;
    if (!point || point->quality != 1 || point->stale || !point->clusterAuthorization) {
        clusterLineageInvalid_ = true;
        clusterInputAuthorization_ = NullOpt;
        return;
    }
    const auto& next = *point->clusterAuthorization;
    if (clusterInputAuthorization_) {
        const auto& current = *clusterInputAuthorization_;
        if (current.version != next.version || current.flags != next.flags ||
            current.kernelBootId != next.kernelBootId || current.authorityEpoch != next.authorityEpoch ||
            current.dispatchSequence != next.dispatchSequence || current.notAfterMonotonicMs != next.notAfterMonotonicMs ||
            current.authorityStoreName != next.authorityStoreName) {
            clusterLineageInvalid_ = true;
            clusterInputAuthorization_ = NullOpt;
            return;
        }
    }
    clusterInputAuthorization_ = next;
}

Optional<GraphEmsEngine::PointSnapshot> GraphEmsEngine::latestPoint(
    std::uint32_t index,
    std::int64_t nowMs
) const {
    if (snapshotActive_) {
        const auto cached = snapshotPoints_.find(index);
        if (cached != snapshotPoints_.end()) {
            observeClusterInput(cached->second);
            return cached->second;
        }
        if (snapshotResolvedIndexes_.find(index) != snapshotResolvedIndexes_.end()) {
            observeClusterInput(NullOpt);
            return NullOpt;
        }
    }
    const auto latest = router_.getLatestByIndex(index, nowMs);
    if (snapshotActive_) {
        snapshotResolvedIndexes_.insert(index);
        if (latest) {
            snapshotPoints_[index] = PointSnapshot{latest->value, latest->quality, latest->ts, latest->stale};
            snapshotPoints_[index].expireAt = latest->expireAt;
            observeClusterInput(snapshotPoints_[index]);
            return snapshotPoints_[index];
        }
    }
    if (!latest) {
        observeClusterInput(NullOpt);
        return NullOpt;
    }
    PointSnapshot point{latest->value, latest->quality, latest->ts, latest->stale};
    point.expireAt = latest->expireAt;
    return point;
}

Optional<double> GraphEmsEngine::latestValue(std::uint32_t index, std::int64_t nowMs) const {
    const auto latest = latestPoint(index, nowMs);
    // Non-finite values (e.g. a NaN float from a field bus) are treated as missing so that
    // comparisons against them can never silently disable a protection.
    if (!latest || latest->quality != 1 || latest->stale || !std::isfinite(latest->value)) return NullOpt;
    // A sample stamped in the future means the wall clock stepped backwards: expiry is no
    // longer trustworthy, so treat it as missing. Never-expiring retained parameters are exempt.
    if (options_.maxInputFutureSkewMs > 0 && latest->expireAt != 0 &&
        latest->ts > nowMs && latest->ts - nowMs > options_.maxInputFutureSkewMs) {
        return NullOpt;
    }
    return latest->value;
}

CommandSubmitResult GraphEmsEngine::set(std::uint32_t index, double value, std::int64_t nowMs, std::int64_t ttlMs) {
    if (!std::isfinite(value)) {
        CommandSubmitResult rejected;
        rejected.message = "graph output value must be finite";
        return rejected;
    }
    PointValue point;
    point.index = index;
    point.value = value;
    point.quality = 1;
    point.ts = nowMs;
    point.expireAt = nowMs + (ttlMs > 0 ? ttlMs : defaultTtlMs_);
    auto result = router_.putLatestByIndex(point);
    if (result.accepted && snapshotActive_) {
        if (options_.onMappedOutput && options_.mappedOutputIndexes.count(index)) {
            options_.onMappedOutput(index, nowMs);
        }
        snapshotResolvedIndexes_.insert(index);
        snapshotValues_[index] = value;
        snapshotPoints_[index] = PointSnapshot{value, 1, nowMs, false};
        snapshotPoints_[index].expireAt = point.expireAt;
        if (propagateClusterLineage_ && !clusterLineageInvalid_)
            snapshotPoints_[index].clusterAuthorization = clusterInputAuthorization_;
    }
    return result;
}

bool GraphEmsEngine::profileEnabled(const std::string& key, bool defaultValue) const {
    const auto it = profile_.find(key);
    if (it == profile_.end()) {
        return defaultValue;
    }
    return stringEnabled(it->second);
}

int GraphEmsEngine::profileInt(const std::string& key, int defaultValue) const {
    const auto it = profile_.find(key);
    if (it == profile_.end()) {
        return defaultValue;
    }
    try {
        return std::stoi(it->second);
    } catch (...) {
        return defaultValue;
    }
}

bool GraphEmsEngine::shouldRunNode(const GraphEmsNodeConfig& node) const {
    if (!node.enabled) {
        return false;
    }
    const char* keys[] = {"profileKey", "profileKey2", "profileKey3", "profileKey4"};
    for (const auto* key : keys) {
        const auto keyIt = node.params.find(key);
        if (keyIt != node.params.end() && !keyIt->second.empty() &&
            !profileEnabled(keyIt->second, true)) {
            return false;
        }
    }
    const char* optionalKeys[] = {
        "optionalProfileKey",
        "optionalProfileKey2",
        "optionalProfileKey3",
        "optionalProfileKey4"
    };
    for (const auto* key : optionalKeys) {
        const auto keyIt = node.params.find(key);
        if (keyIt != node.params.end() && !keyIt->second.empty() &&
            !profileEnabled(keyIt->second, false)) {
            return false;
        }
    }
    const char* disabledKeys[] = {
        "profileDisabledKey",
        "profileDisabledKey2",
        "profileDisabledKey3",
        "profileDisabledKey4"
    };
    for (const auto* key : disabledKeys) {
        const auto keyIt = node.params.find(key);
        if (keyIt != node.params.end() && !keyIt->second.empty() &&
            profileEnabled(keyIt->second, false)) {
            return false;
        }
    }
    const auto profileIntKey = node.params.find("profileIntKey");
    if (profileIntKey != node.params.end() && !profileIntKey->second.empty()) {
        const auto actual = profileInt(profileIntKey->second, 0);
        bool matches = false;
        const char* valueKeys[] = {"profileIntValue", "profileIntValue2", "profileIntValue3", "profileIntValue4"};
        for (const auto* valueKey : valueKeys) {
            const auto value = node.params.find(valueKey);
            if (value != node.params.end() && !value->second.empty() && actual == std::stoi(value->second)) {
                matches = true;
            }
        }
        if (!matches) {
            return false;
        }
    }
    return true;
}

void GraphEmsEngine::restoreState(std::int64_t nowMs) {
    if (stateFile_.empty()) {
        return;
    }
    std::ifstream input(stateFile_.c_str(), std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        if ((!confirmedControls_.empty() || !policies_.empty()) && errno != ENOENT)
            throw std::runtime_error("cannot read existing command state");
        return;
    }
    std::stringstream buffer;
    buffer << input.rdbuf();
    const auto root = JsonParser(buffer.str()).parse();
    const auto& object = root.asObject();
    const auto graphCode = stringValue(object, "graphCode");
    if (!graphCode.empty() && !config_.graphCode.empty() && graphCode != config_.graphCode) {
        if (!confirmedControls_.empty() || !policies_.empty()) throw std::runtime_error("command state belongs to a different graph");
        return;
    }
    if (const auto* records=findValue(object,"siteSafety")) {
        std::set<std::string> seen;
        for (const auto& row:records->asArray().values) {
            const auto& entry=row->asObject();
            const auto id=stringValue(entry,"nodeId");
            auto& binding=policies_.at(id);
            if (!seen.insert(id).second || stringValue(entry,"siteId")!=binding.siteId ||
                uint32Value(entry,"bindingVersion")!=binding.bindingVersion)
                throw std::runtime_error("site safety state binding mismatch");
            auto& state=binding.safety;
            const auto flag=[&](const char* key) {
                const auto* value=findValue(entry,key);
                if (!value || !value->isBool()) throw std::runtime_error("invalid site safety flag");
                return value->asBool();
            };
            state.hardwareLockout=flag("hardwareLockout");
            state.frozen=flag("frozen");
            if (findValue(entry,"operatorPaused") || findValue(entry,"operatorPausing") ||
                findValue(entry,"operatorRecovering")) {
                state.operatorPaused=flag("operatorPaused");
                state.operatorPausing=flag("operatorPausing");
                state.operatorRecovering=flag("operatorRecovering");
                if (state.operatorPaused+state.operatorPausing+state.operatorRecovering>1 ||
                    (state.operatorRecovering && (state.hardwareLockout || state.frozen)))
                    throw std::runtime_error("conflicting policy pause states");
                // 配置撤掉人工入口后不能继续自动恢复或退载。
                if (!binding.operatorPauseIndex && (state.operatorPausing || state.operatorRecovering)) {
                    state.operatorPaused=true;
                    state.operatorPausing=state.operatorRecovering=false;
                }
            }
            state.lockCharge=flag("lockCharge");
            state.lockDischarge=flag("lockDischarge");
            state.waitingForStart=flag("waitingForStart");
            state.voltageStop=flag("voltageStop");
            // 老状态文件没有腾库标记，按未触发恢复。首拍还要复核版本、时窗和两路 SOC。
            if (findValue(entry,"headroomLatch") && flag("headroomLatch")) {
                const auto since=numberValue(entry,"headroomSinceMs");
                if (!(since>0 && since<=9007199254740991. && std::floor(since)==since))
                    throw std::runtime_error("invalid headroom timestamp");
                state.headroomSinceMs=static_cast<std::int64_t>(since);
                state.headroomRevision=uint32Value(entry,"headroomRevision");
                state.headroomLatch=true;
            }
        }
        for (const auto& policy:policies_)
            if (policy.second.bindingVersion && !seen.count(policy.first))
                throw std::runtime_error("missing site safety state");
    }
    if (const auto* records = findValue(object, "commandFlights")) {
        if (stringValue(object, "commandOwner") != ruleCode_)
            throw std::runtime_error("command state owner changed");
        const auto sequence = numberValue(object, "commandSequence");
        if (!std::isfinite(sequence) || sequence < 0 || sequence >= 9007199254740991.0 || std::floor(sequence) != sequence)
            throw std::runtime_error("invalid command sequence");
        commandSequence_ = static_cast<std::uint64_t>(sequence);
        std::set<std::string> seen;
        for (const auto& row : records->asArray().values) {
            const auto& entry = row->asObject();
            const auto id = stringValue(entry, "nodeId");
            const auto found = confirmedControls_.find(id);
            if (found == confirmedControls_.end() || !seen.insert(id).second)
                throw std::runtime_error("command state node changed or duplicated; reconcile original transactions first");
            auto& flight = found->second;
            flight.cmdId = stringValue(entry, "cmdId");
            flight.index = uint32Value(entry, "index");
            flight.value = numberValue(entry, "value");
            const auto requested = numberValue(entry, "requestedAt");
            const auto fault = numberValue(entry, "fault");
            const auto* pending = findValue(entry, "pending");
            if (!pending || !pending->isBool() || !std::isfinite(requested) || requested < 0 ||
                requested > 9007199254740991.0 || std::floor(requested) != requested ||
                !std::isfinite(flight.value) || std::floor(fault) != fault || fault < -4 || fault > 0)
                throw std::runtime_error("invalid saved command state");
            flight.pending = pending->asBool();
            flight.fault = static_cast<int>(fault);
            flight.requestedAt = static_cast<std::int64_t>(requested);
            if (!flight.cmdId.empty()) {
                const auto node = std::find_if(config_.nodes.begin(), config_.nodes.end(), [&](const GraphEmsNodeConfig& n) { return n.id == id; });
                if (flight.cmdId.size() > 63 || flight.requestedAt <= 0 || flight.index != paramIndex(*node, "targetIndex"))
                    throw std::runtime_error("saved command target or identity changed");
            } else if (flight.pending || flight.requestedAt || flight.index) {
                throw std::runtime_error("missing saved command identity");
            }
        }
        if (seen.size() != confirmedControls_.size()) throw std::runtime_error("command state node set changed");
    }
    const auto* pointsValue = findValue(object, "points");
    const auto allowedIndexes = stateOutputIndexes();
    std::set<std::uint32_t> allowed(allowedIndexes.begin(), allowedIndexes.end());
    if (!options_.restoreSetpointOutputs) {
        // Power targets and BMS limits must be recomputed from live inputs after a restart; a
        // restored value would otherwise drive the PCS before any fresh BMS data exists.
        for (const auto index : setpointOutputIndexes()) {
            allowed.erase(index);
        }
    }
    if (pointsValue != nullptr && !pointsValue->isNull()) {
        for (const auto& item : pointsValue->asArray().values) {
            const auto& pointObject = item->asObject();
            const auto index = uint32Value(pointObject, "index");
            const auto* value = findValue(pointObject, "value");
            const auto* timestamp = findValue(pointObject, "ts");
            if (index == 0 || allowed.find(index) == allowed.end() || value == nullptr || !value->isNumber() ||
                !std::isfinite(value->asNumber()) || timestamp == nullptr || !timestamp->isNumber() ||
                !std::isfinite(timestamp->asNumber()) || timestamp->asNumber() <= 0.0 ||
                timestamp->asNumber() > static_cast<double>(nowMs) ||
                timestamp->asNumber() > static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
                continue;
            }
            const auto restoredAt = static_cast<std::int64_t>(timestamp->asNumber());
            const auto ttlMs = std::max<std::int64_t>(0, defaultTtlMs_);
            const auto expireAt = restoredAt > std::numeric_limits<std::int64_t>::max() - ttlMs
                ? std::numeric_limits<std::int64_t>::max()
                : restoredAt + ttlMs;
            PointValue point;
            point.index = index;
            point.value = value->asNumber();
            point.quality = 1;
            point.ts = restoredAt;
            point.expireAt = expireAt;
            point.stale = expireAt > 0 && nowMs > expireAt;
            router_.putLatestByIndex(point);
        }
    }

    const auto* runtimeValue = findValue(object, "runtime");
    if (runtimeValue == nullptr || runtimeValue->isNull()) {
        stateSaved_ = true;
        lastStateSaveAt_ = nowMs;
        return;
    }
    const auto& runtime = runtimeValue->asObject();
    const auto findNode = [&](const std::string& id, const std::string& type) -> const GraphEmsNodeConfig* {
        for (const auto& node : config_.nodes) {
            if (node.id == id && node.type == type && shouldRunNode(node)) {
                return &node;
            }
        }
        return nullptr;
    };

    if (const auto* windows = findValue(runtime, "averageWindows")) {
        for (const auto& item : windows->asArray().values) {
            const auto& windowObject = item->asObject();
            const auto index = uint32Value(windowObject, "index");
            const auto* values = findValue(windowObject, "values");
            if (index == 0 || allowed.find(index) == allowed.end() || values == nullptr) {
                continue;
            }
            std::vector<double> restored;
            for (const auto& value : values->asArray().values) {
                if (restored.size() >= 4096 || !value->isNumber() || !std::isfinite(value->asNumber())) {
                    continue;
                }
                restored.push_back(value->asNumber());
            }
            if (!restored.empty()) {
                averageWindows_[index] = std::move(restored);
            }
        }
    }

    if (const auto* states = findValue(runtime, "voltageQualification")) {
        for (const auto& item : states->asArray().values) {
            const auto& stateObject = item->asObject();
            const auto nodeId = stringValue(stateObject, "nodeId");
            const auto* node = findNode(nodeId, "voltageQualification");
            if (node == nullptr) {
                continue;
            }
            const auto inputCount = paramCount(*node, "inputIndexes");
            const auto readNumbers = [&](const char* key) {
                std::vector<double> values;
                const auto* array = findValue(stateObject, key);
                if (array == nullptr || !array->isArray()) {
                    return values;
                }
                for (const auto& value : array->asArray().values) {
                    if (!value->isNumber() || !std::isfinite(value->asNumber())) {
                        values.clear();
                        return values;
                    }
                    values.push_back(value->asNumber());
                }
                return values;
            };
            const auto sums = readNumbers("sums");
            const auto counts = readNumbers("counts");
            const auto inputTimestamps = readNumbers("lastInputTimestamps");
            const auto averages = readNumbers("lastAverages");
            if (sums.size() != inputCount || counts.size() != inputCount || averages.size() != inputCount ||
                (!inputTimestamps.empty() && inputTimestamps.size() != inputCount)) {
                continue;
            }

            VoltageQualityState state;
            state.currentMinuteKey = static_cast<std::int64_t>(numberValue(stateObject, "currentMinuteKey", -1.0));
            if (state.currentMinuteKey < 0 || state.currentMinuteKey > nowMs / 60000LL + 1) {
                continue;
            }
            // Resume the minute bucket, but let the first post-restart run take a fresh sample.
            state.lastSampleAt = 0;
            state.sums = sums;
            state.lastAverages = averages;
            state.counts.reserve(counts.size());
            bool validCounts = true;
            for (const auto count : counts) {
                if (count < 0.0 || count > 1000000.0 || std::floor(count) != count) {
                    validCounts = false;
                    break;
                }
                state.counts.push_back(static_cast<std::uint32_t>(count));
            }
            if (!validCounts) {
                continue;
            }
            state.lastInputTimestamps.assign(inputCount, 0);
            bool validTimestamps = true;
            for (std::size_t i = 0; i < inputTimestamps.size(); ++i) {
                const auto timestamp = inputTimestamps[i];
                if (timestamp < 0.0 || timestamp > static_cast<double>(nowMs) ||
                    std::floor(timestamp) != timestamp) {
                    validTimestamps = false;
                    break;
                }
                state.lastInputTimestamps[i] = static_cast<std::int64_t>(timestamp);
            }
            if (!validTimestamps) {
                continue;
            }
            state.lastMinuteStatus = static_cast<int>(numberValue(stateObject, "lastMinuteStatus", 0.0));
            state.lastMinuteCoverage = numberValue(stateObject, "lastMinuteCoverage", 0.0);
            const auto restorePeriod = [&](const char* prefix, VoltageQualityPeriodState& period) {
                const auto key = std::string(prefix);
                period.key = static_cast<int>(numberValue(stateObject, (key + "Key").c_str(), 0.0));
                period.monitoredMinutes = static_cast<std::uint64_t>(std::max(
                    0.0,
                    numberValue(stateObject, (key + "MonitoredMinutes").c_str(), 0.0)
                ));
                period.overlimitMinutes = static_cast<std::uint64_t>(std::max(
                    0.0,
                    numberValue(stateObject, (key + "OverlimitMinutes").c_str(), 0.0)
                ));
                period.invalidMinutes = static_cast<std::uint64_t>(std::max(
                    0.0,
                    numberValue(stateObject, (key + "InvalidMinutes").c_str(), 0.0)
                ));
                if (period.overlimitMinutes > period.monitoredMinutes) {
                    period = VoltageQualityPeriodState();
                }
            };
            restorePeriod("day", state.day);
            restorePeriod("completedDay", state.completedDay);
            voltageQualityStates_[nodeId] = std::move(state);
        }
    }

    if (const auto* states = findValue(runtime, "feedbackVerify")) {
        for (const auto& item : states->asArray().values) {
            const auto& stateObject = item->asObject();
            const auto nodeId = stringValue(stateObject, "nodeId");
            const auto target = numberValue(stateObject, "target");
            if (findNode(nodeId, "feedbackVerify") == nullptr || !std::isfinite(target)) {
                continue;
            }
            FeedbackVerifyState state;
            state.initialized = boolValue(stateObject, "initialized", true);
            state.target = target;
            state.targetChangedAt = restoredTimestamp(nowMs, numberValue(stateObject, "targetAgeMs"));
            feedbackVerifyStates_[nodeId] = state;
        }
    }

    if (const auto* states = findValue(runtime, "rateLimit")) {
        for (const auto& item : states->asArray().values) {
            const auto& stateObject = item->asObject();
            const auto nodeId = stringValue(stateObject, "nodeId");
            const auto output = numberValue(stateObject, "output");
            if (findNode(nodeId, "rateLimit") == nullptr || !std::isfinite(output)) {
                continue;
            }
            RateLimitState state;
            state.initialized = boolValue(stateObject, "initialized", true);
            state.output = output;
            state.lastRunAt = restoredTimestamp(nowMs, numberValue(stateObject, "lastRunAgeMs"));
            rateLimitStates_[nodeId] = state;
        }
    }

    const auto restoreBooleanStates = [&](const char* key, const std::string& type,
                                          std::unordered_map<std::string, BooleanFilterState>& target) {
        const auto* states = findValue(runtime, key);
        if (states == nullptr) {
            return;
        }
        for (const auto& item : states->asArray().values) {
            const auto& stateObject = item->asObject();
            const auto nodeId = stringValue(stateObject, "nodeId");
            if (findNode(nodeId, type) == nullptr) {
                continue;
            }
            BooleanFilterState state;
            state.initialized = boolValue(stateObject, "initialized", true);
            state.output = boolValue(stateObject, "output", false);
            state.candidate = boolValue(stateObject, "candidate", state.output);
            state.candidateSince = restoredTimestamp(nowMs, numberValue(stateObject, "candidateAgeMs"));
            target[nodeId] = state;
        }
    };
    restoreBooleanStates("hysteresis", "hysteresis", hysteresisStates_);
    restoreBooleanStates("debounce", "debounce", debounceStates_);

    if (const auto* states = findValue(runtime, "sequence")) {
        for (const auto& item : states->asArray().values) {
            const auto& stateObject = item->asObject();
            const auto nodeId = stringValue(stateObject, "nodeId");
            const auto* node = findNode(nodeId, "sequence");
            const auto current = static_cast<int>(numberValue(stateObject, "current", -1.0));
            if (node == nullptr) {
                continue;
            }
            bool configured = false;
            const auto count = paramCount(*node, "states");
            for (std::size_t i = 0; i < count; ++i) {
                if (static_cast<int>(paramDouble(*node, "states." + std::to_string(i) + ".id").value()) == current) {
                    configured = true;
                    break;
                }
            }
            if (!configured) {
                continue;
            }
            SequenceState state;
            state.initialized = boolValue(stateObject, "initialized", true);
            state.current = current;
            state.enteredAt = restoredTimestamp(nowMs, numberValue(stateObject, "enteredAgeMs"));
            sequenceStates_[nodeId] = state;
        }
    }
    stateSaved_ = true;
    lastStateSaveAt_ = nowMs;
}

void GraphEmsEngine::saveState(std::int64_t nowMs, bool force) {
    if (commandStateFault_) throw std::runtime_error("command state unavailable; original file preserved");
    if (stateFile_.empty()) {
        return;
    }
    const auto saveIntervalMs = std::max(0, profileInt("stateSaveIntervalMs", 5000));
    if (!force && stateSaved_ && nowMs >= lastStateSaveAt_ && nowMs - lastStateSaveAt_ < saveIntervalMs) {
        return;
    }
    const auto indexes = stateOutputIndexes();
    std::vector<StoredPointValue> points;
    const auto latestValues = router_.getLatestByIndexes(indexes, nowMs);
    points.reserve(latestValues.size());
    for (const auto& latest : latestValues) {
        if (latest.quality == 1 && !latest.stale && std::isfinite(latest.value)) {
            points.push_back(latest);
        }
    }
    std::ostringstream output;
    output << "{\n";
    output << "  \"schemaVersion\": \"1.1.0\",\n";
    output << "  \"graphCode\": \"" << jsonEscape(config_.graphCode) << "\",\n";
    output << "  \"savedAt\": " << nowMs << ",\n";
    if (!confirmedControls_.empty()) {
        output << "  \"commandOwner\": \"" << jsonEscape(ruleCode_) << "\",\n";
        output << "  \"commandSequence\": " << commandSequence_ << ",\n";
        output << "  \"commandFlights\": [";
        bool comma = false;
        for (const auto& entry : confirmedControls_) {
            if (comma) output << ',';
            comma = true;
            const auto& f = entry.second;
            output << "{\"nodeId\":\"" << jsonEscape(entry.first) << "\",\"cmdId\":\"" << jsonEscape(f.cmdId)
                   << "\",\"index\":" << f.index << ",\"value\":" << std::setprecision(17) << f.value
                   << ",\"requestedAt\":" << f.requestedAt << ",\"pending\":" << (f.pending ? "true" : "false")
                   << ",\"fault\":" << f.fault << '}';
        }
        output << "],\n";
    }
    bool firstSite=true;
    for (const auto& entry:policies_) {
        const auto& binding=entry.second;
        if (!binding.bindingVersion) continue;
        output << (firstSite ? "  \"siteSafety\": [" : ",");
        firstSite=false;
        const auto& state=binding.safety;
        output << "{\"nodeId\":\"" << jsonEscape(entry.first) << "\",\"siteId\":\"" << jsonEscape(binding.siteId)
               << "\",\"bindingVersion\":" << binding.bindingVersion
               << ",\"hardwareLockout\":" << (state.hardwareLockout ? "true" : "false")
               << ",\"operatorPausing\":" << (state.operatorPausing ? "true" : "false")
               << ",\"operatorPaused\":" << (state.operatorPaused ? "true" : "false")
               << ",\"operatorRecovering\":" << (state.operatorRecovering ? "true" : "false")
               << ",\"frozen\":" << (state.frozen ? "true" : "false")
               << ",\"lockCharge\":" << (state.lockCharge ? "true" : "false")
               << ",\"lockDischarge\":" << (state.lockDischarge ? "true" : "false")
               << ",\"waitingForStart\":" << (state.waitingForStart ? "true" : "false")
               << ",\"headroomLatch\":" << (state.headroomLatch ? "true" : "false")
               << ",\"headroomSinceMs\":" << state.headroomSinceMs
               << ",\"headroomRevision\":" << state.headroomRevision
               << ",\"voltageStop\":" << (state.voltageStop ? "true" : "false") << '}';
    }
    if (!firstSite) output << "],\n";
    output << "  \"points\": [\n";
    output << std::setprecision(15);
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto& point = points[i];
        output << "    {\"index\": " << point.index
               << ", \"value\": " << point.value
               << ", \"ts\": " << point.ts << "}";
        if (i + 1 < points.size()) {
            output << ",";
        }
        output << "\n";
    }
    output << "  ],\n";
    output << "  \"runtime\": {\n";

    output << "    \"averageWindows\": [";
    bool first = true;
    for (const auto& entry : averageWindows_) {
        if (!first) {
            output << ",";
        }
        first = false;
        output << "\n      {\"index\": " << entry.first << ", \"values\": [";
        bool firstValue = true;
        for (const auto value : entry.second) {
            // NaN/Inf would be written as nan/inf and make the whole state file unparsable.
            if (!std::isfinite(value)) {
                continue;
            }
            if (!firstValue) {
                output << ", ";
            }
            firstValue = false;
            output << value;
        }
        output << "]}";
    }
    output << (first ? "]" : "\n    ]") << ",\n";

    output << "    \"feedbackVerify\": [";
    first = true;
    for (const auto& entry : feedbackVerifyStates_) {
        if (!entry.second.initialized) {
            continue;
        }
        output << (first ? "\n" : ",\n")
               << "      {\"nodeId\": \"" << jsonEscape(entry.first)
               << "\", \"initialized\": true, \"target\": " << entry.second.target
               << ", \"targetAgeMs\": " << elapsedAt(nowMs, entry.second.targetChangedAt) << "}";
        first = false;
    }
    output << (first ? "]" : "\n    ]") << ",\n";

    output << "    \"rateLimit\": [";
    first = true;
    for (const auto& entry : rateLimitStates_) {
        if (!entry.second.initialized) {
            continue;
        }
        output << (first ? "\n" : ",\n")
               << "      {\"nodeId\": \"" << jsonEscape(entry.first)
               << "\", \"initialized\": true, \"output\": " << entry.second.output
               << ", \"lastRunAgeMs\": " << elapsedAt(nowMs, entry.second.lastRunAt) << "}";
        first = false;
    }
    output << (first ? "]" : "\n    ]") << ",\n";

    const auto writeBooleanStates = [&](const char* key,
                                        const std::unordered_map<std::string, BooleanFilterState>& states,
                                        bool trailingComma) {
        output << "    \"" << key << "\": [";
        bool firstState = true;
        for (const auto& entry : states) {
            if (!entry.second.initialized) {
                continue;
            }
            output << (firstState ? "\n" : ",\n")
                   << "      {\"nodeId\": \"" << jsonEscape(entry.first)
                   << "\", \"initialized\": true, \"output\": " << (entry.second.output ? "true" : "false")
                   << ", \"candidate\": " << (entry.second.candidate ? "true" : "false")
                   << ", \"candidateAgeMs\": " << elapsedAt(nowMs, entry.second.candidateSince) << "}";
            firstState = false;
        }
        output << (firstState ? "]" : "\n    ]") << (trailingComma ? ",\n" : "\n");
    };
    writeBooleanStates("hysteresis", hysteresisStates_, true);
    writeBooleanStates("debounce", debounceStates_, true);

    output << "    \"voltageQualification\": [";
    first = true;
    for (const auto& entry : voltageQualityStates_) {
        const auto& state = entry.second;
        if (state.currentMinuteKey < 0) {
            continue;
        }
        output << (first ? "\n" : ",\n")
               << "      {\"nodeId\": \"" << jsonEscape(entry.first)
               << "\", \"currentMinuteKey\": " << state.currentMinuteKey
               << ", \"lastMinuteStatus\": " << state.lastMinuteStatus
               << ", \"lastMinuteCoverage\": " << state.lastMinuteCoverage;
        const auto writeDoubles = [&](const char* key, const std::vector<double>& values) {
            output << ", \"" << key << "\": [";
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (i > 0) {
                    output << ", ";
                }
                output << values[i];
            }
            output << "]";
        };
        writeDoubles("sums", state.sums);
        output << ", \"counts\": [";
        for (std::size_t i = 0; i < state.counts.size(); ++i) {
            if (i > 0) {
                output << ", ";
            }
            output << state.counts[i];
        }
        output << "]";
        output << ", \"lastInputTimestamps\": [";
        for (std::size_t i = 0; i < state.lastInputTimestamps.size(); ++i) {
            if (i > 0) {
                output << ", ";
            }
            output << state.lastInputTimestamps[i];
        }
        output << "]";
        writeDoubles("lastAverages", state.lastAverages);
        const auto writePeriod = [&](const char* prefix, const VoltageQualityPeriodState& period) {
            output << ", \"" << prefix << "Key\": " << period.key
                   << ", \"" << prefix << "MonitoredMinutes\": " << period.monitoredMinutes
                   << ", \"" << prefix << "OverlimitMinutes\": " << period.overlimitMinutes
                   << ", \"" << prefix << "InvalidMinutes\": " << period.invalidMinutes;
        };
        writePeriod("day", state.day);
        writePeriod("completedDay", state.completedDay);
        output << "}";
        first = false;
    }
    output << (first ? "]" : "\n    ]") << ",\n";

    output << "    \"sequence\": [";
    first = true;
    for (const auto& entry : sequenceStates_) {
        if (!entry.second.initialized) {
            continue;
        }
        output << (first ? "\n" : ",\n")
               << "      {\"nodeId\": \"" << jsonEscape(entry.first)
               << "\", \"initialized\": true, \"current\": " << entry.second.current
               << ", \"enteredAgeMs\": " << elapsedAt(nowMs, entry.second.enteredAt) << "}";
        first = false;
    }
    output << (first ? "]\n" : "\n    ]\n");
    output << "  }\n";
    output << "}\n";

    makeDirectory(directoryOf(stateFile_));
    const auto temporaryFile = stateFile_ + ".tmp";
    {
        std::ofstream stateOutput(temporaryFile.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
        if (!stateOutput.is_open()) {
            throw std::runtime_error("failed to open graph EMS temporary state file: " + temporaryFile);
        }
        stateOutput << output.str();
        stateOutput.flush();
        if (!stateOutput.good()) {
            stateOutput.close();
            std::remove(temporaryFile.c_str());
            throw std::runtime_error("failed to write graph EMS state file: " + temporaryFile);
        }
    }
#if defined(_WIN32)
    if (!confirmedControls_.empty() || !policies_.empty()) {
        const auto handle = CreateFileA(temporaryFile.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const bool synced = handle != INVALID_HANDLE_VALUE && FlushFileBuffers(handle);
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        if (!synced) throw std::runtime_error("failed to sync command state");
    }
#else
    // Durable replace: the data must reach disk before the rename, otherwise a power loss can
    // leave an empty/garbled state file behind the new name.
    {
        const int fd = ::open(temporaryFile.c_str(), O_RDONLY | O_CLOEXEC);
        const bool synced = fd >= 0 && ::fsync(fd) == 0;
        if (fd >= 0) {
            ::close(fd);
        }
        if (!synced) {
            std::remove(temporaryFile.c_str());
            throw std::runtime_error("failed to sync graph EMS state file: " + temporaryFile);
        }
    }
#endif
#if defined(_WIN32)
    if (!MoveFileExA(temporaryFile.c_str(), stateFile_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::remove(temporaryFile.c_str());
        throw std::runtime_error("failed to replace graph EMS state file: " + stateFile_);
    }
#else
    if (std::rename(temporaryFile.c_str(), stateFile_.c_str()) != 0) {
        std::remove(temporaryFile.c_str());
        throw std::runtime_error("failed to replace graph EMS state file: " + stateFile_);
    }
    {
        const auto parent = directoryOf(stateFile_).empty() ? std::string(".") : directoryOf(stateFile_);
        const int dirFd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        const bool synced = dirFd >= 0 && ::fsync(dirFd) == 0;
        if (dirFd >= 0) {
            ::close(dirFd);
        }
        if (!synced && (!confirmedControls_.empty() || !policies_.empty())) throw std::runtime_error("command state directory sync failed");
    }
#endif
    stateSaved_ = true;
    lastStateSaveAt_ = nowMs;
}

std::vector<std::uint32_t> GraphEmsEngine::stateOutputIndexes() const {
    std::set<std::uint32_t> indexes;
    const auto add = [&](std::uint32_t index) {
        if (index != 0) {
            indexes.insert(index);
        }
    };
    for (const auto& node : config_.nodes) {
        if (!shouldRunNode(node)) {
            continue;
        }
        if (node.type == "meterAverage") {
            const auto countIt = node.params.find("mappings.count");
            const auto count = countIt == node.params.end() ? 0U : static_cast<std::size_t>(std::stoul(countIt->second));
            for (std::size_t i = 0; i < count; ++i) {
                add(paramIndex(node, "mappings." + std::to_string(i) + ".output"));
            }
        } else if (node.type == "derivedLoad") {
            add(paramIndex(node, "fhPaOutput", 309));
            add(paramIndex(node, "fhPbOutput", 310));
            add(paramIndex(node, "fhPcOutput", 311));
            add(paramIndex(node, "fhP3Output", 312));
            add(paramIndex(node, "fhQaOutput", 313));
            add(paramIndex(node, "fhQbOutput", 314));
            add(paramIndex(node, "fhQcOutput", 315));
            add(paramIndex(node, "fhQ3Output", 316));
            add(paramIndex(node, "fhSaOutput", 317));
            add(paramIndex(node, "fhSbOutput", 318));
            add(paramIndex(node, "fhScOutput", 319));
            add(paramIndex(node, "fhS3Output", 320));
            add(paramIndex(node, "fhCosAOutput", 321));
            add(paramIndex(node, "fhCosBOutput", 322));
            add(paramIndex(node, "fhCosCOutput", 323));
            add(paramIndex(node, "fhCos3Output", 324));
            add(paramIndex(node, "fhBalanceOutput", 325));
        } else if (node.type == "bmsDerived") {
            add(paramIndex(node, "chargeKwAllowOutput", 1552));
            add(paramIndex(node, "dischargeKwAllowOutput", 1553));
            add(paramIndex(node, "chargeKwhTodayOutput", 1615));
            add(paramIndex(node, "dischargeKwhTodayOutput", 1616));
        } else if (node.type == "cosCompensation") {
            add(paramIndex(node, "targetQaOutput", 505));
            add(paramIndex(node, "targetQbOutput", 506));
            add(paramIndex(node, "targetQcOutput", 507));
            add(paramIndex(node, "targetQ3Output", 508));
            add(paramIndex(node, "qaOutput", 601));
            add(paramIndex(node, "qbOutput", 602));
            add(paramIndex(node, "qcOutput", 603));
            add(paramIndex(node, "q3Output", 604));
            add(paramIndex(node, "runOutput", 8));
        } else if (node.type == "voltageCompensation") {
            add(paramIndex(node, "lvPaOutput", 605));
            add(paramIndex(node, "lvPbOutput", 606));
            add(paramIndex(node, "lvPcOutput", 607));
            add(paramIndex(node, "lvP3Output", 608));
            add(paramIndex(node, "hvPaOutput", 609));
            add(paramIndex(node, "hvPbOutput", 610));
            add(paramIndex(node, "hvPcOutput", 611));
            add(paramIndex(node, "hvP3Output", 612));
            add(paramIndex(node, "lvRunOutput", 10));
            add(paramIndex(node, "hvRunOutput", 12));
        } else if (node.type == "chargeDischarge") {
            add(paramIndex(node, "cdRunOutput", 14));
            add(paramIndex(node, "fdRunOutput", 16));
            add(paramIndex(node, "cdP3Output", 613));
            add(paramIndex(node, "fdP3Output", 614));
            add(paramIndex(node, "phaseStateOutput", 0));
        } else if (node.type == "chargeDischargeCycleTest") {
            add(paramIndex(node, "paOutput", 615));
            add(paramIndex(node, "pbOutput", 616));
            add(paramIndex(node, "pcOutput", 617));
            add(paramIndex(node, "p3Output", 618));
            add(paramIndex(node, "runOutput", 18));
            add(paramIndex(node, "phaseStateOutput", 0));
        } else if (node.type == "timedChargeDischarge") {
            add(paramIndex(node, "powerNowOutput", 461));
            add(paramIndex(node, "socNowOutput", 462));
            add(paramIndex(node, "paOutput", 615));
            add(paramIndex(node, "pbOutput", 616));
            add(paramIndex(node, "pcOutput", 617));
            add(paramIndex(node, "p3Output", 618));
            add(paramIndex(node, "runOutput", 18));
        } else if (node.type == "photovoltaicCharge") {
            add(paramIndex(node, "paOutput", 619));
            add(paramIndex(node, "pbOutput", 620));
            add(paramIndex(node, "pcOutput", 621));
            add(paramIndex(node, "p3Output", 622));
            add(paramIndex(node, "runOutput", 22));
        } else if (node.type == "phaseBalance") {
            add(paramIndex(node, "balanceOutput", 564));
            add(paramIndex(node, "tqCnPaOutput", 565));
            add(paramIndex(node, "tqCnPbOutput", 566));
            add(paramIndex(node, "tqCnPcOutput", 567));
            add(paramIndex(node, "paOutput", 623));
            add(paramIndex(node, "pbOutput", 624));
            add(paramIndex(node, "pcOutput", 625));
            add(paramIndex(node, "runOutput", 20));
        } else if (node.type == "flexiblePhaseBalance") {
            static const char* outputs[] = {
                "paOutput", "pbOutput", "pcOutput",
                "pcsTransferPaOutput", "pcsTransferPbOutput", "pcsTransferPcOutput",
                "batteryAssistPaOutput", "batteryAssistPbOutput", "batteryAssistPcOutput",
                "inputSpreadOutput", "pcsOnlySpreadOutput", "finalSpreadOutput",
                "unservedSpreadOutput", "batteryNetPowerOutput", "targetGridPhasePowerOutput",
                "modeOutput", "runOutput"
            };
            for (const auto* output : outputs) {
                add(paramIndex(node, output, 0));
            }
        } else if (node.type == "skOverride") {
            add(paramIndex(node, "runOutput", 26));
        } else if (node.type == "reserveCapacity") {
            add(paramIndex(node, "runOutput", 24));
        } else if (node.type == "scheduleSelect") {
            add(paramIndex(node, "powerOutputIndex", 0));
            add(paramIndex(node, "socOutputIndex", 0));
            add(paramIndex(node, "modeOutputIndex", 0));
            add(paramIndex(node, "enableOutputIndex", 0));
        } else if (node.type == "phaseArbiter" || node.type == "powerConstraint") {
            for (const auto index : paramIndexes(node, "activeOutputIndexes")) {
                add(index);
            }
            for (const auto index : paramIndexes(node, "reactiveOutputIndexes")) {
                add(index);
            }
            if (node.type == "phaseArbiter") {
                const auto candidateCount = paramCount(node, "candidates");
                for (std::size_t i = 0; i < candidateCount; ++i) {
                    add(paramIndex(node, "candidates." + std::to_string(i) + ".runOutputIndex", 0));
                }
            }
            if (node.type == "powerConstraint") {
                add(paramIndex(node, "reserveRunOutputIndex", 0));
                for (const auto index : paramIndexes(node, "lowStateClearIndexes")) {
                    add(index);
                }
                for (const auto index : paramIndexes(node, "highStateClearIndexes")) {
                    add(index);
                }
            }
        } else if (node.type == "voltageQualification") {
            for (const auto index : paramIndexes(node, "minuteAverageOutputIndexes")) {
                add(index);
            }
            static const char* scalarOutputs[] = {
                "minuteStatusOutputIndex", "minuteSampleCoverageOutputIndex",
                "dayKeyOutputIndex", "dayMonitoredMinutesOutputIndex",
                "dayOverlimitMinutesOutputIndex", "dayInvalidMinutesOutputIndex",
                "dayQualifiedRateOutputIndex", "dayAvailabilityRateOutputIndex",
                "dayPassOutputIndex", "completedDayKeyOutputIndex",
                "completedDayMonitoredMinutesOutputIndex", "completedDayOverlimitMinutesOutputIndex",
                "completedDayInvalidMinutesOutputIndex", "completedDayQualifiedRateOutputIndex",
                "completedDayAvailabilityRateOutputIndex", "completedDayPassOutputIndex"
            };
            for (const auto* key : scalarOutputs) {
                add(paramIndex(node, key, 0));
            }
        } else if (node.type == "formula" || node.type == "timeSource" || node.type == "windowAggregate" ||
                   node.type == "switch" || node.type == "controlGate" ||
                   node.type == "feedbackVerify" || node.type == "rateLimit" ||
                   node.type == "hysteresis" || node.type == "debounce" || node.type == "sequence") {
            add(paramIndex(node, node.type == "sequence" ? "stateOutputIndex" : "outputIndex", 0));
        } else if (node.type == "pcsPowerSolve") {
            add(paramIndex(node, "zrRunOutput", 24));
            add(paramIndex(node, "cosRunOutput", 8));
            add(paramIndex(node, "lvRunOutput", 10));
            add(paramIndex(node, "hvRunOutput", 12));
            add(paramIndex(node, "gfRunOutput", 22));
            add(paramIndex(node, "paOutput", 627));
            add(paramIndex(node, "pbOutput", 628));
            add(paramIndex(node, "pcOutput", 629));
            add(paramIndex(node, "qaOutput", 630));
            add(paramIndex(node, "qbOutput", 631));
            add(paramIndex(node, "qcOutput", 632));
        }
    }
    return std::vector<std::uint32_t>(indexes.begin(), indexes.end());
}

std::set<std::uint32_t> GraphEmsEngine::setpointOutputIndexes() const {
    // Subset of stateOutputIndexes() that carries active/reactive power targets or BMS power
    // limits. These are never republished from the state file unless explicitly allowed.
    std::set<std::uint32_t> indexes;
    const auto add = [&](std::uint32_t index) {
        if (index != 0) {
            indexes.insert(index);
        }
    };
    const auto addKeys = [&](const GraphEmsNodeConfig& node,
                             std::initializer_list<std::pair<const char*, std::uint32_t>> keys) {
        for (const auto& key : keys) {
            add(paramIndex(node, key.first, key.second));
        }
    };
    for (const auto& node : config_.nodes) {
        if (node.type == "bmsDerived") {
            addKeys(node, {{"chargeKwAllowOutput", 1552}, {"dischargeKwAllowOutput", 1553}});
        } else if (node.type == "cosCompensation") {
            addKeys(node, {{"qaOutput", 601}, {"qbOutput", 602}, {"qcOutput", 603}, {"q3Output", 604}});
        } else if (node.type == "voltageCompensation") {
            addKeys(node, {{"lvPaOutput", 605}, {"lvPbOutput", 606}, {"lvPcOutput", 607}, {"lvP3Output", 608},
                           {"hvPaOutput", 609}, {"hvPbOutput", 610}, {"hvPcOutput", 611}, {"hvP3Output", 612}});
        } else if (node.type == "chargeDischarge") {
            addKeys(node, {{"cdP3Output", 613}, {"fdP3Output", 614}});
        } else if (node.type == "chargeDischargeCycleTest" || node.type == "timedChargeDischarge") {
            addKeys(node, {{"paOutput", 615}, {"pbOutput", 616}, {"pcOutput", 617}, {"p3Output", 618}});
        } else if (node.type == "photovoltaicCharge") {
            addKeys(node, {{"paOutput", 619}, {"pbOutput", 620}, {"pcOutput", 621}, {"p3Output", 622}});
        } else if (node.type == "phaseBalance") {
            addKeys(node, {{"paOutput", 623}, {"pbOutput", 624}, {"pcOutput", 625}});
        } else if (node.type == "flexiblePhaseBalance") {
            addKeys(node, {{"paOutput", 0}, {"pbOutput", 0}, {"pcOutput", 0}});
        } else if (node.type == "phaseArbiter" || node.type == "powerConstraint") {
            for (const auto index : paramIndexes(node, "activeOutputIndexes")) add(index);
            for (const auto index : paramIndexes(node, "reactiveOutputIndexes")) add(index);
        } else if (node.type == "scheduleSelect") {
            add(paramIndex(node, "powerOutputIndex", 0));
        } else if (node.type == "rateLimit") {
            add(paramIndex(node, "outputIndex", 0));
        } else if (node.type == "pcsPowerSolve") {
            addKeys(node, {{"paOutput", 627}, {"pbOutput", 628}, {"pcOutput", 629},
                           {"qaOutput", 630}, {"qbOutput", 631}, {"qcOutput", 632}});
        }
    }
    return indexes;
}

bool GraphEmsEngine::runMeterAverage(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    if (!shouldRunNode(node)) {
        return false;
    }
    const auto windowIt = node.params.find("windowSizeIndex");
    const auto windowIndex = windowIt == node.params.end()
        ? 0U
        : static_cast<std::uint32_t>(std::stoul(windowIt->second));
    const auto windowRaw = windowIndex == 0 ? 10.0 : latestValue(windowIndex, nowMs).value_or(10.0);
    const auto windowSize = static_cast<std::size_t>(std::max(1.0, windowRaw > 0.0 ? windowRaw : 10.0));

    const auto countIt = node.params.find("mappings.count");
    const auto count = countIt == node.params.end() ? 0U : static_cast<std::size_t>(std::stoul(countIt->second));
    bool updated = false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto inputIt = node.params.find("mappings." + std::to_string(i) + ".input");
        const auto outputIt = node.params.find("mappings." + std::to_string(i) + ".output");
        if (inputIt == node.params.end() || outputIt == node.params.end()) {
            continue;
        }

        const auto inputIndex = static_cast<std::uint32_t>(std::stoul(inputIt->second));
        const auto outputIndex = static_cast<std::uint32_t>(std::stoul(outputIt->second));
        const auto input = latestValue(inputIndex, nowMs);
        if (!input) {
            continue;
        }

        auto& values = averageWindows_[outputIndex];
        while (values.size() >= windowSize) {
            values.erase(values.begin());
        }
        values.push_back(*input);
        const auto average = std::accumulate(values.begin(), values.end(), 0.0) /
            static_cast<double>(values.size());
        const auto routed = set(outputIndex, average, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    if (paramBool(node, "deriveTqMetrics", false)) {
        const auto pa = latestValue(paramIndex(node, "tqPaIndex", 209), nowMs);
        const auto pb = latestValue(paramIndex(node, "tqPbIndex", 210), nowMs);
        const auto pc = latestValue(paramIndex(node, "tqPcIndex", 211), nowMs);
        const auto p3 = latestValue(paramIndex(node, "tqP3Index", 212), nowMs);
        const auto qa = latestValue(paramIndex(node, "tqQaIndex", 213), nowMs);
        const auto qb = latestValue(paramIndex(node, "tqQbIndex", 214), nowMs);
        const auto qc = latestValue(paramIndex(node, "tqQcIndex", 215), nowMs);
        const auto q3 = latestValue(paramIndex(node, "tqQ3Index", 216), nowMs);

        const auto writeMetric = [&](std::uint32_t index, double value) {
            const auto routed = set(index, value, nowMs);
            if (routed.accepted) {
                ++result.latestWrites;
                updated = true;
            }
        };
        if (pa && qa) {
            writeMetric(paramIndex(node, "tqSaOutput", 217), apparentPower(*pa, *qa));
        }
        if (pb && qb) {
            writeMetric(paramIndex(node, "tqSbOutput", 218), apparentPower(*pb, *qb));
        }
        if (pc && qc) {
            writeMetric(paramIndex(node, "tqScOutput", 219), apparentPower(*pc, *qc));
        }
        if (p3 && q3) {
            writeMetric(paramIndex(node, "tqS3Output", 220), apparentPower(*p3, *q3));
        }

        const auto sa = latestValue(paramIndex(node, "tqSaOutput", 217), nowMs);
        const auto sb = latestValue(paramIndex(node, "tqSbOutput", 218), nowMs);
        const auto sc = latestValue(paramIndex(node, "tqScOutput", 219), nowMs);
        const auto s3 = latestValue(paramIndex(node, "tqS3Output", 220), nowMs);
        if (pa && sa) {
            writeMetric(paramIndex(node, "tqCosAOutput", 221), powerFactor(*pa, *sa));
        }
        if (pb && sb) {
            writeMetric(paramIndex(node, "tqCosBOutput", 222), powerFactor(*pb, *sb));
        }
        if (pc && sc) {
            writeMetric(paramIndex(node, "tqCosCOutput", 223), powerFactor(*pc, *sc));
        }
        if (p3 && s3) {
            writeMetric(paramIndex(node, "tqCos3Output", 224), powerFactor(*p3, *s3));
        }

        if (pa && pb && pc && p3 && isFiniteNonZero(*p3)) {
            const auto maxPhase = std::max(*pa, std::max(*pb, *pc));
            const auto minPhase = std::min(*pa, std::min(*pb, *pc));
            writeMetric(paramIndex(node, "tqBalanceOutput", 225), std::abs((maxPhase - minPhase) / *p3 * 300.0));
        }
    }
    return updated;
}

bool GraphEmsEngine::runDerivedLoad(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto sourceIt = node.params.find("source");
    const auto source = sourceIt == node.params.end() ? std::string("tqCn") : sourceIt->second;
    const bool useBw = source == "tqBw" || source == "bw";
    const bool useDirectFh = source == "fh" || source == "direct" || source == "directFh";

    double fhPa = 0.0;
    double fhPb = 0.0;
    double fhPc = 0.0;
    double fhP3 = 0.0;
    double fhQa = 0.0;
    double fhQb = 0.0;
    double fhQc = 0.0;
    double fhQ3 = 0.0;

    if (useDirectFh) {
        const auto directPa = latestValue(paramIndex(node, "fhPaIndex", 309), nowMs);
        const auto directPb = latestValue(paramIndex(node, "fhPbIndex", 310), nowMs);
        const auto directPc = latestValue(paramIndex(node, "fhPcIndex", 311), nowMs);
        const auto directP3 = latestValue(paramIndex(node, "fhP3Index", 312), nowMs);
        const auto directQa = latestValue(paramIndex(node, "fhQaIndex", 313), nowMs);
        const auto directQb = latestValue(paramIndex(node, "fhQbIndex", 314), nowMs);
        const auto directQc = latestValue(paramIndex(node, "fhQcIndex", 315), nowMs);
        const auto directQ3 = latestValue(paramIndex(node, "fhQ3Index", 316), nowMs);
        if (!directPa || !directPb || !directPc || !directP3 ||
            !directQa || !directQb || !directQc || !directQ3) {
            return false;
        }
        fhPa = *directPa;
        fhPb = *directPb;
        fhPc = *directPc;
        fhP3 = *directP3;
        fhQa = *directQa;
        fhQb = *directQb;
        fhQc = *directQc;
        fhQ3 = *directQ3;
    } else {
        const auto tqPa = latestValue(paramIndex(node, "tqPaIndex", 209), nowMs);
        const auto tqPb = latestValue(paramIndex(node, "tqPbIndex", 210), nowMs);
        const auto tqPc = latestValue(paramIndex(node, "tqPcIndex", 211), nowMs);
        const auto tqP3 = latestValue(paramIndex(node, "tqP3Index", 212), nowMs);
        const auto tqQa = latestValue(paramIndex(node, "tqQaIndex", 213), nowMs);
        const auto tqQb = latestValue(paramIndex(node, "tqQbIndex", 214), nowMs);
        const auto tqQc = latestValue(paramIndex(node, "tqQcIndex", 215), nowMs);
        const auto tqQ3 = latestValue(paramIndex(node, "tqQ3Index", 216), nowMs);

        const auto otherPa = latestValue(paramIndex(node, useBw ? "bwPaIndex" : "cnPaIndex", useBw ? 401 : 259), nowMs);
        const auto otherPb = latestValue(paramIndex(node, useBw ? "bwPbIndex" : "cnPbIndex", useBw ? 402 : 260), nowMs);
        const auto otherPc = latestValue(paramIndex(node, useBw ? "bwPcIndex" : "cnPcIndex", useBw ? 403 : 261), nowMs);
        const auto otherP3 = latestValue(paramIndex(node, useBw ? "bwP3Index" : "cnP3Index", useBw ? 404 : 262), nowMs);
        const auto otherQa = latestValue(paramIndex(node, useBw ? "bwQaIndex" : "cnQaIndex", useBw ? 405 : 263), nowMs);
        const auto otherQb = latestValue(paramIndex(node, useBw ? "bwQbIndex" : "cnQbIndex", useBw ? 406 : 264), nowMs);
        const auto otherQc = latestValue(paramIndex(node, useBw ? "bwQcIndex" : "cnQcIndex", useBw ? 407 : 265), nowMs);
        const auto otherQ3 = latestValue(paramIndex(node, useBw ? "bwQ3Index" : "cnQ3Index", useBw ? 408 : 266), nowMs);

        if (!tqPa || !tqPb || !tqPc || !tqP3 || !tqQa || !tqQb || !tqQc || !tqQ3 ||
            !otherPa || !otherPb || !otherPc || !otherP3 || !otherQa || !otherQb || !otherQc || !otherQ3) {
            return false;
        }

        fhPa = *tqPa - *otherPa;
        fhPb = *tqPb - *otherPb;
        fhPc = *tqPc - *otherPc;
        fhP3 = *tqP3 - *otherP3;
        fhQa = *tqQa - *otherQa;
        fhQb = *tqQb - *otherQb;
        fhQc = *tqQc - *otherQc;
        fhQ3 = *tqQ3 - *otherQ3;
    }

    const double fhSa = apparentPower(fhPa, fhQa);
    const double fhSb = apparentPower(fhPb, fhQb);
    const double fhSc = apparentPower(fhPc, fhQc);
    const double fhS3 = apparentPower(fhP3, fhQ3);
    const double fhCosA = powerFactor(fhPa, fhSa);
    const double fhCosB = powerFactor(fhPb, fhSb);
    const double fhCosC = powerFactor(fhPc, fhSc);
    const double fhCos3 = powerFactor(fhP3, fhS3);

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "fhPaOutput", 309), fhPa},
        {paramIndex(node, "fhPbOutput", 310), fhPb},
        {paramIndex(node, "fhPcOutput", 311), fhPc},
        {paramIndex(node, "fhP3Output", 312), fhP3},
        {paramIndex(node, "fhQaOutput", 313), fhQa},
        {paramIndex(node, "fhQbOutput", 314), fhQb},
        {paramIndex(node, "fhQcOutput", 315), fhQc},
        {paramIndex(node, "fhQ3Output", 316), fhQ3},
        {paramIndex(node, "fhSaOutput", 317), fhSa},
        {paramIndex(node, "fhSbOutput", 318), fhSb},
        {paramIndex(node, "fhScOutput", 319), fhSc},
        {paramIndex(node, "fhS3Output", 320), fhS3},
        {paramIndex(node, "fhCosAOutput", 321), fhCosA},
        {paramIndex(node, "fhCosBOutput", 322), fhCosB},
        {paramIndex(node, "fhCosCOutput", 323), fhCosC},
        {paramIndex(node, "fhCos3Output", 324), fhCos3}
    };
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }

    if (isFiniteNonZero(fhP3)) {
        const auto maxPhase = std::max(fhPa, std::max(fhPb, fhPc));
        const auto minPhase = std::min(fhPa, std::min(fhPb, fhPc));
        const auto routed = set(
            paramIndex(node, "fhBalanceOutput", 325),
            std::abs((maxPhase - minPhase) / fhP3 * 300.0),
            nowMs
        );
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runBmsDerived(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    bool updated = false;
    const auto bmsModelParam = paramDouble(node, "bmsModel");
    const auto bmsModel = bmsModelParam
        ? static_cast<int>(*bmsModelParam)
        : profileInt("BMS_MODEL", 2);
    const auto voltage = latestValue(paramIndex(node, "voltageIndex", 1566), nowMs);
    const auto chargeCurrent = latestValue(paramIndex(node, "chargeCurrentAllowIndex", 1556), nowMs);
    const auto dischargeCurrent = latestValue(paramIndex(node, "dischargeCurrentAllowIndex", 1557), nowMs);
    if (voltage && chargeCurrent) {
        const auto routed = set(paramIndex(node, "chargeKwAllowOutput", 1552), *voltage * *chargeCurrent * 0.001, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    if (voltage && dischargeCurrent) {
        const auto routed = set(paramIndex(node, "dischargeKwAllowOutput", 1553), *voltage * *dischargeCurrent * 0.001, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }

    if (bmsModel == 1 || bmsModel == 3) {
        const auto chargeSum = latestValue(paramIndex(node, "chargeKwhSumIndex", 1586), nowMs);
        const auto chargeZero = latestValue(paramIndex(node, "chargeKwhZeroIndex", 398), nowMs);
        if (chargeSum && chargeZero) {
            const auto routed = set(paramIndex(node, "chargeKwhTodayOutput", 1615), *chargeSum - *chargeZero, nowMs);
            if (routed.accepted) {
                ++result.latestWrites;
                updated = true;
            }
        }
        const auto dischargeSum = latestValue(paramIndex(node, "dischargeKwhSumIndex", 1587), nowMs);
        const auto dischargeZero = latestValue(paramIndex(node, "dischargeKwhZeroIndex", 399), nowMs);
        if (dischargeSum && dischargeZero) {
            const auto routed = set(paramIndex(node, "dischargeKwhTodayOutput", 1616), *dischargeSum - *dischargeZero, nowMs);
            if (routed.accepted) {
                ++result.latestWrites;
                updated = true;
            }
        }
    }
    return updated;
}

bool GraphEmsEngine::runCosCompensation(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto cosTarget = latestValue(paramIndex(node, "targetCosIndex", 514), nowMs);
    const auto pa = latestValue(paramIndex(node, "tqPaIndex", 209), nowMs);
    const auto pb = latestValue(paramIndex(node, "tqPbIndex", 210), nowMs);
    const auto pc = latestValue(paramIndex(node, "tqPcIndex", 211), nowMs);
    const auto qa = latestValue(paramIndex(node, "tqQaIndex", 213), nowMs);
    const auto qb = latestValue(paramIndex(node, "tqQbIndex", 214), nowMs);
    const auto qc = latestValue(paramIndex(node, "tqQcIndex", 215), nowMs);
    if (!cosTarget || !pa || !pb || !pc || !qa || !qb || !qc) {
        return false;
    }
    if (*cosTarget <= -1.0 || *cosTarget >= 1.0) {
        return false;
    }

    const double targetTan = std::tan(std::acos(*cosTarget));
    const double targetQa = std::abs(targetTan * *pa);
    const double targetQb = std::abs(targetTan * *pb);
    const double targetQc = std::abs(targetTan * *pc);
    const double targetQ3 = targetQa + targetQb + targetQc;

    const auto outputQ = [](double current, double target) {
        if ((current > 0.0 && current > target) || (current < 0.0 && current < -target)) {
            return current > 0.0 ? (current - target) : (current + target);
        }
        return 0.0;
    };
    const double outQa = outputQ(*qa, targetQa);
    const double outQb = outputQ(*qb, targetQb);
    const double outQc = outputQ(*qc, targetQc);
    const double outQ3 = std::abs(outQa) + std::abs(outQb) + std::abs(outQc);

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "targetQaOutput", 505), targetQa},
        {paramIndex(node, "targetQbOutput", 506), targetQb},
        {paramIndex(node, "targetQcOutput", 507), targetQc},
        {paramIndex(node, "targetQ3Output", 508), targetQ3},
        {paramIndex(node, "qaOutput", 601), outQa},
        {paramIndex(node, "qbOutput", 602), outQb},
        {paramIndex(node, "qcOutput", 603), outQc},
        {paramIndex(node, "q3Output", 604), outQ3},
        {paramIndex(node, "runOutput", 8), outQ3 != 0.0 ? 1.0 : 0.0}
    };
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runVoltageCompensation(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto cnUa = latestValue(paramIndex(node, "cnUaIndex", 251), nowMs);
    const auto cnUb = latestValue(paramIndex(node, "cnUbIndex", 252), nowMs);
    const auto cnUc = latestValue(paramIndex(node, "cnUcIndex", 253), nowMs);
    const auto lvLow = latestValue(paramIndex(node, "lvLowIndex", 544), nowMs);
    const auto lvUp = latestValue(paramIndex(node, "lvUpIndex", 545), nowMs);
    const auto hvLow = latestValue(paramIndex(node, "hvLowIndex", 546), nowMs);
    const auto hvUp = latestValue(paramIndex(node, "hvUpIndex", 547), nowMs);
    const auto gradP = latestValue(paramIndex(node, "gradPIndex", 533), nowMs);
    const auto pMax = latestValue(paramIndex(node, "pMaxIndex", 535), nowMs);
    if (!cnUa || !cnUb || !cnUc || !lvLow || !lvUp || !hvLow || !hvUp || !gradP || !pMax) {
        return false;
    }

    const auto clamp = [](double value, double lower, double upper) {
        return std::max(lower, std::min(value, upper));
    };
    const auto lvOutput = [&](double voltage) {
        double value = 0.0;
        if (voltage < *lvLow) {
            value -= *gradP;
        } else if (voltage > *lvUp) {
            value += *gradP;
        }
        return clamp(value, -*pMax, 0.0);
    };
    const auto hvOutput = [&](double voltage) {
        double value = 0.0;
        if (voltage > *hvUp) {
            value += *gradP;
        } else if (voltage < *hvLow) {
            value -= *gradP;
        }
        return clamp(value, 0.0, *pMax);
    };

    const double outPaLv = lvOutput(*cnUa);
    const double outPbLv = lvOutput(*cnUb);
    const double outPcLv = lvOutput(*cnUc);
    const double outP3Lv = std::abs(outPaLv) + std::abs(outPbLv) + std::abs(outPcLv);
    const double outPaHv = hvOutput(*cnUa);
    const double outPbHv = hvOutput(*cnUb);
    const double outPcHv = hvOutput(*cnUc);
    const double outP3Hv = std::abs(outPaHv) + std::abs(outPbHv) + std::abs(outPcHv);

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "lvPaOutput", 605), outPaLv},
        {paramIndex(node, "lvPbOutput", 606), outPbLv},
        {paramIndex(node, "lvPcOutput", 607), outPcLv},
        {paramIndex(node, "lvP3Output", 608), outP3Lv},
        {paramIndex(node, "hvPaOutput", 609), outPaHv},
        {paramIndex(node, "hvPbOutput", 610), outPbHv},
        {paramIndex(node, "hvPcOutput", 611), outPcHv},
        {paramIndex(node, "hvP3Output", 612), outP3Hv},
        {paramIndex(node, "lvRunOutput", 10), outP3Lv != 0.0 ? 1.0 : 0.0},
        {paramIndex(node, "hvRunOutput", 12), outP3Hv != 0.0 ? 1.0 : 0.0}
    };
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runChargeDischarge(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto modeIt = node.params.find("mode");
    if (modeIt != node.params.end() && modeIt->second == "dischargeThenCharge") {
        return runSequentialChargeDischarge(node, nowMs, result);
    }

    const auto bmsSoc = latestValue(paramIndex(node, "bmsSocIndex", 1570), nowMs);
    const auto cdTargetP = latestValue(paramIndex(node, "cdTargetPowerIndex", 451), nowMs);
    const auto cdTargetSoc = latestValue(paramIndex(node, "cdTargetSocIndex", 452), nowMs);
    const auto tqPxzPosValue = latestValue(paramIndex(node, "positiveLimitIndex", 453), nowMs);
    const auto tqPxzPosEn = latestValue(paramIndex(node, "positiveLimitEnableIndex", 454), nowMs);
    const auto fdTargetP = latestValue(paramIndex(node, "fdTargetPowerIndex", 455), nowMs);
    const auto fdTargetSoc = latestValue(paramIndex(node, "fdTargetSocIndex", 456), nowMs);
    const auto tqPxzNegValue = latestValue(paramIndex(node, "negativeLimitIndex", 457), nowMs);
    const auto tqPxzNegEn = latestValue(paramIndex(node, "negativeLimitEnableIndex", 458), nowMs);
    const auto fhP3 = latestValue(paramIndex(node, "fhP3Index", 312), nowMs);
    if (!bmsSoc || !cdTargetP || !cdTargetSoc || !fdTargetP || !fdTargetSoc || !fhP3) {
        return false;
    }

    double outP3Cd = 0.0;
    double cdRun = 0.0;
    if (*bmsSoc < *cdTargetSoc && *cdTargetP != 0.0) {
        cdRun = 1.0;
        if (tqPxzPosEn && *tqPxzPosEn == 1.0 && tqPxzPosValue) {
            const double pYx = *tqPxzPosValue - *fhP3;
            outP3Cd = pYx > 0.0 ? std::min(pYx, *cdTargetP) : 0.0;
        } else {
            outP3Cd = *cdTargetP;
        }
    }

    double outP3Fd = 0.0;
    double fdRun = 0.0;
    if (*bmsSoc > *fdTargetSoc && *fdTargetP != 0.0) {
        fdRun = 1.0;
        if (tqPxzNegEn && *tqPxzNegEn == 1.0 && tqPxzNegValue) {
            outP3Fd = -1.0 * std::min(std::max(*tqPxzNegValue - *fhP3, 0.0), *fdTargetP);
        } else {
            outP3Fd = -1.0 * (*fdTargetP);
        }
    }

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "cdRunOutput", 14), cdRun},
        {paramIndex(node, "fdRunOutput", 16), fdRun},
        {paramIndex(node, "cdP3Output", 613), outP3Cd},
        {paramIndex(node, "fdP3Output", 614), outP3Fd}
    };
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runSequentialChargeDischarge(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto bmsSoc = latestValue(paramIndex(node, "bmsSocIndex", 1570), nowMs);
    const auto cdTargetP = latestValue(paramIndex(node, "cdTargetPowerIndex", 451), nowMs);
    const auto cdTargetSoc = latestValue(paramIndex(node, "cdTargetSocIndex", 452), nowMs);
    const auto fdTargetP = latestValue(paramIndex(node, "fdTargetPowerIndex", 455), nowMs);
    const auto fdTargetSoc = latestValue(paramIndex(node, "fdTargetSocIndex", 456), nowMs);
    if (!bmsSoc || !cdTargetP || !cdTargetSoc || !fdTargetP || !fdTargetSoc) {
        return false;
    }

    const auto phaseStateOutput = paramIndex(node, "phaseStateOutput", 0);
    int phase = 1;
    if (phaseStateOutput != 0) {
        if (const auto savedPhase = latestValue(phaseStateOutput, nowMs)) {
            phase = static_cast<int>(*savedPhase);
        }
    }
    if (phase < 1 || phase > 3) {
        phase = 1;
    }

    double outP3Cd = 0.0;
    double outP3Fd = 0.0;
    double cdRun = 0.0;
    double fdRun = 0.0;

    if (phase == 1) {
        if (*bmsSoc <= *fdTargetSoc) {
            phase = 2;
        } else if (*fdTargetP != 0.0) {
            fdRun = 1.0;
            outP3Fd = -1.0 * std::abs(*fdTargetP);
        }
    }

    if (phase == 2) {
        if (*bmsSoc >= *cdTargetSoc) {
            phase = 3;
        } else if (*cdTargetP != 0.0) {
            cdRun = 1.0;
            outP3Cd = std::abs(*cdTargetP);
        }
    }

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "cdRunOutput", 14), cdRun},
        {paramIndex(node, "fdRunOutput", 16), fdRun},
        {paramIndex(node, "cdP3Output", 613), outP3Cd},
        {paramIndex(node, "fdP3Output", 614), outP3Fd},
        {phaseStateOutput, static_cast<double>(phase)}
    };
    for (const auto& output : outputs) {
        if (output.first == 0) {
            continue;
        }
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runGridReserve(
    const GraphEmsNodeConfig& node, std::int64_t nowMs, GraphEmsRunResult& result
) {
    auto& charging = gridReserveCharging_[node.id];
    double power = 0;
    int status = 0;
    bool standby = false;
    const auto read = [&](const char* key) { return latestValue(paramIndex(node, key), nowMs); };
    const auto valid = [](const Optional<double>& v) { return v && std::isfinite(*v); };
    const auto mode = read("modeIndex");
    if (!valid(mode)) {
        charging = false;
        status = 4;
    } else if (*mode != paramDouble(node, "reserveMode").value_or(3.0)) {
        charging = false;
    } else {
        const auto soc = read("socIndex");
        const auto grid = read("gridConnectedIndex");
        const auto safety = read("safetyPermitIndex");
        const auto charge = read("chargePermitIndex");
        const auto full = hasParam(node, "fullIndex") ? read("fullIndex") : Optional<double>(0.0);
        const auto request = hasParam(node, "phasePowerIndex") ? read("phasePowerIndex")
            : Optional<double>(paramDouble(node, "phasePowerKw").value_or(1.0));
        if (!valid(soc) || *soc < 0 || *soc > 100 || !valid(grid) ||
            (*grid != 0 && *grid != 1) || !valid(safety)) {
            charging = false;
            status = 4;
        } else if (*safety != 1) {
            charging = false;
            status = 4;
        } else if (*grid == 0) {
            // A valid not-connected feedback inhibits charging, not safe enable.
            // This is not an island-ready signal; power must remain zero.
            charging = false;
            standby = true;
            status = 3;
        } else {
            // Charging permission may legitimately drop at full SOC. Keep the PCS enabled at zero power.
            standby = true;
            const bool fullValid = valid(full) && (*full == 0 || *full == 1);
            const bool isFull = (fullValid && *full == 1) ||
                *soc >= paramDouble(node, "fullSoc").value_or(100.0);
            if (isFull) charging = false;
            else if (*soc < paramDouble(node, "restartSoc").value_or(99.0)) charging = true;
            if (isFull) status = 2;
            else if (!fullValid || !valid(charge) || *charge != 1 || !valid(request) ||
                     *request <= 0 || *request > paramDouble(node, "maxPhaseKw").value_or(0.0)) status = 4;
            else if (charging) { power = *request; status = 1; }
            else status = 2;
        }
    }
    const std::pair<const char*, double> values[] = {
        {"paOutput", power}, {"pbOutput", power}, {"pcOutput", power},
        {"statusOutput", static_cast<double>(status)}, {"standbyOutput", standby ? 1.0 : 0.0}
    };
    try {
        for (const auto& item : values) {
            const auto written = set(paramIndex(node, item.first), item.second, nowMs);
            if (!written.accepted) throw std::runtime_error("gridReserve output rejected: " + written.message);
            ++result.latestWrites;
        }
    } catch (...) {
        charging = false;
        // Continue the existing safety/ownership/write chain using protective zero requests.
        // Shared candidates stay invalid; this fallback exists only in this graph's scan snapshot.
        for (const auto& output : values) {
            const auto index = paramIndex(node, output.first);
            const auto fallback = std::string(output.first) == "statusOutput" ? 4.0 : 0.0;
            snapshotValues_[index] = fallback;
            snapshotPoints_[index] = PointSnapshot{fallback, 1, nowMs, false};
            snapshotResolvedIndexes_.insert(index);
            PointValue invalid;
            invalid.index = index;
            invalid.value = fallback;
            invalid.quality = 0;
            invalid.ts = nowMs;
            invalid.expireAt = nowMs;
            try { router_.putLatestByIndex(invalid); } catch (...) {}
        }
        throw;
    }
    return true;
}

bool GraphEmsEngine::runChargeDischargeCycleTest(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto bmsSoc = latestValue(paramIndex(node, "bmsSocIndex", 1570), nowMs);
    if (!bmsSoc) {
        return false;
    }

    const auto latestParam = [&](std::uint32_t index) {
        return latestValue(index, nowMs);
    };
    const auto dischargeDepth = paramOrLatestValue(
        node,
        "dischargeDepth",
        "dischargeDepthIndex",
        latestParam
    );
    const auto chargeDepth = paramOrLatestValue(
        node,
        "chargeDepth",
        "chargeDepthIndex",
        latestParam
    );
    if (!dischargeDepth || !chargeDepth) {
        return false;
    }

    Optional<double> phasePowerA = paramOrLatestValue(node, "phasePowerA", "phasePowerAIndex", latestParam);
    Optional<double> phasePowerB = paramOrLatestValue(node, "phasePowerB", "phasePowerBIndex", latestParam);
    Optional<double> phasePowerC = paramOrLatestValue(node, "phasePowerC", "phasePowerCIndex", latestParam);
    const auto totalPower = paramOrLatestValue(node, "totalPower", "totalPowerIndex", latestParam);
    if (!phasePowerA || !phasePowerB || !phasePowerC) {
        if (!totalPower) {
            return false;
        }
        const double perPhase = std::abs(*totalPower) / 3.0;
        phasePowerA = perPhase;
        phasePowerB = perPhase;
        phasePowerC = perPhase;
    }

    if (*chargeDepth <= *dischargeDepth) {
        return false;
    }

    const auto phaseStateOutput = paramIndex(node, "phaseStateOutput", 0);
    int phase = 1;
    bool hasSavedPhase = false;
    if (phaseStateOutput != 0) {
        if (const auto savedPhase = latestValue(phaseStateOutput, nowMs)) {
            phase = static_cast<int>(*savedPhase);
            hasSavedPhase = true;
        }
    }
    if (phase != 1 && phase != 2) {
        hasSavedPhase = false;
        phase = 1;
    }
    if (!hasSavedPhase && *bmsSoc <= *dischargeDepth) {
        phase = 2;
    }

    if (phase == 1 && *bmsSoc <= *dischargeDepth) {
        phase = 2;
    } else if (phase == 2 && *bmsSoc >= *chargeDepth) {
        phase = 1;
    }

    const bool charging = phase == 2;
    const double sign = charging ? 1.0 : -1.0;
    const double outPa = sign * std::abs(*phasePowerA);
    const double outPb = sign * std::abs(*phasePowerB);
    const double outPc = sign * std::abs(*phasePowerC);
    const double outP3 = std::abs(outPa) + std::abs(outPb) + std::abs(outPc);

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "paOutput", 615), outPa},
        {paramIndex(node, "pbOutput", 616), outPb},
        {paramIndex(node, "pcOutput", 617), outPc},
        {paramIndex(node, "p3Output", 618), outP3},
        {paramIndex(node, "runOutput", 18), outP3 != 0.0 ? 1.0 : 0.0},
        {phaseStateOutput, static_cast<double>(phase)}
    };
    for (const auto& output : outputs) {
        if (output.first == 0) {
            continue;
        }
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runTimedChargeDischarge(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto hour = static_cast<std::uint32_t>(localHourFromEpochMs(nowMs));
    Optional<double> power = NullOpt;
    Optional<double> soc = NullOpt;
    Optional<double> modeValue = NullOpt;
    Optional<double> chargePower = NullOpt;
    Optional<double> dischargePower = NullOpt;
    Optional<double> targetSoc = NullOpt;
    const auto curveCountIt = node.params.find("scheduleCurve.count");
    const auto curveCount = curveCountIt == node.params.end()
        ? 0U
        : static_cast<std::size_t>(std::stoul(curveCountIt->second));
    for (std::size_t i = 0; i < curveCount; ++i) {
        const auto prefix = "scheduleCurve." + std::to_string(i) + ".";
        const auto hourIt = node.params.find(prefix + "hour");
        const auto curveHour = hourIt == node.params.end()
            ? static_cast<std::uint32_t>(i)
            : static_cast<std::uint32_t>(std::stoul(hourIt->second));
        if (curveHour != hour) {
            continue;
        }
        power = paramDouble(node, prefix + "power");
        soc = paramDouble(node, prefix + "soc");
        modeValue = paramDouble(node, prefix + "mode");
        chargePower = paramDouble(node, prefix + "chargePower");
        dischargePower = paramDouble(node, prefix + "dischargePower");
        targetSoc = paramDouble(node, prefix + "targetSoc");
        break;
    }
    const bool hasSignedCurvePlan = power && targetSoc;
    const bool hasSplitCurvePlan = !hasSignedCurvePlan && chargePower && dischargePower && targetSoc;
    if (hasSignedCurvePlan) {
        soc = targetSoc;
        modeValue = 0.0;
    } else if (hasSplitCurvePlan) {
        power = chargePower;
        soc = targetSoc;
        modeValue = 0.0;
    } else if (!power || !soc || !modeValue) {
        power = latestValue(paramIndex(node, "powerScheduleStartIndex", 400) + hour, nowMs);
        soc = latestValue(paramIndex(node, "socScheduleStartIndex", 424) + hour, nowMs);
        modeValue = latestValue(paramIndex(node, "modeScheduleStartIndex", 760) + hour, nowMs);
    }
    const auto bmsSoc = latestValue(paramIndex(node, "bmsSocIndex", 1570), nowMs);
    const auto cnUa = latestValue(paramIndex(node, "cnUaIndex", 251), nowMs);
    const auto cnUb = latestValue(paramIndex(node, "cnUbIndex", 252), nowMs);
    const auto cnUc = latestValue(paramIndex(node, "cnUcIndex", 253), nowMs);
    const auto gradP = latestValue(paramIndex(node, "gradPIndex", 533), nowMs);
    const auto dsEnVmax = latestValue(paramIndex(node, "vMaxIndex", 463), nowMs);
    const auto dsEnVmin = latestValue(paramIndex(node, "vMinIndex", 464), nowMs);
    if (!power || !soc || !modeValue || !bmsSoc || !cnUa || !cnUb || !cnUc || !gradP || !dsEnVmax || !dsEnVmin) {
        return false;
    }

    const auto paOutput = paramIndex(node, "paOutput", 615);
    const auto pbOutput = paramIndex(node, "pbOutput", 616);
    const auto pcOutput = paramIndex(node, "pcOutput", 617);
    const auto p3Output = paramIndex(node, "p3Output", 618);
    const int mode = static_cast<int>(*modeValue);
    double outPaDs = latestValue(paOutput, nowMs).value_or(0.0);
    double outPbDs = latestValue(pbOutput, nowMs).value_or(0.0);
    double outPcDs = latestValue(pcOutput, nowMs).value_or(0.0);
    double outP3Ds = latestValue(p3Output, nowMs).value_or(0.0);
    const auto activePowerLimit = [&](bool charging) {
        if (hasSignedCurvePlan) {
            return std::abs(*power);
        }
        if (hasSplitCurvePlan) {
            return std::max(0.0, charging ? *chargePower : *dischargePower);
        }
        return std::max(0.0, *power);
    };
    const bool shouldCharge = hasSignedCurvePlan
        ? (*power > 0.0 && *bmsSoc < *soc)
        : (*bmsSoc < *soc && mode != 2);
    const bool shouldDischarge = hasSignedCurvePlan
        ? (*power < 0.0 && *bmsSoc > *soc)
        : (*bmsSoc > *soc && mode != 1);

    if (shouldCharge) {
        const auto limit = activePowerLimit(true);
        if (outP3Ds < limit - 1.0) {
            if (*cnUa > *dsEnVmin) {
                outPaDs += *gradP;
            }
            if (*cnUb > *dsEnVmin) {
                outPbDs += *gradP;
            }
            if (*cnUc > *dsEnVmin) {
                outPcDs += *gradP;
            }
        }
        if ((std::abs(outPaDs) + std::abs(outPbDs) + std::abs(outPcDs)) > limit) {
            outPaDs = 0.3333 * limit;
            outPbDs = 0.3333 * limit;
            outPcDs = 0.3333 * limit;
        }
        if (*cnUa < *dsEnVmin - 1.0) {
            outPaDs -= *gradP;
        }
        if (*cnUb < *dsEnVmin - 1.0) {
            outPbDs -= *gradP;
        }
        if (*cnUc < *dsEnVmin - 1.0) {
            outPcDs -= *gradP;
        }
        outPaDs = std::max(0.0, outPaDs);
        outPbDs = std::max(0.0, outPbDs);
        outPcDs = std::max(0.0, outPcDs);
    } else if (shouldDischarge) {
        const auto limit = activePowerLimit(false);
        if (outP3Ds < limit - 1.0) {
            if (*cnUa < *dsEnVmax) {
                outPaDs -= *gradP;
            }
            if (*cnUb < *dsEnVmax) {
                outPbDs -= *gradP;
            }
            if (*cnUc < *dsEnVmax) {
                outPcDs -= *gradP;
            }
        }
        if ((std::abs(outPaDs) + std::abs(outPbDs) + std::abs(outPcDs)) > limit) {
            outPaDs = -0.3333 * limit;
            outPbDs = -0.3333 * limit;
            outPcDs = -0.3333 * limit;
        }
        if (*cnUa > *dsEnVmax + 1.0) {
            outPaDs += *gradP;
        }
        if (*cnUb > *dsEnVmax + 1.0) {
            outPbDs += *gradP;
        }
        if (*cnUc > *dsEnVmax + 1.0) {
            outPcDs += *gradP;
        }
        outPaDs = std::min(0.0, outPaDs);
        outPbDs = std::min(0.0, outPbDs);
        outPcDs = std::min(0.0, outPcDs);
    } else {
        auto decayToZero = [&](double value) {
            if (value > 0.0) {
                value -= 2.0 * *gradP;
                return std::max(0.0, value);
            }
            if (value < 0.0) {
                value += 2.0 * *gradP;
                return std::min(0.0, value);
            }
            return value;
        };
        outPaDs = decayToZero(outPaDs);
        outPbDs = decayToZero(outPbDs);
        outPcDs = decayToZero(outPcDs);
    }

    if (mode == 1) {
        outPaDs = std::max(0.0, outPaDs);
        outPbDs = std::max(0.0, outPbDs);
        outPcDs = std::max(0.0, outPcDs);
    } else if (mode == 2) {
        outPaDs = std::min(0.0, outPaDs);
        outPbDs = std::min(0.0, outPbDs);
        outPcDs = std::min(0.0, outPcDs);
    }

    outP3Ds = std::abs(outPaDs) + std::abs(outPbDs) + std::abs(outPcDs);
    double currentScheduledPower = *power;
    if (hasSignedCurvePlan) {
        currentScheduledPower = *power;
    } else if (hasSplitCurvePlan) {
        if (*bmsSoc > *soc) {
            currentScheduledPower = *dischargePower;
        } else if (*bmsSoc < *soc) {
            currentScheduledPower = *chargePower;
        } else {
            currentScheduledPower = 0.0;
        }
    }

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "powerNowOutput", 461), currentScheduledPower},
        {paramIndex(node, "socNowOutput", 462), *soc},
        {paOutput, outPaDs},
        {pbOutput, outPbDs},
        {pcOutput, outPcDs},
        {p3Output, outP3Ds},
        {paramIndex(node, "runOutput", 18), outP3Ds != 0.0 ? 1.0 : 0.0}
    };
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runPhotovoltaicCharge(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto fhPa = latestValue(paramIndex(node, "fhPaIndex", 309), nowMs);
    const auto fhPb = latestValue(paramIndex(node, "fhPbIndex", 310), nowMs);
    const auto fhPc = latestValue(paramIndex(node, "fhPcIndex", 311), nowMs);
    const auto tqPxzNegValue = latestValue(paramIndex(node, "negativeLimitIndex", 457), nowMs);
    const auto startHour = latestValue(paramIndex(node, "startHourIndex", 581), nowMs);
    const auto endHour = latestValue(paramIndex(node, "endHourIndex", 583), nowMs);
    if (!fhPa || !fhPb || !fhPc || !tqPxzNegValue || !startHour || !endHour) {
        return false;
    }

    const int currentHour = localHourFromEpochMs(nowMs);
    double outPaGf = 0.0;
    double outPbGf = 0.0;
    double outPcGf = 0.0;
    if (currentHour >= static_cast<int>(*startHour) && currentHour <= static_cast<int>(*endHour)) {
        outPaGf = *fhPa <= *tqPxzNegValue ? (*tqPxzNegValue - *fhPa) : 0.0;
        outPbGf = *fhPb <= *tqPxzNegValue ? (*tqPxzNegValue - *fhPb) : 0.0;
        outPcGf = *fhPc <= *tqPxzNegValue ? (*tqPxzNegValue - *fhPc) : 0.0;
    }
    const double outP3Gf = std::abs(outPaGf) + std::abs(outPbGf) + std::abs(outPcGf);

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "paOutput", 619), outPaGf},
        {paramIndex(node, "pbOutput", 620), outPbGf},
        {paramIndex(node, "pcOutput", 621), outPcGf},
        {paramIndex(node, "p3Output", 622), outP3Gf},
        {paramIndex(node, "runOutput", 22), outP3Gf != 0.0 ? 1.0 : 0.0}
    };
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runPhaseBalance(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto tqPa = latestValue(paramIndex(node, "tqPaIndex", 209), nowMs);
    const auto tqPb = latestValue(paramIndex(node, "tqPbIndex", 210), nowMs);
    const auto tqPc = latestValue(paramIndex(node, "tqPcIndex", 211), nowMs);
    const auto tqP3 = latestValue(paramIndex(node, "tqP3Index", 212), nowMs);
    const auto cnPa = latestValue(paramIndex(node, "cnPaIndex", 259), nowMs);
    const auto cnPb = latestValue(paramIndex(node, "cnPbIndex", 260), nowMs);
    const auto cnPc = latestValue(paramIndex(node, "cnPcIndex", 261), nowMs);
    const auto bphPer = latestValue(paramIndex(node, "balancePercentIndex", 562), nowMs);
    if (!tqPa || !tqPb || !tqPc || !tqP3 || !cnPa || !cnPb || !cnPc || !bphPer ||
        !isFiniteNonZero(*tqP3)) {
        return false;
    }

    const double tqCnPa = *tqPa + *cnPa;
    const double tqCnPb = *tqPb + *cnPb;
    const double tqCnPc = *tqPc + *cnPc;
    const double allowBph = *bphPer * *tqP3 / 300.0;
    const double maxVal = std::max(tqCnPa, std::max(tqCnPb, tqCnPc));
    const double minVal = std::min(tqCnPa, std::min(tqCnPb, tqCnPc));
    const double dVal = maxVal - minVal;
    const double tqCnBph = std::abs(dVal / *tqP3 * 300.0);

    double outPaPh = 0.0;
    double outPbPh = 0.0;
    double outPcPh = 0.0;
    if (dVal > allowBph) {
        const double setVal = (dVal - allowBph) / 2.0;
        if (tqCnPa == maxVal) {
            outPaPh = setVal;
        } else if (tqCnPb == maxVal) {
            outPbPh = setVal;
        } else if (tqCnPc == maxVal) {
            outPcPh = setVal;
        }

        if (tqCnPa == minVal) {
            outPaPh = -setVal;
        } else if (tqCnPb == minVal) {
            outPbPh = -setVal;
        } else if (tqCnPc == minVal) {
            outPcPh = -setVal;
        }
    }
    const double outP3Ph = std::abs(outPaPh) + std::abs(outPbPh) + std::abs(outPcPh);

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "balanceOutput", 564), tqCnBph},
        {paramIndex(node, "tqCnPaOutput", 565), tqCnPa},
        {paramIndex(node, "tqCnPbOutput", 566), tqCnPb},
        {paramIndex(node, "tqCnPcOutput", 567), tqCnPc},
        {paramIndex(node, "paOutput", 623), outPaPh},
        {paramIndex(node, "pbOutput", 624), outPbPh},
        {paramIndex(node, "pcOutput", 625), outPcPh},
        {paramIndex(node, "runOutput", 20), outP3Ph != 0.0 ? 1.0 : 0.0}
    };
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runFlexiblePhaseBalance(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto pa = latestValue(paramIndex(node, "phaseAIndex"), nowMs);
    const auto pb = latestValue(paramIndex(node, "phaseBIndex"), nowMs);
    const auto pc = latestValue(paramIndex(node, "phaseCIndex"), nowMs);
    if (!pa || !pb || !pc) {
        return false;
    }

    const auto latestParam = [&](std::uint32_t index) {
        return latestValue(index, nowMs);
    };
    const auto readLimit = [&](const std::string& base, const char* phase) -> Optional<double> {
        const auto phaseValue = paramOrLatestValue(
            node,
            base + phase,
            base + phase + "Index",
            latestParam
        );
        if (phaseValue) {
            return phaseValue;
        }
        return paramOrLatestValue(node, base, base + "Index", latestParam);
    };

    FlexiblePhaseBalanceInput input;
    input.loadPowerKw = {*pa, *pb, *pc};
    const char* phases[] = {"A", "B", "C"};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto charge = readLimit("pcsMaxChargeKw", phases[i]);
        const auto discharge = readLimit("pcsMaxDischargeKw", phases[i]);
        if (!charge || !discharge) {
            return false;
        }
        input.pcsMaxChargeKw[i] = *charge;
        input.pcsMaxDischargeKw[i] = *discharge;
    }

    const auto directAllowedSpread = paramOrLatestValue(
        node,
        "allowedSpreadKw",
        "allowedSpreadKwIndex",
        latestParam
    );
    if (directAllowedSpread) {
        input.allowedSpreadKw = *directAllowedSpread;
    } else {
        const auto allowedPercent = paramOrLatestValue(
            node,
            "allowedSpreadPercent",
            "allowedSpreadPercentIndex",
            latestParam
        );
        if (!allowedPercent) {
            return false;
        }
        const double reference = std::max(std::abs(*pa), std::max(std::abs(*pb), std::abs(*pc)));
        input.allowedSpreadKw = reference * *allowedPercent / 100.0;
    }

    input.batteryMaxChargeKw = paramOrLatestValue(
        node,
        "batteryMaxChargeKw",
        "batteryMaxChargeKwIndex",
        latestParam
    ).value_or(0.0);
    input.batteryMaxDischargeKw = paramOrLatestValue(
        node,
        "batteryMaxDischargeKw",
        "batteryMaxDischargeKwIndex",
        latestParam
    ).value_or(0.0);
    const bool batteryAssistEnabled = paramBool(node, "batteryAssistEnabled", true);
    input.batteryChargeAllowed = batteryAssistEnabled;
    input.batteryDischargeAllowed = batteryAssistEnabled;
    const auto socIndex = paramIndex(node, "socIndex", 0);
    if (socIndex != 0) {
        const auto soc = latestValue(socIndex, nowMs);
        if (!soc) {
            input.batteryChargeAllowed = false;
            input.batteryDischargeAllowed = false;
        } else {
            input.batteryChargeAllowed = input.batteryChargeAllowed &&
                *soc < paramDouble(node, "socMax").value_or(100.0);
            input.batteryDischargeAllowed = input.batteryDischargeAllowed &&
                *soc > paramDouble(node, "socMin").value_or(0.0);
        }
    }

    const auto solved = solveFlexiblePhaseBalance(input);
    const double commandSign = paramDouble(node, "commandSign").value_or(1.0);
    bool updated = false;
    const auto emit = [&](const char* key, double value) {
        const auto index = paramIndex(node, key, 0);
        if (index == 0) {
            return;
        }
        const auto routed = set(index, value, nowMs);
        if (!routed.accepted) {
            throw std::runtime_error(std::string("flexiblePhaseBalance output rejected: ") + routed.message);
        }
        ++result.latestWrites;
        updated = true;
    };

    // 求解器的补偿、相间转移和电池辅助都是放电为正。三类输出统一按节点约定转换一次。
    const auto power = [commandSign](double dischargePositive) {
        return commandSign < 0 ? FlexiblePhaseBalancePower::toPolicy({dischargePositive}).kw
                                 : dischargePositive;
    };
    emit("paOutput", power(solved.finalCompensationKw[0]));
    emit("pbOutput", power(solved.finalCompensationKw[1]));
    emit("pcOutput", power(solved.finalCompensationKw[2]));
    emit("pcsTransferPaOutput", power(solved.pcsTransferKw[0]));
    emit("pcsTransferPbOutput", power(solved.pcsTransferKw[1]));
    emit("pcsTransferPcOutput", power(solved.pcsTransferKw[2]));
    emit("batteryAssistPaOutput", power(solved.batteryAssistDeltaKw[0]));
    emit("batteryAssistPbOutput", power(solved.batteryAssistDeltaKw[1]));
    emit("batteryAssistPcOutput", power(solved.batteryAssistDeltaKw[2]));
    emit("inputSpreadOutput", solved.inputSpreadKw);
    emit("pcsOnlySpreadOutput", solved.pcsOnlySpreadKw);
    emit("finalSpreadOutput", solved.finalSpreadKw);
    emit("unservedSpreadOutput", solved.unservedSpreadKw);
    emit("batteryNetPowerOutput", power(solved.batteryNetPowerKw));
    emit("targetGridPhasePowerOutput", solved.targetGridPhasePowerKw);
    emit("modeOutput", static_cast<double>(static_cast<int>(solved.mode)));
    emit("runOutput", solved.mode == FlexiblePhaseBalanceMode::Idle ? 0.0 : 1.0);
    return updated;
}

bool GraphEmsEngine::runSkOverride(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto skP3 = latestValue(paramIndex(node, "skP3Index", 590), nowMs);
    const auto skQ3 = latestValue(paramIndex(node, "skQ3Index", 591), nowMs);
    if (!skP3 || !skQ3) {
        return false;
    }
    const auto routed = set(
        paramIndex(node, "runOutput", 26),
        (*skP3 != 0.0 || *skQ3 != 0.0) ? 1.0 : 0.0,
        nowMs
    );
    if (routed.accepted) {
        ++result.latestWrites;
    }
    return routed.accepted;
}

bool GraphEmsEngine::runReserveCapacity(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto zrEn = latestValue(paramIndex(node, "enableIndex", 23), nowMs);
    const auto zrP1 = latestValue(paramIndex(node, "zrP1Index", 588), nowMs);
    const auto tqPxzNegValue = latestValue(paramIndex(node, "negativeLimitIndex", 457), nowMs);
    const auto fhPa = latestValue(paramIndex(node, "fhPaIndex", 309), nowMs);
    const auto fhPb = latestValue(paramIndex(node, "fhPbIndex", 310), nowMs);
    const auto fhPc = latestValue(paramIndex(node, "fhPcIndex", 311), nowMs);
    double zrRunValue = 0.0;
    if (zrEn && *zrEn == 1.0 && zrP1 && tqPxzNegValue && fhPa && fhPb && fhPc) {
        if (*tqPxzNegValue - *fhPa - *zrP1 < 0.0 ||
            *tqPxzNegValue - *fhPb - *zrP1 < 0.0 ||
            *tqPxzNegValue - *fhPc - *zrP1 < 0.0) {
            zrRunValue = 1.0;
        }
    }
    const auto routed = set(paramIndex(node, "runOutput", 24), zrRunValue, nowMs);
    if (routed.accepted) {
        ++result.latestWrites;
    }
    return routed.accepted;
}

bool GraphEmsEngine::runFormula(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    std::vector<double> inputs;
    const auto count = paramCount(node, "inputs");
    inputs.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto prefix = "inputs." + std::to_string(i) + ".";
        const auto index = paramIndex(node, prefix + "index", 0);
        if (index != 0) {
            const auto value = latestValue(index, nowMs);
            if (!value) {
                const auto defaultValue = paramDouble(node, prefix + "defaultValue");
                if (!defaultValue || !std::isfinite(*defaultValue)) {
                    return false;
                }
                inputs.push_back(*defaultValue);
                continue;
            }
            inputs.push_back(*value);
            continue;
        }
        const auto value = paramDouble(node, prefix + "value");
        if (!value) {
            return false;
        }
        inputs.push_back(*value);
    }

    const auto operation = normalizedToken(node.params.at("operation"));
    double output = 0.0;
    if (operation == "add" || operation == "sum") {
        output = std::accumulate(inputs.begin(), inputs.end(), 0.0);
    } else if (operation == "subtract") {
        output = inputs.front();
        for (std::size_t i = 1; i < inputs.size(); ++i) {
            output -= inputs[i];
        }
    } else if (operation == "multiply") {
        output = std::accumulate(inputs.begin(), inputs.end(), 1.0, std::multiplies<double>());
    } else if (operation == "divide" || operation == "safedivide") {
        output = inputs.front();
        for (std::size_t i = 1; i < inputs.size(); ++i) {
            if (std::abs(inputs[i]) <= 1e-12) {
                if (operation == "safedivide") {
                    output = paramDouble(node, "zeroDivisorValue").value_or(0.0);
                    break;
                }
                throw std::runtime_error("formula division by zero");
            }
            output /= inputs[i];
        }
    } else if (operation == "min") {
        output = *std::min_element(inputs.begin(), inputs.end());
    } else if (operation == "max") {
        output = *std::max_element(inputs.begin(), inputs.end());
    } else if (operation == "average") {
        output = std::accumulate(inputs.begin(), inputs.end(), 0.0) / static_cast<double>(inputs.size());
    } else if (operation == "abs") {
        output = std::abs(inputs.front());
    } else if (operation == "negate") {
        output = -inputs.front();
    } else if (operation == "square") {
        output = inputs.front() * inputs.front();
    } else if (operation == "sqrt") {
        if (inputs.front() < 0.0) {
            if (normalizedToken(node.params.count("invalidPolicy") ? node.params.at("invalidPolicy") : "error") == "skip") {
                return false;
            }
            throw std::runtime_error("formula square root of negative value");
        }
        output = std::sqrt(inputs.front());
    } else if (operation == "acos") {
        if (inputs.front() < -1.0 || inputs.front() > 1.0) {
            if (normalizedToken(node.params.count("invalidPolicy") ? node.params.at("invalidPolicy") : "error") == "skip") {
                return false;
            }
            throw std::runtime_error("formula acos input outside [-1, 1]");
        }
        output = std::acos(inputs.front());
    } else if (operation == "tan") {
        output = std::tan(inputs.front());
    } else if (operation == "sin") {
        output = std::sin(inputs.front());
    } else if (operation == "cos") {
        output = std::cos(inputs.front());
    } else if (operation == "clamp") {
        const auto latestParam = [&](std::uint32_t index) {
            return latestValue(index, nowMs);
        };
        const auto lower = paramOrLatestValue(node, "lower", "lowerIndex", latestParam);
        const auto upper = paramOrLatestValue(node, "upper", "upperIndex", latestParam);
        if (!lower || !upper) {
            return false;
        }
        if (*lower > *upper) {
            throw std::runtime_error("formula clamp lower bound exceeds upper bound");
        }
        output = std::max(*lower, std::min(inputs.front(), *upper));
    }

    if (!std::isfinite(output)) {
        throw std::runtime_error("formula result is not finite");
    }
    const auto routed = set(paramIndex(node, "outputIndex"), output, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("formula output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runTimeSource(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto component = normalizedToken(
        node.params.count("component") ? node.params.at("component") : "hour"
    );
    const auto routed = set(
        paramIndex(node, "outputIndex"),
        static_cast<double>(localTimeComponentFromEpochMs(nowMs, component)),
        nowMs
    );
    if (!routed.accepted) {
        throw std::runtime_error("timeSource output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runWindowAggregate(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto input = latestValue(paramIndex(node, "inputIndex"), nowMs);
    if (!input || !std::isfinite(*input)) {
        return false;
    }

    double configuredWindowSize = paramDouble(node, "windowSize").value_or(10.0);
    const auto windowSizeIndex = paramIndex(node, "windowSizeIndex", 0);
    if (windowSizeIndex != 0) {
        const auto dynamicWindowSize = latestValue(windowSizeIndex, nowMs);
        if (!dynamicWindowSize || !std::isfinite(*dynamicWindowSize)) {
            return false;
        }
        configuredWindowSize = *dynamicWindowSize;
    }
    const auto windowSize = static_cast<std::size_t>(
        std::max(1.0, std::min(std::floor(configuredWindowSize), 4096.0))
    );
    const auto outputIndex = paramIndex(node, "outputIndex");
    auto& values = averageWindows_[outputIndex];
    while (values.size() >= windowSize) {
        values.erase(values.begin());
    }
    values.push_back(*input);

    const auto operationIt = node.params.find("operation");
    const auto operation = operationIt == node.params.end() ? std::string("average") : normalizedToken(operationIt->second);
    double output = 0.0;
    if (operation == "average") {
        output = std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
    } else if (operation == "sum") {
        output = std::accumulate(values.begin(), values.end(), 0.0);
    } else if (operation == "min") {
        output = *std::min_element(values.begin(), values.end());
    } else {
        output = *std::max_element(values.begin(), values.end());
    }

    const auto routed = set(outputIndex, output, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("windowAggregate output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runVoltageQualification(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto inputIndexes = paramIndexes(node, "inputIndexes");
    const auto averageOutputIndexes = paramIndexes(node, "minuteAverageOutputIndexes");
    std::vector<double> nominalVoltages;
    nominalVoltages.reserve(inputIndexes.size());
    for (std::size_t i = 0; i < inputIndexes.size(); ++i) {
        nominalVoltages.push_back(paramDouble(node, "nominalVoltages." + std::to_string(i)).value());
    }

    const auto sampleIntervalMs = 200LL;
    const auto expectedSamples = 60000.0 / static_cast<double>(sampleIntervalMs);
    const auto minimumCoverage = paramDouble(node, "minimumCoveragePercent").value_or(90.0);
    const auto requiredSamples = static_cast<std::uint32_t>(
        std::ceil(expectedSamples * minimumCoverage / 100.0)
    );
    const auto passThreshold = paramDouble(node, "passThresholdPercent").value_or(95.0);
    const auto minuteKey = nowMs / 60000LL;
    auto& state = voltageQualityStates_[node.id];

    const auto resetMinute = [&]() {
        state.sums.assign(inputIndexes.size(), 0.0);
        state.counts.assign(inputIndexes.size(), 0U);
    };
    if (state.sums.size() != inputIndexes.size() || state.counts.size() != inputIndexes.size()) {
        resetMinute();
    }
    if (state.lastAverages.size() != inputIndexes.size()) {
        state.lastAverages.assign(inputIndexes.size(), 0.0);
    }
    if (state.lastInputTimestamps.size() != inputIndexes.size()) {
        state.lastInputTimestamps.assign(inputIndexes.size(), 0);
    }
    if (state.currentMinuteKey < 0) {
        state.currentMinuteKey = minuteKey;
    } else if (minuteKey < state.currentMinuteKey) {
        state.currentMinuteKey = minuteKey;
        state.lastSampleAt = 0;
        resetMinute();
    } else if (minuteKey - state.currentMinuteKey > 600000LL) {
        state = VoltageQualityState();
        state.currentMinuteKey = minuteKey;
        resetMinute();
        state.lastAverages.assign(inputIndexes.size(), 0.0);
    }

    const auto finalizeDay = [&]() {
        if (state.day.key != 0) {
            state.completedDay = state.day;
        }
    };
    const auto updatePeriod = [&](VoltageQualityPeriodState& period, int key, int status) {
        if (period.key != key) {
            finalizeDay();
            period = VoltageQualityPeriodState();
            period.key = key;
        }
        if (status == 1 || status == 2) {
            ++period.monitoredMinutes;
            if (status == 2) {
                ++period.overlimitMinutes;
            }
        } else {
            ++period.invalidMinutes;
        }
    };

    const auto accountCompletedMinute = [&](std::int64_t completedMinuteKey) {
        double coverage = 100.0;
        bool valid = true;
        for (std::size_t i = 0; i < state.counts.size(); ++i) {
            coverage = std::min(
                coverage,
                std::min(100.0, static_cast<double>(state.counts[i]) * 100.0 / expectedSamples)
            );
            if (state.counts[i] < requiredSamples) {
                valid = false;
            }
        }

        int status = 3;
        if (valid) {
            bool qualified = true;
            for (std::size_t i = 0; i < inputIndexes.size(); ++i) {
                const auto average = state.sums[i] / static_cast<double>(state.counts[i]);
                state.lastAverages[i] = average;
                const auto limits = voltageQualityLimits(nominalVoltages[i]);
                if (average < limits.first || average > limits.second) {
                    qualified = false;
                }
            }
            status = qualified ? 1 : 2;
        }
        state.lastMinuteStatus = status;
        state.lastMinuteCoverage = coverage;

        updatePeriod(state.day, voltageQualityDayKey(completedMinuteKey), status);
    };

    bool completedMinute = false;
    if (minuteKey > state.currentMinuteKey) {
        accountCompletedMinute(state.currentMinuteKey);
        completedMinute = true;
        for (auto missing = state.currentMinuteKey + 1; missing < minuteKey; ++missing) {
            resetMinute();
            accountCompletedMinute(missing);
        }
        state.currentMinuteKey = minuteKey;
        resetMinute();
    }
    const auto currentDayKey = voltageQualityDayKey(minuteKey);
    if (state.day.key != 0 && state.day.key != currentDayKey) {
        finalizeDay();
        state.day = VoltageQualityPeriodState();
        state.day.key = currentDayKey;
    }

    // Statistics are published once per minute; they are not power setpoints, so they keep a
    // TTL that spans the publication period regardless of the short graph output TTL.
    const auto statisticsTtlMs = std::max<std::int64_t>(defaultTtlMs_, 180000);
    const auto writeOutput = [&](std::uint32_t index, double value, const char* field) {
        const auto routed = set(index, value, nowMs, statisticsTtlMs);
        if (!routed.accepted) {
            throw std::runtime_error(std::string("voltageQualification ") + field +
                " output rejected: " + routed.message);
        }
        ++result.latestWrites;
    };
    const auto writePeriod = [&](const char* prefix, const VoltageQualityPeriodState& period) {
        const auto monitored = static_cast<double>(period.monitoredMinutes);
        const auto invalid = static_cast<double>(period.invalidMinutes);
        const auto overlimit = static_cast<double>(period.overlimitMinutes);
        const auto qualifiedRate = monitored > 0.0
            ? (monitored - overlimit) * 100.0 / monitored
            : 0.0;
        const auto total = monitored + invalid;
        const auto availabilityRate = total > 0.0 ? monitored * 100.0 / total : 0.0;
        const auto key = std::string(prefix);
        writeOutput(paramIndex(node, key + "KeyOutputIndex"), static_cast<double>(period.key), "period key");
        writeOutput(paramIndex(node, key + "MonitoredMinutesOutputIndex"), monitored, "monitored minutes");
        writeOutput(paramIndex(node, key + "OverlimitMinutesOutputIndex"), overlimit, "overlimit minutes");
        writeOutput(paramIndex(node, key + "InvalidMinutesOutputIndex"), invalid, "invalid minutes");
        writeOutput(paramIndex(node, key + "QualifiedRateOutputIndex"), qualifiedRate, "qualified rate");
        writeOutput(paramIndex(node, key + "AvailabilityRateOutputIndex"), availabilityRate, "availability rate");
        writeOutput(
            paramIndex(node, key + "PassOutputIndex"),
            monitored > 0.0 && qualifiedRate + 1e-9 >= passThreshold ? 1.0 : 0.0,
            "pass status"
        );
    };

    if (completedMinute) {
        if (state.lastMinuteStatus == 1 || state.lastMinuteStatus == 2) {
            for (std::size_t i = 0; i < averageOutputIndexes.size(); ++i) {
                writeOutput(averageOutputIndexes[i], state.lastAverages[i], "minute average");
            }
        }
        writeOutput(
            paramIndex(node, "minuteStatusOutputIndex"),
            static_cast<double>(state.lastMinuteStatus),
            "minute status"
        );
        writeOutput(
            paramIndex(node, "minuteSampleCoverageOutputIndex"),
            state.lastMinuteCoverage,
            "minute sample coverage"
        );
        writePeriod("day", state.day);
        if (state.completedDay.key != 0) {
            writePeriod("completedDay", state.completedDay);
        }
    }

    if (state.lastSampleAt == 0 || nowMs < state.lastSampleAt || nowMs - state.lastSampleAt >= sampleIntervalMs) {
        for (std::size_t i = 0; i < inputIndexes.size(); ++i) {
            const auto point = latestPoint(inputIndexes[i], nowMs);
            if (point && point->quality == 1 && !point->stale && std::isfinite(point->value) &&
                point->ts / 60000LL == state.currentMinuteKey &&
                point->ts != state.lastInputTimestamps[i]) {
                state.sums[i] += point->value;
                ++state.counts[i];
                state.lastInputTimestamps[i] = point->ts;
            }
        }
        state.lastSampleAt = nowMs;
    }
    return completedMinute;
}

bool GraphEmsEngine::runScheduleSelect(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto currentHour = localHourFromEpochMs(nowMs);
    double power = paramDouble(node, "defaultPower").value_or(0.0);
    double targetSoc = paramDouble(node, "defaultTargetSoc").value_or(0.0);
    double mode = paramDouble(node, "defaultMode").value_or(0.0);
    bool matched = false;
    bool indexedValuesAvailable = true;
    const auto count = paramCount(node, "scheduleCurve");
    for (std::size_t i = 0; i < count; ++i) {
        const auto prefix = "scheduleCurve." + std::to_string(i) + ".";
        const auto hour = static_cast<int>(paramDouble(node, prefix + "hour").value());
        if (hour != currentHour) {
            continue;
        }
        matched = true;
        power = paramDouble(node, prefix + "power").value_or(power);
        targetSoc = paramDouble(node, prefix + "targetSoc").value_or(
            paramDouble(node, prefix + "soc").value_or(targetSoc)
        );
        mode = paramDouble(node, prefix + "mode").value_or(mode);
        const auto loadIndexedValue = [&](const std::string& field, double& output) {
            const auto index = paramIndex(node, prefix + field, 0);
            if (index == 0) {
                return;
            }
            const auto value = latestValue(index, nowMs);
            if (!value || !std::isfinite(*value)) {
                indexedValuesAvailable = false;
                return;
            }
            output = *value;
        };
        loadIndexedValue("powerIndex", power);
        loadIndexedValue("targetSocIndex", targetSoc);
        loadIndexedValue("modeIndex", mode);
        break;
    }

    // A matched indexed schedule is not executable until every referenced value is available.
    // Keeping the previous outputs preserves the legacy startup behavior and avoids writing
    // synthetic zero targets while the schedule points are still being populated.
    if (!indexedValuesAvailable) {
        return false;
    }

    bool enabled = matched && indexedValuesAvailable &&
        paramDouble(node, "defaultEnable").value_or(1.0) != 0.0;
    const auto enableMaskIndexes = paramIndexes(node, "enableMaskIndexes");
    if (!enableMaskIndexes.empty()) {
        enabled = false;
        const auto maskPosition = static_cast<std::size_t>(currentHour / 16);
        if (matched && indexedValuesAvailable && maskPosition < enableMaskIndexes.size()) {
            const auto maskValue = latestValue(enableMaskIndexes[maskPosition], nowMs);
            if (maskValue && std::isfinite(*maskValue) && *maskValue >= 0.0 && *maskValue <= 65535.0 &&
                std::floor(*maskValue) == *maskValue) {
                const auto mask = static_cast<std::uint32_t>(*maskValue);
                enabled = (mask & (1U << static_cast<unsigned>(currentHour % 16))) != 0U;
            }
        }
    }

    bool updated = false;
    const std::pair<std::uint32_t, double> outputs[] = {
        {paramIndex(node, "powerOutputIndex", 0), power},
        {paramIndex(node, "socOutputIndex", 0), targetSoc},
        {paramIndex(node, "modeOutputIndex", 0), mode},
        {paramIndex(node, "enableOutputIndex", 0), enabled ? 1.0 : 0.0}
    };
    for (const auto& output : outputs) {
        if (output.first == 0) {
            continue;
        }
        const auto routed = set(output.first, output.second, nowMs);
        if (!routed.accepted) {
            throw std::runtime_error("scheduleSelect output rejected: " + routed.message);
        }
        ++result.latestWrites;
        updated = true;
    }
    return updated;
}

bool GraphEmsEngine::runClusterDispatch(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto maxTargetAgeMs = static_cast<std::int64_t>(
        paramDouble(node, "maxTargetAgeMs").value_or(3000.0)
    );
    const auto freshPoint = [&](std::uint32_t index) -> Optional<PointSnapshot> {
        const auto point = latestPoint(index, nowMs);
        if (!point || point->quality != 1 || point->stale || !std::isfinite(point->value) ||
            point->ts <= 0 || point->ts > nowMs + 1000 || nowMs - point->ts > maxTargetAgeMs) {
            return NullOpt;
        }
        return point;
    };
    // 加载时已经校验符号，只有明确指定 -1 的节点才把放电为正转为充电为正。
    const bool invert = node.params.at("commandSign") == "-1";
    const auto activePower = [invert](double value) {
        return invert ? EmsClusterPower::toPolicy({value}).kw : value;
    };
    const auto write = [&](std::uint32_t index, double value) {
        const auto routed = set(index, value, nowMs);
        if (!routed.accepted) {
            throw std::runtime_error("clusterDispatch output rejected: " + routed.message);
        }
        ++result.latestWrites;
    };

    const auto enable = freshPoint(paramIndex(node, "enableIndex"));
    const auto& clusterConfig = router_.emsClusterConfig();
    if (clusterConfig.enabled) {
        // Read the atomic record before sampling time: a blocked store read must not extend a lease.
        Optional<ClusterAuthoritySnapshot> authority;
        ClusterBootId boot{};
        try {
            authority = router_.clusterAuthority();
            boot = localKernelBootId();
        } catch (const std::exception& error) {
            result.errors.push_back(std::string("clusterDispatch authority unavailable: ") + error.what());
            authority = NullOpt;
        }
        const auto monotonicNow = clusterMonotonicNowMs();
        const bool enabled = clusterConfig.controlEnabled && enable && enable->value >= 0.5;
        const bool stationLeader = enabled && authority &&
            clusterStationStrategyAllowed(*authority, boot, monotonicNow);
        PendingWriteCommand probe;
        probe.index = clusterConfig.controlTargetIndexes.empty() ? 0 : clusterConfig.controlTargetIndexes.front();
        if (authority) probe.clusterAuthorization = authority->authorization;
        const bool valid = enabled && authority &&
            clusterAuthorizationValid(clusterConfig, probe, *authority, boot, monotonicNow);
        const auto activeOutputs = paramIndexes(node, "activeOutputIndexes");
        const auto reactiveOutputs = paramIndexes(node, "reactiveOutputIndexes");
        for (std::size_t i = 0; i < 3; ++i) {
            write(activeOutputs[i], valid ? activePower(authority->targets[i]) : 0.0);
            write(reactiveOutputs[i], valid ? authority->targets[i + 3] : 0.0);
            if (valid) {
                snapshotPoints_[activeOutputs[i]].clusterAuthorization = authority->authorization;
                snapshotPoints_[reactiveOutputs[i]].clusterAuthorization = authority->authorization;
            }
        }
        write(paramIndex(node, "validOutputIndex"), valid ? 1.0 : 0.0);
        write(paramIndex(node, "stationLeaderOutputIndex"), stationLeader ? 1.0 : 0.0);
        write(paramIndex(node, "reasonOutputIndex"), valid ? authority->dispatchCode :
              static_cast<int>(enabled ? EmsClusterDispatchCode::Expired : EmsClusterDispatchCode::ControlDisabled));
        return true;
    }
    const auto role = freshPoint(paramIndex(node, "roleIndex"));
    const auto quorum = freshPoint(paramIndex(node, "quorumIndex"));
    const auto dispatchValid = freshPoint(paramIndex(node, "dispatchValidIndex"));
    const auto dispatchReason = freshPoint(paramIndex(node, "dispatchReasonIndex"));
    const auto stationStrategy = freshPoint(paramIndex(node, "stationStrategyActiveIndex"));
    const auto dispatchCode = [&](double value) -> Optional<double> {
        const auto code = static_cast<int>(std::llround(value));
        if (std::fabs(value - static_cast<double>(code)) > 0.01) return NullOpt;
        switch (static_cast<EmsClusterDispatchCode>(code)) {
            case EmsClusterDispatchCode::Accepted:
            case EmsClusterDispatchCode::Clamped:
            case EmsClusterDispatchCode::ControlDisabled:
            case EmsClusterDispatchCode::NoQuorum:
            case EmsClusterDispatchCode::NotLeader:
            case EmsClusterDispatchCode::TermMismatch:
            case EmsClusterDispatchCode::MembershipMismatch:
            case EmsClusterDispatchCode::StaleSequence:
            case EmsClusterDispatchCode::Expired:
            case EmsClusterDispatchCode::CapabilityStale:
            case EmsClusterDispatchCode::NotReady:
            case EmsClusterDispatchCode::Interlocked:
            case EmsClusterDispatchCode::ManualOverride:
            case EmsClusterDispatchCode::InvalidTarget:
                return static_cast<double>(code);
        }
        return NullOpt;
    };

    double stationLeader = stationStrategy && stationStrategy->value >= 0.5 ? 1.0 : 0.0;
    double reason = static_cast<double>(EmsClusterDispatchCode::Expired);
    bool valid = false;
    std::vector<double> active(3, 0.0);
    std::vector<double> reactive(3, 0.0);

    Optional<double> sourceDispatchCode = NullOpt;
    if (dispatchReason) sourceDispatchCode = dispatchCode(dispatchReason->value);
    if (!enable || !role || !quorum || !dispatchValid || !dispatchReason || !stationStrategy) {
        stationLeader = 0.0;
    } else if (!sourceDispatchCode) {
        reason = static_cast<double>(EmsClusterDispatchCode::InvalidTarget);
    } else if (enable->value < 0.5) {
        reason = static_cast<double>(EmsClusterDispatchCode::ControlDisabled);
        stationLeader = 0.0;
    } else {
        const auto roleValue = static_cast<int>(std::llround(role->value));
        const bool validRole = std::fabs(role->value - static_cast<double>(roleValue)) <= 0.01 &&
            (roleValue == static_cast<int>(EmsClusterRole::Leader) ||
             roleValue == static_cast<int>(EmsClusterRole::Follower));
        if (!validRole) {
            reason = static_cast<double>(EmsClusterDispatchCode::NotLeader);
            stationLeader = 0.0;
        } else if (quorum->value < 0.5) {
            reason = static_cast<double>(EmsClusterDispatchCode::NoQuorum);
            stationLeader = 0.0;
        } else if (dispatchValid->value < 0.5) {
            reason = *sourceDispatchCode;
        } else if (*sourceDispatchCode != static_cast<double>(EmsClusterDispatchCode::Accepted) &&
                   *sourceDispatchCode != static_cast<double>(EmsClusterDispatchCode::Clamped)) {
            reason = static_cast<double>(EmsClusterDispatchCode::InvalidTarget);
        } else {
            const auto activeInputs = paramIndexes(node, "dispatchActiveIndexes");
            const auto reactiveInputs = paramIndexes(node, "dispatchReactiveIndexes");
            valid = true;
            for (std::size_t i = 0; i < 3; ++i) {
                const auto activePoint = freshPoint(activeInputs[i]);
                const auto reactivePoint = freshPoint(reactiveInputs[i]);
                if (!activePoint || !reactivePoint) {
                    valid = false;
                    reason = static_cast<double>(EmsClusterDispatchCode::Expired);
                    break;
                }
                active[i] = activePower(activePoint->value);
                reactive[i] = reactivePoint->value;
            }
            if (valid) {
                reason = *sourceDispatchCode;
            }
        }
    }

    if (!valid && paramBool(node, "zeroOnInvalid", true)) {
        const auto activeOutputs = paramIndexes(node, "activeOutputIndexes");
        const auto reactiveOutputs = paramIndexes(node, "reactiveOutputIndexes");
        for (std::size_t i = 0; i < 3; ++i) {
            write(activeOutputs[i], 0.0);
            write(reactiveOutputs[i], 0.0);
        }
    } else if (valid) {
        const auto activeOutputs = paramIndexes(node, "activeOutputIndexes");
        const auto reactiveOutputs = paramIndexes(node, "reactiveOutputIndexes");
        for (std::size_t i = 0; i < 3; ++i) {
            write(activeOutputs[i], active[i]);
            write(reactiveOutputs[i], reactive[i]);
        }
    }
    write(paramIndex(node, "validOutputIndex"), valid ? 1.0 : 0.0);
    write(paramIndex(node, "stationLeaderOutputIndex"), stationLeader);
    write(paramIndex(node, "reasonOutputIndex"), reason);
    return true;
}

bool GraphEmsEngine::runPhaseArbiter(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto activeOutputs = paramIndexes(node, "activeOutputIndexes");
    const auto reactiveOutputs = paramIndexes(node, "reactiveOutputIndexes");
    const auto phaseCount = activeOutputs.size();
    std::vector<double> active(phaseCount, 0.0);
    std::vector<double> reactive(phaseCount, 0.0);

    const auto loadBase = [&](const std::string& key, std::vector<double>& target) {
        const auto indexes = paramIndexes(node, key);
        for (std::size_t i = 0; i < indexes.size(); ++i) {
            const auto value = latestValue(indexes[i], nowMs);
            target[i] = value && std::isfinite(*value) ? *value : 0.0;
        }
    };
    loadBase("activeBaseIndexes", active);
    loadBase("reactiveBaseIndexes", reactive);

    const auto candidateCount = paramCount(node, "candidates");
    std::vector<std::pair<std::uint32_t, double>> candidateRunOutputs;
    candidateRunOutputs.reserve(candidateCount);
    for (std::size_t i = 0; i < candidateCount; ++i) {
        candidateRunOutputs.push_back({
            paramIndex(node, "candidates." + std::to_string(i) + ".runOutputIndex", 0),
            0.0
        });
    }
    for (std::size_t i = 0; i < candidateCount; ++i) {
        const auto prefix = "candidates." + std::to_string(i) + ".";
        const auto enableIndex = paramIndex(node, prefix + "enableIndex", 0);
        if (enableIndex != 0) {
            const auto enabled = latestValue(enableIndex, nowMs);
            const auto expected = paramDouble(node, prefix + "enableValue").value_or(1.0);
            if (!enabled || !std::isfinite(*enabled) || std::abs(*enabled - expected) > 1e-9) {
                continue;
            }
        }

        std::vector<double> values(phaseCount, paramDouble(node, prefix + "defaultValue").value_or(0.0));
        const auto totalIndex = paramIndex(node, prefix + "totalIndex", 0);
        if (totalIndex != 0) {
            const auto total = latestValue(totalIndex, nowMs);
            if (!total || !std::isfinite(*total)) {
                continue;
            }
            std::fill(values.begin(), values.end(), *total / static_cast<double>(phaseCount));
        } else {
            const auto indexes = paramIndexes(node, prefix + "indexes");
            for (std::size_t phase = 0; phase < indexes.size(); ++phase) {
                const auto value = latestValue(indexes[phase], nowMs);
                if (value && std::isfinite(*value)) {
                    values[phase] = *value;
                }
            }
        }

        const auto targetName = normalizedToken(node.params.count(prefix + "target")
            ? node.params.at(prefix + "target") : "active");
        const auto merge = normalizedToken(node.params.count(prefix + "merge")
            ? node.params.at(prefix + "merge") : "stronger");
        const auto direction = normalizedToken(node.params.count(prefix + "direction")
            ? node.params.at(prefix + "direction") : "any");
        auto& target = targetName == "reactive" ? reactive : active;
        bool intervened = false;
        for (std::size_t phase = 0; phase < phaseCount; ++phase) {
            const auto value = values[phase];
            if ((direction == "positive" && value <= 0.0) ||
                (direction == "negative" && value >= 0.0)) {
                continue;
            }
            const auto previous = target[phase];
            if (merge == "max") {
                target[phase] = std::max(target[phase], value);
            } else if (merge == "min") {
                target[phase] = std::min(target[phase], value);
            } else if (merge == "add") {
                target[phase] += value;
            } else if (merge == "override") {
                target[phase] = value;
            } else if (value > 0.0) {
                target[phase] = std::max(target[phase], value);
            } else if (value < 0.0) {
                target[phase] = std::min(target[phase], value);
            }
            if (std::abs(target[phase] - previous) > 1e-9) {
                intervened = true;
            }
        }
        candidateRunOutputs[i].second = intervened ? 1.0 : 0.0;
    }

    const auto overrideEnableIndex = paramIndex(node, "override.enableIndex", 0);
    if (overrideEnableIndex != 0) {
        const auto enabled = latestValue(overrideEnableIndex, nowMs);
        const auto expected = paramDouble(node, "override.enableValue").value_or(1.0);
        if (enabled && std::isfinite(*enabled) && std::abs(*enabled - expected) <= 1e-9) {
            const auto activeTotal = latestValue(paramIndex(node, "override.activeTotalIndex", 0), nowMs);
            const auto reactiveTotal = latestValue(paramIndex(node, "override.reactiveTotalIndex", 0), nowMs);
            if (activeTotal && reactiveTotal && std::isfinite(*activeTotal) && std::isfinite(*reactiveTotal)) {
                std::fill(active.begin(), active.end(), *activeTotal / static_cast<double>(phaseCount));
                std::fill(reactive.begin(), reactive.end(), *reactiveTotal / static_cast<double>(phaseCount));
            }
        }
    }

    bool updated = false;
    for (const auto& output : candidateRunOutputs) {
        if (output.first == 0) {
            continue;
        }
        const auto routed = set(output.first, output.second, nowMs);
        if (!routed.accepted) {
            throw std::runtime_error("phaseArbiter candidate run output rejected: " + routed.message);
        }
        ++result.latestWrites;
        updated = true;
    }
    for (std::size_t phase = 0; phase < phaseCount; ++phase) {
        const std::pair<std::uint32_t, double> outputs[] = {
            {activeOutputs[phase], active[phase]},
            {reactiveOutputs[phase], reactive[phase]}
        };
        for (const auto& output : outputs) {
            const auto routed = set(output.first, output.second, nowMs);
            if (!routed.accepted) {
                throw std::runtime_error("phaseArbiter output rejected: " + routed.message);
            }
            ++result.latestWrites;
            updated = true;
        }
    }
    return updated;
}

bool GraphEmsEngine::runPowerConstraint(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto activeInputs = paramIndexes(node, "activeInputIndexes");
    const auto reactiveInputs = paramIndexes(node, "reactiveInputIndexes");
    const auto activeOutputs = paramIndexes(node, "activeOutputIndexes");
    const auto reactiveOutputs = paramIndexes(node, "reactiveOutputIndexes");
    const auto phaseCount = activeInputs.size();
    std::vector<double> active(phaseCount, 0.0);
    std::vector<double> reactive(phaseCount, 0.0);
    for (std::size_t phase = 0; phase < phaseCount; ++phase) {
        const auto p = latestValue(activeInputs[phase], nowMs);
        const auto q = latestValue(reactiveInputs[phase], nowMs);
        if (!p || !q || !std::isfinite(*p) || !std::isfinite(*q)) {
            return false;
        }
        active[phase] = *p;
        reactive[phase] = *q;
    }
    const auto requestedActive = active;
    const auto requestedReactive = reactive;
    int limitationFlags = 0;

    std::vector<Optional<double>> loads(phaseCount);
    const auto loadIndexes = paramIndexes(node, "loadIndexes");
    for (std::size_t phase = 0; phase < loadIndexes.size(); ++phase) {
        loads[phase] = latestValue(loadIndexes[phase], nowMs);
    }
    const auto allLoadsValid = [&]() {
        return loads.size() == phaseCount && std::all_of(loads.begin(), loads.end(), [](const Optional<double>& value) {
            return value && std::isfinite(*value);
        });
    };

    const auto positiveEnabled = latestValue(paramIndex(node, "positiveLimitEnableIndex", 0), nowMs);
    const auto positiveLimit = latestValue(paramIndex(node, "positiveLimitIndex", 0), nowMs);
    if (positiveEnabled && *positiveEnabled == 1.0 && positiveLimit && allLoadsValid()) {
        for (std::size_t phase = 0; phase < phaseCount; ++phase) {
            if (active[phase] > 0.0) {
                active[phase] = std::max(0.0, std::min(active[phase], *positiveLimit - *loads[phase]));
            }
        }
    }

    const auto negativeEnabled = latestValue(paramIndex(node, "negativeLimitEnableIndex", 0), nowMs);
    const auto negativeLimit = latestValue(paramIndex(node, "negativeLimitIndex", 0), nowMs);
    if (negativeEnabled && *negativeEnabled == 1.0 && negativeLimit && allLoadsValid()) {
        for (std::size_t phase = 0; phase < phaseCount; ++phase) {
            if (active[phase] < 0.0) {
                active[phase] = std::min(0.0, std::max(active[phase], *negativeLimit - *loads[phase]));
            }
        }
    }

    double reserveRun = 0.0;
    const auto reserveEnabled = latestValue(paramIndex(node, "reserveEnableIndex", 0), nowMs);
    const auto reserveMargin = latestValue(paramIndex(node, "reserveMarginIndex", 0), nowMs);
    if (reserveEnabled && *reserveEnabled == 1.0 && reserveMargin && negativeLimit && allLoadsValid()) {
        for (std::size_t phase = 0; phase < phaseCount; ++phase) {
            const auto reserveTarget = *negativeLimit - *loads[phase] - *reserveMargin;
            if (reserveTarget < 0.0) {
                active[phase] = std::min(active[phase], reserveTarget);
                reserveRun = 1.0;
                limitationFlags |= 32;
            }
        }
    }

    const auto clampAbs = [](double value, double limit) {
        if (!std::isfinite(value)) {
            return 0.0;
        }
        if (!(limit > 0.0) || !std::isfinite(limit) || std::abs(value) <= limit) {
            return value;
        }
        return value > 0.0 ? limit : -limit;
    };
    const auto activeLimit = latestValue(paramIndex(node, "activeAbsLimitIndex", 0), nowMs);
    const auto reactiveLimit = latestValue(paramIndex(node, "reactiveAbsLimitIndex", 0), nowMs);
    for (std::size_t phase = 0; phase < phaseCount; ++phase) {
        if (activeLimit) {
            active[phase] = clampAbs(active[phase], *activeLimit);
        }
        if (reactiveLimit) {
            reactive[phase] = clampAbs(reactive[phase], *reactiveLimit);
        }
    }

    const auto apparentTotalLimit = latestValue(paramIndex(node, "apparentTotalLimitIndex", 0), nowMs);
    if (apparentTotalLimit && *apparentTotalLimit > 0.0) {
        const auto phaseLimit = *apparentTotalLimit / static_cast<double>(phaseCount);
        const auto priority = normalizedToken(node.params.count("pqPriority")
            ? node.params.at("pqPriority") : "reactivePowerFirst");
        for (std::size_t phase = 0; phase < phaseCount; ++phase) {
            const auto apparent = apparentPower(active[phase], reactive[phase]);
            if (apparent <= phaseLimit) {
                continue;
            }
            limitationFlags |= 4;
            if (priority == "activepowerfirst") {
                active[phase] = std::max(-phaseLimit, std::min(active[phase], phaseLimit));
                const auto remaining = std::max(0.0, phaseLimit * phaseLimit - active[phase] * active[phase]);
                reactive[phase] = std::copysign(std::sqrt(remaining), reactive[phase]);
            } else if (priority == "proportional") {
                const auto ratio = phaseLimit / apparent;
                active[phase] *= ratio;
                reactive[phase] *= ratio;
            } else {
                reactive[phase] = std::max(-phaseLimit, std::min(reactive[phase], phaseLimit));
                const auto remaining = std::max(0.0, phaseLimit * phaseLimit - reactive[phase] * reactive[phase]);
                active[phase] = std::copysign(std::sqrt(remaining), active[phase]);
            }
        }
    }

    const auto activeTotal = std::accumulate(active.begin(), active.end(), 0.0);
    if (activeTotal > 0.0) {
        auto limit = latestValue(paramIndex(node, "positiveTotalLimitIndex", 0), nowMs);
        if (limit) limit = std::max(0.0, *limit);  // negative allowance = no charging, never a sign flip
        if (limit && activeTotal > *limit) {
            limitationFlags |= 8;
            const auto positive = std::accumulate(active.begin(), active.end(), 0.0, [](double total, double value) {
                return total + (value > 0.0 ? value : 0.0);
            });
            const auto negative = activeTotal - positive;
            if (positive > 0.0) {
                const auto ratio = std::max(0.0, std::min(1.0, (*limit - negative) / positive));
                for (auto& value : active) {
                    if (value > 0.0) value *= ratio;
                }
            }
        }
    } else if (activeTotal < 0.0) {
        auto limit = latestValue(paramIndex(node, "negativeTotalLimitIndex", 0), nowMs);
        if (limit) limit = std::max(0.0, *limit);
        if (limit && activeTotal < -*limit) {
            limitationFlags |= 8;
            const auto positive = std::accumulate(active.begin(), active.end(), 0.0, [](double total, double value) {
                return total + (value > 0.0 ? value : 0.0);
            });
            const auto negative = activeTotal - positive;
            if (negative < 0.0) {
                const auto ratio = std::max(0.0, std::min(1.0, (-*limit - positive) / negative));
                for (auto& value : active) {
                    if (value < 0.0) value *= ratio;
                }
            }
        }
    }

    bool lowState = false;
    bool highState = false;
    const auto stateIndex = paramIndex(node, "stateIndex", 0);
    const auto upperIndex = paramIndex(node, "stateUpperIndex", 0);
    const auto lowerIndex = paramIndex(node, "stateLowerIndex", 0);
    const bool stateConstraintConfigured = stateIndex != 0 || upperIndex != 0 || lowerIndex != 0;
    const auto state = latestValue(stateIndex, nowMs);
    const auto upper = latestValue(upperIndex, nowMs);
    const auto lower = latestValue(lowerIndex, nowMs);
    const bool stateConstraintValid = !stateConstraintConfigured ||
        (stateIndex != 0 && upperIndex != 0 && lowerIndex != 0 &&
         state && upper && lower && std::isfinite(*state) && std::isfinite(*upper) &&
         std::isfinite(*lower) && *lower <= *upper);
    if (stateConstraintConfigured && !stateConstraintValid) {
        std::fill(active.begin(), active.end(), 0.0);
        limitationFlags |= 16;
    } else if (stateConstraintConfigured) {
        lowState = *state < *lower;
        highState = *state > *upper;
        for (std::size_t phase = 0; phase < phaseCount; ++phase) {
            if (lowState && active[phase] < 0.0) active[phase] = 0.0;
            if (highState && active[phase] > 0.0) active[phase] = 0.0;
            if (lowState && paramBool(node, "lowStateClearReactive", true)) reactive[phase] = 0.0;
        }
        if (lowState || highState) {
            limitationFlags |= 16;
        }
    }

    double unservedActive = 0.0;
    double unservedReactive = 0.0;
    for (std::size_t phase = 0; phase < phaseCount; ++phase) {
        unservedActive += std::abs(requestedActive[phase] - active[phase]);
        unservedReactive += std::abs(requestedReactive[phase] - reactive[phase]);
    }
    if (unservedActive > 1e-9) limitationFlags |= 1;
    if (unservedReactive > 1e-9) limitationFlags |= 2;

    bool updated = false;
    const auto write = [&](std::uint32_t index, double value) {
        if (index == 0) return;
        const auto routed = set(index, value, nowMs);
        if (!routed.accepted) {
            throw std::runtime_error("powerConstraint output rejected: " + routed.message);
        }
        ++result.latestWrites;
        updated = true;
    };
    for (std::size_t phase = 0; phase < phaseCount; ++phase) {
        write(activeOutputs[phase], active[phase]);
        write(reactiveOutputs[phase], reactive[phase]);
    }
    const auto unservedActiveOutputs = paramIndexes(node, "unservedActiveOutputIndexes");
    const auto unservedReactiveOutputs = paramIndexes(node, "unservedReactiveOutputIndexes");
    for (std::size_t phase = 0; phase < phaseCount; ++phase) {
        if (phase < unservedActiveOutputs.size()) {
            write(unservedActiveOutputs[phase], requestedActive[phase] - active[phase]);
        }
        if (phase < unservedReactiveOutputs.size()) {
            write(unservedReactiveOutputs[phase], requestedReactive[phase] - reactive[phase]);
        }
    }
    write(paramIndex(node, "requestedActiveTotalOutputIndex", 0),
        std::accumulate(requestedActive.begin(), requestedActive.end(), 0.0));
    write(paramIndex(node, "requestedReactiveTotalOutputIndex", 0),
        std::accumulate(requestedReactive.begin(), requestedReactive.end(), 0.0));
    write(paramIndex(node, "deliveredActiveTotalOutputIndex", 0),
        std::accumulate(active.begin(), active.end(), 0.0));
    write(paramIndex(node, "deliveredReactiveTotalOutputIndex", 0),
        std::accumulate(reactive.begin(), reactive.end(), 0.0));
    write(paramIndex(node, "unservedActiveTotalOutputIndex", 0), unservedActive);
    write(paramIndex(node, "unservedReactiveTotalOutputIndex", 0), unservedReactive);
    write(paramIndex(node, "limitationFlagsOutputIndex", 0), static_cast<double>(limitationFlags));
    write(paramIndex(node, "reserveRunOutputIndex", 0), reserveRun);
    if (lowState) {
        for (const auto index : paramIndexes(node, "lowStateClearIndexes")) write(index, 0.0);
    }
    if (highState) {
        for (const auto index : paramIndexes(node, "highStateClearIndexes")) write(index, 0.0);
    }
    return updated;
}

bool GraphEmsEngine::runSwitch(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto latestParam = [&](std::uint32_t index) {
        return latestValue(index, nowMs);
    };
    bool condition = false;
    const auto conditionIndex = paramIndex(node, "conditionIndex", 0);
    if (conditionIndex != 0) {
        const auto value = latestValue(conditionIndex, nowMs);
        if (!value) {
            return false;
        }
        condition = *value != 0.0;
    } else {
        const auto left = paramOrLatestValue(node, "leftValue", "leftIndex", latestParam);
        const auto right = paramOrLatestValue(node, "rightValue", "rightIndex", latestParam);
        if (!left || !right) {
            return false;
        }
        const auto tolerance = std::abs(paramDouble(node, "tolerance").value_or(1e-9));
        condition = evaluateComparison(*left, *right, node.params.at("operator"), tolerance);
    }

    const auto selected = condition
        ? paramOrLatestValue(node, "trueValue", "trueIndex", latestParam)
        : paramOrLatestValue(node, "falseValue", "falseIndex", latestParam);
    if (!selected || !std::isfinite(*selected)) {
        return false;
    }
    const auto routed = set(paramIndex(node, "outputIndex"), *selected, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("switch output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runControlGate(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto combineIt = node.params.find("combine");
    const auto combine = combineIt == node.params.end() ? std::string("all") : normalizedToken(combineIt->second);
    const bool requireAll = combine == "all";
    bool permitted = requireAll;
    bool missingInput = false;
    const auto count = paramCount(node, "conditions");
    for (std::size_t i = 0; i < count; ++i) {
        const auto prefix = "conditions." + std::to_string(i) + ".";
        const auto left = latestValue(paramIndex(node, prefix + "index"), nowMs);
        Optional<double> right = paramDouble(node, prefix + "value");
        if (!right) {
            right = latestValue(paramIndex(node, prefix + "valueIndex"), nowMs);
        }
        if (!left || !right || !std::isfinite(*left) || !std::isfinite(*right)) {
            missingInput = true;
            permitted = false;
            break;
        }
        const auto tolerance = std::abs(paramDouble(node, prefix + "tolerance").value_or(1e-9));
        bool passed = evaluateComparison(*left, *right, node.params.at(prefix + "operator"), tolerance);
        if (paramBool(node, prefix + "invert", false)) {
            passed = !passed;
        }
        if (requireAll) {
            permitted = permitted && passed;
            if (!permitted) {
                break;
            }
        } else {
            permitted = permitted || passed;
        }
    }
    if (missingInput) {
        permitted = false;
    }

    const auto routed = set(paramIndex(node, "outputIndex"), permitted ? 1.0 : 0.0, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("controlGate output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runFeedbackVerify(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto target = latestValue(paramIndex(node, "targetIndex"), nowMs);
    const auto feedback = latestValue(paramIndex(node, "feedbackIndex"), nowMs);
    auto& state = feedbackVerifyStates_[node.id];
    double status = -2.0;

    if (!target || !std::isfinite(*target)) {
        state = FeedbackVerifyState{};
    } else {
        const auto targetChangeTolerance = paramDouble(node, "targetChangeTolerance").value_or(1e-9);
        if (!state.initialized || nowMs < state.targetChangedAt ||
            std::abs(*target - state.target) > targetChangeTolerance) {
            state.initialized = true;
            state.target = *target;
            state.targetChangedAt = nowMs;
        }

        if (feedback && std::isfinite(*feedback)) {
            const auto tolerance = paramDouble(node, "tolerance").value_or(0.0);
            if (std::abs(*feedback - state.target) <= tolerance) {
                status = 1.0;
            } else {
                const auto timeoutMs = static_cast<std::int64_t>(paramDouble(node, "timeoutMs").value_or(5000.0));
                status = nowMs - state.targetChangedAt >= timeoutMs ? -1.0 : 0.0;
            }
        }
    }

    const auto routed = set(paramIndex(node, "outputIndex"), status, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("feedbackVerify output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runControlWrite(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    if (!paramBool(node, "submitWrites", false)) {
        return false;
    }

    const auto permitIndex = paramIndex(node, "permitIndex", 0);
    if (permitIndex != 0) {
        const auto permit = latestValue(permitIndex, nowMs);
        const auto expected = paramDouble(node, "permitValue").value_or(1.0);
        const auto tolerance = paramDouble(node, "permitTolerance").value_or(1e-9);
        if (!permit || !std::isfinite(*permit) || std::abs(*permit - expected) > tolerance) {
            return false;
        }
    }

    const auto input = latestValue(paramIndex(node, "inputIndex"), nowMs);
    if (!input || !std::isfinite(*input)) {
        return false;
    }
    const auto minValue = paramDouble(node, "minValue").value();
    const auto maxValue = paramDouble(node, "maxValue").value();
    if (*input < minValue || *input > maxValue) {
        throw std::runtime_error("controlWrite input outside configured bounds");
    }

    double commandValue = *input;
    const auto valueModeIt = node.params.find("valueMode");
    const auto valueMode = valueModeIt == node.params.end() ? std::string("none") : normalizedToken(valueModeIt->second);
    if (valueMode == "truncate") {
        commandValue = std::trunc(commandValue);
    } else if (valueMode == "round") {
        commandValue = std::round(commandValue);
    }

    const auto targetIndex = paramIndex(node, "targetIndex");
    if (options_.mappedOutputIndexes.count(targetIndex) != 0) {
        // Point mapping output: publish the command for this run; the mapping compares it with the
        // device point (deadband) and writes the device.
        const auto inputPoint = latestPoint(paramIndex(node, "inputIndex"), nowMs);
        if (inputPoint && inputPoint->clusterAuthorization) {
            throw std::runtime_error("controlWrite rejected: a cluster-authorized command cannot go through the point mapping");
        }
        const auto routed = set(targetIndex, commandValue, nowMs);
        if (!routed.accepted) {
            throw std::runtime_error("controlWrite rejected: " + routed.message);
        }
        ++result.latestWrites;
        return true;
    }
    const auto deadband = paramDouble(node, "deadband").value_or(0.0);
    const auto current = latestValue(targetIndex, nowMs);
    if (current && std::abs(*current - commandValue) <= deadband) {
        return false;
    }
    const auto duplicateTolerance = std::max(deadband, 1e-9);
    for (const auto& pending : router_.peekPendingWrites()) {
        if (pending.index == targetIndex && std::abs(pending.value - commandValue) <= duplicateTolerance) {
            return false;
        }
    }

    PendingWriteCommand pending;
    pending.index = targetIndex;
    pending.value = commandValue;
    pending.source = "graph-ems";
    pending.ts = nowMs;
    pending.highPriority = paramBool(node, "highPriority", false);
    const auto inputPoint = latestPoint(paramIndex(node, "inputIndex"), nowMs);
    if (inputPoint) pending.clusterAuthorization = inputPoint->clusterAuthorization;
    const auto routed = submitDeviceWrite(node, std::move(pending), result);
    if (!routed.accepted) {
        if (routed.message == "maxWritesPerScan reached before submit") {
            return false;
        }
        throw std::runtime_error("controlWrite rejected: " + routed.message);
    }
    return true;
}

std::string GraphEmsEngine::commandObservation() const {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(17) << "{\"stateSavedAt\":" << lastStateSaveAt_
        << ",\"storageFault\":" << (commandStateFault_ ? "true" : "false") << ",\"nodes\":[";
    bool comma = false;
    for (const auto& node : config_.nodes) {
        const auto found = confirmedControls_.find(node.id);
        if (found == confirmedControls_.end()) continue;
        const auto& f = found->second;
        if (comma) out << ',';
        comma = true;
        out << "{\"nodeId\":\"" << jsonEscape(node.id) << "\",\"targetIndex\":" << paramIndex(node, "targetIndex")
            << ",\"outputIndex\":" << paramIndex(node, "outputIndex")
            << ",\"maxGapMs\":" << paramDouble(node, "maxGapMs").value()
            << ",\"lastScan\":" << f.lastScan << ",\"status\":" << f.status()
            << ",\"cmdId\":\"" << jsonEscape(f.cmdId) << "\",\"index\":" << f.index
            << ",\"value\":" << f.value << ",\"requestedAt\":" << f.requestedAt
            << ",\"pending\":" << (f.pending ? "true" : "false")
            << ",\"fault\":" << f.fault << ",\"armed\":" << (f.armed ? "true" : "false")
            << ",\"confirmed\":" << (f.confirmed ? "true" : "false") << '}';
    }
    out << "]}";
    return out.str();
}

bool GraphEmsEngine::runConfirmedControlWrite(
    const GraphEmsNodeConfig& node, std::int64_t nowMs, GraphEmsRunResult& result
) {
    auto& flight = confirmedControls_.at(node.id);
    const auto gap = static_cast<std::int64_t>(paramDouble(node, "maxGapMs").value());
    const auto maxAge = static_cast<std::int64_t>(paramDouble(node, "maxInputAgeMs").value());
    const auto publish = [&] {
        const auto written = set(paramIndex(node, "outputIndex"), flight.status(), nowMs,
                                 std::min(defaultTtlMs_, gap));
        if (!written.accepted) throw std::runtime_error("confirmedControlWrite status output rejected");
        ++result.latestWrites;
    };
    const auto persist = [&] {
        try { saveState(nowMs, true); }
        catch (...) { commandStateFault_ = true; flight.trip(-3); throw; }
    };
    const auto read = [&](const char* key) -> Optional<PointSnapshot> {
        const auto p = latestPoint(paramIndex(node, key), nowMs);
        if (!p || p->quality != 1 || p->stale || !std::isfinite(p->value) || p->ts <= 0 ||
            p->ts > nowMs || nowMs - p->ts > maxAge || p->expireAt <= p->ts || nowMs > p->expireAt)
            return NullOpt;
        return p;
    };
    bool submitted = false;
    try {
        if (commandStateFault_) { flight.trip(-3); publish(); return false; }
        const auto oldFault = flight.fault;
        const auto oldPending = flight.pending;
        const auto route = router_.routeByIndex(paramIndex(node, "targetIndex"));
        // The target decides what confirms an action and what its readback is (driver read-back, or
        // the auxiliary contact / device status signal of write.verifyIndex for local_dio and CAN).
        const auto targetSpec = route
            ? confirmedControlTargetSpec(route->protocolType, route->writable, route->write, route->index)
            : ConfirmedControlTargetSpec{"target route is missing", paramIndex(node, "targetIndex"), false, 1.0};
        // A completed receipt is evidence only for this exact original transaction.
        // Apply the deadline before observing it so a late success cannot erase a timeout.
        flight.checkTimeout(nowMs, static_cast<std::int64_t>(paramDouble(node, "receiptTimeoutMs").value()));
        if (flight.pending && route) {
            const auto receipt = router_.getWritebackResult(*route, flight.cmdId, flight.index);
            if (receipt) flight.observeReceipt(*receipt, nowMs);
        }
        const bool first = flight.lastScan == 0;
        const bool discontinuity = !first && (nowMs <= flight.lastScan || nowMs - flight.lastScan > gap);
        flight.lastScan = nowMs;
        const auto input = read("inputIndex"), permit = read("permitIndex"), reset = read("resetIndex"),
                   stopped = read("stoppedIndex"), actual = read("feedbackIndex");
        Optional<PointSnapshot> readback;
        if (targetSpec.refusal.empty()) {
            const auto p = latestPoint(targetSpec.readbackIndex, nowMs);
            double mapped = 0;
            if (p && p->quality == 1 && !p->stale && std::isfinite(p->value) && p->ts > 0 && p->ts <= nowMs &&
                nowMs - p->ts <= maxAge && p->expireAt > p->ts && nowMs <= p->expireAt &&
                confirmedControlReadback(targetSpec, p->value, &mapped)) {
                readback = p;
                readback->value = mapped;
            }
        } else {
            readback = read("targetIndex");
        }
        const auto binary = [](const Optional<PointSnapshot>& p) {
            return p && (p->value == 0 || p->value == 1);
        };
        const bool valid = currentPolicyAction(node,nowMs) && input && readback && actual &&
                           binary(permit) && binary(reset) && binary(stopped);
        const bool edge = flight.observeReset(binary(reset) ? static_cast<int>(reset->value) : -1,
                                              reset ? reset->ts : 0);
        const double minimum = paramDouble(node, "minValue").value(), maximum = paramDouble(node, "maxValue").value();
        double value = input ? input->value : 0;
        const auto mode = node.params.find("valueMode");
        if (mode != node.params.end() && normalizedToken(mode->second) == "round") value = std::round(value);
        if (mode != node.params.end() && normalizedToken(mode->second) == "truncate") value = std::trunc(value);
        if (!valid || discontinuity || (input && (input->value < minimum || input->value > maximum || value < minimum || value > maximum))) {
            flight.trip(-4);
        } else {
            // Withdrawal after operation requires a fresh reset. Waiting in the armed state
            // with permission low is normal; it does not itself issue a device command.
            if (permit->value == 0 && (flight.pending || flight.confirmed)) flight.armed = false;
            const auto tolerance = paramDouble(node, "stoppedTolerance").value();
            const bool isStopped = stopped->value == 1 && std::abs(readback->value) <= tolerance &&
                                   std::abs(actual->value) <= tolerance;
            if (!first) flight.reset(edge, isStopped, static_cast<int>(permit->value));
        }
        if (oldPending != flight.pending || oldFault != flight.fault) persist();
        publish(); // If the status route cannot be written, do not enqueue a command.
        if (!valid || discontinuity || first || flight.fault || flight.pending || !flight.armed ||
            reset->value != 0 || permit->value != 1 || !paramBool(node, "submitWrites", false)) return false;
        if (!route || !targetSpec.refusal.empty())
            throw std::runtime_error("confirmedControlWrite requires a target that confirms the action: " +
                                     targetSpec.refusal);
        // An equal point value does not substitute for the first command's receipt. Only
        // a previously confirmed command can suppress unchanged output.
        const auto deadband = paramDouble(node, "deadband").value_or(0.0);
        if (flight.confirmed && std::abs(value - flight.value) <= deadband &&
            std::abs(readback->value - value) <= deadband) return false;
        for (const auto& pending : router_.peekPendingWrites()) {
            if (pending.index == route->index) { flight.trip(-2); persist(); publish(); return false; }
        }
        if (result.deviceWrites >= maxDeviceWritesThisRun_) {
            ++result.deviceWritesSkipped; result.writeLimitReached = true; return false;
        }
        PendingWriteCommand command;
        command.index = route->index; command.value = value; command.ts = nowMs;
        command.source = "graph-ems";
        command.highPriority = paramBool(node, "highPriority", false);
        command.clusterAuthorization = input->clusterAuthorization;
        command.cmdId = graphCmdId(ruleCode_, node.id, command.index, nowMs, ++commandSequence_);
        flight.cmdId = command.cmdId; flight.index = command.index; flight.value = value;
        flight.requestedAt = nowMs; flight.pending = true; flight.confirmed = false;
        // Write intent durably BEFORE enqueue. A crash between these operations remains
        // unknown and is never automatically replayed with either the same or a new ID.
        persist();
        try {
            const auto routed = submitDeviceWrite(node, command, result);
            submitted = routed.accepted;
            if (!routed.accepted) { flight.pending = false; flight.trip(-1); persist(); }
        } catch (...) { flight.trip(-2); persist(); throw; }
        publish();
    } catch (const std::exception& ex) {
        flight.trip(commandStateFault_ ? -3 : -2);
        result.errors.push_back(std::string("confirmedControlWrite: ") + ex.what());
        publish();
    }
    return submitted;
}

bool GraphEmsEngine::runRateLimit(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto input = latestValue(paramIndex(node, "inputIndex"), nowMs);
    if (!input || !std::isfinite(*input)) {
        return false;
    }
    const auto minValue = paramDouble(node, "minValue").value();
    const auto maxValue = paramDouble(node, "maxValue").value();
    if (*input < minValue || *input > maxValue) {
        throw std::runtime_error("rateLimit input outside configured bounds");
    }
    const auto latestParam = [this, nowMs](std::uint32_t index) {
        return latestValue(index, nowMs);
    };
    const auto risePerSecond = paramOrLatestValue(
        node,
        "risePerSecond",
        "risePerSecondIndex",
        latestParam
    );
    const auto fallPerSecond = paramOrLatestValue(
        node,
        "fallPerSecond",
        "fallPerSecondIndex",
        latestParam
    );
    if (!risePerSecond || !std::isfinite(*risePerSecond) || *risePerSecond <= 0.0) {
        throw std::runtime_error("rateLimit rise speed is unavailable or not positive");
    }
    if (!fallPerSecond || !std::isfinite(*fallPerSecond) || *fallPerSecond <= 0.0) {
        throw std::runtime_error("rateLimit fall speed is unavailable or not positive");
    }

    const auto outputIndex = paramIndex(node, "outputIndex");
    auto& state = rateLimitStates_[node.id];
    double next = state.output;
    if (!state.initialized) {
        const auto existing = latestValue(outputIndex, nowMs);
        next = existing && std::isfinite(*existing)
            ? *existing
            : paramDouble(node, "initialValue").value_or(0.0);
    } else if (nowMs >= state.lastRunAt) {
        // A gap (stale input, skipped node, restart) must not be converted into one large step.
        const auto configuredGap = paramDouble(node, "maxGapMs");
        const auto maxGapMs = configuredGap
            ? static_cast<std::int64_t>(*configuredGap)
            : options_.rateLimitMaxGapMs;
        auto elapsedMs = nowMs - state.lastRunAt;
        if (maxGapMs > 0 && elapsedMs > maxGapMs) {
            elapsedMs = maxGapMs;
        }
        const auto elapsedSeconds = static_cast<double>(elapsedMs) / 1000.0;
        const auto delta = *input - state.output;
        if (delta > 0.0) {
            next = state.output + std::min(delta, *risePerSecond * elapsedSeconds);
        } else if (delta < 0.0) {
            next = state.output + std::max(delta, -*fallPerSecond * elapsedSeconds);
        }
    }

    next = std::max(minValue, std::min(next, maxValue));
    const auto routed = set(outputIndex, next, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("rateLimit output rejected: " + routed.message);
    }
    state.initialized = true;
    state.output = next;
    state.lastRunAt = nowMs;
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runHysteresis(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto input = latestValue(paramIndex(node, "inputIndex"), nowMs);
    const auto outputIndex = paramIndex(node, "outputIndex");
    auto& state = hysteresisStates_[node.id];
    if (!state.initialized) {
        const auto existing = latestValue(outputIndex, nowMs);
        const auto invert = paramBool(node, "invert", false);
        state.output = existing ? ((*existing != 0.0) != invert) : paramBool(node, "initialState", false);
        state.initialized = true;
    }

    if (!input || !std::isfinite(*input)) {
        state.output = false;
    } else if (*input >= paramDouble(node, "highThreshold").value()) {
        state.output = true;
    } else if (*input <= paramDouble(node, "lowThreshold").value()) {
        state.output = false;
    }
    const auto output = input && std::isfinite(*input) &&
        (paramBool(node, "invert", false) ? !state.output : state.output);
    const auto routed = set(outputIndex, output ? 1.0 : 0.0, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("hysteresis output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runDebounce(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto input = latestValue(paramIndex(node, "inputIndex"), nowMs);
    const auto outputIndex = paramIndex(node, "outputIndex");
    auto& state = debounceStates_[node.id];
    const bool inputValid = input && std::isfinite(*input);
    const bool desired = inputValid && (*input != 0.0);
    if (!state.initialized) {
        const auto existing = latestValue(outputIndex, nowMs);
        const auto invert = paramBool(node, "invert", false);
        state.output = existing ? ((*existing != 0.0) != invert) : paramBool(node, "initialState", false);
        state.candidate = desired;
        state.candidateSince = nowMs;
        state.initialized = true;
    }

    if (!inputValid) {
        state.output = false;
        state.candidate = false;
        state.candidateSince = nowMs;
    } else {
        if (desired != state.candidate || nowMs < state.candidateSince) {
            state.candidate = desired;
            state.candidateSince = nowMs;
        }
        if (state.candidate != state.output) {
            const auto delay = static_cast<std::int64_t>(paramDouble(
                node,
                state.candidate ? "onDelayMs" : "offDelayMs"
            ).value_or(0.0));
            if (nowMs - state.candidateSince >= delay) {
                state.output = state.candidate;
            }
        }
    }

    const auto output = inputValid &&
        (paramBool(node, "invert", false) ? !state.output : state.output);
    const auto routed = set(outputIndex, output ? 1.0 : 0.0, nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("debounce output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runManualRecovery(
    const GraphEmsNodeConfig& node, std::int64_t nowMs, GraphEmsRunResult& result
) {
    ManualRecovery::Inputs inputs;
    const auto maxAge = static_cast<std::int64_t>(paramDouble(node, "maxInputAgeMs").value());
    const auto read = [&](const char* key, std::int64_t* timestamp = nullptr) {
        const auto p = latestPoint(paramIndex(node, key), nowMs);
        if (!p || p->quality != 1 || p->stale || p->ts <= 0 || p->ts > nowMs ||
            nowMs - p->ts > maxAge || p->expireAt <= 0 || p->expireAt < p->ts ||
            nowMs > p->expireAt || (p->value != 0.0 && p->value != 1.0)) return -1;
        if (timestamp) *timestamp = p->ts;
        return static_cast<int>(p->value);
    };
    inputs.healthy = read("healthyIndex");
    inputs.fault = read("faultIndex");
    inputs.permit = read("permitIndex");
    inputs.stopped = read("stoppedIndex");
    inputs.reset = read("resetIndex", &inputs.resetTs);
    inputs.start = read("startIndex", &inputs.startTs);
    const auto gap = static_cast<std::int64_t>(paramDouble(node, "maxGapMs").value());
    auto& latch = manualRecoveryStates_[node.id];
    auto& monitoring = recoveryFeedbackStates_[node.id];
    Optional<double> request, readback, actual;
    if (node.type == "feedbackRecovery") {
        const auto number = [&](const char* key) -> Optional<double> {
            const auto p = latestPoint(paramIndex(node, key), nowMs);
            if (!p || p->quality != 1 || p->stale || p->ts <= 0 || p->ts > nowMs ||
                nowMs - p->ts > maxAge || p->expireAt <= 0 || p->expireAt < p->ts ||
                nowMs > p->expireAt || !std::isfinite(p->value)) return NullOpt;
            return p->value;
        };
        request = number("requestIndex"); readback = number("readbackIndex"); actual = number("feedbackIndex");
        if (!request || !readback || !actual) inputs.healthy = -1;
        // A status bit cannot establish a stop if the actual measurements disagree.
        if (inputs.stopped == 1 && (!readback || !actual ||
            std::abs(*readback) > paramDouble(node, "stoppedTolerance").value() ||
            std::abs(*actual) > paramDouble(node, "stoppedTolerance").value())) inputs.stopped = 0;
    }
    auto status = latch.update(inputs, nowMs, gap);
    if (node.type == "feedbackRecovery" && status.permitted && request && readback && actual) {
        const auto fault = monitoring.update(*request, *readback, *actual,
            paramDouble(node, "requestTolerance").value(), paramDouble(node, "feedbackTolerance").value(),
            nowMs, static_cast<std::int64_t>(paramDouble(node, "requestTimeoutMs").value()),
            static_cast<std::int64_t>(paramDouble(node, "feedbackTimeoutMs").value()),
            static_cast<std::int64_t>(paramDouble(node, "stableMs").value()));
        if (fault != ManualRecovery::None) { latch.trip(fault); status = latch.current(); }
    }
    if (!status.permitted) monitoring.clear();
    const auto publish = [&](const char* key, double value) {
        const auto written = set(paramIndex(node, key), value, nowMs, std::min(defaultTtlMs_, gap));
        if (!written.accepted) throw std::runtime_error("manualRecovery output rejected: " + written.message);
        ++result.latestWrites;
    };
    // Publish denial first; incomplete diagnostic output must not grant permission.
    publish("outputIndex", 0.0);
    publish("stateOutputIndex", status.state);
    publish("reasonOutputIndex", status.reason);
    if (status.permitted) publish("outputIndex", 1.0);
    return true;
}

bool GraphEmsEngine::runSequence(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    std::set<int> configuredStates;
    const auto stateCount = paramCount(node, "states");
    for (std::size_t i = 0; i < stateCount; ++i) {
        configuredStates.insert(static_cast<int>(paramDouble(
            node,
            "states." + std::to_string(i) + ".id"
        ).value()));
    }

    auto& state = sequenceStates_[node.id];
    bool skipTransitions = false;
    if (!state.initialized) {
        const auto existing = latestValue(paramIndex(node, "stateOutputIndex"), nowMs);
        const auto existingState = existing && std::isfinite(*existing) && std::floor(*existing) == *existing
            ? static_cast<int>(*existing)
            : -1;
        state.current = configuredStates.find(existingState) != configuredStates.end()
            ? existingState
            : static_cast<int>(paramDouble(node, "initialState").value_or(
                static_cast<double>(*configuredStates.begin())
            ));
        state.enteredAt = nowMs;
        state.initialized = true;
        skipTransitions = !paramBool(node, "evaluateOnInitialize", false);
    } else if (nowMs < state.enteredAt) {
        state.enteredAt = nowMs;
        skipTransitions = true;
    }

    if (!skipTransitions) {
        const auto transitionCount = paramCount(node, "transitions");
        for (std::size_t i = 0; i < transitionCount; ++i) {
            const auto prefix = "transitions." + std::to_string(i) + ".";
            const auto from = static_cast<int>(paramDouble(node, prefix + "from").value());
            if (from != state.current) {
                continue;
            }
            const auto minDurationMs = static_cast<std::int64_t>(
                paramDouble(node, prefix + "minDurationMs").value_or(0.0)
            );
            if (nowMs - state.enteredAt < minDurationMs) {
                continue;
            }

            const auto combineIt = node.params.find(prefix + "combine");
            const auto combine = combineIt == node.params.end() ? std::string("all") : normalizedToken(combineIt->second);
            const bool requireAll = combine == "all";
            bool matched = requireAll;
            bool allInputsValid = true;
            const auto conditionCount = paramCount(node, prefix + "conditions");
            for (std::size_t j = 0; j < conditionCount; ++j) {
                const auto conditionPrefix = prefix + "conditions." + std::to_string(j) + ".";
                const auto left = latestValue(paramIndex(node, conditionPrefix + "index"), nowMs);
                Optional<double> right = paramDouble(node, conditionPrefix + "value");
                if (!right) {
                    right = latestValue(paramIndex(node, conditionPrefix + "valueIndex"), nowMs);
                }
                if (!left || !right || !std::isfinite(*left) || !std::isfinite(*right)) {
                    allInputsValid = false;
                    continue;
                }
                bool passed = evaluateComparison(
                    *left,
                    *right,
                    node.params.at(conditionPrefix + "operator"),
                    paramDouble(node, conditionPrefix + "tolerance").value_or(1e-9)
                );
                if (paramBool(node, conditionPrefix + "invert", false)) {
                    passed = !passed;
                }
                matched = requireAll ? (matched && passed) : (matched || passed);
            }
            if (!allInputsValid || !matched) {
                continue;
            }

            state.current = static_cast<int>(paramDouble(node, prefix + "to").value());
            state.enteredAt = nowMs;
            break;
        }
    }

    const auto routed = set(paramIndex(node, "stateOutputIndex"), static_cast<double>(state.current), nowMs);
    if (!routed.accepted) {
        throw std::runtime_error("sequence state output rejected: " + routed.message);
    }
    ++result.latestWrites;
    return true;
}

bool GraphEmsEngine::runPcsPowerSolve(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    const auto outQaCos = latestValue(paramIndex(node, "outQaCosIndex", 601), nowMs);
    const auto outQbCos = latestValue(paramIndex(node, "outQbCosIndex", 602), nowMs);
    const auto outQcCos = latestValue(paramIndex(node, "outQcCosIndex", 603), nowMs);
    const auto skRun = latestValue(paramIndex(node, "skRunIndex", 26), nowMs);
    const auto skP3 = latestValue(paramIndex(node, "skP3Index", 590), nowMs);
    const auto skQ3 = latestValue(paramIndex(node, "skQ3Index", 591), nowMs);
    const auto zrEn = latestValue(paramIndex(node, "zrEnableIndex", 23), nowMs);
    const auto zrP1 = latestValue(paramIndex(node, "zrP1Index", 588), nowMs);
    const auto tqPxzPosEn = latestValue(paramIndex(node, "positiveLimitEnableIndex", 454), nowMs);
    const auto tqPxzPosValue = latestValue(paramIndex(node, "positiveLimitIndex", 453), nowMs);
    const auto tqPxzNegEn = latestValue(paramIndex(node, "negativeLimitEnableIndex", 458), nowMs);
    const auto tqPxzNegValue = latestValue(paramIndex(node, "negativeLimitIndex", 457), nowMs);
    const auto fhPa = latestValue(paramIndex(node, "fhPaIndex", 309), nowMs);
    const auto fhPb = latestValue(paramIndex(node, "fhPbIndex", 310), nowMs);
    const auto fhPc = latestValue(paramIndex(node, "fhPcIndex", 311), nowMs);
    const auto outP3Cd = latestValue(paramIndex(node, "outP3CdIndex", 613), nowMs);
    const auto outP3Fd = latestValue(paramIndex(node, "outP3FdIndex", 614), nowMs);
    const auto outPaDs = latestValue(paramIndex(node, "outPaDsIndex", 615), nowMs);
    const auto outPbDs = latestValue(paramIndex(node, "outPbDsIndex", 616), nowMs);
    const auto outPcDs = latestValue(paramIndex(node, "outPcDsIndex", 617), nowMs);
    const auto outPaLv = latestValue(paramIndex(node, "outPaLvIndex", 605), nowMs);
    const auto outPbLv = latestValue(paramIndex(node, "outPbLvIndex", 606), nowMs);
    const auto outPcLv = latestValue(paramIndex(node, "outPcLvIndex", 607), nowMs);
    const auto outPaHv = latestValue(paramIndex(node, "outPaHvIndex", 609), nowMs);
    const auto outPbHv = latestValue(paramIndex(node, "outPbHvIndex", 610), nowMs);
    const auto outPcHv = latestValue(paramIndex(node, "outPcHvIndex", 611), nowMs);
    const auto outPaGf = latestValue(paramIndex(node, "outPaGfIndex", 619), nowMs);
    const auto outPbGf = latestValue(paramIndex(node, "outPbGfIndex", 620), nowMs);
    const auto outPcGf = latestValue(paramIndex(node, "outPcGfIndex", 621), nowMs);
    const auto outPaPh = latestValue(paramIndex(node, "outPaPhIndex", 623), nowMs);
    const auto outPbPh = latestValue(paramIndex(node, "outPbPhIndex", 624), nowMs);
    const auto outPcPh = latestValue(paramIndex(node, "outPcPhIndex", 625), nowMs);
    const auto pMax = latestValue(paramIndex(node, "pMaxIndex", 535), nowMs);
    const auto qMax = latestValue(paramIndex(node, "qMaxIndex", 504), nowMs);
    const auto s3Max = latestValue(paramIndex(node, "s3MaxIndex", 151), nowMs);

    // Fail safe like powerConstraint: a live telemetry/derived limit point that is routed (i.e.
    // exists on this site) but is missing, stale, bad quality or non-finite must not silently
    // disable its limit. EMS virtual parameters (operator settings, never expiring) are not
    // telemetry: an unset parameter keeps the legacy "no limit" behaviour. The points that cause a
    // zeroing are reported via limitFaultOutput and a rate-limited log line.
    // failSafeOnMissingLimits=false restores the legacy "skip the limit" behaviour everywhere.
    const bool failSafe = paramBool(node, "failSafeOnMissingLimits", true);
    std::set<std::string> limitFaults;
    const auto limitMissing = [&](const char* key, std::uint32_t defaultIndex, const Optional<double>& value) {
        const auto index = paramIndex(node, key, defaultIndex);
        if (!failSafe || index == 0 || value) {
            return false;
        }
        const auto route = router_.routeByIndex(index);
        if (!route || route->protocolType == "ems_virtual") {
            return false;
        }
        limitFaults.insert(std::string(key) + "=" + std::to_string(index));
        return true;
    };
    const bool activeLimitFault = limitMissing("pMaxIndex", 535, pMax) || limitMissing("s3MaxIndex", 151, s3Max);
    const bool reactiveLimitFault = limitMissing("qMaxIndex", 504, qMax) || limitMissing("s3MaxIndex", 151, s3Max);

    double pcsPaOut = outPaDs ? *outPaDs : 0.0;
    double pcsPbOut = outPbDs ? *outPbDs : 0.0;
    double pcsPcOut = outPcDs ? *outPcDs : 0.0;
    double pcsQaOut = outQaCos ? *outQaCos : 0.0;
    double pcsQbOut = outQbCos ? *outQbCos : 0.0;
    double pcsQcOut = outQcCos ? *outQcCos : 0.0;

    const double cdFdP3 = (outP3Cd ? *outP3Cd : 0.0) + (outP3Fd ? *outP3Fd : 0.0);
    if (cdFdP3 != 0.0) {
        const double cdFdPhaseP = cdFdP3 / 3.0;
        if (cdFdPhaseP > 0.0) {
            pcsPaOut = std::max(pcsPaOut, cdFdPhaseP);
            pcsPbOut = std::max(pcsPbOut, cdFdPhaseP);
            pcsPcOut = std::max(pcsPcOut, cdFdPhaseP);
        } else {
            pcsPaOut = std::min(pcsPaOut, cdFdPhaseP);
            pcsPbOut = std::min(pcsPbOut, cdFdPhaseP);
            pcsPcOut = std::min(pcsPcOut, cdFdPhaseP);
        }
    }

    if (outPaLv && *outPaLv < 0.0) {
        pcsPaOut = std::min(pcsPaOut, *outPaLv);
    }
    if (outPbLv && *outPbLv < 0.0) {
        pcsPbOut = std::min(pcsPbOut, *outPbLv);
    }
    if (outPcLv && *outPcLv < 0.0) {
        pcsPcOut = std::min(pcsPcOut, *outPcLv);
    }
    if (outPaHv && *outPaHv > 0.0) {
        pcsPaOut = std::max(pcsPaOut, *outPaHv);
    }
    if (outPbHv && *outPbHv > 0.0) {
        pcsPbOut = std::max(pcsPbOut, *outPbHv);
    }
    if (outPcHv && *outPcHv > 0.0) {
        pcsPcOut = std::max(pcsPcOut, *outPcHv);
    }
    if (outPaGf && *outPaGf > 0.0) {
        pcsPaOut = std::max(pcsPaOut, *outPaGf);
    }
    if (outPbGf && *outPbGf > 0.0) {
        pcsPbOut = std::max(pcsPbOut, *outPbGf);
    }
    if (outPcGf && *outPcGf > 0.0) {
        pcsPcOut = std::max(pcsPcOut, *outPcGf);
    }

    pcsPaOut += outPaPh ? *outPaPh : 0.0;
    pcsPbOut += outPbPh ? *outPbPh : 0.0;
    pcsPcOut += outPcPh ? *outPcPh : 0.0;

    if (skRun && *skRun == 1.0 && skP3 && skQ3) {
        pcsPaOut = pcsPbOut = pcsPcOut = *skP3 / 3.0;
        pcsQaOut = pcsQbOut = pcsQcOut = *skQ3 / 3.0;
    }

    if (tqPxzPosEn && *tqPxzPosEn == 1.0 && tqPxzPosValue && fhPa && fhPb && fhPc) {
        const double powerACdSy = *tqPxzPosValue - *fhPa;
        const double powerBCdSy = *tqPxzPosValue - *fhPb;
        const double powerCCdSy = *tqPxzPosValue - *fhPc;
        if (pcsPaOut > 0.0) {
            pcsPaOut = std::min(pcsPaOut, powerACdSy);
            if (pcsPaOut < 0.0) {
                pcsPaOut = 0.0;
            }
        }
        if (pcsPbOut > 0.0) {
            pcsPbOut = std::min(pcsPbOut, powerBCdSy);
            if (pcsPbOut < 0.0) {
                pcsPbOut = 0.0;
            }
        }
        if (pcsPcOut > 0.0) {
            pcsPcOut = std::min(pcsPcOut, powerCCdSy);
            if (pcsPcOut < 0.0) {
                pcsPcOut = 0.0;
            }
        }
    }

    if (tqPxzNegEn && *tqPxzNegEn == 1.0 && tqPxzNegValue && fhPa && fhPb && fhPc) {
        const double powerAFdSy = *tqPxzNegValue - *fhPa;
        const double powerBFdSy = *tqPxzNegValue - *fhPb;
        const double powerCFdSy = *tqPxzNegValue - *fhPc;
        if (pcsPaOut < 0.0) {
            pcsPaOut = std::max(pcsPaOut, powerAFdSy);
            if (pcsPaOut > 0.0) {
                pcsPaOut = 0.0;
            }
        }
        if (pcsPbOut < 0.0) {
            pcsPbOut = std::max(pcsPbOut, powerBFdSy);
            if (pcsPbOut > 0.0) {
                pcsPbOut = 0.0;
            }
        }
        if (pcsPcOut < 0.0) {
            pcsPcOut = std::max(pcsPcOut, powerCFdSy);
            if (pcsPcOut > 0.0) {
                pcsPcOut = 0.0;
            }
        }
    }

    double zrRunValue = 0.0;
    if (zrEn && *zrEn == 1.0 && tqPxzNegValue && zrP1 && fhPa && fhPb && fhPc) {
        const double powerAZxSy = *tqPxzNegValue - *fhPa - *zrP1;
        const double powerBZxSy = *tqPxzNegValue - *fhPb - *zrP1;
        const double powerCZxSy = *tqPxzNegValue - *fhPc - *zrP1;
        if (powerAZxSy < 0.0) {
            pcsPaOut = std::min(pcsPaOut, powerAZxSy);
            zrRunValue = 1.0;
        }
        if (powerBZxSy < 0.0) {
            pcsPbOut = std::min(pcsPbOut, powerBZxSy);
            zrRunValue = 1.0;
        }
        if (powerCZxSy < 0.0) {
            pcsPcOut = std::min(pcsPcOut, powerCZxSy);
            zrRunValue = 1.0;
        }
    }

    auto clampAbs = [](double value, double limit) {
        // Never map an invalid value onto a full-power limit (NaN > 0 is false -> -limit).
        if (!std::isfinite(value)) {
            return 0.0;
        }
        if (!(limit > 0.0) || !std::isfinite(limit) || std::abs(value) <= limit) {
            return value;
        }
        return value > 0.0 ? limit : -limit;
    };

    if (pMax) {
        pcsPaOut = clampAbs(pcsPaOut, *pMax);
        pcsPbOut = clampAbs(pcsPbOut, *pMax);
        pcsPcOut = clampAbs(pcsPcOut, *pMax);
    }
    if (qMax) {
        pcsQaOut = clampAbs(pcsQaOut, *qMax);
        pcsQbOut = clampAbs(pcsQbOut, *qMax);
        pcsQcOut = clampAbs(pcsQcOut, *qMax);
    }

    if (s3Max && *s3Max > 0.0) {
        const double s1Max = *s3Max / 3.0;
        auto clampByApparentPower = [&](double& p, double q) {
            const double s = apparentPower(p, q);
            if (!(s1Max > 0.0) || s <= s1Max) {
                return;
            }
            const double remain = std::max(0.0, s1Max * s1Max - q * q);
            if (p > 0.0) {
                p = std::sqrt(remain);
            } else if (p < 0.0) {
                p = -std::sqrt(remain);
            } else {
                p = 0.0;
            }
        };
        clampByApparentPower(pcsPaOut, pcsQaOut);
        clampByApparentPower(pcsPbOut, pcsQbOut);
        clampByApparentPower(pcsPcOut, pcsQcOut);
    }

    const double pcsP3Out = pcsPaOut + pcsPbOut + pcsPcOut;
    if (pcsP3Out > 0.0) {
        const auto chargeKwAllow = latestValue(paramIndex(node, "chargeKwAllowIndex", 1552), nowMs);
        if (limitMissing("chargeKwAllowIndex", 1552, chargeKwAllow)) {
            pcsPaOut = std::min(pcsPaOut, 0.0);
            pcsPbOut = std::min(pcsPbOut, 0.0);
            pcsPcOut = std::min(pcsPcOut, 0.0);
        } else if (chargeKwAllow && pcsP3Out > std::max(0.0, *chargeKwAllow)) {
            // A negative allowance (BMS sign convention) means "no charging", never a sign flip.
            const double allow = std::max(0.0, *chargeKwAllow);
            double pcsPos = 0.0;
            double pcsNeg = 0.0;
            const double values[] = {pcsPaOut, pcsPbOut, pcsPcOut};
            for (const auto value : values) {
                if (value > 0.0) {
                    pcsPos += value;
                } else {
                    pcsNeg += value;
                }
            }
            if (pcsPos > 0.0) {
                const double bmsPer = std::max(0.0, std::min(1.0, (allow - pcsNeg) / pcsPos));
                if (pcsPaOut > 0.0) {
                    pcsPaOut *= bmsPer;
                }
                if (pcsPbOut > 0.0) {
                    pcsPbOut *= bmsPer;
                }
                if (pcsPcOut > 0.0) {
                    pcsPcOut *= bmsPer;
                }
            }
        }
    } else if (pcsP3Out < 0.0) {
        const auto dischargeKwAllow = latestValue(paramIndex(node, "dischargeKwAllowIndex", 1553), nowMs);
        if (limitMissing("dischargeKwAllowIndex", 1553, dischargeKwAllow)) {
            pcsPaOut = std::max(pcsPaOut, 0.0);
            pcsPbOut = std::max(pcsPbOut, 0.0);
            pcsPcOut = std::max(pcsPcOut, 0.0);
        } else if (dischargeKwAllow) {
            const double bmsDischargeKwAllow = -std::max(0.0, *dischargeKwAllow);
            if (pcsP3Out < bmsDischargeKwAllow) {
                double pcsPos = 0.0;
                double pcsNeg = 0.0;
                const double values[] = {pcsPaOut, pcsPbOut, pcsPcOut};
                for (const auto value : values) {
                    if (value > 0.0) {
                        pcsPos += value;
                    } else {
                        pcsNeg += value;
                    }
                }
                if (pcsNeg < 0.0) {
                    const double bmsPer = std::max(0.0, std::min(1.0, (bmsDischargeKwAllow - pcsPos) / pcsNeg));
                    if (pcsPaOut < 0.0) {
                        pcsPaOut *= bmsPer;
                    }
                    if (pcsPbOut < 0.0) {
                        pcsPbOut *= bmsPer;
                    }
                    if (pcsPcOut < 0.0) {
                        pcsPcOut *= bmsPer;
                    }
                }
            }
        }
    }

    const auto bmsSoc = latestValue(paramIndex(node, "bmsSocIndex", 1570), nowMs);
    const auto bmsSocMax = latestValue(paramIndex(node, "bmsSocMaxIndex", 161), nowMs);
    const auto bmsSocMin = latestValue(paramIndex(node, "bmsSocMinIndex", 162), nowMs);
    bool bmsLowLimit = false;
    bool bmsUpLimit = false;
    if (bmsSoc && bmsSocMax && bmsSocMin) {
        if (*bmsSoc < *bmsSocMin) {
            bmsLowLimit = true;
            if (pcsPaOut < 0.0) {
                pcsPaOut = 0.0;
            }
            if (pcsPbOut < 0.0) {
                pcsPbOut = 0.0;
            }
            if (pcsPcOut < 0.0) {
                pcsPcOut = 0.0;
            }
            pcsQaOut = 0.0;
            pcsQbOut = 0.0;
            pcsQcOut = 0.0;
        }
        if (*bmsSoc > *bmsSocMax) {
            bmsUpLimit = true;
            if (pcsPaOut > 0.0) {
                pcsPaOut = 0.0;
            }
            if (pcsPbOut > 0.0) {
                pcsPbOut = 0.0;
            }
            if (pcsPcOut > 0.0) {
                pcsPcOut = 0.0;
            }
        }
    }
    // Unknown SOC (routed but missing/stale/non-finite) or an inverted SOC window: no battery power.
    const bool socFault = limitMissing("bmsSocIndex", 1570, bmsSoc) ||
        limitMissing("bmsSocMaxIndex", 161, bmsSocMax) || limitMissing("bmsSocMinIndex", 162, bmsSocMin) ||
        (failSafe && bmsSoc && bmsSocMax && bmsSocMin && *bmsSocMin > *bmsSocMax);
    if (socFault || activeLimitFault) {
        pcsPaOut = pcsPbOut = pcsPcOut = 0.0;
    }
    if (socFault || reactiveLimitFault) {
        pcsQaOut = pcsQbOut = pcsQcOut = 0.0;
    }

    bool updated = false;
    std::vector<std::pair<std::uint32_t, double>> outputs;
    if (bmsLowLimit) {
        outputs.push_back({paramIndex(node, "cosRunOutput", 8), 0.0});
        outputs.push_back({paramIndex(node, "lvRunOutput", 10), 0.0});
    }
    if (bmsUpLimit) {
        outputs.push_back({paramIndex(node, "hvRunOutput", 12), 0.0});
        outputs.push_back({paramIndex(node, "gfRunOutput", 22), 0.0});
    }
    outputs.push_back({paramIndex(node, "zrRunOutput", 24), zrRunValue});
    const bool limitFault = socFault || !limitFaults.empty();
    if (const auto faultOutput = paramIndex(node, "limitFaultOutput", 0)) {
        outputs.push_back({faultOutput, limitFault ? 1.0 : 0.0});
    }
    {
        std::string faultText;
        for (const auto& fault : limitFaults) {
            faultText += (faultText.empty() ? "" : ",") + fault;
        }
        if (socFault && limitFaults.empty()) {
            faultText = "bmsSocMin>bmsSocMax";
        }
        auto& logState = limitFaultLogs_[node.id];
        const bool changed = logState.first != faultText;
        if (changed || (limitFault && (nowMs < logState.second || nowMs - logState.second >= 60000))) {
            if (limitFault) {
                std::cerr << "graph EMS pcsPowerSolve fail-safe node=" << node.id
                          << " zeroing power because limit/SOC inputs are missing, stale or invalid: "
                          << faultText << std::endl;
            } else if (!logState.first.empty()) {
                std::cerr << "graph EMS pcsPowerSolve fail-safe cleared node=" << node.id << std::endl;
            }
            logState.first = faultText;
            logState.second = nowMs;
        }
    }
    outputs.push_back({paramIndex(node, "paOutput", 627), pcsPaOut});
    outputs.push_back({paramIndex(node, "pbOutput", 628), pcsPbOut});
    outputs.push_back({paramIndex(node, "pcOutput", 629), pcsPcOut});
    outputs.push_back({paramIndex(node, "qaOutput", 630), pcsQaOut});
    outputs.push_back({paramIndex(node, "qbOutput", 631), pcsQbOut});
    outputs.push_back({paramIndex(node, "qcOutput", 632), pcsQcOut});
    for (const auto& output : outputs) {
        const auto routed = set(output.first, output.second, nowMs);
        if (routed.accepted) {
            ++result.latestWrites;
            updated = true;
        }
    }
    if (paramBool(node, "submitWrites", false)) {
        updated = submitPcsWritebackCommands(node, nowMs, result, true) || updated;
    }
    return updated;
}

bool GraphEmsEngine::runPcsWriteback(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result
) {
    if (!paramBool(node, "submitWrites", false)) {
        return false;
    }
    return submitPcsWritebackCommands(node, nowMs, result, false);
}

bool GraphEmsEngine::submitPcsWritebackCommands(
    const GraphEmsNodeConfig& node,
    std::int64_t nowMs,
    GraphEmsRunResult& result,
    bool submitMissingZeroTargets
) {
    const auto pcsComStatus = latestValue(paramIndex(node, "comStatusIndex", 1399), nowMs);
    if (!pcsComStatus || *pcsComStatus != 1.0) {
        return false;
    }
    const auto permitIndex = paramIndex(node, "permitIndex", 0);
    if (permitIndex != 0) {
        const auto permit = latestValue(permitIndex, nowMs);
        const auto expected = paramDouble(node, "permitValue").value_or(1.0);
        const auto tolerance = std::abs(paramDouble(node, "permitTolerance").value_or(1e-9));
        if (!permit || std::abs(*permit - expected) > tolerance) {
            return false;
        }
    }

    struct PcsCommandTarget {
        std::uint32_t inputIndex = 0;
        std::uint32_t outputIndex = 0;
    };

    const PcsCommandTarget commands[] = {
        {paramIndex(node, "paInput", 627), paramIndex(node, "pControlAIndex", 1318)},
        {paramIndex(node, "pbInput", 628), paramIndex(node, "pControlBIndex", 1319)},
        {paramIndex(node, "pcInput", 629), paramIndex(node, "pControlCIndex", 1320)},
        {paramIndex(node, "qaInput", 630), paramIndex(node, "qControlAIndex", 1321)},
        {paramIndex(node, "qbInput", 631), paramIndex(node, "qControlBIndex", 1322)},
        {paramIndex(node, "qcInput", 632), paramIndex(node, "qControlCIndex", 1323)}
    };

    bool submitted = false;
    const auto pendingWrites = router_.peekPendingWrites();
    for (const auto& command : commands) {
        const auto target = latestValue(command.inputIndex, nowMs);
        if (!target) {
            continue;
        }
        if (!std::isfinite(*target)) {
            continue;
        }
        const double targetDouble = *target;
        if (options_.mappedOutputIndexes.count(command.outputIndex) != 0) {
            // Point mapping output (see runControlWrite): publish, the mapping writes the device.
            const auto routed = set(command.outputIndex, targetDouble, nowMs);
            if (!routed.accepted) {
                throw std::runtime_error("pcsWriteback rejected: " + routed.message);
            }
            ++result.latestWrites;
            submitted = true;
            continue;
        }
        const auto currentValue = latestValue(command.outputIndex, nowMs);
        const double current = currentValue.value_or(0.0);
        if (targetDouble == 0.0) {
            if (currentValue || !submitMissingZeroTargets) {
                if (current == 0.0) {
                    continue;
                }
            }
        } else if (valueMatches(current, targetDouble)) {
            if (currentValue) {
                continue;
            }
        }
        bool pendingDuplicate = false;
        for (const auto& pending : pendingWrites) {
            if (pending.index == command.outputIndex && valueMatches(pending.value, targetDouble)) {
                pendingDuplicate = true;
                break;
            }
        }
        if (pendingDuplicate) {
            continue;
        }

        PendingWriteCommand pending;
        pending.index = command.outputIndex;
        pending.value = targetDouble;
        pending.source = "graph-ems";
        pending.ts = nowMs;
        const auto routed = submitDeviceWrite(node, std::move(pending), result);
        if (routed.accepted) {
            submitted = true;
        }
    }
    return submitted;
}

CommandSubmitResult GraphEmsEngine::submitDeviceWrite(
    const GraphEmsNodeConfig& node,
    PendingWriteCommand command,
    GraphEmsRunResult& result
) {
    if (result.deviceWrites >= maxDeviceWritesThisRun_) {
        CommandSubmitResult rejected;
        rejected.message = "maxWritesPerScan reached before submit";
        ++result.deviceWritesSkipped;
        result.writeLimitReached = true;
        return rejected;
    }
    if (options_.emsPointWritesOnly) {
        const auto route = router_.routeByIndex(command.index);
        if (!route || route->protocolType != "ems_virtual") {
            CommandSubmitResult rejected;
            rejected.message = "point mapping is active: index " + std::to_string(command.index) +
                " is a device point; write an EMS output point and map it in logic/point-mapping.json";
            return rejected;
        }
    }
    if (command.cmdId.empty()) command.cmdId = graphCmdId(ruleCode_, node.id, command.index, command.ts, ++commandSequence_);
    const auto routed = router_.submitWriteCommand(command);
    if (routed.accepted) {
        ++result.deviceWrites;
    }
    return routed;
}

}  // namespace edge_gateway
