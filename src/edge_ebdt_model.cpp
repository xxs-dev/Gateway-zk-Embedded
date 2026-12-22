#include "edge_gateway/edge_ebdt_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace edge_gateway {
namespace {

using Byte = unsigned char;
constexpr std::uint16_t kLeaf = 0xffff;

std::uint16_t read16(const Byte* bytes) noexcept {
    return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8));
}

std::uint32_t read32(const Byte* bytes) noexcept {
    return read16(bytes) | (static_cast<std::uint32_t>(read16(bytes + 2)) << 16);
}

float readFloat(const Byte* bytes) noexcept {
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559, "需要 IEEE 754 单精度");
    const auto bits = read32(bytes);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::uint32_t payloadCrc32(const Byte* bytes, std::size_t size) noexcept {
    std::uint32_t crc = 0xffffffffu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
        }
    }
    return ~crc;
}

} // namespace

EbdtLoadError EbdtModel::loadFromBytes(const void* bytes, std::size_t size) noexcept {
    using Error = EbdtLoadError;
    version_ = 0;
    if (!bytes || size < kEbdtHeaderBytes) return Error::BadSize;
    const auto* header = static_cast<const Byte*>(bytes);
    if (std::memcmp(header, "GWEBDT01", 8) != 0) return Error::BadMagic;
    if (read32(header + 8) != 1) return Error::BadFormatVersion;
    const auto version = read32(header + 12);
    if (!version) return Error::BadModelVersion;
    schema_ = read32(header + 16);
    if (schema_ != kPolicySchemaHash && schema_ != kPolicySchemaV2) return Error::BadSchema;
    width_ = schema_ == kPolicySchemaV2 ? 63 : kPolicyFeatureCount;
    if (read16(header + 20) != width_ || read16(header + 22) != kPolicyOutputCount)
        return Error::BadDimensions;
    treeCount_ = read32(header + 24);
    nodeCount_ = read32(header + 28);
    if (!treeCount_ || treeCount_ > kEbdtMaxTrees || nodeCount_ < treeCount_ || nodeCount_ > kEbdtMaxNodes)
        return Error::BadCounts;
    if (read32(header + 32) != static_cast<std::uint32_t>(PolicySignConvention::PositiveCharge))
        return Error::BadSign;

    // 先限制数量再计算长度，拒绝截断和尾随数据，不依赖输入缓冲区的对齐方式。
    const auto payloadSize = treeCount_ * sizeof(Tree) + nodeCount_ * sizeof(Node);
    if (size != kEbdtHeaderBytes + payloadSize) return Error::BadSize;
    const Byte* cursor = header + kEbdtHeaderBytes;
    if (payloadCrc32(cursor, payloadSize) != read32(header + 36)) return Error::BadCrc;
    for (std::size_t i = 0; i < 8; ++i) {
        const float score = readFloat(header + 40 + i * 4);
        if (!std::isfinite(score)) return Error::NonFinite;
        if (i < baseScores_.size()) baseScores_[i] = score;
    }
    for (std::size_t i = 72; i < kEbdtHeaderBytes; ++i) {
        if (header[i]) return Error::BadReserved;
    }
    for (std::size_t i = 0; i < treeCount_; ++i, cursor += sizeof(Tree)) {
        Tree& tree = trees_[i];
        tree = {read32(cursor), read16(cursor + 4), read16(cursor + 6)};
        if (tree.root >= nodeCount_) return Error::BadNode;
        if (tree.output >= kPolicyOutputCount) return Error::BadOutput;
        if (tree.maxDepth > kEbdtMaxDepth) return Error::BadDepth;
    }
    for (std::size_t i = 0; i < nodeCount_; ++i, cursor += sizeof(Node)) {
        Node& node = nodes_[i];
        node = {read16(cursor), read16(cursor + 2), read32(cursor + 4),
                read32(cursor + 8), readFloat(cursor + 12)};
        if (!std::isfinite(node.value)) return Error::NonFinite;
        if (node.flags > 1) return Error::BadFlags;
        if (node.feature == kLeaf) {
            // 叶子没有子节点，两个下标位必须清零。
            if (node.left || node.right) return Error::BadNode;
        } else {
            if (node.feature >= width_) return Error::BadFeature;
            if (node.left >= nodeCount_ || node.right >= nodeCount_) return Error::BadNode;
        }
    }
    const auto error = validateForest();
    if (error == Error::None) version_ = version;
    return error;
}

