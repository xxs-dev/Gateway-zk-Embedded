#include "edge_gateway/edge_policy_model_store.hpp"
#include "edge_gateway/json_value.hpp"
#include "ota_query_sha256.hpp"
#include "maintenance_v2/v2_files.hpp"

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
std::string releasePath(const std::string& root, const char* linkName) {
    char buffer[160];
    const auto n = readlink((root + "/" + linkName).c_str(), buffer, sizeof(buffer));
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
              const JsonValue& manifest) {
    const auto schema = checkPolicySchema(manifest);
    const bool universal = schema == kPolicySchemaV2;
    const auto field = [&](const char* key) -> const JsonValue& { return policyField(manifest, key); };
    require(field("manifestVersion").asNumber() == 1 && field("featureCount").asNumber() == (universal ? 63 : 48) &&
            field("outputCount").asNumber() == 7 && field("modelFile").asString() == "model.ebdt" &&
            field("goldenVectorsFile").asString() == "golden_vectors.json");
    const auto& allowed = field("allowedMachineCodes").asArray().values;
    if (universal) {
        require(!allowed.empty() && field("domain").asString()==kPolicyDomainV2 &&
                field("domainSha256").asString()==sha256Hex(kPolicyDomainV2));
    }
    bool matched = allowed.empty();
    for (const auto& item : allowed) {
        require(!item->asString().empty());
        if (item->asString() == machine) matched = true;
    }
    require(matched);
    const double tolerance = field("maxTolerance").asNumber();
    require(tolerance >= 0 && tolerance <= (universal ? 1e-5 : 1e-4));
    const auto binary = readFile(path + "/model.ebdt", 200000);
    const auto golden = readFile(path + "/golden_vectors.json", 16 * 1024 * 1024);
    require(sha256Hex(binary) == field("modelSha256").asString() &&
            sha256Hex(golden) == field("goldenVectorsSha256").asString());
    require(model.loadFromBytes(binary.data(), binary.size()) == EbdtLoadError::None &&
            field("modelVersion").asNumber() == model.modelVersion());
    const auto document = json::JsonParser(golden, 8, 500000).parse();
    require(model.schema() == schema && checkPolicySchema(document) == schema);
    const auto& rows = policyField(document, "vectors").asArray().values;
    require(!rows.empty());
    for (const auto& row : rows) {
        const auto vector = parsePolicyVector(*row, true, schema);
        if (universal) {
            RawScores scores{};
            require(model.infer(vector.universal,scores) && policyError(scores,vector)<=tolerance);
            continue;
        }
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

std::uint32_t checkPolicySchema(const JsonValue& document) {
    const auto& hash = policyField(document, "schemaHash");
    require(policyField(document, "signConvention").asString() == "positiveCharge");
    if (hash.isNumber() ? hash.asNumber()==kPolicySchemaHash : hash.asString()=="0xc172b13b") {
        require(!document.find("contractId") && !document.find("outputMap"));
        return kPolicySchemaHash;
    }
    require(hash.isNumber() ? hash.asNumber()==kPolicySchemaV2 : hash.asString()=="0xf87fd180");
    require(policyField(document,"contractId").asString()=="schema_v2" &&
            policyField(document,"outputMap").asString()=="signedBox1" &&
            policyField(document,"featureCount").asNumber()==63 &&
            policyField(document,"outputCount").asNumber()==7);
    return kPolicySchemaV2;
}

PolicyVector parsePolicyVector(const JsonValue& row, bool golden, std::uint32_t schema) {
    PolicyVector vector{};
    require(schema==kPolicySchemaHash || schema==kPolicySchemaV2);
    const bool universal=schema==kPolicySchemaV2;
    const unsigned width=universal ? 63 : 48;
    auto* values=universal ? vector.universal.values.data() : vector.frame.values.data();
    auto& mask=universal ? vector.universal.missingMask : vector.frame.missingMask;
    vector.universal.signConvention=vector.frame.signConvention=PolicySignConvention::PositiveCharge;
    const auto& features = policyField(row, "features").asArray().values;
    const auto& valid = policyField(row, "valid").asArray().values;
    require(features.size() == width && valid.size() == width);
    for (unsigned i = 0; i < width; ++i) {
        const auto value = features[i]->asNumber();
        require(std::abs(value) <= std::numeric_limits<float>::max());
        values[i] = static_cast<float>(value);
        const double flag = valid[i]->isBool() ? valid[i]->asBool() : valid[i]->asNumber();
        require(flag == 0 || flag == 1);
        if (!flag) mask |= 1ULL << i;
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
    if (universal && golden) require(validScores(RawScores{vector.expected}));
    return vector;
}

double policyError(const RawScores& scores, const PolicyVector& vector) noexcept {
    if (!validScores(scores)) return INFINITY;
    double error=0;
    for (unsigned i=0;i<7;++i)
        error=std::max(error,std::abs(scores.values[i]-vector.expected[i]));
    return error;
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
    const auto bytes = readFile(directory + "/model_manifest.json", 65536);
    validate(checked, directory, machineCode, json::JsonParser(bytes, 8, 4096).parse());
#else
    throw std::runtime_error("仅支持 Linux 边端模型包");
#endif
}

#ifndef _WIN32
namespace {
constexpr unsigned kMaxStateBytes = 1024 * 1024;

bool validDigest(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

struct Release {
    std::string path, bytes, key;
    JsonValue manifest;
};

Release readRelease(const std::string& root, const char* linkName, unsigned publisherUid) {
    Release release;
    release.path = releasePath(root, linkName);
    release.bytes = readFile(release.path + "/model_manifest.json", 65536);
    const auto digest = sha256Hex(release.bytes);
    // 只有 OTA 验签服务写入的清单凭据可信。回退包也要做同样的检查。
    const auto receipt = release.path + "/.verified";
    struct stat info{};
    require(lstat(receipt.c_str(), &info) == 0 && info.st_uid == publisherUid &&
            readFile(receipt, 64) == digest);
    release.key = release.path + ":" + digest;
    release.manifest = json::JsonParser(release.bytes, 8, 4096).parse();
    return release;
}
} // namespace

void EdgePolicyModelStore::readState() {
    if (stateLoaded_ || statePath_.empty()) return;
    stateError_ = true;
    std::ifstream("/proc/sys/kernel/random/boot_id") >> bootId_;
    require(bootId_.size() == 36 && bootId_.find_first_not_of("0123456789abcdef-") == std::string::npos);
    struct stat info{};
    if (lstat(statePath_.c_str(), &info) == 0) {
        const auto bytes = readFile(statePath_, kMaxStateBytes);
        const auto doc = json::JsonParser(bytes, 8, 100000).parse();
        require(policyField(doc, "format").asNumber() == 1);
        const bool sameBoot = policyField(doc, "bootId").asString() == bootId_;
        for (const auto& row : policyField(doc, "models").asArray().values) {
            const auto& sha = policyField(*row, "modelSha256").asString();
            const double version = policyField(*row, "modelVersion").asNumber();
            const double reason = policyField(*row, "fault").asNumber();
            const double start = policyField(*row, "startedMs").asNumber();
            const bool accepted = policyField(*row, "accepted").asBool();
            require(validDigest(sha) && version >= 1 && version <= UINT32_MAX && version == std::floor(version) &&
                    start >= -1 && start <= 9007199254740991.0 && start == std::floor(start) &&
                    (reason == 0 || (!accepted && reason >= 2 && reason <= 5 && reason == std::floor(reason))));
            // 单调时钟只在同一次开机内可比较。设备重启后，未验收的模型重新观察。
            ModelState state{static_cast<std::uint32_t>(version), sameBoot ? static_cast<std::int64_t>(start) : -1,
                             accepted, static_cast<PolicyFallbackReason>(static_cast<unsigned>(reason))};
            require(states_.emplace(sha, state).second);
        }
    } else {
        require(errno == ENOENT);
    }
    stateLoaded_ = true;
    stateError_ = false;
}

void EdgePolicyModelStore::writeState() {
    if (statePath_.empty()) return;
    stateError_ = true;
    std::string data = "{\"format\":1,\"bootId\":\"" + bootId_ + "\",\"models\":[";
    for (const auto& item : states_) {
        const auto& state = item.second;
        if (data.back() != '[') data += ',';
        data += "{\"modelSha256\":\"" + item.first + "\",\"modelVersion\":" + std::to_string(state.version) +
                ",\"startedMs\":" + std::to_string(state.started) +
                ",\"accepted\":" + (state.accepted ? "true" : "false") +
                ",\"fault\":" + std::to_string(static_cast<unsigned>(state.fault)) + "}";
    }
    data += "]}\n";
    require(data.size() <= kMaxStateBytes);
    maintenance_v2::writeFileAtomic(statePath_, data, 0600);
    stateError_ = false;
}

void EdgePolicyModelStore::acceptIfDue(std::int64_t now) {
    const auto index = activeSlot_.load();
    if (index == kNoActiveSlot) return;
    auto& state = states_.at(slots_[index].sha);
    if (!state.accepted && now >= state.started && now - state.started >= kObservationMs) {
        state.accepted = true;
        writeState();
    }
}
#endif

bool EdgePolicyModelStore::reload(const std::string& root, const std::string& machine, std::int64_t now) {
    processRollback();
#ifndef _WIN32
    bool fallback = false;
    try {
        // 状态损坏或写盘失败后不能把拒绝列表当成空表。修复文件并重启后再加载。
        if (stateError_) return false;
        readState();
        acceptIfDue(now);
        struct stat currentLink{};
        if (lstat((root + "/current").c_str(), &currentLink) && errno == ENOENT) {
            const bool changed = activeSlot_.exchange(kNoActiveSlot) != kNoActiveSlot;
            previous_ = kNoActiveSlot;
            lastRelease_.clear();
            rollback_.store(PolicyFallbackReason::None);
            status_.store(PolicyLoadStatus::Absent);
            return changed;
        }
        auto release = readRelease(root, "current", publisherUid_);
        const auto blocked = [&](const Release& candidate) {
            const auto& sha = policyField(candidate.manifest, "modelSha256").asString();
            const auto found = states_.find(sha);
            return found != states_.end() && found->second.fault != PolicyFallbackReason::None;
        };
        if (blocked(release)) {
            // 进程内优先保留已经回滚到的有效槽。冷启动只能从 previous 重新完整校验。
            if (activeSlot_.load() != kNoActiveSlot) {
                if (rollback_.load() == PolicyFallbackReason::None)
                    rollback_.store(PolicyFallbackReason::BlockedCurrent);
                status_.store(PolicyLoadStatus::RolledBack);
                return false;
            }
            fallback = true;
            release = readRelease(root, "previous", publisherUid_);
            require(!blocked(release));
        }
        if (release.key == lastRelease_) {
            rollback_.store(PolicyFallbackReason::None);
            status_.store(PolicyLoadStatus::Ready);
            return false;
        }
        EbdtModel checked;
        validate(checked, release.path, machine, release.manifest);
        require(release.path == releasePath(root, fallback ? "previous" : "current") &&
                release.bytes == readFile(release.path + "/model_manifest.json", 65536));
        if (processRollback()) return false;
        auto sha = policyField(release.manifest, "modelSha256").asString();
        const auto current = activeSlot_.load();
        if (current != kNoActiveSlot && slots_[current].sha == sha) {
            // 同一二进制换目录或重新打包，保留原来的观察起点和回滚槽。
            lastRelease_.swap(release.key);
            rollback_.store(PolicyFallbackReason::None);
            status_.store(PolicyLoadStatus::Ready);
            return false;
        }
        auto& state = states_[sha];
        if (!state.version || (!state.accepted && (state.started < 0 || state.started > now))) {
            state = {checked.modelVersion(), now, false, PolicyFallbackReason::None};
            writeState();
        }
        require(state.version == checked.modelVersion());
        // 刷盘期间也可能上报旧模型故障。先完成回滚，再等旧读者退出后复用槽。
        if (processRollback() || readers_.load() != 0) return false;
        const auto idle = current == 0 ? 1u : 0u;
        auto& slot = slots_[idle];
        slot.sha.swap(sha);
        slot.model = checked;
        slot.generation = ++generation_;
        slot.started = state.accepted ? INT64_MAX : state.started;
        previous_ = current;
        lastRelease_.swap(release.key);
        rollback_.store(fallback ? PolicyFallbackReason::BlockedCurrent : PolicyFallbackReason::None);
        activeSlot_.store(idle);
        status_.store(fallback ? PolicyLoadStatus::RolledBack : PolicyLoadStatus::Ready);
        return true;
    } catch (const std::exception&) {
        if (stateError_) rollback_.store(PolicyFallbackReason::ModelStateError);
        else if (fallback) rollback_.store(PolicyFallbackReason::NoUsablePrevious);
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
    if (index != kNoActiveSlot && slots_[index].model.schema() == kPolicySchemaHash) {
        const auto& slot = slots_[index];
        result.version = slot.model.modelVersion();
        result.generation = slot.generation;
        result.valid = slot.model.infer(frame, result.action);
    }
    readers_.fetch_sub(1);
    return result;
}

PolicyV2Result EdgePolicyModelStore::inferSite(const SiteLimits& limits,const SiteObservation& sample,
                                               const SiteSafetyState& safety,const SiteResult& rule,
                                               PolicyV2State& state) const noexcept {
    PolicyV2Result out{};
    out.reason=PolicyFallbackReason::InvalidModel;
    out.steps=rule.steps;
    // 先占住模型槽，再按该槽合同组帧。调用方在整个过程持有对应的站级配置读槽。
    readers_.fetch_add(1);
    const auto index=activeSlot_.load();
    if (index!=kNoActiveSlot) {
        const auto& slot=slots_[index];
        out=inferSiteV2(slot.model,slot.generation,limits,sample,safety,rule,state);
    }
    readers_.fetch_sub(1);
    return out;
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
    lastRelease_.clear();
    const auto reason = static_cast<PolicyFallbackReason>(static_cast<unsigned>(fault));
    rollback_.store(reason);
    status_.store(PolicyLoadStatus::RolledBack);
#ifndef _WIN32
    // 先撤销坏槽，再由加载线程刷盘。控制线程上报故障时只写原子变量。
    try {
        auto& state = states_.at(slots_[current].sha);
        state.accepted = false;
        state.fault = reason;
        writeState();
    } catch (const std::exception&) {
        stateError_ = true;
        rollback_.store(PolicyFallbackReason::ModelStateError);
        status_.store(PolicyLoadStatus::Rejected);
    }
#endif
    return true;
}

bool policyLimits(const PolicyFeatureFrame& frame, double rated, PolicyShieldInput& input) noexcept {
    const auto& v = frame.values;
    if (frame.missingMask & ((7ULL << 18) | (0xffffffULL << 24))) return false;
    // 启用调压或均衡时不能拿缺测槽里的零值计算方向。
    if (!(v[42] >= 0 && v[43] >= 0) || !std::isfinite(v[42]) || !std::isfinite(v[43]) ||
        (v[30] && (frame.missingMask & (7ULL << 12))) ||
        (v[31] && (frame.missingMask & (7ULL << 7)))) return false;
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
        if (!demand.enabled) {
            demand.target = {};
        } else if (i >= 2) {
            for (auto& phase : demand.target) phase.kw = v[42+i] / 3.0;
        }
    }
    const double meanLoad = (double(v[7]) + v[8] + v[9]) / 3.0;
    for (unsigned phase = 0; phase < 3; ++phase) {
        // 与教师一致，230 V 上下各留 5 V 死区，超出部分按 1 kW/V 换算。高压充电，低压放电。
        if (input.demands[0].enabled) {
            if (!std::isfinite(v[12 + phase])) return false;
            const double delta = v[12 + phase] - 230.0;
            const double kw = std::max(0.0, std::abs(delta) - 5.0);
            input.demands[0].target[phase].kw = std::copysign(std::min<double>(kw, v[42]), delta);
        }
        // 轻载相充电，重载相放电。各相分别限幅，不再均分。
        if (input.demands[1].enabled) {
            if (!std::isfinite(meanLoad)) return false;
            const double kw = meanLoad - v[7 + phase];
            input.demands[1].target[phase].kw = std::copysign(std::min<double>(std::abs(kw), v[43]), kw);
        }
    }
    return true;
}

} // namespace edge_gateway
