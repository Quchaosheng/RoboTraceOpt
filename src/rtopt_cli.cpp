#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "robotrace/admission_gate.hpp"
#include "robotrace/agent_trace.hpp"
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
    const char* agent_events{nullptr};
    const char* trace{nullptr};
    const char* profile{"nominal"};
    bool profile_given{false};
    bool synthetic{false};           // 必须显式 --synthetic；无参数不再默认跑合成器
    bool frames_given{false};
    bool trace_frames_given{false};
    bool top_n_given{false};
    std::size_t frames{31000};       // 默认足够撑起 1-1e-4 分位的置信门禁
    std::size_t trace_frames{200};   // 轨迹只截前 200 帧，避免几十 MB 的 JSON
    std::size_t top_n{5};            // Agent 报告慢步 Top-N 默认值
};

// 严格解析非负十进制计数：拒绝空串、符号、小数、尾随垃圾和 size_t 溢出。
// strtoull 单独使用会把 "abc" 解析成 0、把 "-1" 回绕成 SIZE_MAX，违反 exit 64 参数错误契约。
bool parse_count(const char* text, std::size_t& out) {
    if (text == nullptr || *text == '\0') return false;
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (errno == ERANGE || end == text || end == nullptr || *end != '\0') return false;
    if (value > static_cast<unsigned long long>(std::numeric_limits<std::size_t>::max())) return false;
    out = static_cast<std::size_t>(value);
    return true;
}

