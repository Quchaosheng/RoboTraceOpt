#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <istream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "robotrace/histogram.hpp"
#include "robotrace/trace_json.hpp"

namespace robotrace {

// Agent 阶段部分时间线（Robot-Use Agent 方向）：独立于旧 7 跳 Hop 枚举，不改旧采集/判定/导出语义。
// 这里只是数据接口：解析 NDJSON、按 run/step 配对校验、输出可读报告与 Perfetto 兼容 JSON。
// 不构造 WindowStats、不调用 evaluate()、不输出因果 verdict，也不把缺失阶段补成 0。

enum class AgentPhase : std::uint8_t { Plan, Validate, Dispatch, Execute, Observe, Verify, Count };
inline constexpr std::size_t kAgentPhaseCount = static_cast<std::size_t>(AgentPhase::Count);

inline const char* agent_phase_name(AgentPhase p) {
    static constexpr const char* kNames[kAgentPhaseCount] = {
        "plan", "validate", "dispatch", "execute", "observe", "verify"};
    const auto i = static_cast<std::size_t>(p);
    return i < kAgentPhaseCount ? kNames[i] : "unknown";
}

inline bool agent_phase_from_name(std::string_view s, AgentPhase& out) {
    for (std::size_t i = 0; i < kAgentPhaseCount; ++i) {
        if (s == agent_phase_name(static_cast<AgentPhase>(i))) {
            out = static_cast<AgentPhase>(i);
            return true;
        }
    }
    return false;
}

// 一行 NDJSON = 一个阶段的观测边界。四个关联 id 必填且非空；同一 (run_id, step_id) 内
// action_id / observation_id 必须一致，否则视为关联冲突。
struct AgentEvent {
    std::string run_id;
    std::string step_id;
    std::string action_id;
    std::string observation_id;
    AgentPhase phase{AgentPhase::Plan};
    std::uint64_t ts_ns{0};  // 阶段开始边界（纳秒；调用方保证同一时钟域）
    bool has_end{false};
    std::uint64_t end_ns{0};  // 可选阶段结束边界；缺省时该阶段时长为 unknown，不当 0
    bool has_pid{false};
    std::int32_t pid{0};
    bool has_cpu{false};
    std::int32_t cpu{0};
    std::size_t line_no{0};  // 输入行号，仅用于报错
};

namespace agent_detail {

inline bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

inline void skip_space(std::string_view s, std::size_t& i) {
    while (i < s.size() && is_space(s[i])) {
        ++i;
    }
}

// 严格 JSON 字符串：只接受双引号、标准转义与 \\uXXXX（拒绝代理对）。
inline bool parse_string(std::string_view s, std::size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') {
        return false;
    }
    ++i;
    out.clear();
    while (i < s.size()) {
        const char c = s[i++];
        if (c == '"') {
            return true;
        }
        if (static_cast<unsigned char>(c) < 0x20) {
            return false;
        }
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (i >= s.size()) {
            return false;
        }
        const char e = s[i++];
        switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (i + 4 > s.size()) {
                    return false;
                }
                unsigned cp = 0;
                for (int k = 0; k < 4; ++k) {
                    const char h = s[i++];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') {
                        cp |= static_cast<unsigned>(h - '0');
                    } else if (h >= 'a' && h <= 'f') {
                        cp |= static_cast<unsigned>(h - 'a' + 10);
                    } else if (h >= 'A' && h <= 'F') {
                        cp |= static_cast<unsigned>(h - 'A' + 10);
                    } else {
                        return false;
                    }
                }
                if (cp >= 0xD800 && cp <= 0xDFFF) {
                    return false;  // 拒绝代理对：保持解析器最小
                }
                if (cp < 0x80) {
                    out.push_back(static_cast<char>(cp));
                } else if (cp < 0x800) {
                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default: return false;
        }
    }
    return false;
}

