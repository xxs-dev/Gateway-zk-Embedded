#include "edge_gateway/edge_ebdt_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

using namespace edge_gateway;

namespace {

using Bytes = std::vector<unsigned char>;
using Error = EbdtLoadError;
constexpr std::size_t tree = 96;
constexpr std::size_t node = tree + 8 * 8;
unsigned rejected = 0;

void check(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "模型测试第 %d 行失败\n", line);
        std::exit(1);
    }
}
#define CHECK(condition) check((condition), __LINE__)

void put(Bytes& bytes, std::size_t offset, std::uint32_t value, unsigned width = 4) {
    for (unsigned i = 0; i < width; ++i) bytes.at(offset + i) = static_cast<unsigned char>(value >> (8 * i));
}

void putFloat(Bytes& bytes, std::size_t offset, float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, 4);
    put(bytes, offset, bits);
}

// 修改载荷后重算校验值，确保测试确实进入下标、深度和结构校验。
void seal(Bytes& bytes) {
    std::uint32_t crc = 0xffffffffu;
    for (std::size_t i = tree; i < bytes.size(); ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    put(bytes, 36, ~crc);
}

Bytes header(unsigned trees, unsigned nodes) {
    Bytes bytes(96 + trees * 8 + nodes * 16);
    std::memcpy(bytes.data(), "GWEBDT01", 8);
    put(bytes, 8, 1);
    put(bytes, 12, 42);
    put(bytes, 16, 0xc172b13bu);
    put(bytes, 20, 48, 2);
    put(bytes, 22, 7, 2);
    put(bytes, 24, trees);
    put(bytes, 28, nodes);
    put(bytes, 32, 1);
    return bytes;
}

void leaf(Bytes& bytes, std::size_t offset, float weight) {
    put(bytes, offset, 0xffff, 2);
    putFloat(bytes, offset + 12, weight);
}

Bytes golden() {
    auto bytes = header(8, 10);
    putFloat(bytes, 40, 0.25f);
    putFloat(bytes, 64, 0.8f);
    put(bytes, tree + 6, 1, 2);
    put(bytes, node, 47, 2);
    put(bytes, node + 2, 1, 2);
    put(bytes, node + 4, 1);
    put(bytes, node + 8, 2);
    putFloat(bytes, node + 12, 0.5f);
    leaf(bytes, node + 16, -2.25f);
    leaf(bytes, node + 32, 3.125f);
    const float weights[] = {1, -2, 3, -4, 5, -6, 0.1f};
    for (unsigned i = 0; i < 7; ++i) {
        put(bytes, tree + 8 * (i + 1), i + 3);
        put(bytes, tree + 8 * (i + 1) + 4, i, 2);
        leaf(bytes, node + 16 * (i + 3), weights[i]);
    }
    // 由独立的 zlib.crc32 计算，测试生成器不参与这个合法样本的校验值计算。
    put(bytes, 36, 0x7e285635u);
    return bytes;
}

Bytes chain(unsigned depth) {
    auto bytes = header(1, 2 * depth + 1);
    put(bytes, tree + 6, 8, 2);
    for (unsigned i = 0; i < depth; ++i) {
        put(bytes, 104 + 16 * i + 4, i + 1);
        put(bytes, 104 + 16 * i + 8, depth + 1 + i);
    }
    for (unsigned i = depth; i <= depth * 2; ++i) leaf(bytes, 104 + i * 16, 7);
    seal(bytes);
    return bytes;
}

void reject(EbdtModel& model, Bytes bytes, Error expected) {
    const auto actual = model.loadFromBytes(bytes.data(), bytes.size());
    if (actual != expected) {
        std::fprintf(stderr, "应拒载原因 %d，实际 %d\n", static_cast<int>(expected), static_cast<int>(actual));
        std::exit(1);
    }
    PolicyFeatureFrame frame{};
    frame.signConvention = PolicySignConvention::PositiveCharge;
    PolicyActionProposal action{};
    CHECK(!model.modelVersion() && !model.infer(frame, action));
    ++rejected;
}

void malformed(EbdtModel& model) {
    const auto valid = golden();
    CHECK(model.loadFromBytes(nullptr, valid.size()) == Error::BadSize);
    for (std::size_t i = 0; i < valid.size(); ++i)
        reject(model, Bytes(valid.begin(), valid.begin() + i), Error::BadSize);
    auto bytes = valid;
    bytes.push_back(0);
    reject(model, bytes, Error::BadSize);
    for (std::size_t i = tree; i < valid.size(); ++i) {
        bytes = valid;
        bytes[i] ^= 1;
        reject(model, bytes, Error::BadCrc);
    }
    struct Mutation { std::size_t offset; std::uint32_t value; unsigned width; Error error; };
    const Mutation mutations[] = {
        {0, 0, 1, Error::BadMagic}, {8, 2, 4, Error::BadFormatVersion}, {12, 0, 4, Error::BadModelVersion},
        {16, 0, 4, Error::BadSchema}, {20, 49, 2, Error::BadDimensions}, {22, 8, 2, Error::BadDimensions},
        {24, 0, 4, Error::BadCounts}, {24, 181, 4, Error::BadCounts}, {28, 12001, 4, Error::BadCounts},
        {28, 0xffffffffu, 4, Error::BadCounts}, {32, 2, 4, Error::BadSign}, {32, 0, 4, Error::BadSign},
        {40, 0x7fc00000, 4, Error::NonFinite}, {68, 0xff800000, 4, Error::NonFinite},
        {95, 1, 1, Error::BadReserved}, {tree, 10, 4, Error::BadNode}, {tree + 4, 7, 2, Error::BadOutput},
        {tree + 6, 9, 2, Error::BadDepth}, {tree + 6, 0, 2, Error::BadDepth},
        {tree + 8, 1, 4, Error::RepeatedNode}, {node, 48, 2, Error::BadFeature},
        {node + 2, 2, 2, Error::BadFlags}, {node + 4, 10, 4, Error::BadNode},
        {node + 8, 0xffffffffu, 4, Error::BadNode}, {node + 8, 0, 4, Error::RepeatedNode},
        {node + 4, 2, 4, Error::RepeatedNode}, {node + 20, 10, 4, Error::BadNode},
        {node + 12, 0x7f800000, 4, Error::NonFinite}, {node + 28, 0x7fc00001, 4, Error::NonFinite}
    };
    for (auto change : mutations) {
        bytes = valid;
        put(bytes, change.offset, change.value, change.width);
        seal(bytes);
        reject(model, bytes, change.error);
    }
    bytes = valid;
    put(bytes, 28, 11);
    bytes.resize(bytes.size() + 16);
    leaf(bytes, node + 10 * 16, 1);
    seal(bytes);
    reject(model, bytes, Error::UnreachableNode);
    bytes = valid;
    putFloat(bytes, 40, std::numeric_limits<float>::max());
    putFloat(bytes, node + 44, std::numeric_limits<float>::max());
    seal(bytes);
    reject(model, bytes, Error::ScoreOverflow);
    reject(model, chain(9), Error::BadDepth);
}

} // namespace

