#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "robotrace/admission_gate.hpp"
#include "robotrace/causal_dag.hpp"
#include "robotrace/event.hpp"
#include "robotrace/histogram.hpp"
#include "robotrace/trace_json.hpp"

namespace {

using robotrace::Event;
using robotrace::Hop;
using robotrace::kHopCount;
using robotrace::PathResult;
using robotrace::Verdict;

struct Args {
    const char* events{nullptr};
    const char* trace{nullptr};
    const char* profile{"nominal"};
    bool profile_given{false};
    bool synthetic{true};
    std::size_t frames{31000};       // 默认足够撑起 1-1e-4 分位的置信门禁
    std::size_t trace_frames{200};   // 轨迹只截前 200 帧，避免几十 MB 的 JSON
};

void usage() {
    std::fprintf(stderr,
                 "usage: rtopt_cli [--events in.csv] [--trace out.json] [--synthetic] [--frames N]\n"
                 "                 [--profile nominal|cache|preempt|queue|mixed|skew]\n"
                 "  csv columns: ts_ns,frame_id,pid,cpu,hop   (hop = 0..6)\n"
                 "                 [--trace-frames N]\n"
                 "  --profile 只影响合成数据：nominal 正常尾延迟；cache 注入 200us 尾延迟 +\n"
                 "  IPC 2.20→0.85（零抢占）；preempt 注入抢占（preempt=1200, IPC 2.20→2.10）；\n"
                 "  queue 注入回调排队等待 500us（抢占=0、IPC 不变）；mixed 同时注入抢占、IPC 下降与排队；\n"
                 "  skew 注入跨时钟源误差 100us（应判证据不足）\n");
}

// 确定性 xorshift：仓库不需要 -pthread 之外的随机源，且结果必须可复现。
std::uint64_t next_rng(std::uint64_t& s) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545F4914F6CDD1DULL;
}

std::vector<Event> make_synthetic(std::size_t frames, std::uint64_t tail_ns) {
    static constexpr std::uint64_t kOffset[kHopCount] = {0, 1500, 4000, 9000, 16000, 18000, 22000};
    std::uint64_t s = 0x9E3779B97F4A7C15ULL;
    std::vector<Event> events;
    events.reserve(frames * kHopCount);
    for (std::size_t f = 0; f < frames; ++f) {
        const std::uint64_t base = 1'000'000'000ULL + static_cast<std::uint64_t>(f) * 20'000'000ULL +
                                   next_rng(s) % 50000ULL;
        for (std::size_t h = 0; h < kHopCount; ++h) {
            if (f % 50 == 7 && h == 4) {
                continue;  // 少量丢跳，制造 incomplete 帧
            }
            // 每跳抖动量小于最小跳间间隔，保证正序跳的时间戳仍然单调。
            // 0.2% 的帧从 shm_swap 起整段延后 200us，模拟带宽风暴的尾延迟（保持时间戳单调）。
            const std::uint64_t storm = (tail_ns != 0 && h >= 4 && f % 500 == 3) ? tail_ns : 0;
            const std::uint64_t ts = base + kOffset[h] + storm + next_rng(s) % 400ULL;
            events.push_back(Event{ts, static_cast<std::uint32_t>(f), static_cast<std::uint32_t>(1000 + h % 3),
                                   static_cast<std::uint16_t>(h % 8), static_cast<Hop>(h)});
        }
    }
    for (std::size_t i = events.size(); i > 1; --i) {
        std::swap(events[i - 1], events[next_rng(s) % i]);
    }
    return events;
}

