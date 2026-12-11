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

// 95% 置信度下支撑 1-1e-4 分位（P99.99）所需的最小样本量。
inline constexpr std::uint64_t kMinSamplesForP9999 = 29957;

inline Verdict evaluate(const WindowStats& w) {
    if (w.samples < kMinSamplesForP9999 || w.ringbuf_drops > 0 || w.max_clock_skew_ns > 10000.0) {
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