int main() {
    static EbdtModel model;
    auto bytes = golden();
    bytes.insert(bytes.begin(), 0);
    CHECK(model.loadFromBytes(bytes.data() + 1, bytes.size() - 1) == Error::None);
    CHECK(model.modelVersion() == 42);
    std::fill(bytes.begin(), bytes.end(), 0);
    const IPolicyModel& policy = model;
    PolicyFeatureFrame frame{};
    frame.signConvention = PolicySignConvention::PositiveCharge;
    PolicyActionProposal action{};
    double error = 0;
    for (float value : {-1.f, 0.5f, 0.51f, 100.f}) {
        for (bool missing : {false, true}) {
            frame.values[47] = value;
            frame.missingMask = missing ? 1ull << 47 : 0;
            CHECK(policy.infer(frame, action) && action.signConvention == frame.signConvention);
            const double expected[] = {missing || value <= 0.5 ? -1.0 : 4.375, -2, 3, -4, 5, -6, 0.9};
            const double actual[] = {action.p[0].kw, action.p[1].kw, action.p[2].kw,
                                     action.qKvar[0], action.qKvar[1], action.qKvar[2], action.confidence};
            for (unsigned i = 0; i < 7; ++i) {
                CHECK(std::isfinite(actual[i]));
                error = std::max(error, std::abs(expected[i] - actual[i]));
            }
        }
    }
    CHECK(error <= 1e-5);
    frame.signConvention = PolicySignConvention::PositiveDischarge;
    CHECK(!policy.infer(frame, action) && action.signConvention != PolicySignConvention::PositiveCharge);
    frame.signConvention = PolicySignConvention::PositiveCharge;
    frame.missingMask = 1ull << 48;
    CHECK(!policy.infer(frame, action));
    frame.missingMask = 0;
    frame.values[0] = std::numeric_limits<float>::infinity();
    CHECK(!policy.infer(frame, action));
    frame.values[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!policy.infer(frame, action));
    malformed(model);
    bytes = chain(8);
    CHECK(model.loadFromBytes(bytes.data(), bytes.size()) == Error::None);
    frame.values[0] = 0;
    CHECK(model.infer(frame, action) && action.p[0].kw == 7);
    std::printf("推理最大误差 %.9g，拒载 %u 个畸形样本及空指针，模型槽 %zu 字节\n",
                error, rejected, sizeof(model));
}
