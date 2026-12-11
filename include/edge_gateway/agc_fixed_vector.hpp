#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <stdexcept>
#include <string_view>

namespace edge_gateway {
// The station profile is refused at startup above this commissioned limit. Legacy profiles are unbounded.
inline constexpr std::size_t agcMaxPcs = 32;
template <class T> class AgcFixedVector {
    std::array<T, agcMaxPcs> data_{};
    std::size_t n_ = 0;

  public:
    using value_type = T;
    AgcFixedVector() = default;
    AgcFixedVector(std::size_t n, T value) { assign(n, value); }
    void reserve(std::size_t n) const {
        if (n > data_.size())
            throw std::length_error("station PCS capacity");
    }
    void clear() { n_ = 0; }
    void assign(std::size_t n, T value) {
        reserve(n);
        n_ = n;
        std::fill(begin(), end(), value);
    }
    void push_back(const T &value) {
        reserve(n_ + 1);
        data_[n_++] = value;
    }
    T *begin() { return data_.data(); }
    T *end() { return begin() + n_; }
    const T *begin() const { return data_.data(); }
    const T *end() const { return begin() + n_; }
    std::size_t size() const { return n_; }
    bool empty() const { return !n_; }
    T &operator[](std::size_t i) { return data_[i]; }
    const T &operator[](std::size_t i) const { return data_[i]; }
};
} // namespace edge_gateway
