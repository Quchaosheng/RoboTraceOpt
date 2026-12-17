#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "robotrace/admission_gate.hpp"
#include "robotrace/causal_dag.hpp"
#include "robotrace/clock_regress.hpp"
#include "robotrace/event.hpp"
#include "robotrace/histogram.hpp"
#include "robotrace/trace_json.hpp"

namespace {

int g_pass = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("[FAIL] %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

#define PASS(name)                    \
    do {                              \
        std::printf("[PASS] %s\n", name); \
        ++g_pass;                     \
    } while (0)

using namespace robotrace;

// 完整来源：所有数值都显式声明为「测得的」。默认构造的 WindowStats 全部未测。
WindowStats fully_measured() {
    WindowStats w;
    w.jitter_measured = true;
    w.drops_measured = true;
    w.clock_skew_measured = true;
    w.preempt_measured = true;
    w.ipc_measured = true;
    return w;
}

// 一个「已测抢占、IPC 未下降」的完整来源样本，作为其它分支的基线。
WindowStats preempt_measured_case() {
    WindowStats w = fully_measured();
    w.samples = kMinSamplesForP9999;
    w.p9999_jitter_ns = 100000;
    w.preempt_switches = 2;
    w.baseline_ipc = 4.0;
    w.stressed_ipc = 4.0;
    return w;
}

void test_gate() {
    WindowStats ok = preempt_measured_case();
    CHECK(evaluate(ok) == Verdict::SuspectedSchedulerPreemption);  // 只有信号，没有干预/重复实验
    PASS("gate: scheduler preemption stays suspected without causal verification");

    WindowStats cache = ok;
    cache.preempt_switches = 0;
    cache.stressed_ipc = 4.0 * 0.5;
    CHECK(evaluate(cache) == Verdict::SuspectedCacheContention);
    PASS("gate: cache contention stays suspected without causal verification");

    // 只有受控干预 + 独立重复实验同时成立，才允许升级为 Confirmed。
    WindowStats confirmed_preempt = ok;
    confirmed_preempt.intervention_tested = true;
    confirmed_preempt.reproduced = true;
    CHECK(evaluate(confirmed_preempt) == Verdict::ConfirmedSchedulerPreemption);
    WindowStats confirmed_cache = cache;
    confirmed_cache.intervention_tested = true;
    confirmed_cache.reproduced = true;
    CHECK(evaluate(confirmed_cache) == Verdict::ConfirmedCacheContention);
    WindowStats only_intervention = cache;
    only_intervention.intervention_tested = true;
    WindowStats only_replication = cache;
    only_replication.reproduced = true;
    CHECK(evaluate(only_intervention) == Verdict::SuspectedCacheContention);
    CHECK(evaluate(only_replication) == Verdict::SuspectedCacheContention);
    CHECK(std::string(verdict_level(Verdict::ObservedTailLatency)) == "Observed");
    CHECK(std::string(verdict_level(Verdict::SuspectedCacheContention)) == "Suspected");
    CHECK(std::string(verdict_level(Verdict::ConfirmedCacheContention)) == "Confirmed");
    PASS("gate: Confirmed requires both controlled intervention and replication");

    // 应用层回调排队：测得 queue wait > 50us 且抢占/IPC 无异常 → SuspectedApplicationQueueing；
    // 只有受控干预 + 重复实验才允许升级 Confirmed；未采集排队等待时不能把排队当候选。
    WindowStats queueing = ok;
    queueing.preempt_switches = 0;
    queueing.callback_wait_measured = true;
    queueing.callback_queue_wait_ns = 100000;
    CHECK(evaluate(queueing) == Verdict::SuspectedApplicationQueueing);
    WindowStats confirmed_queueing = queueing;
    confirmed_queueing.intervention_tested = true;
    confirmed_queueing.reproduced = true;
    CHECK(evaluate(confirmed_queueing) == Verdict::ConfirmedApplicationQueueing);
    WindowStats queue_not_measured = queueing;
    queue_not_measured.callback_wait_measured = false;
    CHECK(evaluate(queue_not_measured) == Verdict::ObservedTailLatency);
    PASS("gate: application queue backlog is suspected unless causally verified");

    // 多因素同时存在：抢占 + IPC 下降 + 回调排队 → 只报 ObservedTailLatency，拒绝单因归因。
    WindowStats multi = cache;
    multi.preempt_switches = 2;
    multi.callback_wait_measured = true;
    multi.callback_queue_wait_ns = 100000;
    const GateDecision md = evaluate_with_reason(multi);
    CHECK(md.verdict == Verdict::ObservedTailLatency);
    CHECK(std::string(md.reason).find("multiple candidate causes") != std::string::npos);
    PASS("gate: multiple candidate causes refuse single-cause attribution");

    WindowStats quiet = ok;
    quiet.p9999_jitter_ns = 50000;
    CHECK(evaluate(quiet) == Verdict::RefutedNominal);
    PASS("gate: refuted at the 50us boundary");

    WindowStats few = ok;
    few.samples = kMinSamplesForP9999 - 1;  // 29955
    CHECK(evaluate(few) == Verdict::InsufficientEvidence);
    WindowStats enough = ok;
    enough.samples = kMinSamplesForP9999;  // 29956
    CHECK(evaluate(enough) == Verdict::SuspectedSchedulerPreemption);
    PASS("gate: kMinSamplesForP9999 boundary 29955/29956");

    WindowStats dropped = ok;
    dropped.ringbuf_drops = 1;
    CHECK(evaluate(dropped) == Verdict::InsufficientEvidence);
    WindowStats skew = ok;
    skew.max_clock_skew_ns = 10000.5;
    CHECK(evaluate(skew) == Verdict::InsufficientEvidence);
    WindowStats skew_ok = ok;
    skew_ok.max_clock_skew_ns = 10000.0;
    CHECK(evaluate(skew_ok) != Verdict::InsufficientEvidence);
    PASS("gate: drops and clock skew force InsufficientEvidence");

    CHECK(kMinSamplesForP9999 == 29956);
    CHECK(std::string(verdict_name(Verdict::RefutedNominal)) == "RefutedNominal");
    PASS("gate: constant and names");
}

void test_provenance() {
    // 数值看起来像「已确认抢占」，但来源标记全默认 false：必须保持未知。
    WindowStats unmarked;
    unmarked.samples = kMinSamplesForP9999;
    unmarked.p9999_jitter_ns = 100000;
    unmarked.preempt_switches = 2;
    unmarked.baseline_ipc = 4.0;
    unmarked.stressed_ipc = 4.0;
    CHECK(evaluate(unmarked) == Verdict::InsufficientEvidence);
    const GateDecision unmarked_d = evaluate_with_reason(unmarked);
    CHECK(unmarked_d.verdict == Verdict::InsufficientEvidence);
    CHECK(std::string(unmarked_d.reason).find("not measured") != std::string::npos);
    PASS("provenance: unmarked numeric fields stay unknown");

    // 五个来源任意缺一个都不得下结论，原因要与缺失项对应。
    const WindowStats full = preempt_measured_case();
    WindowStats no_jitter = full;
    no_jitter.jitter_measured = false;
    WindowStats no_drops = full;
    no_drops.drops_measured = false;
    WindowStats no_skew = full;
    no_skew.clock_skew_measured = false;
    WindowStats no_preempt = full;
    no_preempt.preempt_measured = false;
    WindowStats no_ipc = full;
    no_ipc.ipc_measured = false;
    const WindowStats missing_cases[] = {no_jitter, no_drops, no_skew, no_preempt, no_ipc};
    for (const WindowStats& w : missing_cases) {
        CHECK(evaluate(w) == Verdict::InsufficientEvidence);
        CHECK(std::string(evaluate_with_reason(w).reason).find("not measured") != std::string::npos);
    }
    PASS("provenance: each missing source forces InsufficientEvidence");

    // 整帧总延迟不是调度抖动：jitter 未测时，其它来源齐全也不能下结论。
    WindowStats frame_latency_only = full;
    frame_latency_only.jitter_measured = false;
    const GateDecision fl = evaluate_with_reason(frame_latency_only);
    CHECK(fl.verdict == Verdict::InsufficientEvidence);
    CHECK(std::string(fl.reason).find("jitter not measured") != std::string::npos);
    PASS("provenance: total frame latency cannot stand in for scheduling jitter");

    // 旧逻辑会误判：零抢占 + IPC 正常 + 尾延迟超阈值 → 只能算观察到尾延迟，不能指向某个原因。
    WindowStats unattributed = full;
    unattributed.preempt_switches = 0;
    unattributed.baseline_ipc = 4.0;
    unattributed.stressed_ipc = 4.0;
    const GateDecision un = evaluate_with_reason(unattributed);
    CHECK(un.verdict == Verdict::ObservedTailLatency);
    CHECK(std::string(verdict_level(un.verdict)) == "Observed");
    CHECK(std::string(un.reason).find("neither preemption nor IPC drop") != std::string::npos);
    PASS("provenance: zero preemption + stable IPC is not attributed to preemption");

    // 有抢占且 IPC 也显著下降（混杂）→ 只到 Observed，不能选一个候选原因。
    WindowStats mixed = full;
    mixed.preempt_switches = 2;
    mixed.baseline_ipc = 4.0;
    mixed.stressed_ipc = 2.0;  // 掉到 50%
    const GateDecision mx = evaluate_with_reason(mixed);
    CHECK(mx.verdict == Verdict::ObservedTailLatency);
    CHECK(std::string(mx.reason).find("mixed") != std::string::npos);
    PASS("provenance: mixed preemption + IPC drop stays an observed tail only");

    // 每个结论都要有可打印的原因（供 CLI 报告与排障）。
    WindowStats cache = full;
    cache.preempt_switches = 0;
    cache.stressed_ipc = 2.0;
    WindowStats quiet = full;
    quiet.p9999_jitter_ns = 50000;
    WindowStats few = full;
    few.samples = 1;
    CHECK(std::string(evaluate_with_reason(full).reason).find("preemption > 0") != std::string::npos);
    CHECK(std::string(evaluate_with_reason(cache).reason).find("zero preemption") != std::string::npos);
    CHECK(std::string(evaluate_with_reason(quiet).reason).find("<= 50us") != std::string::npos);
    CHECK(std::string(evaluate_with_reason(few).reason).find("too few samples") != std::string::npos);
    PASS("provenance: every verdict carries an explicit reason");
}

void test_histogram() {
    Histogram<1024> h;
    CHECK(h.count() == 0);
    CHECK(h.max() == 0);
    CHECK(h.quantile(0.5) == 0);
    CHECK(h.quantile(1.0) == 0);
    PASS("histogram: empty yields 0");

    for (std::uint64_t v = 1; v <= 1000; ++v) {
        h.record(v);
    }
    CHECK(h.count() == 1000);
    CHECK(h.max() == 1000);
    CHECK(h.quantile(0.5) == 500);
    CHECK(h.quantile(0.99) == 990);
    CHECK(h.quantile(0.999) == 999);
    CHECK(h.quantile(1.0) == 1000);
    CHECK(h.quantile(0.0) == 1);
    PASS("histogram: exact order statistics on 1..1000");

    h.reset();
    CHECK(h.count() == 0);
    for (std::uint64_t v = 0; v < 10; ++v) {
        h.record(v);
    }
    CHECK(h.count() == 10);
    PASS("histogram: reset");

    Histogram<4> small;
    for (std::uint64_t v = 7; v < 20; ++v) {
        small.record(v);  // 超出容量直接丢弃，不扩容
    }
    CHECK(small.count() == 4);
    CHECK(small.max() == 10);
    PASS("histogram: fixed capacity drops overflow");
}

void test_clock_fit() {
    constexpr std::size_t kN = 1024;
    constexpr double kSlope = 1.0000005;
    constexpr double kIntercept = 123456.0;
    static std::uint64_t raw[kN];
    static std::uint64_t gpu[kN];
    for (std::size_t i = 0; i < kN; ++i) {
        raw[i] = 1'000'000'000ULL + static_cast<std::uint64_t>(i) * 1'000'003ULL;
        gpu[i] = static_cast<std::uint64_t>(std::llround(kSlope * static_cast<double>(raw[i]) + kIntercept));
    }
    const ClockFit f = fit_clock(raw, gpu, kN);
    CHECK(f.ok);
    CHECK(std::fabs(f.slope - kSlope) < 1e-6);
    CHECK(f.max_residual_ns < 1.0);
    PASS("clock: slope recovered within 1e-6");

    CHECK(!fit_clock(raw, gpu, 1).ok);
    CHECK(!fit_clock(raw, gpu, 0).ok);
    std::uint64_t flat_raw[4] = {5, 5, 5, 5};
    std::uint64_t flat_gpu[4] = {1, 2, 3, 4};
    CHECK(!fit_clock(flat_raw, flat_gpu, 4).ok);
    PASS("clock: degenerate inputs rejected");
}

std::vector<Event> make_frame(std::uint32_t fid, std::uint64_t base, int drop_hop, int swap) {
    std::vector<Event> ev;
    for (std::size_t h = 0; h < kHopCount; ++h) {
        if (static_cast<int>(h) == drop_hop) {
            continue;
        }
        std::uint64_t ts = base + h * 1000;
        if (swap >= 0 && static_cast<std::size_t>(swap) == h) {
            ts = base + 5;  // 提前到帧首，破坏 hop 顺序
        }
        ev.push_back(Event{ts, fid, 42, static_cast<std::uint16_t>(h), static_cast<Hop>(h)});
    }
    return ev;
}

void test_gate_derivation() {
    // 样本量阈值必须由"尾部概率 + 置信度"推出来，而不是拍一个常数
    CHECK(min_samples_for(1e-4, 0.95) == 29956);
    CHECK(min_samples_for(1e-2, 0.95) == 299);
    CHECK(min_samples_for(1e-3, 0.95) > min_samples_for(1e-2, 0.95));
    CHECK(min_samples_for(0.0, 0.95) == 0);

    WindowStats small;
    small.samples = 1000;
    small.p9999_jitter_ns = 1000;
    CHECK(evaluate(small) == Verdict::InsufficientEvidence);  // 来源未标 + 样本不足
    small = fully_measured();
    small.samples = 1000;
    small.p9999_jitter_ns = 1000;
    CHECK(evaluate(small) == Verdict::InsufficientEvidence);  // 默认阈值下样本不够
    CHECK(evaluate(small, 1000) == Verdict::RefutedNominal);  // 完整来源 + 自定义阈值 → 尾延迟在 nominal 内
    PASS("gate: sample threshold derived from tail probability and confidence");
}

void test_clock_robust() {
    std::vector<std::uint64_t> raw(200);
    std::vector<std::uint64_t> gpu(200);
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = 1000000000ULL + static_cast<std::uint64_t>(i) * 1000000ULL;
        gpu[i] = raw[i] + ((i % 20 == 7) ? 500000ULL : 0ULL);  // 5% 的点被尖峰打偏 500us
    }
    const ClockFit plain = fit_clock(raw.data(), gpu.data(), raw.size());
    const ClockFit robust = fit_clock_robust(raw.data(), gpu.data(), raw.size());

    CHECK(plain.max_residual_ns > 100000.0);   // 普通最小二乘被尖峰拖歪
    CHECK(robust.outliers_removed > 0);
    CHECK(robust.max_residual_ns < 1.0);
    CHECK(std::fabs(robust.slope - 1.0) < 1e-9);
    CHECK(std::fabs(robust.intercept_ns) < 1.0);
    PASS("clock: robust fit rejects spikes and keeps the slope exact");
}

void test_dag() {
    std::vector<Event> ev = make_frame(7, 1000, -1, -1);
    ev.push_back(Event{9, 7, 42, 1, Hop::CamSof});  // 重复 hop，帧 7 因此不完整
    std::vector<PathResult> p = build_paths(ev);
    CHECK(p.size() == 1);
    CHECK(!p[0].complete);
    PASS("dag: duplicate hop makes the frame incomplete");

    ev = make_frame(7, 1000, -1, -1);
    std::vector<Event> shuffled = {ev[6], ev[2], ev[0], ev[5], ev[1], ev[4], ev[3]};
    std::vector<Event> bad = make_frame(8, 5000, 4, -1);
    shuffled.insert(shuffled.end(), bad.begin(), bad.end());
    std::vector<Event> late = make_frame(9, 9000, -1, 3);
    shuffled.insert(shuffled.end(), late.begin(), late.end());

    p = build_paths(shuffled);
    CHECK(p.size() == 3);
    CHECK(p[0].frame_id == 7);
    CHECK(p[0].complete);
    CHECK(p[0].total_ns == 6000);
    CHECK(p[0].hop_ns[0] == 0);
    CHECK(p[0].hop_ns[1] == 1000);
    CHECK(p[0].hop_ns[6] == 1000);
    std::uint64_t sum = 0;
    for (std::size_t h = 0; h < kHopCount; ++h) {
        sum += p[0].hop_ns[h];
    }
    CHECK(sum == p[0].total_ns);
    PASS("dag: out-of-order events rebuilt into a complete 7-hop path");

    CHECK(p[1].frame_id == 8);
    CHECK(!p[1].complete);
    CHECK(p[1].total_ns == 0);
    PASS("dag: missing hop is incomplete");

    CHECK(p[2].frame_id == 9);
    CHECK(!p[2].complete);
    PASS("dag: non-monotonic timestamps are incomplete");

    CHECK(build_paths({}).empty());
    PASS("dag: empty input");
}

void test_trace() {
    TraceWriter w;
    w.slice("a\"b\\c", 100, 10, 1);
    w.flow_start(100, 1, 7);
    w.flow_finish(110, 2, 7);
    w.slice("line\nbreak", 120, 0, 2);
    const std::string j = w.finish();

    CHECK(j.rfind("{\"traceEvents\":[", 0) == 0);
    CHECK(j.size() > 2 && j.compare(j.size() - 2, 2, "]}") == 0);
    CHECK(j.find("\"ph\":\"X\"") != std::string::npos);
    CHECK(j.find("\"ph\":\"s\"") != std::string::npos);
    CHECK(j.find("\"ph\":\"f\"") != std::string::npos);
    CHECK(j.find("\"bind_id\":7") != std::string::npos);
    CHECK(j.find("\"id\":7") != std::string::npos);
    CHECK(j.find("a\\\"b\\\\c") != std::string::npos);
    CHECK(j.find('\n') == std::string::npos);
    CHECK(j.find("\\u000a") != std::string::npos);
    PASS("trace: prefetto-compatible json, escaping, flows");

    // 计数器与瞬时事件
    TraceWriter rich;
    rich.slice("cam_sof", 100, 5, 0);
    rich.counter("frame_latency_us", 100, 22.5, 0);
    rich.counter("llc_miss_rate", 100, 0.75, 1);
    rich.instant("incomplete_frame", 200, 0);
    const std::string rj = rich.finish();
    CHECK(rj.find("\"ph\":\"C\"") != std::string::npos);
    CHECK(rj.find("\"ph\":\"i\"") != std::string::npos);
    CHECK(rj.find("frame_latency_us\":22.5") != std::string::npos);
    CHECK(rj.find("llc_miss_rate\":0.75") != std::string::npos);
    CHECK(rj.find("incomplete_frame") != std::string::npos);
    // NaN / Inf 不能进 JSON
    TraceWriter bad;
    bad.counter("nan_guard", 1, std::nan(""), 0);
    bad.counter("inf_guard", 1, 1e308 * 10, 0);
    const std::string bj = bad.finish();
    CHECK(bj.find("nan") == std::string::npos || bj.find("\"nan_guard\":0") != std::string::npos);
    CHECK(bj.find("inf") == std::string::npos || bj.find("\"inf_guard\":0") != std::string::npos);
    PASS("trace: counters and instant events, NaN/Inf guarded");

    TraceWriter empty;
    CHECK(empty.finish() == "{\"traceEvents\":[]}");
    PASS("trace: empty writer still closes json");
}

}  // namespace

int main() {
    test_gate();
    test_provenance();
    test_gate_derivation();
    test_histogram();
    test_clock_robust();
    test_clock_fit();
    test_dag();
    test_trace();
    std::printf("ALL PASS (%d checks)\n", g_pass);
    return 0;
}
