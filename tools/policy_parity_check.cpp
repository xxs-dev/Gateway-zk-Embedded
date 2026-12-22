#include "edge_gateway/edge_policy_model_store.hpp"
#include "edge_gateway/json_value.hpp"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace edge_gateway;
namespace {
std::string read(const char* path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error(path);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

struct Metrics {
    double cost = 0;
    double peakKw = 0;
    double spreadKw = 0;

    void add(const PolicyActionProposal& action, const PolicyFeatureFrame& frame, double price, double hours) {
        double total = 0, grid[3];
        for (unsigned i = 0; i < 3; ++i) {
            grid[i] = frame.values[7+i] + action.p[i].kw;
            total += grid[i];
        }
        cost += total * price * hours;
        peakKw = std::max(peakKw, total);
        spreadKw += *std::max_element(grid, grid+3) - *std::min_element(grid, grid+3);
    }
};

struct Replay {
    EbdtModel model;
    EdgePolicyShield shield;
    unsigned rows = 0, clipped = 0, inversions = 0, degraded = 0, compared = 0, limitsMissing = 0;
    double maxError = 0, maxClip = 0, maxDelta = 0;
    Metrics rule, policy;

    void run(const PolicyVector& vector, bool golden, const PolicyActionProposal& baseline,
             double rated, double price, double hours) {
        PolicyShieldInput input{};
        const auto& frame = vector.frame;
        if (!model.infer(frame, input.model)) throw std::runtime_error("推理失败");
        ++rows;
        if (golden) maxError = std::max(maxError, policyError(input.model, vector));
        input.baseline = baseline;
        if (!policyLimits(frame, rated, input) || (!golden && (frame.missingMask & (7ULL << 7)))) {
            ++limitsMissing;
            if (!golden) throw std::runtime_error("历史快照缺少边界或负荷");
            return;
        }
        const auto result = shield.apply(input);
        if (result.reason == PolicyFallbackReason::InvalidLimits) {
            ++limitsMissing;
            if (!golden) throw std::runtime_error("历史快照边界无效");
            return;
        }
        ++compared;
        if (result.reason != PolicyFallbackReason::None) ++degraded;
        if (result.maxModelClip > 1e-8) ++clipped;
        maxClip = std::max(maxClip, result.maxModelClip);
        if (!golden) {
            rule.add(baseline, frame, price, hours);
            policy.add(result.action, frame, price, hours);
            for (unsigned i = 0; i < 3; ++i)
                maxDelta = std::max(maxDelta, std::abs(baseline.p[i].kw - result.action.p[i].kw));
        }
        // 移除低优先级需求，再用反向极值探测已锁定的保底边界。无解时只比较实际可达值。
        for (unsigned index = 0; index < input.demands.size(); ++index) {
            const auto& demand = input.demands[index];
            if (!demand.enabled) continue;
            auto probe = input;
            for (unsigned j = 0; j < probe.demands.size(); ++j) {
                auto& other = probe.demands[j];
                if (other.rank > demand.rank || (other.rank == demand.rank && j > index)) other.enabled = false;
            }
            // S1 和 S2 每相方向可能不同，A 相也可能恰好没有需求。
            probe.model.confidence = 1;
            for (unsigned i = 0; i < 3; ++i)
                probe.model.p[i].kw = -std::copysign(rated, demand.target[i].kw);
            const auto locked = EdgePolicyShield().apply(probe);
            for (unsigned i = 0; i < 3; ++i) {
                if (!demand.target[i].kw) continue;
                const int direction = demand.target[i].kw > 0 ? 1 : -1;
                if (direction * (locked.action.p[i].kw - result.action.p[i].kw) > 1e-5) ++inversions;
            }
        }
    }
    void jsonRows(const std::string& text) {
        const auto doc = json::JsonParser(text, 10).parse();
        const auto schema=checkPolicySchema(doc);
        if (model.schema()!=schema) throw std::runtime_error("模型与向量合同不符");
        const bool golden = doc.find("vectors") != nullptr;
        for (const auto& row : policyField(doc, golden ? "vectors" : "snapshots").asArray().values) {
            const auto vector = parsePolicyVector(*row, golden, schema);
            if (schema==kPolicySchemaV2) {
                RawScores scores{};
                if (!golden || !model.infer(vector.universal,scores)) throw std::runtime_error("无量纲向量错误");
                ++rows;
                maxError=std::max(maxError,policyError(scores,vector));
                continue;
            }
            PolicyActionProposal base{};
            base.signConvention = PolicySignConvention::PositiveCharge;
            double price = 0, hours = 0;
            double rated = std::max(vector.frame.values[19], vector.frame.values[20]);
            if (!golden) {
                const auto& values = policyField(*row, "baseline").asArray().values;
                if (values.size() != 6) throw std::runtime_error("规则基线必须为三相有功、三相无功");
                for (unsigned i = 0; i < 3; ++i) {
                    base.p[i].kw = values[i]->asNumber();
                    base.qKvar[i] = values[i+3]->asNumber();
                }
                rated = policyField(*row, "ratedKw").asNumber();
                price = policyField(*row, "price").asNumber();
                hours = policyField(*row, "seconds").asNumber() / 3600;
                if (!(hours > 0)) throw std::runtime_error("快照时长必须大于零");
            }
            run(vector, golden, base, rated, price, hours);
        }
    }
    void csvRows(const std::string& text) {
        std::istringstream stream(text);
        std::string line;
        while (std::getline(stream, line)) {
            if (line.empty() || (!rows && line.find("hourSin,") == 0)) continue;
            std::istringstream fields(line);
            auto number = [&] {
                std::string value;
                std::getline(fields, value, ',');
                std::size_t used = 0;
                const auto parsed = std::stod(value, &used);
                if (value.find_first_not_of(" \r", used) != std::string::npos || !std::isfinite(parsed))
                    throw std::runtime_error("CSV 数值无效");
                return parsed;
            };
            PolicyVector vector{};
            PolicyActionProposal base{};
            base.signConvention = vector.frame.signConvention = PolicySignConvention::PositiveCharge;
            for (auto& feature : vector.frame.values) feature = static_cast<float>(number());
            for (unsigned i = 0; i < 48; ++i) {
                const double valid = number();
                if (valid == 0) vector.frame.missingMask |= 1ULL << i;
                else if (valid != 1) throw std::runtime_error("CSV 有效标志必须是 0 或 1");
            }
            for (auto& p : base.p) p.kw = number();
            for (auto& q : base.qKvar) q = number();
            const auto rated = number(), price = number(), seconds = number();
            if (seconds <= 0 || !fields.eof()) throw std::runtime_error("CSV 列数或时长错误");
            run(vector, false, base, rated, price, seconds / 3600);
        }
    }
};
}

int main(int argc, char** argv) try {
    if (argc != 3) throw std::runtime_error("PolicyParityCheck model.ebdt golden_vectors.json|snapshots.json|snapshots.csv");
    Replay replay;
    const auto binary = read(argv[1]);
    if (replay.model.loadFromBytes(binary.data(), binary.size()) != EbdtLoadError::None)
        throw std::runtime_error("模型格式错误");
    const auto rows = read(argv[2]);
    const std::string path(argv[2]);
    if (path.size() > 4 && path.substr(path.size()-4) == ".csv") replay.csvRows(rows);
    else replay.jsonRows(rows);
    if (!replay.rows) throw std::runtime_error("样本为空");
    std::cout << std::setprecision(10) << "rows=" << replay.rows << " maxError=" << replay.maxError
              << " priorityInversions=" << replay.inversions << " safetyClips=" << replay.clipped
              << " clipRate=" << double(replay.clipped)/std::max(1u, replay.compared)
              << " maxClip=" << replay.maxClip << " degraded=" << replay.degraded
              << " invalidLimits=" << replay.limitsMissing << " maxRuleDeltaKw=" << replay.maxDelta
              << " savings=" << replay.rule.cost - replay.policy.cost
              << " rulePeakKw=" << replay.rule.peakKw << " policyPeakKw=" << replay.policy.peakKw
              << " ruleSpreadKw=" << replay.rule.spreadKw/replay.rows
              << " policySpreadKw=" << replay.policy.spreadKw/replay.rows << '\n';
    return replay.inversions || replay.maxError > 1e-5 ? 1 : 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 2;
}
