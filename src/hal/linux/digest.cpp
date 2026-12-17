#include "digest.hpp"

#include <array>
#include <cstddef>
#include <cstdint>


namespace edge_gateway::hal::linux_detail {
namespace {

// 压缩算法沿用仓库 ota_query_sha256.hpp，输出按字节查表，避免全局区域设置改变锁名或记录。
class Sha256 {
public:
    void update(const std::string& bytes) {
        for (unsigned char byte : bytes) {
            block_[used_++] = byte;
            bits_ += 8;
            if (used_ == block_.size()) { transform(); used_ = 0; }
        }
    }

    std::string finishHex() {
        const auto length = bits_;
        block_[used_++] = 0x80;
        if (used_ > 56) {
            while (used_ < 64) block_[used_++] = 0;
            transform(); used_ = 0;
        }
        while (used_ < 56) block_[used_++] = 0;
        for (int shift = 56; shift >= 0; shift -= 8)
            block_[used_++] = static_cast<std::uint8_t>(length >> shift);
        transform();
        constexpr char hex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (auto word : state_) {
            for (int shift = 24; shift >= 0; shift -= 8) {
                const auto byte = static_cast<std::uint8_t>(word >> shift);
                out += hex[byte >> 4];
                out += hex[byte & 15];
            }
        }
        return out;
    }

private:
    static std::uint32_t rotate(std::uint32_t value, unsigned shift) {
        return (value >> shift) | (value << (32 - shift));
    }
    void transform() {
        static const std::uint32_t k[64] = {
            0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
            0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
            0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,
            0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,0x983e5152U,0xa831c66dU,0xb00327c8U,
            0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,0x27b70a85U,0x2e1b2138U,
            0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,0xa2bfe8a1U,0xa81a664bU,
            0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,0x19a4c116U,0x1e376c08U,
            0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,0x748f82eeU,0x78a5636fU,
            0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U
        };
        std::uint32_t w[64]{};
        for (int i = 0; i < 16; ++i) {
            const auto n = static_cast<std::size_t>(i * 4);
            w[i] = (static_cast<std::uint32_t>(block_[n]) << 24) |
                (static_cast<std::uint32_t>(block_[n + 1]) << 16) |
                (static_cast<std::uint32_t>(block_[n + 2]) << 8) | block_[n + 3];
        }
        for (int i = 16; i < 64; ++i) {
            const auto s0 = rotate(w[i - 15], 7) ^ rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const auto s1 = rotate(w[i - 2], 17) ^ rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto a=state_[0], b=state_[1], c=state_[2], d=state_[3];
        auto e=state_[4], f=state_[5], g=state_[6], h=state_[7];
        for (int i = 0; i < 64; ++i) {
            const auto s1=rotate(e,6)^rotate(e,11)^rotate(e,25);
            const auto t1=h+s1+((e&f)^(~e&g))+k[i]+w[i];
            const auto s0=rotate(a,2)^rotate(a,13)^rotate(a,22);
            const auto t2=s0+((a&b)^(a&c)^(b&c));
            h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        state_[0]+=a; state_[1]+=b; state_[2]+=c; state_[3]+=d;
        state_[4]+=e; state_[5]+=f; state_[6]+=g; state_[7]+=h;
    }
    std::array<std::uint32_t,8> state_{{0x6a09e667U,0xbb67ae85U,0x3c6ef372U,0xa54ff53aU,
        0x510e527fU,0x9b05688cU,0x1f83d9abU,0x5be0cd19U}};
    std::array<std::uint8_t,64> block_{};
    std::size_t used_ = 0;
    std::uint64_t bits_ = 0;
};

}

std::string sha256Hex(const std::string& bytes) {
    Sha256 digest;
    digest.update(bytes);
    return digest.finishHex();
}

}