// 只接受无符号十进制整数：拒绝负数、小数、指数、NaN/Infinity 与溢出。
inline bool parse_u64(std::string_view s, std::size_t& i, std::uint64_t& out) {
    const std::size_t start = i;
    std::uint64_t v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        const unsigned d = static_cast<unsigned>(s[i] - '0');
        if (v > (std::numeric_limits<std::uint64_t>::max() - d) / 10) {
            return false;
        }
        v = v * 10 + d;
        ++i;
    }
    if (i == start) {
        return false;
    }
    if (i < s.size() && (s[i] == '.' || s[i] == 'e' || s[i] == 'E')) {
        return false;
    }
    out = v;
    return true;
}

inline bool has_control_char(const std::string& s) {
    for (const char c : s) {
        if (static_cast<unsigned char>(c) < 0x20) {
            return true;
        }
    }
    return false;
}

}  // namespace agent_detail

// 解析一行 NDJSON。未知字段、重复 key、缺失/空关联 id、未知 phase、非整数时间戳、
// 尾随垃圾、end_ns < ts_ns 一律返回 false 并写入具体原因（不静默截断/跳过）。
inline bool parse_agent_line(std::string_view line, std::size_t line_no, AgentEvent& ev, std::string& err) {
    auto fail = [&](const std::string& msg) {
        err = "line " + std::to_string(line_no) + ": " + msg;
        return false;
    };
    AgentEvent out;
    bool seen_run = false, seen_step = false, seen_action = false, seen_obs = false;
    bool seen_phase = false, seen_ts = false, seen_end = false, seen_pid = false, seen_cpu = false;

    std::size_t i = 0;
    agent_detail::skip_space(line, i);
    if (i >= line.size() || line[i] != '{') {
        return fail("expected a JSON object");
    }
    ++i;
    agent_detail::skip_space(line, i);
    if (i < line.size() && line[i] == '}') {
        ++i;
        agent_detail::skip_space(line, i);
        if (i != line.size()) {
            return fail("trailing characters after JSON object");
        }
        return fail("empty JSON object: missing required fields");
    }

    while (true) {
        agent_detail::skip_space(line, i);
        std::string key;
        if (!agent_detail::parse_string(line, i, key)) {
            return fail("expected a string key");
        }
        agent_detail::skip_space(line, i);
        if (i >= line.size() || line[i] != ':') {
            return fail("expected ':' after key '" + key + "'");
        }
        ++i;
        agent_detail::skip_space(line, i);

        const auto read_string = [&](std::string& dst, bool& seen, const char* name) -> bool {
            if (seen) {
                return fail(std::string("duplicate field ") + name);
            }
            if (!agent_detail::parse_string(line, i, dst)) {
                return fail(std::string("field ") + name + " must be a JSON string");
            }
            if (dst.empty()) {
                return fail(std::string("field ") + name + " must not be empty");
            }
            if (agent_detail::has_control_char(dst)) {
                return fail(std::string("field ") + name + " must not contain control characters");
            }
            seen = true;
            return true;
        };
        const auto read_u64 = [&](std::uint64_t& dst, bool& seen, const char* name) -> bool {
            if (seen) {
                return fail(std::string("duplicate field ") + name);
            }
            if (!agent_detail::parse_u64(line, i, dst)) {
                return fail(std::string("field ") + name +
                            " must be an unsigned integer (no sign/fraction/exponent/NaN)");
            }
            seen = true;
            return true;
        };

        if (key == "run_id") {
            if (!read_string(out.run_id, seen_run, "run_id")) return false;
        } else if (key == "step_id") {
            if (!read_string(out.step_id, seen_step, "step_id")) return false;
        } else if (key == "action_id") {
            if (!read_string(out.action_id, seen_action, "action_id")) return false;
        } else if (key == "observation_id") {
            if (!read_string(out.observation_id, seen_obs, "observation_id")) return false;
        } else if (key == "phase") {
            std::string phase;
            if (!read_string(phase, seen_phase, "phase")) return false;
            if (!agent_phase_from_name(phase, out.phase)) {
                return fail("unknown phase '" + phase + "' (expected plan|validate|dispatch|execute|observe|verify)");
            }
        } else if (key == "ts_ns") {
            if (!read_u64(out.ts_ns, seen_ts, "ts_ns")) return false;
        } else if (key == "end_ns") {
            if (!read_u64(out.end_ns, seen_end, "end_ns")) return false;
            out.has_end = true;
        } else if (key == "pid") {
            std::uint64_t v = 0;
            if (!read_u64(v, seen_pid, "pid")) return false;
            if (v > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
                return fail("field pid out of range (0..2147483647)");
            }
            out.pid = static_cast<std::int32_t>(v);
            out.has_pid = true;
        } else if (key == "cpu") {
            std::uint64_t v = 0;
            if (!read_u64(v, seen_cpu, "cpu")) return false;
            if (v > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
                return fail("field cpu out of range (0..2147483647)");
            }
            out.cpu = static_cast<std::int32_t>(v);
            out.has_cpu = true;
        } else {
            return fail("unknown field '" + key + "'");
        }

        agent_detail::skip_space(line, i);
        if (i < line.size() && line[i] == ',') {
            ++i;
            continue;
        }
        if (i < line.size() && line[i] == '}') {
            ++i;
            break;
        }
        return fail("expected ',' or '}'");
    }
    agent_detail::skip_space(line, i);
    if (i != line.size()) {
        return fail("trailing characters after JSON object");
    }

    if (!seen_run) return fail("missing required field run_id");
    if (!seen_step) return fail("missing required field step_id");
    if (!seen_action) return fail("missing required field action_id");
    if (!seen_obs) return fail("missing required field observation_id");
    if (!seen_phase) return fail("missing required field phase");
    if (!seen_ts) return fail("missing required field ts_ns");
    if (out.has_end && out.end_ns < out.ts_ns) {
        return fail("end_ns < ts_ns: phase ends before it starts");
    }
    out.line_no = line_no;
    ev = std::move(out);
    return true;
}

