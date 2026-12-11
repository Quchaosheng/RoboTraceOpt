#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace robotrace {

struct ClockFit {
    double slope{1.0};
    double intercept_ns{0.0};
    double max_residual_ns{0.0};
    std::size_t outliers_removed{0};
    bool ok{false};
};

// gpu_ns ≈ slope * raw_ns + intercept；max_residual_ns 是这个模型的可信上界。
inline ClockFit fit_clock(const std::uint64_t* raw_ns, const std::uint64_t* gpu_ns, std::size_t n) {
    ClockFit fit;
    if (n < 2 || raw_ns == nullptr || gpu_ns == nullptr) {
        return fit;
    }
    // 先中心化再求斜率：1e9 量级的绝对时间戳直接平方会损失有效位。
    double mx = 0.0;
    double my = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        mx += static_cast<double>(raw_ns[i]);
        my += static_cast<double>(gpu_ns[i]);
    }
    mx /= static_cast<double>(n);
    my /= static_cast<double>(n);

    double sxx = 0.0;
    double sxy = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dx = static_cast<double>(raw_ns[i]) - mx;
        const double dy = static_cast<double>(gpu_ns[i]) - my;
        sxx += dx * dx;
        sxy += dx * dy;
    }
    if (!(sxx > 0.0)) {
        return fit;
    }

    fit.slope = sxy / sxx;
    fit.intercept_ns = my - fit.slope * mx;

    double worst = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double pred = fit.slope * static_cast<double>(raw_ns[i]) + fit.intercept_ns;
        worst = std::max(worst, std::fabs(static_cast<double>(gpu_ns[i]) - pred));
    }
    fit.max_residual_ns = worst;
    fit.ok = std::isfinite(fit.slope) && std::isfinite(fit.intercept_ns) && std::isfinite(worst);
    return fit;
}

// 鲁棒版：先 OLS，再按残差剔除离群点重拟合两轮。
// 传感器抖动、偶发中断尖峰不该把钟差斜率带偏——斜率错了，7 跳的时间轴整体就是歪的。
inline ClockFit fit_clock_robust(const std::uint64_t* raw_ns, const std::uint64_t* gpu_ns, std::size_t n,
                                 double sigma_k = 3.0) {
    ClockFit fit = fit_clock(raw_ns, gpu_ns, n);
    if (!fit.ok || n < 8 || sigma_k <= 0.0) return fit;

    std::vector<std::size_t> idx(n);
    for (std::size_t i = 0; i < n; ++i) idx[i] = i;

    std::size_t removed_total = 0;
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<double> res(idx.size());
        double sum = 0.0;
        for (std::size_t k = 0; k < idx.size(); ++k) {
            const double pred = fit.slope * static_cast<double>(raw_ns[idx[k]]) + fit.intercept_ns;
            res[k] = static_cast<double>(gpu_ns[idx[k]]) - pred;
            sum += res[k] * res[k];
        }
        const double rms = std::sqrt(sum / static_cast<double>(idx.size()));
        if (!(rms > 0.0)) break;

        std::vector<std::size_t> keep;
        keep.reserve(idx.size());
        for (std::size_t k = 0; k < idx.size(); ++k) {
            if (std::fabs(res[k]) <= sigma_k * rms) keep.push_back(idx[k]);
        }
        if (keep.size() == idx.size() || keep.size() < 4) break;

        removed_total += idx.size() - keep.size();
        idx.swap(keep);

        std::vector<std::uint64_t> rx(idx.size());
        std::vector<std::uint64_t> gx(idx.size());
        for (std::size_t k = 0; k < idx.size(); ++k) {
            rx[k] = raw_ns[idx[k]];
            gx[k] = gpu_ns[idx[k]];
        }
        fit = fit_clock(rx.data(), gx.data(), rx.size());
        if (!fit.ok) return fit;
    }
    fit.outliers_removed = removed_total;
    return fit;
}

}  // namespace robotrace
