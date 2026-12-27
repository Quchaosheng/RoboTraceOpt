#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include "robotrace/admission_gate.hpp"
#include "robotrace/agent_trace.hpp"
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
    w.callback_wait_measured = true;  // 竞争候选（应用排队）已采集，排除它之后再允许单因 Confirmed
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

    // 竞争候选（回调排队）未采集时，即使干预 + 重复都做了，也不能排除它后宣称单因 Confirmed。
    WindowStats confirmed_preempt_without_queue = confirmed_preempt;
    confirmed_preempt_without_queue.callback_wait_measured = false;
    const GateDecision unmeasured_preempt = evaluate_with_reason(confirmed_preempt_without_queue);
    CHECK(unmeasured_preempt.verdict == Verdict::SuspectedSchedulerPreemption);
    CHECK(std::string(unmeasured_preempt.reason).find("callback queue wait was not measured") != std::string::npos);
    WindowStats confirmed_cache_without_queue = confirmed_cache;
    confirmed_cache_without_queue.callback_wait_measured = false;
    const GateDecision unmeasured_cache = evaluate_with_reason(confirmed_cache_without_queue);
    CHECK(unmeasured_cache.verdict == Verdict::SuspectedCacheContention);
    CHECK(std::string(unmeasured_cache.reason).find("callback queue wait was not measured") != std::string::npos);
    PASS("gate: Confirmed requires both controlled intervention/replication AND measured competing queue");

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

    DynamicHistogram dynamic;
    for (std::uint64_t v = 1; v <= 70000; ++v) {
        dynamic.record(v);
    }
    CHECK(dynamic.count() == 70000);
    CHECK(dynamic.max() == 70000);
    CHECK(dynamic.quantile(1.0) == 70000);
    CHECK(dynamic.quantile(0.5) == 35000);
    CHECK(dynamic.quantile(0.9999) == 69993);
    dynamic.record(1);  // 排序缓存后继续写入，分位结果必须反映新样本
    CHECK(dynamic.count() == 70001);
    CHECK(dynamic.quantile(0.5) == 35000);
    CHECK(dynamic.quantile(1.0) == 70000);
    PASS("histogram: dynamic capacity retains >65536 samples");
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

    // 完整性与导出共用同一判定：重复 hop、倒序时间在 PathResult 里都必须是不完整。
    std::vector<Event> sorted = make_frame(11, 1000, -1, -1);
    sort_events(sorted);
    std::vector<PathResult> ok_paths = build_paths_from_sorted(sorted);
    CHECK(ok_paths.size() == 1 && ok_paths[0].complete && ok_paths[0].total_ns == 6000);
    std::vector<Event> duplicate = make_frame(7, 1000, -1, -1);
    duplicate.push_back(Event{9, 7, 42, 1, Hop::CamSof});
    sort_events(duplicate);
    std::vector<PathResult> bad_paths = build_paths_from_sorted(duplicate);
    CHECK(bad_paths.size() == 1 && !bad_paths[0].complete);
    PASS("dag: sorted input and PathResult.complete are the single completeness source");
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

bool parse_agent_text(const std::string& text, std::vector<AgentEvent>& out, std::string& err) {
    std::istringstream in(text);
    return parse_agent_ndjson(in, out, err);
}

std::string agent_line(const std::string& run, const std::string& step, const std::string& action,
                       const std::string& obs, const char* phase, std::uint64_t ts, std::int64_t end = -1,
                       std::int64_t pid = -1, std::int64_t cpu = -1) {
    std::string l = "{\"run_id\":\"" + run + "\",\"step_id\":\"" + step + "\",\"action_id\":\"" + action +
                    "\",\"observation_id\":\"" + obs + "\",\"phase\":\"" + phase + "\",\"ts_ns\":" +
                    std::to_string(ts);
    if (end >= 0) l += ",\"end_ns\":" + std::to_string(end);
    if (pid >= 0) l += ",\"pid\":" + std::to_string(pid);
    if (cpu >= 0) l += ",\"cpu\":" + std::to_string(cpu);
    l += "}";
    return l;
}