// 从流里逐行读取 NDJSON（空行/纯空白行忽略；空输入视为错误）。任何一行失败即整体失败。
inline bool parse_agent_ndjson(std::istream& in, std::vector<AgentEvent>& out, std::string& err) {
    out.clear();
    std::string line;
    std::size_t line_no = 0;
    while (std::getline(in, line)) {
        ++line_no;
        bool blank = true;
        for (const char c : line) {
            if (!agent_detail::is_space(c)) {
                blank = false;
                break;
            }
        }
        if (blank) {
            continue;
        }
        AgentEvent ev;
        if (!parse_agent_line(line, line_no, ev, err)) {
            out.clear();
            return false;
        }
        out.push_back(std::move(ev));
    }
    if (out.empty()) {
        err = "no agent events (empty input)";
        return false;
    }
    return true;
}

inline bool load_agent_events(const std::string& path, std::vector<AgentEvent>& out, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        err = path + ": cannot read file";
        return false;
    }
    if (!parse_agent_ndjson(in, out, err)) {
        err = path + ": " + err;
        return false;
    }
    return true;
}

struct AgentPhaseSpan {
    bool present{false};
    bool has_end{false};
    std::uint64_t ts_ns{0};
    std::uint64_t end_ns{0};
    bool has_pid{false};
    std::int32_t pid{0};
    bool has_cpu{false};
    std::int32_t cpu{0};
    std::size_t line_no{0};
};

struct AgentStepTrace {
    std::string run_id;
    std::string step_id;
    std::string action_id;
    std::string observation_id;
    std::array<AgentPhaseSpan, kAgentPhaseCount> phases{};
    std::size_t present_count{0};
    bool has_elapsed{false};
    std::uint64_t elapsed_ns{0};
};

struct AgentRunTrace {
    std::string run_id;
    std::vector<AgentStepTrace> steps;
    bool has_elapsed{false};
    std::uint64_t elapsed_ns{0};
};

