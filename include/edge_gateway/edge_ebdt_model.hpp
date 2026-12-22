#pragma once

#include "edge_gateway/edge_policy_types.hpp"

namespace edge_gateway {

// 版本 1 按小端存储。前 72 字节为蓝图字段，末尾 24 字节保留并填零。
// 载荷依次为树表和节点表，CRC32 覆盖整个载荷，不含文件头。
constexpr std::size_t kEbdtHeaderBytes = 96;
constexpr std::size_t kEbdtMaxTrees = 180;
constexpr std::size_t kEbdtMaxNodes = 12000;
constexpr unsigned kEbdtMaxDepth = 8;

constexpr std::uint32_t kPolicySchemaV2 = 0xf87fd180u;
struct PolicyFrameV2 {
    std::array<float,63> values;
    std::uint64_t missingMask;
    PolicySignConvention signConvention;
};
struct RawScores {
    std::array<double,7> values;
};
static_assert(std::is_pod<PolicyFrameV2>::value && std::is_pod<RawScores>::value, "推理不能分配内存");
bool validScores(const RawScores&) noexcept;

enum class EbdtLoadError {
    None, BadSize, BadMagic, BadFormatVersion, BadModelVersion, BadSchema,
    BadDimensions, BadCounts, BadSign, BadCrc, BadReserved, NonFinite,
    BadOutput, BadDepth, BadFeature, BadNode, BadFlags, RepeatedNode,
    UnreachableNode, ScoreOverflow
};

class EbdtModel final : public IPolicyModel {
public:
    // 仅在未上线的槽位加载，自持数据。加载失败即停用该槽，禁止读到半个新模型。
    EbdtLoadError loadFromBytes(const void* bytes, std::size_t size) noexcept;
    bool infer(const PolicyFeatureFrame& frame, PolicyActionProposal& output) const noexcept override;
    bool infer(const PolicyFrameV2&, RawScores&) const noexcept;
    std::uint32_t schema() const noexcept { return version_ ? schema_ : 0; }
    std::uint32_t modelVersion() const noexcept { return version_; }

private:
    struct Tree {
        std::uint32_t root;
        std::uint16_t output;
        std::uint16_t maxDepth;
    };
    struct Node {
        std::uint16_t feature;
        std::uint16_t flags;
        std::uint32_t left;
        std::uint32_t right;
        float value;
    };
    static_assert(sizeof(Tree) == 8 && sizeof(Node) == 16, "模型记录大小错误");

    EbdtLoadError validateForest() const noexcept;

    template<class Frame>
    bool traverse(const Frame&, RawScores&) const noexcept;
    std::uint32_t schema_ = 0;
    unsigned width_ = 0;
    std::uint32_t version_ = 0;
    std::uint32_t treeCount_ = 0;
    std::uint32_t nodeCount_ = 0;
    std::array<float, kPolicyOutputCount> baseScores_{};
    std::array<Tree, kEbdtMaxTrees> trees_{};
    std::array<Node, kEbdtMaxNodes> nodes_{};
};

static_assert(sizeof(EbdtModel) * 2 < 512 * 1024, "两份模型必须小于 512 KiB");

} // namespace edge_gateway