void test_agent_trace() {
    // 1. 完整链：输入行乱序，按 run/step + 规范 phase 顺序配对，elapsed 取自真实边界。
    const std::string chain = agent_line("r1", "s1", "a1", "o1", "execute", 400, 700, 42, 3) + "\n" +
                              agent_line("r1", "s1", "a1", "o1", "plan", 100, 200, 42, 3) + "\n" +
                              agent_line("r1", "s1", "a1", "o1", "verify", 900, 1000, 42, 3) + "\n" +
                              agent_line("r1", "s1", "a1", "o1", "validate", 200, 250, 42, 3) + "\n" +
                              agent_line("r1", "s1", "a1", "o1", "observe", 700, 900, 42, 3) + "\n" +
                              agent_line("r1", "s1", "a1", "o1", "dispatch", 250, 400, 42, 3) + "\n";
    {
        std::vector<AgentEvent> events;
        std::string err;
        CHECK(parse_agent_text(chain, events, err));
        CHECK(events.size() == 6);
        std::vector<AgentRunTrace> runs;
        CHECK(build_agent_timeline(events, runs, err));
        CHECK(runs.size() == 1);
        CHECK(runs[0].run_id == "r1");
        CHECK(runs[0].steps.size() == 1);
        const AgentStepTrace& step = runs[0].steps[0];
        CHECK(step.present_count == kAgentPhaseCount);
        for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
            CHECK(step.phases[p].present);
        }
        CHECK(step.phases[static_cast<std::size_t>(AgentPhase::Execute)].ts_ns == 400);
        CHECK(step.phases[static_cast<std::size_t>(AgentPhase::Execute)].end_ns == 700);
        CHECK(step.phases[static_cast<std::size_t>(AgentPhase::Execute)].has_pid);
        CHECK(step.phases[static_cast<std::size_t>(AgentPhase::Execute)].pid == 42);
        CHECK(step.phases[static_cast<std::size_t>(AgentPhase::Execute)].has_cpu);
        CHECK(step.phases[static_cast<std::size_t>(AgentPhase::Execute)].cpu == 3);
        CHECK(step.has_elapsed);
        CHECK(step.elapsed_ns == 900);
        CHECK(runs[0].has_elapsed);
        CHECK(runs[0].elapsed_ns == 900);
        const std::string report = format_agent_report(runs, "inline", events.size());
        CHECK(report.find("present : plan,validate,dispatch,execute,observe,verify") != std::string::npos);
        CHECK(report.find("missing : none") != std::string::npos);
        CHECK(report.find("elapsed_ns: 900 (observed boundary span)") != std::string::npos);
    }
    PASS("agent: full chain from shuffled NDJSON lines (parse + pair + elapsed)");

    // 2. 缺阶段：只列 present/missing，不补 0、不伪造时长；缺失阶段不参与 elapsed。
    const std::string partial =
        agent_line("r1", "s1", "a1", "o1", "plan", 1000, 2000, 9, 1) + "\n" +
        agent_line("r1", "s1", "a1", "o1", "observe", 5000, 6000) + "\n" +
        agent_line("r2", "s1", "a2", "o2", "plan", 7000) + "\n" +
        agent_line("r2", "s1", "a2", "o2", "validate", 8000) + "\n";
    {
        std::vector<AgentEvent> events;
        std::string err;
        CHECK(parse_agent_text(partial, events, err));
        std::vector<AgentRunTrace> runs;
        CHECK(build_agent_timeline(events, runs, err));
        CHECK(runs.size() == 2);
        const AgentStepTrace& s1 = runs[0].steps[0];
        CHECK(s1.present_count == 2);
        CHECK(s1.phases[static_cast<std::size_t>(AgentPhase::Plan)].present);
        CHECK(!s1.phases[static_cast<std::size_t>(AgentPhase::Validate)].present);
        CHECK(!s1.phases[static_cast<std::size_t>(AgentPhase::Dispatch)].present);
        CHECK(!s1.phases[static_cast<std::size_t>(AgentPhase::Execute)].present);
        CHECK(s1.phases[static_cast<std::size_t>(AgentPhase::Observe)].present);
        CHECK(!s1.phases[static_cast<std::size_t>(AgentPhase::Verify)].present);
        CHECK(s1.has_elapsed);
        CHECK(s1.elapsed_ns == 5000);  // max(end_ns)=6000 - min(ts_ns)=1000
        CHECK(s1.phases[static_cast<std::size_t>(AgentPhase::Observe)].has_pid == false);  // 缺省不当实测 0
        const AgentStepTrace& s2 = runs[1].steps[0];
        CHECK(s2.present_count == 2);
        CHECK(!s2.has_elapsed);
        const std::string report = format_agent_report(runs, "inline", events.size());
        CHECK(report.find("present : plan,observe") != std::string::npos);
        CHECK(report.find("missing : validate,dispatch,execute,verify") != std::string::npos);
        CHECK(report.find("missing : dispatch,execute,observe,verify") != std::string::npos);
        const std::string r1_part = report.substr(0, report.find("run r2"));
        CHECK(r1_part.find("phase   : validate") == std::string::npos);  // 缺失阶段没有伪造 phase 行
        CHECK(report.find("phase   : observe ts_ns=5000 end_ns=6000 dur_ns=1000") != std::string::npos);
    }
    PASS("agent: missing phases are explicit and never zero-filled");

    // 3. 缺 end_ns：该阶段 present 但 dur=unknown；没有任何 end 边界时整步 elapsed=unknown。
    {
        const std::string boundary_only =
            agent_line("r", "s", "a", "o", "plan", 100) + "\n" +
            agent_line("r", "s", "a", "o", "validate", 200, 350) + "\n";
        std::vector<AgentEvent> events;
        std::string err;
        CHECK(parse_agent_text(boundary_only, events, err));
        std::vector<AgentRunTrace> runs;
        CHECK(build_agent_timeline(events, runs, err));
        const AgentStepTrace& step = runs[0].steps[0];
        CHECK(step.present_count == 2);
        CHECK(!step.phases[static_cast<std::size_t>(AgentPhase::Plan)].has_end);
        CHECK(step.phases[static_cast<std::size_t>(AgentPhase::Validate)].has_end);
        CHECK(step.has_elapsed);
        CHECK(step.elapsed_ns == 250);  // 350 - 100：只由存在的边界计算
        const std::string report = format_agent_report(runs, "inline", events.size());
        CHECK(report.find("phase   : plan ts_ns=100 end_ns=unknown dur_ns=unknown") != std::string::npos);
        CHECK(report.find("phase   : validate ts_ns=200 end_ns=350 dur_ns=150") != std::string::npos);
        CHECK(report.find("elapsed_ns: 250 (observed boundary span)") != std::string::npos);

        std::vector<AgentRunTrace> start_only;
        std::string err2;
        CHECK(parse_agent_text(partial, events, err2));
        CHECK(build_agent_timeline(events, start_only, err2));
        CHECK(!start_only[1].steps[0].has_elapsed);
        CHECK(!start_only[1].has_elapsed);
        const std::string r2 = format_agent_report(start_only, "inline", events.size());
        CHECK(r2.find("elapsed_ns: unknown (no end boundary observed)") != std::string::npos);

        // 同一时间戳边界（零时长但真实存在）允许；不得与「缺失」混为一谈。
        const std::string equal_ts =
            agent_line("r", "s", "a", "o", "plan", 100, 100) + "\n" +
            agent_line("r", "s", "a", "o", "validate", 100, 150) + "\n";
        CHECK(parse_agent_text(equal_ts, events, err2));
        CHECK(build_agent_timeline(events, start_only, err2));
        CHECK(start_only[0].steps[0].has_elapsed);
        CHECK(start_only[0].steps[0].elapsed_ns == 50);
    }
    PASS("agent: end boundary missing keeps duration/elapsed unknown");

    // 4. 重复同阶段 / 关联 id 冲突 → fail-closed。
    {
        std::vector<AgentEvent> events;
        std::vector<AgentRunTrace> runs;
        std::string err;
        const std::string dup = agent_line("r", "s", "a", "o", "plan", 100, 200) + "\n" +
                                agent_line("r", "s", "a", "o", "plan", 300, 400) + "\n";
        CHECK(parse_agent_text(dup, events, err));
        CHECK(!build_agent_timeline(events, runs, err));
        CHECK(err.find("duplicate phase 'plan'") != std::string::npos);
        const std::string identical_dup = agent_line("r", "s", "a", "o", "plan", 100, 200) + "\n" +
                                          agent_line("r", "s", "a", "o", "plan", 100, 200) + "\n";
        CHECK(parse_agent_text(identical_dup, events, err));
        CHECK(!build_agent_timeline(events, runs, err));
        CHECK(err.find("duplicate phase 'plan'") != std::string::npos);
        const std::string action_conflict = agent_line("r", "s", "a1", "o", "plan", 100, 200) + "\n" +
                                            agent_line("r", "s", "a2", "o", "validate", 200, 300) + "\n";
        CHECK(parse_agent_text(action_conflict, events, err));
        CHECK(!build_agent_timeline(events, runs, err));
        CHECK(err.find("correlation conflict") != std::string::npos);
        CHECK(err.find("action_id") != std::string::npos);
        const std::string obs_conflict = agent_line("r", "s", "a", "o1", "plan", 100, 200) + "\n" +
                                         agent_line("r", "s", "a", "o2", "validate", 200, 300) + "\n";
        CHECK(parse_agent_text(obs_conflict, events, err));
        CHECK(!build_agent_timeline(events, runs, err));
        CHECK(err.find("correlation conflict") != std::string::npos);
        CHECK(err.find("observation_id") != std::string::npos);
        // 不同 step 的同名 phase 不是重复。
        const std::string two_steps = agent_line("r", "s1", "a1", "o1", "plan", 100, 200) + "\n" +
                                      agent_line("r", "s2", "a2", "o2", "plan", 100, 200) + "\n";
        CHECK(parse_agent_text(two_steps, events, err));
        CHECK(build_agent_timeline(events, runs, err));
        CHECK(runs.size() == 1 && runs[0].steps.size() == 2);
    }
    PASS("agent: duplicate phase and correlation conflicts fail closed");

    // 5. 时间倒序 / 重叠 / end_ns < ts_ns → fail-closed。
    {
        std::vector<AgentEvent> events;
        std::vector<AgentRunTrace> runs;
        std::string err;
        const std::string end_before_start =
            "{\"run_id\":\"r\",\"step_id\":\"s\",\"action_id\":\"a\",\"observation_id\":\"o\","
            "\"phase\":\"plan\",\"ts_ns\":200,\"end_ns\":100}\n";
        CHECK(!parse_agent_text(end_before_start, events, err));
        CHECK(err.find("end_ns < ts_ns") != std::string::npos);
        const std::string start_reversal =
            agent_line("r", "s", "a", "o", "dispatch", 300, 400) + "\n" +
            agent_line("r", "s", "a", "o", "execute", 250, 280) + "\n";
        CHECK(parse_agent_text(start_reversal, events, err));
        CHECK(!build_agent_timeline(events, runs, err));
        CHECK(err.find("time reversal") != std::string::npos);
        CHECK(err.find("dispatch") != std::string::npos);
        const std::string overlap =
            agent_line("r", "s", "a", "o", "dispatch", 300, 400) + "\n" +
            agent_line("r", "s", "a", "o", "execute", 390, 450) + "\n";
        CHECK(parse_agent_text(overlap, events, err));
        CHECK(!build_agent_timeline(events, runs, err));
        CHECK(err.find("time reversal/overlap") != std::string::npos);
        // 手工构造的事件（绕过 parser）同样在配对阶段被拒绝。
        AgentEvent a;
        a.run_id = "r"; a.step_id = "s"; a.action_id = "a"; a.observation_id = "o";
        a.phase = AgentPhase::Plan; a.ts_ns = 200; a.has_end = true; a.end_ns = 100; a.line_no = 5;
        CHECK(!build_agent_timeline({a}, runs, err));
        CHECK(err.find("end_ns < ts_ns") != std::string::npos);
    }
    PASS("agent: time reversal, overlap and end-before-start fail closed");

    // 6. 畸形行 / 缺失或非法关联 id / NaN / 未知字段 → 全部失败并给出原因。
    {
        const std::vector<std::string> bad_lines = {
            R"({"step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1})",
            R"({"run_id":"","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1})",
            R"({"run_id":"r","step_id":"","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1})",
            R"({"run_id":"r","step_id":"s","action_id":"","observation_id":"o","phase":"plan","ts_ns":1})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan"})",
            R"({"run_id":"r","step_id":"s","action_id":"a","phase":"plan","ts_ns":1})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","ts_ns":1})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"think","ts_ns":1})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":"1"})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1.5})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1e3})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":NaN})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":-5})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":18446744073709551616})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1,"extra":2})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1,"ts_ns":2})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1} trailing)",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1)",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1,"pid":-1})",
            R"({"run_id":"r","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1,"cpu":2147483648})",
            R"({"run_id":"r\u000a1","step_id":"s","action_id":"a","observation_id":"o","phase":"plan","ts_ns":1})",
            R"(["not","an","object"])",
            R"({})",
        };
        for (const std::string& line : bad_lines) {
            std::vector<AgentEvent> events;
            std::string err;
            CHECK(!parse_agent_text(line + "\n", events, err));
            CHECK(!err.empty());
            CHECK(err.find("line 1") != std::string::npos);
            CHECK(events.empty());
        }
        for (const std::string& blank : {std::string(""), std::string("\n\n  \n"), std::string("\r\n")}) {
            std::vector<AgentEvent> events;
            std::string err;
            CHECK(!parse_agent_text(blank, events, err));
            CHECK(err.find("no agent events") != std::string::npos);
        }
        // 合法转义与 CRLF 可解析。
        std::vector<AgentEvent> events;
        std::string err;
        const std::string escaped =
            R"({"run_id":"r\"1","step_id":"s\\1","action_id":"a1","observation_id":"o1","phase":"plan","ts_ns":1})" "\r\n";
        CHECK(parse_agent_text(escaped, events, err));
        CHECK(events.size() == 1 && events[0].run_id == "r\"1" && events[0].step_id == "s\\1");
    }
    PASS("agent: malformed NDJSON and missing/unknown correlation ids fail closed");

    // 7. Perfetto 导出：完整边界→X 切片，只有起点→i 瞬时，缺阶段→agent_step_incomplete 标注；
    //    不输出因果 flow（ph=s/f）；args 携带统一关联 id。
    {
        const std::string mixed =
            agent_line("r1", "s1", "a1", "o1", "plan", 1000000, 2000000, 42, 3) + "\n" +
            agent_line("r1", "s1", "a1", "o1", "validate", 2000000, 2500000) + "\n" +
            agent_line("r1", "s1", "a1", "o1", "execute", 3000000) + "\n" +
            agent_line("r2", "s1", "a2", "o2", "plan", 4000000) + "\n";
        std::vector<AgentEvent> events;
        std::string err;
        CHECK(parse_agent_text(mixed, events, err));
        std::vector<AgentRunTrace> runs;
        CHECK(build_agent_timeline(events, runs, err));
        const std::string json = agent_trace_to_perfetto(runs);
        CHECK(json.rfind("{\"traceEvents\":[", 0) == 0);
        CHECK(json.size() > 2 && json.compare(json.size() - 2, 2, "]}") == 0);
        CHECK(json.find('\n') == std::string::npos);
        CHECK(json.find("NaN") == std::string::npos);
        CHECK(json.find("\"name\":\"process_name\",\"ph\":\"M\"") != std::string::npos);
        CHECK(json.find("\"name\":\"thread_name\",\"ph\":\"M\"") != std::string::npos);
        CHECK(json.find("\"name\":\"plan\",\"ph\":\"X\",\"ts\":1000,\"dur\":1000,\"pid\":1,\"tid\":1") !=
              std::string::npos);
        CHECK(json.find("\"name\":\"validate\",\"ph\":\"X\",\"ts\":2000,\"dur\":500") != std::string::npos);
        CHECK(json.find("\"ph\":\"s\"") == std::string::npos);
        CHECK(json.find("\"ph\":\"f\"") == std::string::npos);
        CHECK(json.find("\"cat\":\"causal\"") == std::string::npos);
        CHECK(json.find("phase_start_only") != std::string::npos);
        CHECK(json.find("\"end_ns\":\"missing\",\"duration_ns\":\"unknown\"") != std::string::npos);
        CHECK(json.find("\"source_pid\":\"missing\"") != std::string::npos);
        CHECK(json.find("agent_step_incomplete") != std::string::npos);
        CHECK(json.find("\"missing_phases\":\"validate,dispatch,execute,observe,verify\"") != std::string::npos);
        CHECK(json.find("\"action_id\":\"a1\",\"observation_id\":\"o1\",\"phase\":\"plan\"") != std::string::npos);
        CHECK(json.find("\"duration_ns\":1000000") != std::string::npos);
        CHECK(json.find("\"name\":\"run r1\"") != std::string::npos);
    }
    PASS("agent: Perfetto export uses slices/instants/metadata with no causal flows");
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
    test_agent_trace();
    std::printf("ALL PASS (%d checks)\n", g_pass);
    return 0;
}
