#include "edge_gateway/compute_engine_service.hpp"
#include "edge_gateway/compute_process_identity.hpp"
#include "edge_gateway/diagnostic_output_json.hpp"
#include "ota_query_sha256.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#include <direct.h>
#include <process.h>
#endif

namespace edge_gateway {

namespace {

std::int64_t currentTimeMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

std::string directoryOf(const std::string& path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string::npos ? std::string() : path.substr(0, pos);
}

void ensureDirectory(const std::string& path) {
    if (path.empty()) return;
    std::string current;
    for (const auto ch : path) {
        current.push_back(ch);
        if ((ch != '/' && ch != '\\') || current.size() <= 1) continue;
#ifndef _WIN32
        mkdir(current.c_str(), 0775);
#else
        _mkdir(current.c_str());
#endif
    }
#ifndef _WIN32
    mkdir(path.c_str(), 0775);
#else
    _mkdir(path.c_str());
#endif
}

double percentile(std::vector<double> values, double ratio) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const auto boundedRatio = std::max(0.0, std::min(1.0, ratio));
    const auto index = boundedRatio <= 0.0
        ? 0
        : static_cast<std::size_t>(std::ceil(values.size() * boundedRatio)) - 1;
    return values[std::min(index, values.size() - 1)];
}

double maximum(const std::vector<double>& values) {
    return values.empty() ? 0.0 : *std::max_element(values.begin(), values.end());
}

void writeComputeHealthFile(const std::string& path, const std::string& payload) {
    if (path.empty()) return;
    ensureDirectory(directoryOf(path));
#ifndef _WIN32
    const auto processId = static_cast<long long>(getpid());
#else
    const auto processId = static_cast<long long>(_getpid());
#endif
    const auto temporary = path + ".tmp." + std::to_string(processId);
    std::ofstream output(temporary.c_str(), std::ios::out | std::ios::trunc | std::ios::binary);
    if (!output) return;
    output << payload << '\n';
    output.close();
    if (!output || std::rename(temporary.c_str(), path.c_str()) != 0) std::remove(temporary.c_str());
}

struct EvalValue {
    bool isNull = true;
    double number = 0.0;

    static EvalValue nullValue() {
        return EvalValue{};
    }

    static EvalValue numberValue(double value) {
        EvalValue result;
        result.isNull = false;
        result.number = value;
        return result;
    }

    bool truthy() const {
        return !isNull && number != 0.0;
    }
};

class ExpressionParser {
public:
    ExpressionParser(
        const std::string& expression,
        const std::unordered_map<std::string, ComputeInputState>& inputs
    ) : expression_(expression), inputs_(inputs) {
    }

    EvalValue parse() {
        auto value = parseLogicalOr();
        skipWhitespace();
        if (!isEnd()) {
            fail("unexpected token");
        }
        return value;
    }

private:
    EvalValue parseLogicalOr() {
        auto left = parseLogicalAnd();
        while (true) {
            skipWhitespace();
            if (match("||")) {
                auto right = parseLogicalAnd();
                left = EvalValue::numberValue(left.truthy() || right.truthy() ? 1.0 : 0.0);
            } else {
                return left;
            }
        }
    }

    EvalValue parseLogicalAnd() {
        auto left = parseEquality();
        while (true) {
            skipWhitespace();
            if (match("&&")) {
                auto right = parseEquality();
                left = EvalValue::numberValue(left.truthy() && right.truthy() ? 1.0 : 0.0);
            } else {
                return left;
            }
        }
    }

    EvalValue parseEquality() {
        auto left = parseComparison();
        while (true) {
            skipWhitespace();
            if (match("==")) {
                auto right = parseComparison();
                left = compare(left, right, "==");
            } else if (match("!=")) {
                auto right = parseComparison();
                left = compare(left, right, "!=");
            } else {
                return left;
            }
        }
    }

    EvalValue parseComparison() {
        auto left = parseAddSub();
        while (true) {
            skipWhitespace();
            if (match(">=")) {
                auto right = parseAddSub();
                left = compare(left, right, ">=");
            } else if (match("<=")) {
                auto right = parseAddSub();
                left = compare(left, right, "<=");
            } else if (match(">")) {
                auto right = parseAddSub();
                left = compare(left, right, ">");
            } else if (match("<")) {
                auto right = parseAddSub();
                left = compare(left, right, "<");
            } else {
                return left;
            }
        }
    }

    EvalValue parseAddSub() {
        auto left = parseMulDiv();
        while (true) {
            skipWhitespace();
            if (match("+")) {
                auto right = parseMulDiv();
                left = arithmetic(left, right, '+');
            } else if (match("-")) {
                auto right = parseMulDiv();
                left = arithmetic(left, right, '-');
            } else {
                return left;
            }
        }
    }

    EvalValue parseMulDiv() {
        auto left = parseUnary();
        while (true) {
            skipWhitespace();
            if (match("*")) {
                auto right = parseUnary();
                left = arithmetic(left, right, '*');
            } else if (match("/")) {
                auto right = parseUnary();
                left = arithmetic(left, right, '/');
            } else if (match("%")) {
                auto right = parseUnary();
                left = arithmetic(left, right, '%');
            } else {
                return left;
            }
        }
    }

    EvalValue parseUnary() {
        skipWhitespace();
        if (match("!")) {
            auto value = parseUnary();
            return EvalValue::numberValue(value.truthy() ? 0.0 : 1.0);
        }
        if (match("-")) {
            auto value = parseUnary();
            if (value.isNull) {
                return EvalValue::nullValue();
            }
            return EvalValue::numberValue(-value.number);
        }
        return parsePrimary();
    }

    EvalValue parsePrimary() {
        skipWhitespace();
        if (isEnd()) {
            fail("unexpected end of expression");
        }
        if (match("(")) {
            auto value = parseLogicalOr();
            expect(")");
            return value;
        }
        if (std::isdigit(static_cast<unsigned char>(peek())) != 0 || peek() == '.') {
            return parseNumber();
        }
        if (isIdentifierStart(peek())) {
            auto name = parseIdentifier();
            if (name == "null") {
                return EvalValue::nullValue();
            }
            if (name == "true") {
                return EvalValue::numberValue(1.0);
            }
            if (name == "false") {
                return EvalValue::numberValue(0.0);
            }
            skipWhitespace();
            if (match("(")) {
                return parseFunction(name);
            }
            const auto it = inputs_.find(name);
            if (it == inputs_.end() || !it->second.valid) {
                return EvalValue::nullValue();
            }
            return EvalValue::numberValue(it->second.value);
        }
        fail("invalid expression token");
    }