// 阶段耗时聚合与异常步汇总（只读统计；不构造 WindowStats、不输出因果 verdict）：
//   * present_count / missing_count：该阶段在多少个 step 里 present / missing；
//   * duration_samples：present 且带 end_ns 的样本数，dur_ns = end_ns - ts_ns；
//   * unknown_end_count：present 但没有 end_ns 的样本数（时长为 unknown，不补 0）；
//   * 缺阶段不进入时长统计；duration_samples == 0 时 p50/p95/max 保持 unknown；
//   * p50/p95 复用 histogram.hpp 的 nearest-rank 定义：升序样本下标 ceil(q*n)-1
//     （q 截断到 [0,1]；n=2 时 p50 取较小值）。
struct AgentPhaseLatencyStats {
    std::size_t present_count{0};
    std::size_t missing_count{0};
    std::size_t duration_samples{0};
    std::size_t unknown_end_count{0};
    std::uint64_t p50_ns{0};
    std::uint64_t p95_ns{0};
    std::uint64_t max_ns{0};
};

struct AgentMissingStep {
    std::string run_id;
    std::string step_id;
    std::vector<std::string> missing_phases;
};

struct AgentSlowStep {
    std::string run_id;
    std::string step_id;
    std::uint64_t elapsed_ns{0};
};

struct AgentLatencySummary {
    std::array<AgentPhaseLatencyStats, kAgentPhaseCount> phases{};
    std::vector<AgentMissingStep> missing_steps;
    std::vector<AgentSlowStep> slow_steps;  // 最多 top_n 条，按 elapsed_ns 降序
    std::size_t elapsed_steps{0};           // 有 elapsed_ns 的 step 数
    std::size_t unranked_steps{0};          // 无 end_ns、elapsed 为 unknown 的 step 数
    std::size_t top_n{5};
};

// 只统计已有边界：慢步只对 step.has_elapsed 的 step 排名；同 elapsed 时按 run_id/step_id 字典序稳定排序。
inline AgentLatencySummary summarize_agent_timeline(const std::vector<AgentRunTrace>& runs,
                                                    std::size_t top_n = 5) {
    AgentLatencySummary summary;
    summary.top_n = top_n;
    std::array<DynamicHistogram, kAgentPhaseCount> hist;
    std::vector<AgentSlowStep> slow;
    for (const AgentRunTrace& run : runs) {
        for (const AgentStepTrace& step : run.steps) {
            AgentMissingStep missing;
            missing.run_id = run.run_id;
            missing.step_id = step.step_id;
            for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
                const AgentPhaseSpan& span = step.phases[p];
                AgentPhaseLatencyStats& st = summary.phases[p];
                if (!span.present) {
                    ++st.missing_count;
                    missing.missing_phases.emplace_back(agent_phase_name(static_cast<AgentPhase>(p)));
                    continue;
                }
                ++st.present_count;
                if (span.has_end) {
                    ++st.duration_samples;
                    hist[p].record(span.end_ns - span.ts_ns);
                } else {
                    ++st.unknown_end_count;
                }
            }
            if (!missing.missing_phases.empty()) {
                summary.missing_steps.push_back(std::move(missing));
            }
            if (step.has_elapsed) {
                ++summary.elapsed_steps;
                slow.push_back(AgentSlowStep{run.run_id, step.step_id, step.elapsed_ns});
            } else {
                ++summary.unranked_steps;
            }
        }
    }
    for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
        AgentPhaseLatencyStats& st = summary.phases[p];
        if (st.duration_samples == 0) {
            continue;
        }
        st.p50_ns = hist[p].quantile(0.50);
        st.p95_ns = hist[p].quantile(0.95);
        st.max_ns = hist[p].max();
    }
    std::sort(slow.begin(), slow.end(), [](const AgentSlowStep& a, const AgentSlowStep& b) {
        if (a.elapsed_ns != b.elapsed_ns) return a.elapsed_ns > b.elapsed_ns;
        if (a.run_id != b.run_id) return a.run_id < b.run_id;
        return a.step_id < b.step_id;
    });
    if (slow.size() > top_n) {
        slow.resize(top_n);
    }
    summary.slow_steps = std::move(slow);
    return summary;
}

inline std::string format_agent_ms(std::uint64_t ns) {
    char buf[48];
    std::snprintf(buf, sizeof buf, "%.3f", static_cast<double>(ns) / 1'000'000.0);
    return std::string(buf);
}