bool load_csv(const char* path, std::vector<Event>& out) {
    std::FILE* fp = std::fopen(path, "r");
    if (fp == nullptr) {
        return false;
    }
    char line[512];
    bool first_line = true;
    while (std::fgets(line, sizeof line, fp) != nullptr) {
        unsigned long long ts = 0;
        unsigned long long fid = 0;
        unsigned long long pid = 0;
        unsigned long long cpu = 0;
        unsigned long long hop = 0;
        if (std::sscanf(line, "%llu,%llu,%llu,%llu,%llu", &ts, &fid, &pid, &cpu, &hop) != 5) {
            const bool header = first_line;
            first_line = false;
            if (!header) {
                std::fprintf(stderr, "rtopt_cli: skip malformed csv line: %s", line);
            }
            continue;
        }
        first_line = false;
        if (hop >= kHopCount) {
            std::fprintf(stderr, "rtopt_cli: hop out of range (0..6): %llu\n", hop);
            std::fclose(fp);
            return false;
        }
        out.push_back(Event{ts, static_cast<std::uint32_t>(fid), static_cast<std::uint32_t>(pid),
                            static_cast<std::uint16_t>(cpu), static_cast<Hop>(hop)});
    }
    std::fclose(fp);
    return true;
}

// 切片按事件粒度，连线连同一帧相邻两跳；时序倒退的事件不连线。
// max_frames 只截取前若干帧：轨迹是给人看的窗口，统计走全量。
void write_trace(const char* path, std::vector<Event>& events, std::size_t max_frames) {
    std::sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
        return a.frame_id != b.frame_id ? a.frame_id < b.frame_id : a.ts_ns < b.ts_ns;
    });

    robotrace::TraceWriter w;
    std::size_t traced_frames = 0;
    std::size_t traced_events = 0;
    for (std::size_t i = 0; i < events.size();) {
        if (max_frames != 0 && traced_frames >= max_frames) break;
        ++traced_frames;
        std::size_t j = i;
        while (j < events.size() && events[j].frame_id == events[i].frame_id) {
            ++j;
        }
        // 每帧一条计数器：总时延曲线（Perfetto 里画成折线，比切片更容易看趋势）
        if (j > i) {
            w.counter("frame_latency_us", events[i].ts_ns / 1000,
                      static_cast<double>(events[j - 1].ts_ns - events[i].ts_ns) / 1000.0, 0);
            if (j - i != robotrace::kHopCount) {
                w.instant("incomplete_frame", events[i].ts_ns / 1000, 0);
            }
        }
        for (std::size_t k = i; k < j; ++k) {
            ++traced_events;
            const Event& e = events[k];
            const std::uint64_t dur = (k + 1 < j && events[k + 1].ts_ns >= e.ts_ns) ? events[k + 1].ts_ns - e.ts_ns : 0;
            w.slice(robotrace::hop_name(e.hop), e.ts_ns / 1000, dur / 1000, static_cast<std::int32_t>(e.cpu));
            if (k + 1 < j && events[k + 1].ts_ns >= e.ts_ns) {
                w.flow_start(e.ts_ns / 1000, static_cast<std::int32_t>(e.cpu), e.frame_id);
                w.flow_finish(events[k + 1].ts_ns / 1000, static_cast<std::int32_t>(events[k + 1].cpu), e.frame_id);
            }
        }
        i = j;
    }

    const std::string json = w.finish();
    std::FILE* fp = std::fopen(path, "wb");
    if (fp == nullptr) {
        std::fprintf(stderr, "rtopt_cli: cannot open %s for writing\n", path);
        return;
    }
    std::fwrite(json.data(), 1, json.size(), fp);
    std::fclose(fp);
    std::printf("trace: %s (%zu bytes, %zu events, %zu frames)\n", path, json.size(), traced_events,
                traced_frames);
}

unsigned long long u64(std::uint64_t v) { return static_cast<unsigned long long>(v); }

}  // namespace