    EvalValue parseFunction(const std::string& name) {
        if (name == "valid" || name == "stale" || name == "quality") {
            skipWhitespace();
            const auto variable = parseIdentifier();
            skipWhitespace();
            expect(")");
            const auto it = inputs_.find(variable);
            if (name == "valid") {
                return EvalValue::numberValue(it != inputs_.end() && it->second.valid ? 1.0 : 0.0);
            }
            if (name == "stale") {
                return EvalValue::numberValue(it != inputs_.end() && it->second.stale ? 1.0 : 0.0);
            }
            if (it == inputs_.end()) {
                return EvalValue::nullValue();
            }
            return EvalValue::numberValue(static_cast<double>(it->second.quality));
        }

        std::vector<EvalValue> args;
        skipWhitespace();
        if (!match(")")) {
            while (true) {
                args.push_back(parseLogicalOr());
                skipWhitespace();
                if (match(")")) {
                    break;
                }
                expect(",");
            }
        }

        if (name == "if") {
            if (args.size() != 3) {
                fail("if requires 3 arguments");
            }
            return args[0].truthy() ? args[1] : args[2];
        }
        if (name == "abs") {
            requireArgs(name, args, 1);
            return unaryMath(args[0], [](double v) { return std::fabs(v); });
        }
        if (name == "min") {
            requireArgs(name, args, 2);
            return binaryMath(args[0], args[1], [](double a, double b) { return std::min(a, b); });
        }
        if (name == "max") {
            requireArgs(name, args, 2);
            return binaryMath(args[0], args[1], [](double a, double b) { return std::max(a, b); });
        }
        if (name == "clamp") {
            requireArgs(name, args, 3);
            if (args[0].isNull || args[1].isNull || args[2].isNull) {
                return EvalValue::nullValue();
            }
            return EvalValue::numberValue(std::max(args[1].number, std::min(args[0].number, args[2].number)));
        }
        if (name == "round") {
            requireArgs(name, args, 2);
            if (args[0].isNull || args[1].isNull) {
                return EvalValue::nullValue();
            }
            const auto scale = std::pow(10.0, args[1].number);
            if (scale == 0.0 || !std::isfinite(scale)) {
                return EvalValue::nullValue();
            }
            return EvalValue::numberValue(std::round(args[0].number * scale) / scale);
        }
        fail("unsupported function: " + name);
    }

    EvalValue parseNumber() {
        const auto start = pos_;
        while (!isEnd() && (std::isdigit(static_cast<unsigned char>(peek())) != 0 || peek() == '.')) {
            ++pos_;
        }
        if (!isEnd() && (peek() == 'e' || peek() == 'E')) {
            ++pos_;
            if (!isEnd() && (peek() == '+' || peek() == '-')) {
                ++pos_;
            }
            while (!isEnd() && std::isdigit(static_cast<unsigned char>(peek())) != 0) {
                ++pos_;
            }
        }
        return EvalValue::numberValue(std::strtod(expression_.c_str() + start, nullptr));
    }

    std::string parseIdentifier() {
        skipWhitespace();
        if (isEnd() || !isIdentifierStart(peek())) {
            fail("expected identifier");
        }
        const auto start = pos_;
        ++pos_;
        while (!isEnd() && isIdentifierPart(peek())) {
            ++pos_;
        }
        return expression_.substr(start, pos_ - start);
    }

    EvalValue arithmetic(const EvalValue& lhs, const EvalValue& rhs, char op) const {
        if (lhs.isNull || rhs.isNull) {
            return EvalValue::nullValue();
        }
        switch (op) {
            case '+': return EvalValue::numberValue(lhs.number + rhs.number);
            case '-': return EvalValue::numberValue(lhs.number - rhs.number);
            case '*': return EvalValue::numberValue(lhs.number * rhs.number);
            case '/':
                if (rhs.number == 0.0) {
                    return EvalValue::nullValue();
                }
                return EvalValue::numberValue(lhs.number / rhs.number);
            case '%':
                if (rhs.number == 0.0) {
                    return EvalValue::nullValue();
                }
                return EvalValue::numberValue(std::fmod(lhs.number, rhs.number));
            default:
                return EvalValue::nullValue();
        }
    }

    EvalValue compare(const EvalValue& lhs, const EvalValue& rhs, const std::string& op) const {
        if (lhs.isNull || rhs.isNull) {
            return EvalValue::nullValue();
        }
        bool result = false;
        if (op == "==") {
            result = lhs.number == rhs.number;
        } else if (op == "!=") {
            result = lhs.number != rhs.number;
        } else if (op == ">") {
            result = lhs.number > rhs.number;
        } else if (op == ">=") {
            result = lhs.number >= rhs.number;
        } else if (op == "<") {
            result = lhs.number < rhs.number;
        } else if (op == "<=") {
            result = lhs.number <= rhs.number;
        }
        return EvalValue::numberValue(result ? 1.0 : 0.0);
    }

    template <typename Fn>
    EvalValue unaryMath(const EvalValue& value, Fn fn) const {
        if (value.isNull) {
            return EvalValue::nullValue();
        }
        return EvalValue::numberValue(fn(value.number));
    }

    template <typename Fn>
    EvalValue binaryMath(const EvalValue& lhs, const EvalValue& rhs, Fn fn) const {
        if (lhs.isNull || rhs.isNull) {
            return EvalValue::nullValue();
        }
        return EvalValue::numberValue(fn(lhs.number, rhs.number));
    }

    void requireArgs(const std::string& name, const std::vector<EvalValue>& args, std::size_t count) const {
        if (args.size() != count) {
            throw std::runtime_error(name + " requires " + std::to_string(count) + " arguments");
        }
    }

    void skipWhitespace() {
        while (!isEnd() && std::isspace(static_cast<unsigned char>(expression_[pos_])) != 0) {
            ++pos_;
        }
    }

    bool match(const std::string& token) {
        skipWhitespace();
        if (expression_.compare(pos_, token.size(), token) == 0) {
            pos_ += token.size();
            return true;
        }
        return false;
    }

    void expect(const std::string& token) {
        if (!match(token)) {
            fail("expected '" + token + "'");
        }
    }

    bool isEnd() const {
        return pos_ >= expression_.size();
    }

    char peek() const {
        return expression_[pos_];
    }

    bool isIdentifierStart(char ch) const {
        return std::isalpha(static_cast<unsigned char>(ch)) != 0 || ch == '_';
    }

    bool isIdentifierPart(char ch) const {
        return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_';
    }

    [[noreturn]] void fail(const std::string& message) const {
        throw std::runtime_error(message + " at expression offset " + std::to_string(pos_));
    }

