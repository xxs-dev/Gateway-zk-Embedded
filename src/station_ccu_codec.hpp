#pragma once
#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>
namespace edge_gateway::ccu_detail {
inline void require(bool v) {
    if (!v)
        throw std::runtime_error("CCU ledger validation failed");
}
inline std::uint64_t number(const std::string &s) {
    std::uint64_t v = 0;
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    require(r.ec == std::errc() && r.ptr == s.data() + s.size() && std::to_string(v) == s);
    return v;
}
// Length framing keeps audit digests and SBO bindings unambiguous even for empty fields.
inline std::string pack(const std::vector<std::string> &fields) {
    std::string s;
    for (const auto &f : fields) {
        s += std::to_string(f.size());
        s += ':';
        s += f;
    }
    return s;
}
inline std::vector<std::string> unpack(const std::string &s) {
    std::vector<std::string> r;
    for (std::size_t i = 0; i < s.size();) {
        auto j = s.find(':', i);
        require(j != s.npos);
        auto n = number(s.substr(i, j - i));
        i = j + 1;
        require(n <= s.size() - i);
        r.push_back(s.substr(i, n));
        i += n;
    }
    return r;
}
inline bool identifier(const std::string &s) {
    if (s.empty() || s.size() > 128)
        return false;
    for (unsigned char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
              c == '_' || c == '.'))
            return false;
    return s != "." && s != "..";
}
} // namespace edge_gateway::ccu_detail