// 追加在逐步明细之后，不改动原有报告段落；不发散到因果判断。
inline std::string format_agent_latency_summary(const AgentLatencySummary& summary) {
    std::string out;
    out += "\nphase latency summary (ms; nearest-rank p50/p95 over present phases with end_ns; "
           "missing phases excluded; present without end_ns counted as unknown_end_count, not 0):\n";
    char line[256];
    std::snprintf(line, sizeof line, "%-10s %8s %8s %8s %18s %10s %10s %10s\n", "phase", "present",
                  "missing", "samples", "unknown_end_count", "p50_ms", "p95_ms", "max_ms");
    out += line;
    for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
        const AgentPhaseLatencyStats& st = summary.phases[p];
        const bool has_samples = st.duration_samples > 0;
        const std::string p50 = has_samples ? format_agent_ms(st.p50_ns) : "unknown";
        const std::string p95 = has_samples ? format_agent_ms(st.p95_ns) : "unknown";
        const std::string mx = has_samples ? format_agent_ms(st.max_ns) : "unknown";
        std::snprintf(line, sizeof line, "%-10s %8zu %8zu %8zu %18zu %10s %10s %10s\n",
                      agent_phase_name(static_cast<AgentPhase>(p)), st.present_count, st.missing_count,
                      st.duration_samples, st.unknown_end_count, p50.c_str(), p95.c_str(), mx.c_str());
        out += line;
    }

    out += "\nanomalous steps (missing phases):\n";
    if (summary.missing_steps.empty()) {
        out += "  none\n";
    } else {
        for (const AgentMissingStep& m : summary.missing_steps) {
            out += "  " + m.run_id + " / " + m.step_id + " : missing=";
            for (std::size_t i = 0; i < m.missing_phases.size(); ++i) {
                if (i != 0) out += ',';
                out += m.missing_phases[i];
            }
            out += "\n";
        }
    }

    out += "\nslow steps top-" + std::to_string(summary.top_n) +
           " (by step.elapsed_ns, descending; only steps with an observed end boundary are ranked):\n";
    if (summary.slow_steps.empty()) {
        out += "  none\n";
    } else {
        for (std::size_t i = 0; i < summary.slow_steps.size(); ++i) {
            const AgentSlowStep& s = summary.slow_steps[i];
            out += "  " + std::to_string(i + 1) + ". " + s.run_id + " / " + s.step_id +
                   "  elapsed_ns=" + std::to_string(s.elapsed_ns) + " (" + format_agent_ms(s.elapsed_ns) +
                   " ms)\n";
        }
    }
    out += "  counts: with_elapsed=" + std::to_string(summary.elapsed_steps) +
           "  listed=" + std::to_string(summary.slow_steps.size()) +
           "  elapsed_unknown=" + std::to_string(summary.unranked_steps) + "\n";
    return out;
}

