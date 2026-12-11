#pragma once
#include <cstdint>

namespace robotrace {

enum class Verdict : std::uint8_t {
    ConfirmedCacheContention,
    ConfirmedSchedulerPreemption,
    RefutedNominal,
    InsufficientEvidence
};

inline const char* verdict_name(Verdict v) {
    switch (v) {
        case Verdict::ConfirmedCacheContention:
            return "ConfirmedCacheContention";
        case Verdict::ConfirmedSchedulerPreemption:
            return "ConfirmedSchedulerPreemption";
        case Verdict::RefutedNominal:
            return "RefutedNominal";
        case Verdict::InsufficientEvidence:
            return "InsufficientEvidence";
    }
    return "Unknown";
}

struct WindowStats {
    std::uint64_t samples{};
    std::uint64_t ringbuf_drops{};
    double max_clock_skew_ns{};
    std::uint64_t p9999_jitter_ns{};
    std::uint64_t preempt_switches{};
    double baseline_ipc{};
    double stressed_ipc{};
};

// 估计尾部概率 tail 的分位、置信度 confidence 下所需的最小样本量：
//   需要 P(一次都没落进尾部) = (1-tail)^n <= 1-confidence
// 例如 tail=1e-4、confidence=0.95 → n >= 29956（ceil(ln(0.05)/ln(0.9999))）。
constexpr std::uint64_t min_samples_for(double tail, double confidence) {
    if (tail <= 0.0 || tail >= 1.0 || confidence <= 0.0 || confidence >= 1.0) return 0;
    double miss = 1.0;
    const double target = 1.0 - confidence;
    std::uint64_t n = 0;
    while (miss > target && n < 100000000ULL) {
        miss *= (1.0 - tail);
        ++n;
    }
    return n;
}

// 95% 置信度下支撑 1-1e-4 分位（P99.99）所需的最小样本量。
inline constexpr std::uint64_t kMinSamplesForP9999 = min_samples_for(1e-4, 0.95);
static_assert(kMinSamplesForP9999 == 29956, "分位数样本量推导与文档不一致");

inline Verdict evaluate(const WindowStats& w, std::uint64_t min_samples = kMinSamplesForP9999) {
    if (w.samples < min_samples || w.ringbuf_drops > 0 || w.max_clock_skew_ns > 10000.0) {
        return Verdict::InsufficientEvidence;
    }
    if (w.p9999_jitter_ns <= 50000) {
        return Verdict::RefutedNominal;
    }
    if (w.preempt_switches == 0 && w.stressed_ipc < w.baseline_ipc * 0.65) {
        return Verdict::ConfirmedCacheContention;
    }
    return Verdict::ConfirmedSchedulerPreemption;
}

}  // namespace robotrace
