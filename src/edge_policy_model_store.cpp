#include "edge_gateway/edge_policy_model_store.hpp"
#include "edge_gateway/json_value.hpp"
#include "ota_query_sha256.hpp"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace edge_gateway {
namespace {
using json::JsonValue;
using ota_query_detail::sha256Hex;
void require(bool ok) {
    if (!ok) throw std::runtime_error("策略模型契约或校验失败");
}

#ifndef _WIN32
std::string releasePath(const std::string& root) {
    char buffer[160];
    const auto n = readlink((root + "/current").c_str(), buffer, sizeof(buffer));
    require(n > 9 && n < static_cast<ssize_t>(sizeof(buffer)));
    const std::string link(buffer, n);
    require(link.compare(0, 9, "releases/") == 0 && link[9] != '.' &&
            link.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-", 9) ==
                std::string::npos);
    const auto path = root + "/" + link;
    struct stat info{};
    for (const auto& directory : {root, root + "/releases", path})
        require(lstat(directory.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && !(info.st_mode & 0022));
    return path;
}

std::string readFile(const std::string& path, unsigned limit) {
    struct stat info{};
    require(lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
            info.st_size <= limit && !(info.st_mode & 0022));
    std::ifstream stream(path, std::ios::binary);
    std::string data(static_cast<std::size_t>(info.st_size), '\0');
    require(stream.read(&data[0], info.st_size) && stream.peek() == EOF);
    return data;
}

void validate(EbdtModel& model, const std::string& path, const std::string& machine,
              const std::string& bytes) {
    const auto manifest = json::JsonParser(bytes, 8, 4096).parse();
    checkPolicySchema(manifest);
    const auto field = [&](const char* key) -> const JsonValue& { return policyField(manifest, key); };
    require(field("manifestVersion").asNumber() == 1 && field("featureCount").asNumber() == 48 &&
            field("outputCount").asNumber() == 7 && field("modelFile").asString() == "model.ebdt" &&
            field("goldenVectorsFile").asString() == "golden_vectors.json");
    const auto& allowed = field("allowedMachineCodes").asArray().values;
    bool matched = allowed.empty();
    for (const auto& item : allowed) {
        require(!item->asString().empty());
        if (item->asString() == machine) matched = true;
    }
    require(matched);
    const double tolerance = field("maxTolerance").asNumber();
    require(tolerance >= 0 && tolerance <= 1e-4);
    const auto binary = readFile(path + "/model.ebdt", 200000);
    const auto golden = readFile(path + "/golden_vectors.json", 16 * 1024 * 1024);
    require(sha256Hex(binary) == field("modelSha256").asString() &&
            sha256Hex(golden) == field("goldenVectorsSha256").asString());
    require(model.loadFromBytes(binary.data(), binary.size()) == EbdtLoadError::None &&
            field("modelVersion").asNumber() == model.modelVersion());
    const auto document = json::JsonParser(golden, 8, 500000).parse();
    checkPolicySchema(document);
    const auto& rows = policyField(document, "vectors").asArray().values;
    require(!rows.empty());
    for (const auto& row : rows) {
        const auto vector = parsePolicyVector(*row, true);
        PolicyActionProposal action{};
        require(model.infer(vector.frame, action) && policyError(action, vector) <= tolerance);
    }
}
#endif
} // namespace

std::int64_t policyClockMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

const JsonValue& policyField(const JsonValue& object, const std::string& name) {
    const JsonValue* value = nullptr;
    for (const auto& field : object.asObject().values) {
        if (field.key != name) continue;
        require(!value);
        value = field.value.get();
    }
    require(value != nullptr);
    return *value;
}

void checkPolicySchema(const JsonValue& document) {
    const auto& hash = policyField(document, "schemaHash");
    require((hash.isNumber() ? hash.asNumber() == kPolicySchemaHash : hash.asString() == "0xc172b13b") &&
            policyField(document, "signConvention").asString() == "positiveCharge");
}

PolicyVector parsePolicyVector(const JsonValue& row, bool golden) {
    PolicyVector vector{};
    vector.frame.signConvention = PolicySignConvention::PositiveCharge;
    const auto& features = policyField(row, "features").asArray().values;
    const auto& valid = policyField(row, "valid").asArray().values;
    require(features.size() == 48 && valid.size() == 48);
    for (unsigned i = 0; i < 48; ++i) {
        const auto value = features[i]->asNumber();
        require(std::abs(value) <= std::numeric_limits<float>::max());
        vector.frame.values[i] = static_cast<float>(value);
        const double flag = valid[i]->isBool() ? valid[i]->asBool() : valid[i]->asNumber();
        require(flag == 0 || flag == 1);
        if (!flag) vector.frame.missingMask |= 1ULL << i;
    }
    if (golden) {
        require(!policyField(row, "name").asString().empty());
        const auto& expected = policyField(row, "expected").asArray().values;
        require(expected.size() == 7);
        for (unsigned i = 0; i < 7; ++i) {
            vector.expected[i] = expected[i]->asNumber();
            require(std::isfinite(vector.expected[i]));
        }
    }
    return vector;
}

double policyError(const PolicyActionProposal& action, const PolicyVector& vector) noexcept {
    double error = 0;
    for (unsigned i = 0; i < 7; ++i) {
        const double actual = i < 3 ? action.p[i].kw : i < 6 ? action.qKvar[i - 3] : action.confidence;
        if (!std::isfinite(actual)) return INFINITY;
        error = std::max(error, std::abs(actual - vector.expected[i]));
    }
    return error;
}

void EdgePolicyModelStore::checkRelease(const std::string& directory, const std::string& machineCode) {
#ifndef _WIN32
    EbdtModel checked;
    validate(checked, directory, machineCode, readFile(directory + "/model_manifest.json", 65536));
#else
    throw std::runtime_error("仅支持 Linux 边端模型包");
#endif
}

bool EdgePolicyModelStore::reload(const std::string& root, const std::string& machine, std::int64_t now) {
    processRollback();
#ifndef _WIN32
    try {
        struct stat currentLink{};
        if (lstat((root + "/current").c_str(), &currentLink) && errno == ENOENT) {
            // 首次安装被撤销时没有 previous，下一轮检测必须停用内存里的模型。
            const bool changed = activeSlot_.exchange(kNoActiveSlot) != kNoActiveSlot;
            previous_ = kNoActiveSlot;
            lastRelease_.clear();
            status_.store(PolicyLoadStatus::Absent);
            return changed;
        }
        const auto path = releasePath(root);
        const auto manifest = readFile(path + "/model_manifest.json", 65536);
        const auto digest = sha256Hex(manifest);
        // OTA 服务验签，发布脚本把已签包中的清单摘要写入受保护的凭据。包本身不能提供该文件。
        const auto receipt = path + "/.verified";
        struct stat info{};
        require(lstat(receipt.c_str(), &info) == 0 && info.st_uid == publisherUid_ &&
                readFile(receipt, 64) == digest);
        auto release = path + ":" + digest;
        if (release == lastRelease_) {
            status_.store(rollback_.load() == PolicyFallbackReason::None ?
                          PolicyLoadStatus::Ready : PolicyLoadStatus::RolledBack);
            return false;
        }
        // 暂存验证结果。坏包不能覆盖观察窗内唯一的可回滚模型。
        EbdtModel checked;
        validate(checked, path, machine, manifest);
        require(path == releasePath(root) && manifest == readFile(path + "/model_manifest.json", 65536));
        processRollback();
        const auto current = activeSlot_.load();
        const auto idle = current == 0 ? 1u : 0u;
        // 旧读者可能还持有上上代槽。让加载线程下次重试，控制线程永不等待。
        if (readers_.load() != 0) return false;
        slots_[idle].model = checked;
        slots_[idle].generation = ++generation_;
        slots_[idle].started = now;
        previous_ = current;
        lastRelease_.swap(release);
        rollback_.store(PolicyFallbackReason::None);
        activeSlot_.store(idle);
        status_.store(PolicyLoadStatus::Ready);
        return true;
    } catch (const std::exception&) {
        status_.store(PolicyLoadStatus::Rejected);
    }
#endif
    return false;
}

PolicyInference EdgePolicyModelStore::infer(const PolicyFeatureFrame& frame) const noexcept {
    PolicyInference result{};
    // 先登记读者再读索引，防止连续切两次时加载线程提前复用本槽。
    readers_.fetch_add(1);
    const auto index = activeSlot_.load();
    if (index != kNoActiveSlot) {
        const auto& slot = slots_[index];
        result.version = slot.model.modelVersion();
        result.generation = slot.generation;
        result.valid = slot.model.infer(frame, result.action);
    }
    readers_.fetch_sub(1);
    return result;
}

void EdgePolicyModelStore::reportFault(std::uint32_t generation, PolicyFallbackReason reason,
                                       std::int64_t now) noexcept {
    if (reason != PolicyFallbackReason::InvalidModel && reason != PolicyFallbackReason::LowConfidence &&
        reason != PolicyFallbackReason::Timeout && reason != PolicyFallbackReason::Drift) return;
    readers_.fetch_add(1);
    const auto index = activeSlot_.load();
    if (index != kNoActiveSlot && slots_[index].generation == generation &&
        now >= slots_[index].started && now - slots_[index].started < kObservationMs)
        fault_.store((std::uint64_t(generation) << 32) | static_cast<unsigned>(reason));
    readers_.fetch_sub(1);
}

bool EdgePolicyModelStore::processRollback() noexcept {
    const auto fault = fault_.exchange(0);
    const auto current = activeSlot_.load();
    if (!fault || current == kNoActiveSlot || slots_[current].generation != fault >> 32) return false;
    activeSlot_.store(previous_);
    previous_ = kNoActiveSlot;
    rollback_.store(static_cast<PolicyFallbackReason>(static_cast<unsigned>(fault)));
    status_.store(PolicyLoadStatus::RolledBack);
    return true;
}

bool policyLimits(const PolicyFeatureFrame& frame, double rated, PolicyShieldInput& input) noexcept {
    const auto& v = frame.values;
    if (frame.missingMask & ((7ULL << 18) | (0xffffffULL << 24))) return false;
    input.soc = v[18];
    input.socMax = 100;
    input.bmsChargeKw = v[19];
    input.bmsDischargeKw = v[20];
    input.ratedKw = rated;
    for (unsigned i = 0; i < 3; ++i) {
        auto& phase = input.phases[i];
        phase.negativeLimitKw = v[24 + i];
        phase.positiveLimitKw = v[27 + i];
        phase.highVoltageV = 1;
        phase.apparentKva = phase.pcsChargeKw = phase.pcsDischargeKw = rated / 3;
        phase.rampKw = phase.rampKvar = rated;
    }
    for (unsigned i = 0; i < 6; ++i) {
        if ((v[30+i] != 0 && v[30+i] != 1) || !(v[36+i] >= 0 && v[36+i] <= 1)) return false;
        auto& demand = input.demands[i];
        demand.enabled = v[30+i] == 1;
        demand.rank = 1;
        for (unsigned j = 0; j < 6; ++j)
            if (v[36+j] > v[36+i]) ++demand.rank;
        for (auto& phase : demand.target) phase.kw = v[42+i] / 3.0;
    }
    return true;
}

} // namespace edge_gateway