// 配对 + 校验（fail-closed）：
//   * 按 (run_id, step_id) 字典序、phase 规范顺序排序（与输入行顺序无关）；
//   * 同一 (run_id, step_id) 内 action_id / observation_id 必须一致，否则关联冲突；
//   * 同一 (run_id, step_id, phase) 重复出现即失败；
//   * 阶段自身 end_ns < ts_ns 失败；按规范顺序相邻的 present 阶段必须 ts_ns 不递减，
//     且后一阶段不得早于前一阶段的 end_ns 开始（倒序/重叠）；
//   * 缺失阶段不补值、不参与 min/max；没有 end_ns 的阶段时长为 unknown；
//     只有至少存在一个 end_ns 边界时才计算 elapsed_ns = max(end_ns) - min(ts_ns)。
inline bool build_agent_timeline(std::vector<AgentEvent> events, std::vector<AgentRunTrace>& runs,
                                 std::string& err) {
    runs.clear();
    if (events.empty()) {
        err = "no agent events";
        return false;
    }
    std::sort(events.begin(), events.end(), [](const AgentEvent& a, const AgentEvent& b) {
        if (a.run_id != b.run_id) return a.run_id < b.run_id;
        if (a.step_id != b.step_id) return a.step_id < b.step_id;
        if (a.phase != b.phase) return static_cast<unsigned>(a.phase) < static_cast<unsigned>(b.phase);
        return a.line_no < b.line_no;
    });

    for (const AgentEvent& ev : events) {
        if (runs.empty() || runs.back().run_id != ev.run_id) {
            runs.push_back(AgentRunTrace{ev.run_id, {}, false, 0});
        }
        AgentRunTrace& run = runs.back();
        if (run.steps.empty() || run.steps.back().step_id != ev.step_id) {
            AgentStepTrace step;
            step.run_id = ev.run_id;
            step.step_id = ev.step_id;
            step.action_id = ev.action_id;
            step.observation_id = ev.observation_id;
            run.steps.push_back(std::move(step));
        }
        AgentStepTrace& step = run.steps.back();
        const auto where = [&]() {
            return "run '" + ev.run_id + "' step '" + ev.step_id + "'";
        };
        if (ev.action_id != step.action_id) {
            err = "line " + std::to_string(ev.line_no) + ": correlation conflict in " + where() +
                  ": action_id '" + ev.action_id + "' differs from '" + step.action_id + "'";
            return false;
        }
        if (ev.observation_id != step.observation_id) {
            err = "line " + std::to_string(ev.line_no) + ": correlation conflict in " + where() +
                  ": observation_id '" + ev.observation_id + "' differs from '" + step.observation_id + "'";
            return false;
        }
        AgentPhaseSpan& span = step.phases[static_cast<std::size_t>(ev.phase)];
        if (span.present) {
            err = "line " + std::to_string(ev.line_no) + ": duplicate phase '" +
                  agent_phase_name(ev.phase) + "' in " + where() + " (first at line " +
                  std::to_string(span.line_no) + ")";
            return false;
        }
        span.present = true;
        span.has_end = ev.has_end;
        span.ts_ns = ev.ts_ns;
        span.end_ns = ev.end_ns;
        span.has_pid = ev.has_pid;
        span.pid = ev.pid;
        span.has_cpu = ev.has_cpu;
        span.cpu = ev.cpu;
        span.line_no = ev.line_no;
    }

    for (AgentRunTrace& run : runs) {
        bool run_any_start = false;
        bool run_any_end = false;
        std::uint64_t run_min_start = 0;
        std::uint64_t run_max_end = 0;
        for (AgentStepTrace& step : run.steps) {
            const AgentPhaseSpan* prev = nullptr;
            const char* prev_name = "";
            std::uint64_t min_start = 0;
            std::uint64_t max_end = 0;
            bool any_end = false;
            bool first = true;
            step.present_count = 0;
            for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
                const AgentPhaseSpan& cur = step.phases[p];
                if (!cur.present) {
                    continue;
                }
                ++step.present_count;
                const AgentPhase phase = static_cast<AgentPhase>(p);
                const auto where = [&]() {
                    return "run '" + step.run_id + "' step '" + step.step_id + "' phase '" +
                           agent_phase_name(phase) + "'";
                };
                if (cur.has_end && cur.end_ns < cur.ts_ns) {
                    err = where() + ": end_ns < ts_ns: phase ends before it starts";
                    return false;
                }
                if (prev != nullptr) {
                    if (cur.ts_ns < prev->ts_ns) {
                        err = where() + ": time reversal: starts before earlier phase '" + prev_name + "'";
                        return false;
                    }
                    if (prev->has_end && cur.ts_ns < prev->end_ns) {
                        err = where() + ": time reversal/overlap: starts before earlier phase '" + prev_name +
                              "' ends";
                        return false;
                    }
                }
                if (first) {
                    min_start = cur.ts_ns;
                    first = false;
                }
                if (cur.has_end) {
                    if (!any_end || cur.end_ns > max_end) {
                        max_end = cur.end_ns;
                    }
                    any_end = true;
                }
                prev = &cur;
                prev_name = agent_phase_name(phase);
            }
            if (any_end) {
                step.has_elapsed = true;
                step.elapsed_ns = max_end - min_start;
            }
            // run 级边界：所有 present 阶段的最早 ts_ns 与最晚 end_ns（仅有 end 的阶段参与 max）。
            for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
                const AgentPhaseSpan& cur = step.phases[p];
                if (!cur.present) continue;
                if (!run_any_start || cur.ts_ns < run_min_start) {
                    run_min_start = cur.ts_ns;
                    run_any_start = true;
                }
                if (cur.has_end) {
                    if (!run_any_end || cur.end_ns > run_max_end) {
                        run_max_end = cur.end_ns;
                    }
                    run_any_end = true;
                }
            }
        }
        if (run_any_end) {
            run.has_elapsed = true;
            run.elapsed_ns = run_max_end - run_min_start;
        }
    }
    return true;
}

