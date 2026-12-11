#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace robotrace {

// 固定容量：采集热路径上 record 不做任何分配，满了直接丢弃。
template <std::size_t Capacity = 262144>
class Histogram {
 public:
    void record(std::uint64_t v) {
        if (n_ < Capacity) {
            samples_[n_++] = v;
        }
    }

    std::size_t count() const { return n_; }

    std::uint64_t max() const {
        std::uint64_t m = 0;
        for (std::size_t i = 0; i < n_; ++i) {
            m = std::max(m, samples_[i]);
        }
        return m;
    }

    // q∈[0,1]，返回次序统计量；空样本返回 0。
    std::uint64_t quantile(double q) const {
        if (n_ == 0) {
            return 0;
        }
        const double qc = q < 0.0 ? 0.0 : (q > 1.0 ? 1.0 : q);
        std::vector<std::uint64_t> tmp(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(n_));
        const double rank = std::ceil(qc * static_cast<double>(n_));
        const std::size_t idx = rank <= 1.0 ? 0 : static_cast<std::size_t>(rank) - 1;
        std::nth_element(tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(idx), tmp.end());
        return tmp[idx];
    }

    void reset() { n_ = 0; }

 private:
    std::array<std::uint64_t, Capacity> samples_{};
    std::size_t n_{0};
};

}  // namespace robotrace