    const std::string& expression_;
    const std::unordered_map<std::string, ComputeInputState>& inputs_;
    std::size_t pos_ = 0;
};

std::vector<std::uint32_t> collectInputIndexes(const ComputeRuleConfig& rule) {
    std::vector<std::uint32_t> indexes;
    indexes.reserve(rule.inputs.size());
    for (const auto& input : rule.inputs) {
        if (input.index != 0) {
            indexes.push_back(input.index);
        }
    }
    std::sort(indexes.begin(), indexes.end());
    indexes.erase(std::unique(indexes.begin(), indexes.end()), indexes.end());
    return indexes;
}

std::string safeRuleCode(const ComputeRuleConfig& rule) {
    if (!rule.ruleCode.empty()) {
        return rule.ruleCode;
    }
    if (!rule.name.empty()) {
        return rule.name;
    }
    return "compute_rule";
}

std::string filesystemSafeName(std::string value) {
    if (value.empty()) {
        value = "compute_rule";
    }
    for (auto& ch : value) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) == 0 && ch != '_' && ch != '-') {
            ch = '_';
        }
    }
    return value;
}

bool isLatestMode(const std::string& mode) {
    return mode.empty() || mode == "latestOnly" || mode == "both";
}

bool isDeviceWriteMode(const std::string& mode) {
    return mode == "deviceWrite" || mode == "both";
}

std::string graphProfileDigest(const std::unordered_map<std::string, std::string>& profile) {
    // Sort UTF-8 bytes and encode each key/value as hex, separated by ':' and '\n'.
    // No profile values (which may be installation-specific) leave the process.
    const std::map<std::string, std::string> sorted(profile.begin(), profile.end());
    const char* digits = "0123456789abcdef";
    auto hex = [&](const std::string& value) {
        std::string result;
        for (const unsigned char c : value) { result += digits[c >> 4]; result += digits[c & 15]; }
        return result;
    };
    std::string canonical;
    for (const auto& entry : sorted) canonical += hex(entry.first) + ':' + hex(entry.second) + '\n';
    return ota_query_detail::sha256Hex(canonical);
}

}  // namespace

ComputeEngineService::ComputeEngineService(
    ComputeEngineConfig config,
    PointStoreRouter& router,
    std::string machineCode
) : config_(std::move(config)),
    router_(router),
    running_(false), machineCode_(std::move(machineCode)) {
#ifndef _WIN32
    processIdentity_ = computeProcessIdentity(getpid());
#endif
    loadPointMapping();  // before the graphs: an active mapping restricts their device writes
    for (const auto& rule : config_.rules) {
        if (rule.script.type == "legacyEms") {
            throw std::invalid_argument(
                "production ComputeEngine no longer supports legacyEms rule '" +
                safeRuleCode(rule) +
                "'; migrate the referenced strategy to schemaVersion 2.x in GatewayDesktop"
            );
        }
        if (!rule.enabled || rule.script.type != "graphEms") {
            continue;
        }
        try {
            preloadGraphEmsEngine(rule);
        } catch (const std::exception& ex) {
            throw std::invalid_argument(
                "failed to preload enabled graphEms rule '" + safeRuleCode(rule) +
                "': " + ex.what()
            );
        }
    }
    validateEnabledRuleIndexOwnership();
    if (siteStore_) reloadSiteLimits();
    if (policyStore_) policyStore_->reload("/opt/modbus-gateway/config/runtime/models", machineCode_, -1);
}

ComputeEngineService::~ComputeEngineService() {
    stop();
}

void ComputeEngineService::reloadSiteLimits() {
    std::string error;
    if (!siteStore_->reload("/opt/modbus-gateway/data/policy-site",machineCode_,error))
        std::cerr << "policyLimits " << error << std::endl;
    SiteLimitsStore::Read read(*siteStore_);
    if (read.get() && policyStore_) policyStore_->configure(read.get()->modelContractSha, read.get()->periodMs, read.get()->sha);
}