EbdtLoadError EbdtModel::validateForest() const noexcept {
    // 每个节点只能归一棵树的一条路径所有，遍历全部分支，连推理时走不到的环也要拒绝。
    std::array<Byte, (kEbdtMaxNodes + 7) / 8> visited{};
    std::size_t visitedCount = 0;
    std::array<double, kPolicyOutputCount> lower{}, upper{};
    std::copy(baseScores_.begin(), baseScores_.end(), lower.begin());
    upper = lower;
    for (std::size_t i = 0; i < treeCount_; ++i) {
        const auto& tree = trees_[i];
        struct Step { std::uint32_t index; unsigned depth; };
        // 根深度为零，每深入一层最多多存一个待访问的兄弟节点。
        Step pending[kEbdtMaxDepth + 1] = {{tree.root, 0}};
        unsigned count = 1;
        float minimum = std::numeric_limits<float>::max();
        float maximum = -minimum;
        while (count) {
            const Step step = pending[--count];
            auto& byte = visited[step.index / 8];
            const auto bit = static_cast<Byte>(1u << (step.index % 8));
            if (byte & bit) return EbdtLoadError::RepeatedNode;
            byte |= bit;
            ++visitedCount;
            const auto& node = nodes_[step.index];
            if (node.feature == kLeaf) {
                minimum = std::min(minimum, node.value);
                maximum = std::max(maximum, node.value);
            } else {
                if (step.depth >= tree.maxDepth) return EbdtLoadError::BadDepth;
                pending[count++] = {node.right, step.depth + 1};
                pending[count++] = {node.left, step.depth + 1};
            }
        }
        // 用每棵树的叶值范围检查累加上限，防止有限权重相加后超出单精度范围。
        lower[tree.output] += minimum;
        upper[tree.output] += maximum;
        if (lower[tree.output] < -std::numeric_limits<float>::max() ||
            upper[tree.output] > std::numeric_limits<float>::max()) return EbdtLoadError::ScoreOverflow;
    }
    if (schema_ == kPolicySchemaV2) {
        for (int i=3; i<6; ++i)
            if (lower[i] < -1e-5 || upper[i] > 1e-5) return EbdtLoadError::BadOutput;
    }
    return visitedCount == nodeCount_ ? EbdtLoadError::None : EbdtLoadError::UnreachableNode;
}

template<class Frame>
bool EbdtModel::traverse(const Frame& frame, RawScores& output) const noexcept {
    output = {};
    if (!version_ || frame.values.size() != width_ || frame.signConvention != PolicySignConvention::PositiveCharge ||
        (frame.missingMask >> width_)) return false;
    for (float value : frame.values) {
        if (!std::isfinite(value)) return false;
    }
    auto& scores = output.values;
    std::copy(baseScores_.begin(), baseScores_.end(), scores.begin());
    for (std::size_t i = 0; i < treeCount_; ++i) {
        const auto& tree = trees_[i];
        auto index = tree.root;
        for (unsigned depth = 0; ; ++depth) {
            if (index >= nodeCount_ || tree.output >= scores.size()) return false;
            const auto& node = nodes_[index];
            if (node.feature == kLeaf) {
                scores[tree.output] += node.value;
                break;
            }
            if (node.feature >= width_ || depth >= tree.maxDepth) return false;
            const bool missing = (frame.missingMask >> node.feature) & 1u;
            const bool left = missing ? (node.flags & 1u) : frame.values[node.feature] <= node.value;
            index = left ? node.left : node.right;
        }
    }
    return true;
}

bool validScores(const RawScores& scores) noexcept {
    const auto& y = scores.values;
    for (int i=0;i<3;++i)
        if (!(std::abs(y[i])<=1.00001 && std::abs(y[i+3])<=1e-5)) return false;
    return y[6]>=-1e-5 && y[6]<=1.00001;
}

bool EbdtModel::infer(const PolicyFrameV2& frame, RawScores& output) const noexcept {
    if (traverse(frame,output) && validScores(output)) return true;
    output = {};
    return false;
}

bool EbdtModel::infer(const PolicyFeatureFrame& frame, PolicyActionProposal& output) const noexcept {
    output = {};
    RawScores raw{};
    if (!traverse(frame,raw)) return false;
    const auto& scores = raw.values;
    for (std::size_t i = 0; i < 3; ++i) {
        output.p[i].kw = scores[i];
        output.qKvar[i] = scores[i + 3];
    }
    output.confidence = scores[6];
    output.signConvention = PolicySignConvention::PositiveCharge;
    return true;
}

} // namespace edge_gateway