void usage(std::FILE* out = stderr) {
    std::fprintf(out,
                 "usage: rtopt_cli --synthetic [--frames N] [--trace out.json] [--trace-frames N]\n"
                 "                 [--profile nominal|cache|preempt|queue|mixed|skew]\n"
                 "       rtopt_cli --events in.csv [--trace out.json] [--trace-frames N]\n"
                 "       rtopt_cli --agent-events in.ndjson [--trace out.json] [--top-n N]\n"
                 "       rtopt_cli --help\n"
                 "  exactly one input is required: --synthetic (explicit), --events <csv>, or --agent-events <ndjson>.\n"
                 "  csv columns: ts_ns,frame_id,pid,cpu,hop   (hop = 0..6; legacy 7-hop path)\n"
                 "  --profile and --frames only apply to --synthetic; --trace-frames only applies to --synthetic/--events.\n"
                 "  --top-n N only applies to --agent-events (default 5): number of slow steps ranked by elapsed_ns.\n"
                 "  --profile 只影响合成数据：nominal 正常尾延迟；cache 注入 200us 尾延迟 +\n"
                 "  IPC 2.20→0.85（零抢占）；preempt 注入抢占（preempt=1200, IPC 2.20→2.10）；\n"
                 "  queue 注入回调排队等待 500us（抢占=0、IPC 不变）；mixed 同时注入抢占、IPC 下降与排队；\n"
                 "  skew 注入跨时钟源误差 100us（应判证据不足）\n"
                 "  --agent-events: NDJSON, one phase boundary per line with run_id/step_id/action_id/observation_id/\n"
                 "  phase/ts_ns (+ optional end_ns/pid/cpu); phase = plan|validate|dispatch|execute|observe|verify.\n"
                 "  Agent path is a data interface / partial timeline slice only: no WindowStats, no causal verdict.\n"
                 "  exit codes: 0 ok; 64 usage/argument error; 65 agent input/output error; 2 legacy gate insufficient evidence.\n"
                 "  see docs/AGENT-TRACE.md for the input schema and missing-phase semantics.\n");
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

// 切片按事件粒度；完整性与连线只看 PathResult.complete（与统计报告同一判定）。
// 只有完整帧才写 frame_latency_us 计数器（完整帧时长取 total_ns）；不完整帧的跨度不是
// 有效延迟，只打一个 incomplete_frame 瞬时标注，不以 0 时长冒充延迟样本。
// 不完整帧不在相邻跳之间画 flow。max_frames 只截取前若干帧：轨迹是给人看的窗口，统计走全量。
bool write_trace(const char* path, const std::vector<Event>& events, const std::vector<PathResult>& paths,
                 std::size_t max_frames) {
    robotrace::TraceWriter w;
    std::size_t traced_frames = 0;
    std::size_t traced_events = 0;
    for (std::size_t i = 0; i < events.size();) {
        if (max_frames != 0 && traced_frames >= max_frames) break;
        const std::size_t frame_index = traced_frames++;
        std::size_t j = i;
        while (j < events.size() && events[j].frame_id == events[i].frame_id) {
            ++j;
        }
        const bool complete = paths[frame_index].complete;
        // 每帧一条计数器或标注；只有完整帧才写帧总延迟（不完整帧的跨度不是有效延迟）。
        if (j > i) {
            if (complete) {
                w.counter("frame_latency_us", events[i].ts_ns / 1000,
                          static_cast<double>(paths[frame_index].total_ns) / 1000.0, 0);
            } else {
                w.instant("incomplete_frame", events[i].ts_ns / 1000, 0);
            }
        }
        for (std::size_t k = i; k < j; ++k) {
            ++traced_events;
            const Event& e = events[k];
            const bool has_next = complete && k + 1 < j;
            const std::uint64_t dur = has_next ? events[k + 1].ts_ns - e.ts_ns : 0;
            w.slice(robotrace::hop_name(e.hop), e.ts_ns / 1000, dur / 1000, static_cast<std::int32_t>(e.cpu));
            if (has_next) {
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
        return false;
    }
    const bool written = std::fwrite(json.data(), 1, json.size(), fp) == json.size();
    const bool flushed = std::fflush(fp) == 0;
    const bool closed = std::fclose(fp) == 0;
    if (!written || !flushed || !closed) {
        std::fprintf(stderr, "rtopt_cli: write failed for %s\n", path);
        return false;
    }
    std::printf("trace: %s (%zu bytes, %zu events, %zu frames)\n", path, json.size(), traced_events,
                traced_frames);
    return true;
}

unsigned long long u64(std::uint64_t v) { return static_cast<unsigned long long>(v); }

}  // namespace

int main(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--events") == 0 && i + 1 < argc) {
            args.events = argv[++i];
        } else if (std::strcmp(argv[i], "--agent-events") == 0 && i + 1 < argc) {
            args.agent_events = argv[++i];
        } else if (std::strcmp(argv[i], "--trace") == 0 && i + 1 < argc) {
            args.trace = argv[++i];
        } else if (std::strcmp(argv[i], "--synthetic") == 0) {
            args.synthetic = true;
        } else if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            if (!parse_count(argv[++i], args.frames)) {
                std::fprintf(stderr,
                             "rtopt_cli: --frames requires a non-negative decimal integer within size_t "
                             "(no signs, suffix or overflow)\n");
                return 64;
            }
            args.frames_given = true;
        } else if (std::strcmp(argv[i], "--trace-frames") == 0 && i + 1 < argc) {
            if (!parse_count(argv[++i], args.trace_frames)) {
                std::fprintf(stderr,
                             "rtopt_cli: --trace-frames requires a non-negative decimal integer within size_t "
                             "(no signs, suffix or overflow)\n");
                return 64;
            }
            args.trace_frames_given = true;
        } else if (std::strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            args.profile = argv[++i];
            args.profile_given = true;
            if (std::strcmp(args.profile, "nominal") != 0 && std::strcmp(args.profile, "cache") != 0 &&
                std::strcmp(args.profile, "preempt") != 0 && std::strcmp(args.profile, "queue") != 0 &&
                std::strcmp(args.profile, "mixed") != 0 && std::strcmp(args.profile, "skew") != 0) {
                usage();
                return 64;
            }
        } else if (std::strcmp(argv[i], "--top-n") == 0 && i + 1 < argc) {
            if (!parse_count(argv[++i], args.top_n)) {
                std::fprintf(stderr,
                             "rtopt_cli: --top-n requires a non-negative decimal integer within size_t "
                             "(no signs, suffix or overflow)\n");
                return 64;
            }
            args.top_n_given = true;
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else {
            usage();
            return 64;
        }
    }
    // 输入必须显式且唯一；不适用开关直接报参数错误，不再「警告后忽略」。
    const int inputs = (args.synthetic ? 1 : 0) + (args.events != nullptr ? 1 : 0) +
                       (args.agent_events != nullptr ? 1 : 0);
    if (inputs == 0) {
        std::fprintf(stderr,
                     "rtopt_cli: no input selected; pass --synthetic, --events <csv>, or --agent-events <ndjson> "
                     "explicitly (no default synthetic run)\n");
        usage();
        return 64;
    }
    if (inputs > 1) {
        std::fprintf(stderr,
                     "rtopt_cli: conflicting inputs; choose exactly one of --synthetic, --events, --agent-events\n");
        return 64;
    }
    if (args.profile_given && !args.synthetic) {
        std::fprintf(stderr,
                     "rtopt_cli: --profile=%s only applies to --synthetic; it cannot be combined with --events or "
                     "--agent-events\n",
                     args.profile);
        return 64;
    }
    if (args.frames_given && !args.synthetic) {
        std::fprintf(stderr, "rtopt_cli: --frames only applies to --synthetic\n");
        return 64;
    }
    if (args.trace_frames_given && args.agent_events != nullptr) {
        std::fprintf(stderr,
                     "rtopt_cli: --trace-frames does not apply to --agent-events (agent trace exports all observed "
                     "steps)\n");
        return 64;
    }
    if (args.top_n_given && args.agent_events == nullptr) {
        std::fprintf(stderr, "rtopt_cli: --top-n only applies to --agent-events\n");
        return 64;
    }

    if (args.agent_events != nullptr) {
        // Agent 阶段部分时间线：独立数据接口。不构造 WindowStats、不调用 evaluate()、不输出因果 verdict，
        // 缺阶段/缺边界保持 missing/unknown，不进入旧 7 跳统计或门禁。
        std::vector<robotrace::AgentEvent> agent_events;
        std::string err;
        if (!robotrace::load_agent_events(args.agent_events, agent_events, err)) {
            std::fprintf(stderr, "rtopt_cli: agent-events rejected: %s\n", err.c_str());
            return 65;
        }
        const std::size_t event_count = agent_events.size();
        std::vector<robotrace::AgentRunTrace> runs;
        if (!robotrace::build_agent_timeline(std::move(agent_events), runs, err)) {
            std::fprintf(stderr, "rtopt_cli: agent-events rejected: %s\n", err.c_str());
            return 65;
        }
        const std::string report =
            robotrace::format_agent_report(runs, args.agent_events, event_count, args.top_n);
        std::fwrite(report.data(), 1, report.size(), stdout);
        if (args.trace != nullptr) {
            std::size_t bytes = 0;
            std::string werr;
            if (!robotrace::write_agent_trace(args.trace, runs, bytes, werr)) {
                std::fprintf(stderr, "rtopt_cli: %s\n", werr.c_str());
                return 65;
            }
            std::size_t steps = 0;
            for (const robotrace::AgentRunTrace& run : runs) {
                steps += run.steps.size();
            }
            std::printf("trace: %s (%zu bytes, %zu runs, %zu steps)\n", args.trace, bytes, runs.size(), steps);
        }
        return 0;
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

    robotrace::sort_events(events);
    const std::vector<PathResult> paths = robotrace::build_paths_from_sorted(events);
    // CLI 离线分析可能超过旧固定容量 65536；使用不丢样本的动态直方图，
    // 避免 ws.samples 与分位数基于不同样本集。采集热路径的固定容量类保持不变。
    static robotrace::DynamicHistogram hop_hist[kHopCount];
    static robotrace::DynamicHistogram total_hist;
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
    const std::uint64_t total_p9999 = total_hist.quantile(0.9999);
    robotrace::WindowStats ws;
    ws.samples = complete;
    if (args.synthetic) {
        ws.p9999_jitter_ns = total_p9999;  // 合成 profile 的注入尾延迟（窗口抖动代理），与报告复用同一分位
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
                static_cast<double>(total_p9999) / 1000.0,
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
        if (!write_trace(args.trace, events, paths, args.trace_frames)) {
            return 65;
        }
    }
    return verdict == Verdict::InsufficientEvidence ? 2 : 0;
}