void ComputeEngineService::start() {
    if (running_.exchange(true)) {
        return;
    }
    worker_ = std::thread(&ComputeEngineService::loop, this);
#ifndef _WIN32
    if (candidate_) telemetryWorker_=std::thread([this] {
        // 写盘延迟不得拖慢正式模型的故障回滚线程。
        try {
            TelemetrySpool spool;
            spool.open("/opt/modbus-gateway/data/policy-telemetry");
            while (running_.load()) {
                PolicyTelemetry row{};
                if (candidate_->telemetry.pop(row))
                    spool.consume(row,currentTimeMs()/86400000,policyClockMs());
                else std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        } catch (const std::exception&) {
            std::cerr << "policy telemetry unavailable" << std::endl;
        }
    });
#endif
    if (policyStore_ || siteStore_) modelLoader_ = std::thread([this] {
        auto nextLimits = policyClockMs();
#ifndef _WIN32
        const std::string root="/opt/modbus-gateway/data/policy-candidate";
        std::string installed;
#endif
        auto next = policyClockMs() + 4900;
        while (running_.load()) {
            if (policyStore_) policyStore_->processRollback();
            const auto now = policyClockMs();
            if (siteStore_ && now >= nextLimits) {
                reloadSiteLimits();
#ifndef _WIN32
                char target[160];
                const auto length=readlink((root+"/candidate").c_str(),target,sizeof(target));
                const std::string link=length>0 && length<160 ? std::string(target,length) : "";
                if (installed!=link) {
                    candidate_->stop();
                    installed.clear();
                    try {
                        if (!link.empty() && candidate_->replace(root,machineCode_)) installed=link;
                    } catch (const std::exception& error) {
                        std::cerr << "modelCandidate " << error.what() << std::endl;
                    }
                }
#endif
                nextLimits = now + 1000;
            }
            if (policyStore_ && now >= next) {
                policyStore_->reload("/opt/modbus-gateway/config/runtime/models", machineCode_, -1);
                next = now + 4900;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
}

void ComputeEngineService::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (modelLoader_.joinable()) modelLoader_.join();
    if (worker_.joinable()) {
        worker_.join();
    }
    // 两个线程都已退出，补处理最后一个周期上报的熔断，防止正常停机时丢失。
    if (candidate_) candidate_->stop();
    if (policyStore_) policyStore_->shutdown();
    if (telemetryWorker_.joinable()) telemetryWorker_.join();
}

void ComputeEngineService::loop() {
    using SteadyClock = std::chrono::steady_clock;
    const auto scanPeriod = std::chrono::milliseconds(std::max(1, config_.scanIntervalMs));
    auto nextScan = SteadyClock::now();

    while (running_) {
        const auto now = currentTimeMs();
        const auto cycleStarted = SteadyClock::now();
        bool failed = false;
        try {
            runOnceWithClock(now, currentTimeMs);
        } catch (const std::exception& ex) {
            failed = true;
            std::cerr << "compute engine scan failed error=" << ex.what() << std::endl;
        }
        // A graph whose nodes keep failing (e.g. PCS solve/writeback) is not a healthy controller.
        if (graphErrorsThisScan_ && config_.graphNodeErrorsUnhealthy) {
            failed = true;
        }
        const auto durationMs = std::chrono::duration<double, std::milli>(SteadyClock::now() - cycleStarted).count();
        recordAndPublishHealth(durationMs, failed, currentTimeMs());

        nextScan += scanPeriod;
        auto steadyNow = SteadyClock::now();
        if (steadyNow >= nextScan) {
            const auto missedPeriods = (steadyNow - nextScan) / scanPeriod + 1;
            nextScan += scanPeriod * missedPeriods;
        }
        while (running_ && (steadyNow = SteadyClock::now()) < nextScan) {
            const auto remaining = nextScan - steadyNow;
            const auto maxSleepSlice = std::chrono::milliseconds(10);
            std::this_thread::sleep_for(remaining < maxSleepSlice ? remaining : maxSleepSlice);
        }
    }
}

void ComputeEngineService::recordAndPublishHealth(double durationMs, bool failed, std::int64_t wallNowMs) {
    const auto window = std::max<std::size_t>(10, config_.healthWindowCycles);
    const bool deadlineMissed = durationMs > std::max(1, config_.scanIntervalMs);
    if (healthStartedAtMs_ == 0) healthStartedAtMs_ = wallNowMs;
    ++totalCycles_;
    if (deadlineMissed) ++deadlineMissCycles_;
    if (failed) ++failedCycles_;
    cycleDurationsMs_.push_back(durationMs);
    cycleFailures_.push_back(failed || deadlineMissed);
    cycleDeadlineMisses_.push_back(deadlineMissed);
    cycleExecutionFailures_.push_back(failed);
    while (cycleDurationsMs_.size() > window) cycleDurationsMs_.pop_front();
    while (cycleFailures_.size() > window) cycleFailures_.pop_front();
    while (cycleDeadlineMisses_.size() > window) cycleDeadlineMisses_.pop_front();
    while (cycleExecutionFailures_.size() > window) cycleExecutionFailures_.pop_front();
    if (config_.healthFile.empty() ||
        (lastHealthPublishMs_ > 0 && wallNowMs - lastHealthPublishMs_ < std::max(100, config_.healthPublishIntervalMs))) {
        return;
    }

    std::vector<double> durations(cycleDurationsMs_.begin(), cycleDurationsMs_.end());
    std::vector<double> queueDelays;
    for (const auto& pending : router_.peekPendingWrites(2048)) {
        const auto acceptedAt = pending.acceptedAt > 0 ? pending.acceptedAt : pending.ts;
        if (acceptedAt > 0 && wallNowMs >= acceptedAt) {
            queueDelays.push_back(static_cast<double>(wallNowMs - acceptedAt));
        }
    }
    const auto failures = static_cast<std::size_t>(std::count(cycleFailures_.begin(), cycleFailures_.end(), true));
    const auto deadlineMisses = static_cast<std::size_t>(
        std::count(cycleDeadlineMisses_.begin(), cycleDeadlineMisses_.end(), true)
    );
    const auto executionFailures = static_cast<std::size_t>(
        std::count(cycleExecutionFailures_.begin(), cycleExecutionFailures_.end(), true)
    );
    const auto timeoutPercent = cycleFailures_.empty()
        ? 100.0
        : 100.0 * static_cast<double>(failures) / static_cast<double>(cycleFailures_.size());
    const auto deadlineMissPercent = cycleDeadlineMisses_.empty()
        ? 100.0
        : 100.0 * static_cast<double>(deadlineMisses) / static_cast<double>(cycleDeadlineMisses_.size());
    const auto executionFailurePercent = cycleExecutionFailures_.empty()
        ? 100.0
        : 100.0 * static_cast<double>(executionFailures) /
            static_cast<double>(cycleExecutionFailures_.size());
    const auto elapsedMs = std::max<std::int64_t>(1, wallNowMs - healthStartedAtMs_);
    const auto rulesPerSecond = static_cast<double>(evaluatedRulesTotal_) * 1000.0 /
        static_cast<double>(elapsedMs);
    const auto scanP50Ms = percentile(durations, 0.50);
    const auto scanP95Ms = percentile(durations, 0.95);
    const auto scanP99Ms = percentile(durations, 0.99);
    const auto scanMaxMs = maximum(durations);
    const auto queueP50Ms = percentile(queueDelays, 0.50);
    const auto queueP95Ms = percentile(queueDelays, 0.95);
    const auto queueP99Ms = percentile(queueDelays, 0.99);
    const auto queueMaxMs = maximum(queueDelays);
    const bool healthy = !cycleFailures_.empty() && timeoutPercent < 20.0;
    std::ostringstream payload;
    payload << std::fixed << std::setprecision(2)
            << "{\"schemaVersion\":\"1.1\",\"ts\":" << wallNowMs
            << ",\"healthy\":" << (healthy ? "true" : "false")
            << ",\"windowCycles\":" << cycleFailures_.size()
            << ",\"totalCycles\":" << totalCycles_
            << ",\"deadlineMissCycles\":" << deadlineMissCycles_
            << ",\"failedCycles\":" << failedCycles_
            << ",\"timeoutPercent\":" << timeoutPercent
            << ",\"deadlineMissPercent\":" << deadlineMissPercent
            << ",\"executionFailurePercent\":" << executionFailurePercent
            << ",\"scanP50Ms\":" << scanP50Ms
            << ",\"scanP95Ms\":" << scanP95Ms
            << ",\"scanP99Ms\":" << scanP99Ms
            << ",\"scanMaxMs\":" << scanMaxMs
            << ",\"scanUtilizationP95Percent\":"
            << (scanP95Ms * 100.0 / static_cast<double>(std::max(1, config_.scanIntervalMs)))
            << ",\"evaluatedRules\":" << evaluatedRulesTotal_
            << ",\"outputsWritten\":" << outputsWrittenTotal_
            << ",\"rulesPerSecond\":" << rulesPerSecond
            << ",\"controlQueueP50Ms\":" << queueP50Ms
            << ",\"controlQueueP95Ms\":" << queueP95Ms
            << ",\"controlQueueP99Ms\":" << queueP99Ms
            << ",\"controlQueueMaxMs\":" << queueMaxMs
            << ",\"pendingWrites\":" << router_.peekPendingWrites(2048).size()
            << ",\"graphObservationVersion\":1,\"processIdentity\":\""
            << escapeDiagnosticOutputJson(processIdentity_)
            << "\",\"executionObservationVersion\":1,\"execution\":{\"scanIntervalMs\":" << std::max(1, config_.scanIntervalMs)
            << ",\"maxRuleEvalPerScan\":" << config_.maxRuleEvalPerScan
            << ",\"maxWritesPerScan\":" << config_.maxWritesPerScan
            << ",\"graphNodeErrorsUnhealthy\":" << (config_.graphNodeErrorsUnhealthy ? "true" : "false")
            << ",\"enabledRuleOrder\":[";
    bool firstRule = true;
    for (const auto& rule : config_.rules) {
        if (!rule.enabled) continue;
        if (!firstRule) payload << ',';
        firstRule = false;
        payload << "{\"ruleCode\":\"" << escapeDiagnosticOutputJson(safeRuleCode(rule))
                << "\",\"type\":\"" << escapeDiagnosticOutputJson(rule.script.type) << "\"}";
    }
    payload << "]},\"commandObservationVersion\":1,\"loadedGraphs\":[";
    bool firstGraph = true;
    for (const auto& rule : config_.rules) {
        const auto found = graphEmsStates_.find(safeRuleCode(rule));
        if (!rule.enabled || rule.script.type != "graphEms" || found == graphEmsStates_.end()) continue;
        if (!firstGraph) payload << ',';
        firstGraph = false;
        payload << "{\"ruleCode\":\"" << escapeDiagnosticOutputJson(safeRuleCode(rule))
                << "\",\"graphFile\":\"" << escapeDiagnosticOutputJson(found->second->config.sourcePath)
                << "\",\"sha256\":\"" << found->second->config.sourceSha256
                << "\",\"execution\":" << found->second->executionObservation
                << ",\"commands\":" << found->second->engine->commandObservation();
        const auto& stats = found->second->engine->policyObservation();
        if (stats.site) {
            payload << ",\"policyLimits\":{\"mode\":\"" << (stats.controlled ? "controlled" : "shadow") << "\",\"appliedRevision\":" << stats.version
                    << ",\"sha\":\"" << stats.sha.data() << "\",\"status\":" << static_cast<unsigned>(stats.status)
                    << ",\"reasons\":" << stats.reasons
                    << ",\"startEligible\":" << ((stats.reasons & StartEligible) ? "true" : "false")
                    << ",\"hardwareLockout\":" << ((stats.reasons & HardwareLockout) ? "true" : "false");
            if (candidate_) payload << ",\"candidatePaired\":" << candidate_->paired()
                << ",\"candidateDropped\":" << candidate_->dropped()
                << ",\"candidateWindows\":" << candidate_->windows()
                << ",\"candidateHealthy\":" << candidate_->healthy()
                << ",\"candidateFallback\":" << candidate_->failures()
                << ",\"candidateViolations\":" << candidate_->violations()
                << ",\"candidateTimeout\":" << candidate_->slow()
                << ",\"telemetryLost\":" << candidate_->telemetry.lost();
            if (stats.siteModelVersion)
                payload << ",\"modelVersion\":" << stats.siteModelVersion << ",\"clipDeltaKw\":" << stats.clipDeltaKw
                        << ",\"fallbackReason\":" << static_cast<unsigned>(stats.fallback);
            if (stats.status == SiteStatus::RULE_ONLY || stats.status == SiteStatus::MODEL_OK)
                payload << ",\"steps\":[" << stats.steps[0] << ',' << stats.steps[1] << ',' << stats.steps[2] << ']';
            payload << '}';
        } else if (stats.cycles) {
            payload << ",\"policyModel\":{\"mode\":\"" << (stats.controlled ? "controlled" : "shadow") << "\",\"version\":" << stats.version
                    << ",\"cycles\":" << stats.cycles << ",\"degradedCycles\":" << stats.degradedCycles
                    << ",\"inferenceUs\":" << stats.inferenceUs << ",\"clipDeltaKw\":" << stats.clipDeltaKw
                    << ",\"fallbackReason\":" << static_cast<unsigned>(stats.fallback)
                    << ",\"rollbackReason\":" << static_cast<unsigned>(stats.rollback)
                    << ",\"loadStatus\":" << static_cast<unsigned>(policyStore_->status()) << "}";
        }
        payload << '}';
    }
    payload << "]}";
    writeComputeHealthFile(config_.healthFile, payload.str());
    lastHealthPublishMs_ = wallNowMs;
}

void ComputeEngineService::loadPointMapping() {
    if (config_.pointMappingFile.empty()) return;
    std::ifstream input(config_.pointMappingFile.c_str(), std::ios::binary);
    if (!input) return;  // no mapping file: no mapping stage
    std::ostringstream text;
    text << input.rdbuf();
    auto mapping = parsePointMapping(text.str());
    PointMappingTargets targets;
    for (const auto& entry : router_.routes()) {
        const auto& route = entry.second;
        if (route.derived) continue;
        PointMappingTarget t;
        t.meterCode = route.meterCode;
        t.pointCode = route.pointCode;
        t.protocol = route.protocolType;
        t.writable = route.writable;
        targets[entry.first] = t;
    }
    auto problems = checkPointMapping(mapping, targets, std::string());
    for (auto& p : checkPointMappingCluster(mapping, router_.emsClusterConfig())) problems.push_back(std::move(p));
    if (!problems.empty()) {
        std::string message = "point mapping " + config_.pointMappingFile + " does not match the point tables:";
        for (std::size_t i = 0; i < problems.size() && i < 5; ++i) message += " [" + problems[i].rule + "] " + problems[i].message;
        throw std::invalid_argument(message);
    }
    const auto ttl = config_.graphOutputTtlMs > 0 ? config_.graphOutputTtlMs : config_.defaultOutputTtlMs;
    pointMapping_.reset(new PointMappingStage(std::move(mapping), router_, ttl, config_.inputMaxFutureSkewMs));
    std::cerr << "compute engine point mapping loaded file=" << config_.pointMappingFile
              << " entries=" << pointMapping_->size() << std::endl;
}

void ComputeEngineService::runPointMapping(const PointMappingRunResult& result, const char* phase) {
    outputsWrittenTotal_ += result.latestWrites + result.deviceWrites;
    if (!result.errors.empty()) graphErrorsThisScan_ = true;  // rejected writes count like graph node errors
    for (const auto& error : result.errors) {
        std::cerr << "point mapping " << phase << " failed error=" << error << std::endl;
    }
    if (result.deviceWritesSkipped > 0) {
        std::cerr << "point mapping output skipped maxWritesPerScan reached skipped=" << result.deviceWritesSkipped << std::endl;
    }
}

void ComputeEngineService::runOnce(std::int64_t nowMs) {
    runOnceWithClock(nowMs, {});
}

void ComputeEngineService::runOnceWithClock(std::int64_t nowMs,
                                           const std::function<std::int64_t()>& snapshotClock) {
    graphErrorsThisScan_ = false;
    std::size_t deviceWritesThisScan = 0;
    mappedOutputTimes_.clear();
    // 1. input mapping: device points -> EMS virtual points the graphs read this scan
    if (pointMapping_) runPointMapping(pointMapping_->runInputs(nowMs), "input");
    // 2. strategy graphs and expression rules
    if (!config_.rules.empty() && config_.maxRuleEvalPerScan > 0) runRules(nowMs, deviceWritesThisScan, snapshotClock);
    // 3. output mapping: EMS output points -> device control points (shares maxWritesPerScan)
    if (pointMapping_) {
        const auto remaining = deviceWritesThisScan < config_.maxWritesPerScan ? config_.maxWritesPerScan - deviceWritesThisScan : 0;
        if (snapshotClock && !graphEmsStates_.empty()) nowMs = snapshotClock();
        const auto result = pointMapping_->runOutputs(nowMs, remaining,
            graphEmsStates_.empty() ? nullptr : &mappedOutputTimes_);
        deviceWritesThisScan += result.deviceWrites;
        runPointMapping(result, "output");
        if (!config_.pointMappingStatusFile.empty() &&
            (lastMappingStatusMs_ == 0 || nowMs - lastMappingStatusMs_ >= std::max(100, config_.healthPublishIntervalMs) || nowMs < lastMappingStatusMs_)) {
            writeComputeHealthFile(config_.pointMappingStatusFile, pointMapping_->statusJson(nowMs));
            lastMappingStatusMs_ = nowMs;
        }
    }
}

void ComputeEngineService::runRules(std::int64_t nowMs, std::size_t& deviceWritesThisScan,
                                    const std::function<std::int64_t()>& snapshotClock) {
    std::size_t evaluated = 0;
    const auto ruleCount = config_.rules.size();
    const auto start = ruleCursor_ % ruleCount;
    std::size_t visited = 0;
    for (; visited < ruleCount; ++visited) {
        const auto ruleIndex = (start + visited) % ruleCount;
        const auto& rule = config_.rules[ruleIndex];
        if (!rule.enabled) {
            continue;
        }

        const auto indexes = collectInputIndexes(rule);
        std::unordered_map<std::uint32_t, StoredPointValue> currentInputs;
        const auto values = router_.getLatestByIndexes(indexes, nowMs);
        for (const auto& value : values) {
            currentInputs[value.index] = value;
        }

        if (!shouldEvaluate(rule, currentInputs, nowMs)) {
            continue;
        }

        evaluateRule(rule, currentInputs, nowMs, deviceWritesThisScan, snapshotClock);
        ruleStates_[safeRuleCode(rule)].lastEvalMs = nowMs;
        ruleStates_[safeRuleCode(rule)].lastInputs = std::move(currentInputs);
        ++evaluated;
        ++evaluatedRulesTotal_;
        if (evaluated >= config_.maxRuleEvalPerScan) {
            ++visited;
            break;
        }
    }
    ruleCursor_ = (start + visited) % ruleCount;
}

bool ComputeEngineService::shouldEvaluate(
    const ComputeRuleConfig& rule,
    const std::unordered_map<std::uint32_t, StoredPointValue>& currentInputs,
    std::int64_t nowMs
) {
    auto& state = ruleStates_[safeRuleCode(rule)];
    // Wall clock stepped backwards: re-anchor instead of freezing the rule until the clock
    // catches up with the old timestamp (which would silently stop all EMS control).
    if (state.lastEvalMs > nowMs) {
        state.lastEvalMs = 0;
    }
    const auto triggerType = rule.trigger.type.empty() ? std::string("interval") : rule.trigger.type;
    if (triggerType == "interval") {
        const auto interval = std::max(1, rule.trigger.intervalMs);
        return state.lastEvalMs == 0 || (nowMs - state.lastEvalMs) >= interval;
    }
    if (triggerType == "onInputChanged") {
        const auto minInterval = std::max(0, rule.trigger.minIntervalMs);
        if (minInterval > 0 && state.lastEvalMs > 0 && (nowMs - state.lastEvalMs) < minInterval) {
            return false;
        }
        if (state.lastInputs.empty()) {
            return true;
        }
        for (const auto& entry : currentInputs) {
            const auto previous = state.lastInputs.find(entry.first);
            if (previous == state.lastInputs.end()) {
                return true;
            }
            const auto& lhs = previous->second;
            const auto& rhs = entry.second;
            if (lhs.quality != rhs.quality || lhs.stale != rhs.stale || lhs.ts != rhs.ts) {
                return true;
            }
            if (std::fabs(lhs.value - rhs.value) > rule.trigger.deadband) {
                return true;
            }
        }
        return false;
    }
    return true;
}

void ComputeEngineService::evaluateRule(
    const ComputeRuleConfig& rule,
    const std::unordered_map<std::uint32_t, StoredPointValue>& currentInputs,
    std::int64_t nowMs,
    std::size_t& deviceWritesThisScan,
    const std::function<std::int64_t()>& snapshotClock
) {
    if (rule.script.type == "graphEms") {
        try {
            const auto remainingWrites = deviceWritesThisScan < config_.maxWritesPerScan
                ? config_.maxWritesPerScan - deviceWritesThisScan
                : 0;
            const auto result = graphEmsEngineFor(rule).runOnce(nowMs, remainingWrites, snapshotClock);
            deviceWritesThisScan += result.deviceWrites;
            outputsWrittenTotal_ += result.latestWrites + result.deviceWrites;
            if (result.writeLimitReached) {
                std::cerr << "graph EMS write skipped maxWritesPerScan reached before submit"
                          << " rule=" << safeRuleCode(rule)
                          << " acceptedThisScan=" << deviceWritesThisScan
                          << " skipped=" << result.deviceWritesSkipped
                          << std::endl;
            }
            if (!result.errors.empty()) {
                graphErrorsThisScan_ = true;
            }
            for (const auto& error : result.errors) {
                std::cerr << "graph EMS node failed"
                          << " rule=" << safeRuleCode(rule)
                          << " error=" << error
                          << std::endl;
            }
        } catch (const std::exception& ex) {
            graphErrorsThisScan_ = true;
            std::cerr << "graph EMS rule failed"
                      << " rule=" << safeRuleCode(rule)
                      << " error=" << ex.what()
                      << std::endl;
        }
        return;
    }

    std::unordered_map<std::string, ComputeInputState> inputs;
    inputs.reserve(rule.inputs.size());
    for (const auto& input : rule.inputs) {
        ComputeInputState state;
        const auto it = currentInputs.find(input.index);
        if (it != currentInputs.end()) {
            state.present = true;
            state.stale = it->second.stale;
            state.quality = it->second.quality;
            state.value = it->second.value;
            state.ts = it->second.ts;
            const bool futureSample = config_.inputMaxFutureSkewMs > 0 && it->second.expireAt != 0 &&
                it->second.ts > nowMs && it->second.ts - nowMs > config_.inputMaxFutureSkewMs;
            state.valid = it->second.quality == 1 && !it->second.stale &&
                std::isfinite(it->second.value) && !futureSample;
        }
        inputs[input.name] = state;
    }

    EvalValue result;
    bool expressionOk = false;
    try {
        if (rule.script.type != "expression") {
            throw std::runtime_error("unsupported compute script.type: " + rule.script.type);
        }
        result = ExpressionParser(rule.script.expression, inputs).parse();
        expressionOk = !result.isNull && std::isfinite(result.number);
    } catch (const std::exception& ex) {
        std::cerr << "compute rule expression failed"
                  << " rule=" << safeRuleCode(rule)
                  << " error=" << ex.what()
                  << std::endl;
    }

    const auto value = expressionOk ? result.number : 0.0;
    for (const auto& output : rule.outputs) {
        const auto quality = outputQuality(rule, output, inputs, expressionOk);
        if (!shouldSubmitOutput(rule, output, value, quality, nowMs)) {
            continue;
        }

        if (isLatestMode(output.mode)) {
            PointValue point;
            point.index = output.index;
            point.value = value;
            point.quality = quality;
            point.ts = nowMs;
            point.expireAt = nowMs + (output.ttlMs > 0 ? output.ttlMs : config_.defaultOutputTtlMs);
            const auto routed = router_.putLatestByIndex(point);
            if (!routed.accepted) {
                std::cerr << "compute latest rejected"
                          << " rule=" << safeRuleCode(rule)
                          << " index=" << output.index
                          << " message=" << routed.message
                          << std::endl;
            } else {
                ++outputsWrittenTotal_;
                if (pointMapping_) mappedOutputTimes_[point.index] = point.ts;
            }
        }

        if (isDeviceWriteMode(output.mode)) {
            if (quality != 1) {
                continue;
            }
            if (deviceWritesThisScan >= config_.maxWritesPerScan) {
                std::cerr << "compute write skipped maxWritesPerScan reached"
                          << " rule=" << safeRuleCode(rule)
                          << std::endl;
                break;
            }
            PendingWriteCommand command;
            command.cmdId = "CMP_" + safeRuleCode(rule) + "_" + std::to_string(nowMs);
            command.index = output.index;
            command.value = value;
            command.source = "compute-engine";
            command.ts = nowMs;
            const auto routed = router_.submitWriteCommand(command);
            if (!routed.accepted) {
                std::cerr << "compute device write rejected"
                          << " rule=" << safeRuleCode(rule)
                          << " index=" << output.index
                          << " message=" << routed.message
                          << std::endl;
            } else {
                ++deviceWritesThisScan;
                ++outputsWrittenTotal_;
            }
        }

        auto& state = outputStates_[outputStateKey(rule, output)];
        state.lastWriteMs = nowMs;
        state.lastValue = value;
        state.lastQuality = quality;
        state.hasLastValue = true;
    }
}

void ComputeEngineService::preloadGraphEmsEngine(const ComputeRuleConfig& rule) {
    const auto key = safeRuleCode(rule);
    if (graphEmsStates_.find(key) != graphEmsStates_.end()) {
        throw std::runtime_error("duplicate enabled graphEms rule identity: " + key);
    }

    if (rule.script.graphFile.empty()) {
        throw std::runtime_error("graphEms script missing graphFile");
    }

    auto state = std::unique_ptr<GraphEmsRuntimeState>(new GraphEmsRuntimeState());
    state->config = GraphEmsConfig::loadFromFile(rule.script.graphFile);
    for (const auto& warning : state->config.loadWarnings) {
        std::cerr << "graph EMS V2 migration warning"
                  << " rule=" << key
                  << " warning=" << warning
                  << std::endl;
    }
    const auto stateFile = rule.script.graphStateFile.empty()
        ? std::string("/opt/modbus-gateway/data/graph_ems_state_") + filesystemSafeName(key) + ".json"
        : rule.script.graphStateFile;
    // Short TTL for graph outputs: a node that stops updating must not keep an old power target
    // "fresh" for defaultOutputTtlMs (10 min). Never shorter than 3 evaluation intervals so that
    // nodes reading their own previous output keep working between runs.
    // Only interval rules have a bounded time between runs; change-triggered rules may sit idle for
    // long periods, so they keep defaultOutputTtlMs (their outputs must not expire between changes).
    const bool intervalTrigger = rule.trigger.type.empty() || rule.trigger.type == "interval";
    const auto evaluationIntervalMs = static_cast<std::int64_t>(std::max(
        std::max(1, config_.scanIntervalMs),
        intervalTrigger ? rule.trigger.intervalMs : rule.trigger.minIntervalMs
    ));
    const auto graphTtlMs = config_.graphOutputTtlMs > 0 && intervalTrigger
        ? std::max<std::int64_t>(config_.graphOutputTtlMs, 3 * evaluationIntervalMs)
        : config_.defaultOutputTtlMs;
    if (!intervalTrigger && config_.graphOutputTtlMs > 0) {
        std::cerr << "graph EMS rule=" << key << " trigger=" << rule.trigger.type
                  << " is not interval-driven; short graphOutputTtlMs is not applied (output TTL="
                  << graphTtlMs << " ms). Use an interval trigger for PCS setpoint graphs." << std::endl;
    }
    state->engine.reset(new GraphEmsEngine(
        state->config,
        router_,
        graphTtlMs,
        stateFile,
        rule.script.graphProfile,
        key
    ));
    GraphEmsEngineOptions options;
    for (const auto& node : state->config.nodes) {
        if (node.enabled && node.type == "policyModel") {
            if (node.params.count("siteInputs.count")) {
                if (!intervalTrigger || siteStore_ || options.policyStore)
                    throw std::runtime_error("siteInputs requires one interval policy");
                siteStore_.reset(new SiteLimitsStore);
                candidate_.reset(new CandidateRunner);
                options.candidate = candidate_.get();
                options.siteStore = siteStore_.get();
                if (!policyStore_) policyStore_.reset(new EdgePolicyModelStore);
                options.policyStore = policyStore_.get();
                options.sitePeriodMs = evaluationIntervalMs;
                continue;
            }
            if (options.siteStore) throw std::runtime_error("mixed policy bindings");
            if (!policyStore_) policyStore_.reset(new EdgePolicyModelStore);
            options.policyStore = policyStore_.get();
        }
    }
    options.restoreSetpointOutputs = config_.graphRestoreSetpointOutputs;
    options.maxInputFutureSkewMs = config_.inputMaxFutureSkewMs;
    options.rateLimitMaxGapMs = config_.graphRateLimitMaxGapMs > 0
        ? std::max<std::int64_t>(config_.graphRateLimitMaxGapMs, 2 * evaluationIntervalMs)
        : 0;
    options.emsPointWritesOnly = pointMapping_ != nullptr;
    if (pointMapping_) {
        for (const auto index : pointMapping_->outputVirtualIndexes()) options.mappedOutputIndexes.insert(index);
        options.onMappedOutput = [this](std::uint32_t index, std::int64_t ts) { mappedOutputTimes_[index] = ts; };
    }
    state->engine->setOptions(options);
    std::ostringstream observation;
    observation.imbue(std::locale::classic());
    observation << std::setprecision(17)
                << "{\"triggerType\":\"" << escapeDiagnosticOutputJson(rule.trigger.type.empty() ? "interval" : rule.trigger.type)
                << "\",\"intervalMs\":" << std::max(1, rule.trigger.intervalMs)
                << ",\"minIntervalMs\":" << std::max(0, rule.trigger.minIntervalMs)
                << ",\"deadband\":" << rule.trigger.deadband
                << ",\"outputTtlMs\":" << graphTtlMs
                << ",\"rateLimitMaxGapMs\":" << options.rateLimitMaxGapMs
                << ",\"restoreSetpointOutputs\":" << (options.restoreSetpointOutputs ? "true" : "false")
                << ",\"inputMaxFutureSkewMs\":" << options.maxInputFutureSkewMs
                << ",\"stateFile\":\"" << escapeDiagnosticOutputJson(stateFile)
                << "\",\"profileSha256\":\"" << graphProfileDigest(rule.script.graphProfile)
                << "\",\"inputIndexes\":[";
    bool firstInput = true;
    for (const auto index : collectInputIndexes(rule)) {
        if (!firstInput) observation << ',';
        firstInput = false;
        observation << index;
    }
    observation << "]}";
    state->executionObservation = observation.str();
    graphEmsStates_[key] = std::move(state);
}

void ComputeEngineService::validateEnabledRuleIndexOwnership() const {
    struct IndexOwner {
        std::string description;
        bool preserveImportedBehavior = false;
    };

    std::unordered_map<std::uint32_t, IndexOwner> owners;
    const auto registerOwner = [&](std::uint32_t index, IndexOwner owner) {
        if (index == 0) {
            return;
        }
        const auto existing = owners.find(index);
        if (existing == owners.end()) {
            owners.emplace(index, std::move(owner));
            return;
        }
        if (!existing->second.preserveImportedBehavior || !owner.preserveImportedBehavior) {
            throw std::invalid_argument(
                "enabled compute rule index ownership conflict index=" + std::to_string(index) +
                " first={" + existing->second.description + "} duplicate={" + owner.description + "}"
            );
        }
        std::cerr << "graph EMS V2 migration ownership warning"
                  << " index=" << index
                  << " first={" << existing->second.description << "}"
                  << " later={" << owner.description << "}"
                  << " behavior=rules execute in configured order and graph nodes execute by dependency order"
                  << " with order/nodeId tie-breakers;"
                  << " later eligible writes are processed after earlier writes"
                  << std::endl;
    };

    for (const auto& rule : config_.rules) {
        if (!rule.enabled) {
            continue;
        }
        const auto ruleCode = safeRuleCode(rule);
        if (rule.script.type == "graphEms") {
            const auto state = graphEmsStates_.find(ruleCode);
            if (state == graphEmsStates_.end() || !state->second) {
                throw std::logic_error("enabled graphEms rule ownership checked before preload: " + ruleCode);
            }
            const auto& graph = state->second->config;
            for (const auto& claim : graph.indexClaims) {
                IndexOwner owner;
                owner.preserveImportedBehavior = graph.preserveImportedBehavior;
                owner.description = "rule=" + ruleCode +
                    " graph=" + graph.graphCode +
                    " node=" + claim.nodeId +
                    " port=" + claim.portId +
                    " kind=" + claim.kind +
                    " order=" + std::to_string(claim.order);
                registerOwner(claim.index, std::move(owner));
            }
            continue;
        }
        for (const auto& output : rule.outputs) {
            IndexOwner owner;
            owner.description = "rule=" + ruleCode +
                " script=" + rule.script.type +
                " output=" + (output.name.empty() ? std::string("<unnamed>") : output.name) +
                " mode=" + output.mode;
            registerOwner(output.index, std::move(owner));
        }
    }
}

GraphEmsEngine& ComputeEngineService::graphEmsEngineFor(const ComputeRuleConfig& rule) {
    const auto key = safeRuleCode(rule);
    const auto it = graphEmsStates_.find(key);
    if (it == graphEmsStates_.end() || !it->second || !it->second->engine) {
        throw std::logic_error("enabled graphEms rule was not preloaded: " + key);
    }
    return *it->second->engine;
}

bool ComputeEngineService::shouldSubmitOutput(
    const ComputeRuleConfig& rule,
    const ComputeOutputConfig& output,
    double value,
    int quality,
    std::int64_t nowMs
) {
    if (output.index == 0) {
        return false;
    }
    auto& state = outputStates_[outputStateKey(rule, output)];
    if (output.minIntervalMs > 0 && state.lastWriteMs > 0 && (nowMs - state.lastWriteMs) < output.minIntervalMs) {
        return false;
    }
    if (state.hasLastValue && state.lastQuality != quality) {
        return true;
    }
    if (output.deadband > 0.0 && state.hasLastValue && std::fabs(value - state.lastValue) <= output.deadband) {
        return false;
    }
    return true;
}

int ComputeEngineService::outputQuality(
    const ComputeRuleConfig& rule,
    const ComputeOutputConfig& output,
    const std::unordered_map<std::string, ComputeInputState>& inputs,
    bool expressionOk
) const {
    if (!expressionOk) {
        return config_.badQuality;
    }
    bool requiredMissing = false;
    bool anyBad = false;
    for (const auto& input : rule.inputs) {
        const auto it = inputs.find(input.name);
        if (it == inputs.end() || !it->second.present) {
            if (input.required) {
                requiredMissing = true;
            }
            anyBad = true;
            continue;
        }
        if (!it->second.valid) {
            anyBad = true;
        }
    }
    const auto policy = output.qualityPolicy.empty()
        ? std::string("bad_if_any_input_bad")
        : output.qualityPolicy;
    if (policy == "always_good") {
        return 1;
    }
    if (policy == "bad_if_required_missing" && requiredMissing) {
        return config_.badQuality;
    }
    if ((policy.empty() || policy == "bad_if_any_input_bad") && anyBad) {
        return config_.badQuality;
    }
    return 1;
}

std::string ComputeEngineService::outputStateKey(
    const ComputeRuleConfig& rule,
    const ComputeOutputConfig& output
) const {
    return safeRuleCode(rule) + ":" + std::to_string(output.index) + ":" + output.mode;
}

}  // namespace edge_gateway