inline std::string format_agent_report(const std::vector<AgentRunTrace>& runs, const std::string& source,
                                       std::size_t event_count, std::size_t top_n = 5) {
    std::size_t step_count = 0;
    for (const AgentRunTrace& run : runs) {
        step_count += run.steps.size();
    }
    std::string out;
    out += "=== RoboTraceOpt agent trace report ===\n";
    out += "source        : " + source + "\n";
    out += "scope         : agent phase partial timeline (data interface + timeline slice only; "
           "not measured WindowStats; no causal verdict)\n";
    out += "events        : " + std::to_string(event_count) + "  runs: " + std::to_string(runs.size()) +
           "  steps: " + std::to_string(step_count) + "\n";
    out += "phase_order   : plan validate dispatch execute observe verify\n";
    for (const AgentRunTrace& run : runs) {
        out += "\nrun " + run.run_id + "  steps=" + std::to_string(run.steps.size()) + "\n";
        out += "  elapsed_ns: ";
        if (run.has_elapsed) {
            out += std::to_string(run.elapsed_ns) + " (observed boundary span)\n";
        } else {
            out += "unknown (no end boundary observed)\n";
        }
        for (const AgentStepTrace& step : run.steps) {
            out += "  step " + step.step_id + "  action_id=" + step.action_id +
                   "  observation_id=" + step.observation_id + "\n";
            out += "    present : ";
            bool first = true;
            for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
                if (!step.phases[p].present) continue;
                if (!first) out += ',';
                out += agent_phase_name(static_cast<AgentPhase>(p));
                first = false;
            }
            out += "\n    missing : ";
            bool any_missing = false;
            for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
                if (step.phases[p].present) continue;
                if (any_missing) out += ',';
                out += agent_phase_name(static_cast<AgentPhase>(p));
                any_missing = true;
            }
            if (!any_missing) out += "none";
            out += "\n";
            for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
                const AgentPhaseSpan& span = step.phases[p];
                if (!span.present) continue;
                out += "    phase   : ";
                out += agent_phase_name(static_cast<AgentPhase>(p));
                out += " ts_ns=" + std::to_string(span.ts_ns);
                if (span.has_end) {
                    out += " end_ns=" + std::to_string(span.end_ns) +
                           " dur_ns=" + std::to_string(span.end_ns - span.ts_ns);
                } else {
                    out += " end_ns=unknown dur_ns=unknown";
                }
                out += "\n";
            }
            out += "    elapsed_ns: ";
            if (step.has_elapsed) {
                out += std::to_string(step.elapsed_ns) + " (observed boundary span)\n";
            } else {
                out += "unknown (no end boundary observed)\n";
            }
        }
    }
    // 聚合摘要追加在逐步明细之后，原有输出行保持不动。
    out += format_agent_latency_summary(summarize_agent_timeline(runs, top_n));
    return out;
}

