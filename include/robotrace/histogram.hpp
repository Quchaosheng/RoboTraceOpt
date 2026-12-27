#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace robotrace {

// nearest-rank 分位数在已排序样本中的下标（n > 0）；Histogram 与 DynamicHistogram 共用。
inline std::size_t nearest_rank_index(std::size_t n, double q) {
    const double qc = q < 0.0 ? 0.0 : (q > 1.0 ? 1.0 : q);
    const double rank = std::ceil(qc * static_cast<double>(n));
    return rank <= 1.0 ? 0 : static_cast<std::size_t>(rank) - 1;
}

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
        std::vector<std::uint64_t> tmp(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(n_));
        const std::size_t idx = nearest_rank_index(n_, q);
        std::nth_element(tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(idx), tmp.end());
        return tmp[idx];
    }

    void reset() { n_ = 0; }

 private:
    std::array<std::uint64_t, Capacity> samples_{};
    std::size_t n_{0};
};

// 动态容量版本：供离线报告/长轨迹使用，不丢样本（采集热路径仍用上面的固定容量 Histogram）。
class DynamicHistogram {
 public:
    void record(std::uint64_t v) {
        samples_.push_back(v);
        sorted_ = false;
    }

    std::size_t count() const { return samples_.size(); }

    std::uint64_t max() const {
        return samples_.empty() ? 0 : *std::max_element(samples_.begin(), samples_.end());
    }

    // q∈[0,1]，返回次序统计量；空样本返回 0。与 Histogram 使用同一 nearest-rank 定义。
    // 首次调用后原地排序并复用（mutable），后续分位数/最大值查询不再复制或重排。
    std::uint64_t quantile(double q) const {
        if (samples_.empty()) {
            return 0;
        }
        if (!sorted_) {
            std::sort(samples_.begin(), samples_.end());
            sorted_ = true;
        }
        return samples_[nearest_rank_index(samples_.size(), q)];
    }

    void reset() {
        samples_.clear();
        sorted_ = true;
    }

 private:
    mutable std::vector<std::uint64_t> samples_;
    mutable bool sorted_{true};
};

}  // namespace robotrace
