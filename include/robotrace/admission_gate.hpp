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

// 判定输入与来源标记。
//
// 数值字段默认 0，但**来源标记默认全部 false（未测）**：即使调用方把数字填成看似
// 合理的值，只要没有显式声明「这是测得的」，evaluate() 就保持 InsufficientEvidence。
// 这样 CSV / 整帧总延迟等路径的占位 0、1.00/1.00 就不会冒充实测或抢占/缓存证据。
struct WindowStats {
    std::uint64_t samples{};
    std::uint64_t ringbuf_drops{};
    double max_clock_skew_ns{};
    std::uint64_t p9999_jitter_ns{};
    std::uint64_t preempt_switches{};
    double baseline_ipc{};
    double stressed_ipc{};

    // 以下来源标记必须由采集方显式置 true；默认 false = 未知/未采集。
    bool jitter_measured{false};      // p9999_jitter_ns 是实测的窗口/调度抖动，不能是整帧总延迟代理
    bool drops_measured{false};       // ringbuf_drops 已采集
    bool clock_skew_measured{false};  // max_clock_skew_ns 已采集
    bool preempt_measured{false};     // preempt_switches 已采集
    bool ipc_measured{false};         // baseline_ipc / stressed_ipc 已采集
};

// 判定结果 + 可打印的原因。evaluate() 只返回 Verdict；需要向报告解释「为什么不知道」
// 时用 evaluate_with_reason()。
struct GateDecision {
    Verdict verdict{Verdict::InsufficientEvidence};
    const char* reason{"insufficient evidence"};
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

// IPC 掉到基线 65% 以下才视为「显著下降」；零抢占 + 显著下降 → 缓存/带宽污染候选。
inline constexpr double kIpcDropRatio = 0.65;

// 判定规则（对应规划文档 §06 第 2 步「隔离演示与实测、缺值保留未知、不硬归因」）：
//
//   1. 样本不足 / 已测丢包>0 / 已测对时误差>10us → InsufficientEvidence；
//   2. 来源不完整（jitter / drops / skew / preempt / ipc 任一项未测）→ InsufficientEvidence；
//   3. 已测尾抖动 <= 50us → RefutedNominal（尾延迟在 nominal 阈值内）；
//   4. 已测抢占>0 且 IPC 未显著下降 → ConfirmedSchedulerPreemption；
//   5. 已测零抢占且 IPC 显著下降（< 基线 65%）→ ConfirmedCacheContention；
//   6. 抢占>0 且 IPC 同时显著下降（混杂），或尾延迟超阈值但两者都不支持归因 → InsufficientEvidence。
//
// 任何一条结论都要求完整来源；只有整帧总延迟、没有真正的抖动/抢占/IPC 时不做归因。
inline GateDecision evaluate_with_reason(const WindowStats& w, std::uint64_t min_samples = kMinSamplesForP9999) {
    if (w.samples < min_samples) {
        return {Verdict::InsufficientEvidence, "too few samples for target quantile"};
    }
    if (w.drops_measured && w.ringbuf_drops > 0) {
        return {Verdict::InsufficientEvidence, "ringbuf drops > 0: event set is incomplete"};
    }
    if (w.clock_skew_measured && w.max_clock_skew_ns > 10000.0) {
        return {Verdict::InsufficientEvidence, "clock skew > 10us: timestamps are not comparable"};
    }
    if (!w.jitter_measured) {
        return {Verdict::InsufficientEvidence,
                "jitter not measured: total frame latency cannot stand in for scheduling jitter"};
    }
    if (!w.drops_measured) {
        return {Verdict::InsufficientEvidence, "ringbuf drops not measured"};
    }
    if (!w.clock_skew_measured) {
        return {Verdict::InsufficientEvidence, "clock skew not measured"};
    }
    if (!w.preempt_measured) {
        return {Verdict::InsufficientEvidence, "preemption count not measured"};
    }
    if (!w.ipc_measured) {
        return {Verdict::InsufficientEvidence, "IPC not measured"};
    }
    if (w.p9999_jitter_ns <= 50000) {
        return {Verdict::RefutedNominal, "measured tail jitter <= 50us: nominal"};
    }

    const bool ipc_dropped = w.baseline_ipc > 0.0 && w.stressed_ipc < w.baseline_ipc * kIpcDropRatio;
    if (w.preempt_switches > 0) {
        if (ipc_dropped) {
            return {Verdict::InsufficientEvidence,
                    "mixed: preemption > 0 and IPC dropped below 65% of baseline"};
        }
        return {Verdict::ConfirmedSchedulerPreemption, "preemption > 0 with IPC not dropped"};
    }
    if (ipc_dropped) {
        return {Verdict::ConfirmedCacheContention,
                "zero preemption with IPC dropped below 65% of baseline"};
    }
    return {Verdict::InsufficientEvidence,
            "tail > 50us but neither preemption nor IPC drop supports a cause"};
}

inline Verdict evaluate(const WindowStats& w, std::uint64_t min_samples = kMinSamplesForP9999) {
    return evaluate_with_reason(w, min_samples).verdict;
}

}  // namespace robotrace
