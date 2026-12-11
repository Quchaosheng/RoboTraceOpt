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

void test_gate() {
    WindowStats ok;
    ok.samples = kMinSamplesForP9999;
    ok.p9999_jitter_ns = 100000;
    ok.preempt_switches = 2;
    ok.baseline_ipc = 4.0;
    ok.stressed_ipc = 2.0;
    CHECK(evaluate(ok) == Verdict::ConfirmedSchedulerPreemption);
    PASS("gate: confirmed scheduler preemption");

    WindowStats cache = ok;
    cache.preempt_switches = 0;
    cache.stressed_ipc = 4.0 * 0.5;
    CHECK(evaluate(cache) == Verdict::ConfirmedCacheContention);
    PASS("gate: confirmed cache contention");

    WindowStats quiet = ok;
    quiet.p9999_jitter_ns = 50000;
    CHECK(evaluate(quiet) == Verdict::RefutedNominal);
    PASS("gate: refuted at the 50us boundary");

    WindowStats few = ok;
    few.samples = kMinSamplesForP9999 - 1;  // 29955
    CHECK(evaluate(few) == Verdict::InsufficientEvidence);
    WindowStats enough = ok;
    enough.samples = kMinSamplesForP9999;  // 29956
    CHECK(evaluate(enough) == Verdict::ConfirmedSchedulerPreemption);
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
    CHECK(evaluate(small) == Verdict::InsufficientEvidence);
    CHECK(evaluate(small, 1000) == Verdict::RefutedNominal);  // 自定义阈值下样本够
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
    test_gate_derivation();
    test_histogram();
    test_clock_robust();
    test_clock_fit();
    test_dag();
    test_trace();
    std::printf("ALL PASS (%d checks)\n", g_pass);
    return 0;
}
