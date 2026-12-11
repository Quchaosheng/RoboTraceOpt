#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace robotrace {

struct ClockFit {
    double slope{1.0};
    double intercept_ns{0.0};
    double max_residual_ns{0.0};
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

}  // namespace robotrace