int main(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--events") == 0 && i + 1 < argc) {
            args.events = argv[++i];
            args.synthetic = false;
        } else if (std::strcmp(argv[i], "--trace") == 0 && i + 1 < argc) {
            args.trace = argv[++i];
        } else if (std::strcmp(argv[i], "--synthetic") == 0) {
            args.synthetic = true;
        } else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            args.frames = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--trace-frames") == 0 && i + 1 < argc) {
            args.trace_frames = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            args.profile = argv[++i];
            args.profile_given = true;
            if (std::strcmp(args.profile, "nominal") != 0 && std::strcmp(args.profile, "cache") != 0 &&
                std::strcmp(args.profile, "preempt") != 0 && std::strcmp(args.profile, "queue") != 0 &&
                std::strcmp(args.profile, "mixed") != 0 && std::strcmp(args.profile, "skew") != 0) {
                usage();
                return 64;
            }
        } else {
            usage();
            return 64;
        }
    }
    if (args.events != nullptr) {
        args.synthetic = false;
    }
    if (!args.synthetic && args.profile_given) {
        // MD §06 第 2 步：导入真实事件时禁用合成 profile。CSV 路径忽略 --profile。
        std::fprintf(stderr, "rtopt_cli: --profile=%s 只作用于 --synthetic；--events 路径忽略（不注入 IPC/抢占）。\n",
                     args.profile);
    }
    if (args.synthetic && args.frames == 0) {
        args.frames = 31000;
    }

    std::vector<Event> events;
    const char* source = "synthetic";
    if (args.synthetic) {
        events = make_synthetic(args.frames, std::strcmp(args.profile, "nominal") == 0 ? 0ULL : 200000ULL);
    } else {
        source = args.events;
        if (!load_csv(args.events, events)) {
            std::fprintf(stderr, "rtopt_cli: cannot read %s\n", args.events);
            return 64;
        }
    }

    const std::vector<PathResult> paths = robotrace::build_paths(events);
    static robotrace::Histogram<65536> hop_hist[kHopCount];
    static robotrace::Histogram<65536> total_hist;
    std::size_t complete = 0;
    std::uint64_t hop_sum[kHopCount] = {};
    std::uint64_t total_sum = 0;
    for (const PathResult& p : paths) {
        if (!p.complete) {
            continue;
        }
        ++complete;
        total_sum += p.total_ns;
        total_hist.record(p.total_ns);
        for (std::size_t h = 0; h < kHopCount; ++h) {
            hop_sum[h] += p.hop_ns[h];
            hop_hist[h].record(p.hop_ns[h]);
        }
    }
    const auto mean_us = [](std::uint64_t sum, std::size_t n) {
        return n == 0 ? 0.0 : static_cast<double>(sum) / static_cast<double>(n) / 1000.0;
    };
    const double complete_ratio =
        paths.empty() ? 0.0 : 100.0 * static_cast<double>(complete) / static_cast<double>(paths.size());

    std::printf("=== RoboTraceOpt report ===\n");
    std::printf("source    : %s", source);
    if (args.synthetic) {
        std::printf(" [profile=%s]", args.profile);
    }
    if (args.synthetic) {
        std::printf(" (%zu frames requested)", args.frames);
    }
    std::printf("\nevents    : %zu\n", events.size());
    std::printf("frames    : %zu  complete: %zu  incomplete: %zu  complete_ratio: %.3f%%\n", paths.size(),
                complete, paths.size() - complete, complete_ratio);
    std::printf("\nhop              mean(us)   p99.9(us)\n");
    for (std::size_t h = 0; h < kHopCount; ++h) {
        std::printf("%-14s %10.3f  %10.3f\n", robotrace::hop_name(static_cast<Hop>(h)),
                    mean_us(hop_sum[h], hop_hist[h].count()),
                    static_cast<double>(hop_hist[h].quantile(0.999)) / 1000.0);
    }
    std::printf("# per-hop value = time to enter hop i; hop 0 is the origin, so it is 0 by definition\n");

    // 判定输入按来源分开：
    // - 合成 profile：显式声明所有输入已测（合成注入值），仅用于判定层四分支演示；
    // - CSV：只计 samples / 完整帧比例，jitter、drops、对时、抢占、IPC 全部保持未测（unknown）。
    //   整帧总延迟不是调度/窗口抖动，不能填进 p9999_jitter_ns 冒充。
    robotrace::WindowStats ws;
    ws.samples = complete;
    if (args.synthetic) {
        ws.p9999_jitter_ns = total_hist.quantile(0.9999);  // 合成 profile 的注入尾延迟（窗口抖动代理）
        ws.jitter_measured = true;
        ws.drops_measured = true;
        ws.clock_skew_measured = true;
        ws.preempt_measured = true;
        ws.ipc_measured = true;
        ws.baseline_ipc = 1.0;
        ws.stressed_ipc = 1.0;
        if (std::strcmp(args.profile, "cache") == 0) {
            ws.baseline_ipc = 2.20;
            ws.stressed_ipc = 0.85;  // 零抢占但 IPC 掉 61%：缓存/带宽污染
        } else if (std::strcmp(args.profile, "preempt") == 0) {
            ws.baseline_ipc = 2.20;
            ws.stressed_ipc = 2.10;  // 有抢占但 IPC 未显著下降
            ws.preempt_switches = 1200;
        } else if (std::strcmp(args.profile, "queue") == 0) {
            ws.baseline_ipc = 2.20;
            ws.stressed_ipc = 2.20;  // 抢占与 IPC 都正常，只有应用回调排队等待
            ws.callback_wait_measured = true;
            ws.callback_queue_wait_ns = 500000;
        } else if (std::strcmp(args.profile, "mixed") == 0) {
            ws.baseline_ipc = 2.20;
            ws.stressed_ipc = 0.85;  // 抢占 + IPC 下降 + 回调排队同时存在
            ws.preempt_switches = 1200;
            ws.callback_wait_measured = true;
            ws.callback_queue_wait_ns = 500000;
        } else if (std::strcmp(args.profile, "skew") == 0) {
            ws.max_clock_skew_ns = 100000.0;  // 跨时钟源残差超 10us：时间戳不可比
        }
    }
    const robotrace::GateDecision decision = robotrace::evaluate_with_reason(ws);
    const Verdict verdict = decision.verdict;

    std::printf("\ntotal latency  mean = %.3f us  p99.9 = %.3f us  p99.99 = %.3f us  max = %.3f us  (n=%zu)\n",
                mean_us(total_sum, complete),
                static_cast<double>(total_hist.quantile(0.999)) / 1000.0,
                static_cast<double>(total_hist.quantile(0.9999)) / 1000.0,
                static_cast<double>(total_hist.max()) / 1000.0, total_hist.count());
    if (args.synthetic) {
        std::printf("gate       samples=%llu drops=%llu skew=%.1fns p99.99_jitter=%lluns preempt=%llu ipc=%.2f/%.2f"
                    " callback_wait=%s"
                    "  [synthetic-injected, marked measured for gate demo; no intervention/replication]\n",
                    u64(ws.samples), u64(ws.ringbuf_drops), ws.max_clock_skew_ns, u64(ws.p9999_jitter_ns),
                    u64(ws.preempt_switches), ws.baseline_ipc, ws.stressed_ipc,
                    ws.callback_wait_measured ? (std::to_string(ws.callback_queue_wait_ns) + "ns").c_str() : "unknown");
    } else {
        std::printf("gate       samples=%llu; jitter=unknown (frame latency is not scheduling jitter); drops=unknown; "
                    "skew=unknown; preempt=unknown; ipc=unknown\n",
                    u64(ws.samples));
    }
    std::printf("verdict    %s\n", robotrace::verdict_name(verdict));
    std::printf("level      %s\n", robotrace::verdict_level(verdict));
    std::printf("reason     %s\n", decision.reason);
    if (!args.synthetic) {
        // 缺值保持未知：CSV 只携带时间戳，不能把整帧总延迟当作调度抖动，也不做因果归因。
        std::printf("note       : CSV 只携带时间戳：完整帧比例 %.3f%%；丢事件数、对时误差、抢占计数、IPC 均未采集"
                    "（unknown）。\n"
                    "             整帧总延迟不能冒充调度抖动，因此不做抢占/缓存归因。\n",
                    complete_ratio);
    }
    if (verdict == Verdict::InsufficientEvidence && ws.samples < robotrace::kMinSamplesForP9999) {
        std::printf("           need >= %llu windows for 1-1e-4 quantile at 95%% confidence\n",
                    u64(robotrace::kMinSamplesForP9999));
    }

    if (args.trace != nullptr) {
        write_trace(args.trace, events, args.trace_frames);
    }
    return verdict == Verdict::InsufficientEvidence ? 2 : 0;
}