// Perfetto 导出约定（不添加 ph=s/f 因果 flow）：
//   * run_id → Perfetto pid 轨道（process_name = "run <run_id>"），step_id → tid 轨道
//     （thread_name 里带 step/action/observation id）；轨道编号只是展示用，不代表真实进程/线程。
//   * 有 ts_ns+end_ns 的 present 阶段 → X 切片（微秒整数，纳秒截断）；只有 ts_ns 的 present 阶段
//     → 瞬时事件（end_ns:"missing"，不造 0 时长切片）；带缺失阶段的 step → 在首个真实观测边界放一个
//     agent_step_incomplete 瞬时标注（args.missing_phases 列出缺失阶段，仅注释不是测量）。
//   * args 携带 run_id/step_id/action_id/observation_id/phase 与原始 source_pid/source_cpu。
inline std::string agent_trace_to_perfetto(const std::vector<AgentRunTrace>& runs) {
    const auto wrap_args = [](const std::string& inner) { return "{" + inner + "}"; };
    TraceWriter w;
    for (std::size_t r = 0; r < runs.size(); ++r) {
        const AgentRunTrace& run = runs[r];
        const std::int32_t pid = static_cast<std::int32_t>(r + 1);
        w.process_name(pid, "run " + run.run_id);
        for (std::size_t s = 0; s < run.steps.size(); ++s) {
            const AgentStepTrace& step = run.steps[s];
            const std::int32_t tid = static_cast<std::int32_t>(s + 1);
            w.thread_name(pid, tid, "step " + step.step_id + " action=" + step.action_id +
                                        " obs=" + step.observation_id);
            std::string id_args;
            id_args += "\"run_id\":" + TraceWriter::quote(step.run_id);
            id_args += ",\"step_id\":" + TraceWriter::quote(step.step_id);
            id_args += ",\"action_id\":" + TraceWriter::quote(step.action_id);
            id_args += ",\"observation_id\":" + TraceWriter::quote(step.observation_id);

            std::string missing;
            std::uint64_t first_ts = 0;
            bool any_present = false;
            for (std::size_t p = 0; p < kAgentPhaseCount; ++p) {
                const AgentPhaseSpan& span = step.phases[p];
                const char* phase = agent_phase_name(static_cast<AgentPhase>(p));
                if (!span.present) {
                    if (!missing.empty()) missing += ',';
                    missing += phase;
                    continue;
                }
                if (!any_present || span.ts_ns < first_ts) {
                    first_ts = span.ts_ns;
                    any_present = true;
                }
                std::string args = id_args;
                args += ",\"phase\":" + TraceWriter::quote(phase);
                args += ",\"status\":\"present\"";
                args += ",\"start_ns\":" + std::to_string(span.ts_ns);
                if (span.has_end) {
                    args += ",\"end_ns\":" + std::to_string(span.end_ns);
                    args += ",\"duration_ns\":" + std::to_string(span.end_ns - span.ts_ns);
                } else {
                    args += ",\"end_ns\":\"missing\",\"duration_ns\":\"unknown\"";
                }
                args += ",\"source_pid\":";
                args += span.has_pid ? std::to_string(span.pid) : std::string("\"missing\"");
                args += ",\"source_cpu\":";
                args += span.has_cpu ? std::to_string(span.cpu) : std::string("\"missing\"");
                const std::uint64_t ts_us = span.ts_ns / 1000;
                if (span.has_end) {
                    w.slice(phase, ts_us, (span.end_ns - span.ts_ns) / 1000, tid, pid, wrap_args(args));
                } else {
                    w.instant("phase_start_only", ts_us, tid, pid, wrap_args(args));
                }
            }
            if (!missing.empty() && any_present) {
                std::string args = id_args;
                args += ",\"status\":\"missing\",\"missing_phases\":" + TraceWriter::quote(missing);
                w.instant("agent_step_incomplete", first_ts / 1000, tid, pid, wrap_args(args));
            }
        }
    }
    return w.finish();
}

inline bool write_agent_trace(const std::string& path, const std::vector<AgentRunTrace>& runs,
                              std::size_t& bytes_written, std::string& err) {
    const std::string json = agent_trace_to_perfetto(runs);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        err = "cannot open " + path + " for writing";
        return false;
    }
    out.write(json.data(), static_cast<std::streamsize>(json.size()));
    out.close();
    if (!out) {
        err = "failed to write " + path;
        return false;
    }
    bytes_written = json.size();
    return true;
}

}  // namespace robotrace
