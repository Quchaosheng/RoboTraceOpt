# RoboTraceOpt · 机器人/智能体跨层性能分析与诊断（RUA + CUA）

项目组合转向 **Robot-Use Agent（RUA）主导、CUA 纳入同一执行运行时** 后，RoboTraceOpt（保留仓库名）定位为**机器人/智能体跨层性能分析与诊断**。Agent 阶段时间线与领域无关，CUA 或 RUA 的调用方都可用同一组 `run_id/step_id/action_id/observation_id` 导出；已有格式 fixture，以及 2026-12-29 起从 `det-embodied-rt --live --export-trace` 真实 1 kHz 控制/推理事件转换的输入（只覆盖 plan/execute/observe），但仍没有真实 CUA/RUA/LLM 工具调用的采集：

- **Agent 阶段部分时间线（新，独立数据接口）**：读取 NDJSON 阶段事件（`plan` / `validate` / `dispatch` /
  `execute` / `observe` / `verify`），用统一 `run_id` / `step_id` / `action_id` / `observation_id` 关联，
  缺阶段明确标 `missing`，只对真实存在的边界计算耗时，输出可读报告与 Perfetto 兼容 JSON；报告末尾附
  阶段耗时聚合（present/missing/samples/p50/p95/max）、异常步列表与慢步 Top-N。它**不是真实采集器、
  不做自动归因**，也不进入旧 `WindowStats` 门禁，见 [docs/AGENT-TRACE.md](docs/AGENT-TRACE.md)。
  `tools/det_trace_to_agent_events.py` 把 `det-embodied-rt` 的 `--export-trace` 转成该输入；真实样本见
  [docs/evidence/](docs/evidence/README.md) §6。
- **旧 7 跳硬件控制链（保留，语义未改）**：把具身机器人单帧控制链拆成 7 跳，用内核 eBPF 探针 + 用户态打点 +
  GPU 硬件时钟三源采集，在用户态做乱序重排、分位数判定和 Perfetto 可视化；证据不足时明确说不知道，不硬归因。

C++20 主路径零第三方依赖（不需要 cmake/网络，`build.sh` 一键编译并跑完 40 项断言）。
Linux 采集侧另有 `bpf/`（eBPF CO-RE，需 libbpf/bpftool）与 `tools/perf_collector.c`（PMU，需
`perf_event_open` 权限）：无 root 时可以编译，但加载/打开会被内核拒绝——2026-12-14 的 Ubuntu 24.04
实测记录、精确报错与边界见 [docs/LINUX-VERIFY-2026-12-14.md](docs/LINUX-VERIFY-2026-12-14.md)。
无 root 时可用 `tools/linux_proc_collector.py` 只读 `/proc/<pid>/task/<tid>/{schedstat,status,stat}`
与 `/proc/<pid>/stat` 获取真实 OS 调度证据（每线程运行/排队累计时间、时间片、上下文切换增量、
utime/stime），导出 NDJSON 与 Perfetto 计数器 JSON；它只证明 OS 调度层，不是 GPU/DMA/CAN 证据，
也不冒充 7 跳 trace。用法与边界见 [docs/LINUX-PROC-COLLECTOR.md](docs/LINUX-PROC-COLLECTOR.md)，
2026-12-29 真实样本与复现命令见 [docs/evidence/README.md](docs/evidence/README.md)；eBPF/ftrace
仍是需要 `CAP_BPF`/root 的增强源。

## 分层与组件（每层都能单独验证）

| 层 | 职责 | 代码 | 怎么验证 |
|---|---|---|---|
| 采集层 | 内核探针 → ringbuf 事件（`sched_switch` / 直接回收 / CAN 发送） | `bpf/robo_causal.bpf.c` + `bpf/loader/` | **Linux 已编译**（clang 18 + libbpf 1.3.0）；`make -C bpf` 一键构建；**加载被 EPERM 阻塞**，见 Linux 验证文档 |
| 关联层 | 乱序事件 → 7 跳单帧路径，缺跳/倒序判 incomplete | `causal_dag.hpp` | `test_all.cpp` |
| 判定层 | 次序统计量证据门禁 + 来源标记（缺值保持未知）+ 跨钟源线性回归 | `admission_gate.hpp` / `clock_regress.hpp` | 单测 + CLI profile 分支 + CSV `unknown` 路径 |
| 导出层（旧 7 跳） | Perfetto 兼容 JSON（切片 / 因果连线 / 计数器 / 瞬时事件四种） | `trace_json.hpp` | `--trace` + `json.load` |
| Agent 阶段时间线（RUA/CUA 通用，新） | NDJSON 阶段边界 → 按 run/step 配对 + fail-closed 校验 → 报告（含阶段聚合/异常步/慢步 Top-N）+ Perfetto 兼容 JSON | `agent_trace.hpp` | `--agent-events` + `tests/test_agent_trace_cli.py` + `tests/test_det_trace_converter.py`；**数据接口，不是真实采集器/自动归因** |
| PMU 采集 | `perf_event_open` 读 cycles / instructions / LLC-miss → IPC | `tools/perf_collector.c` | **Linux 已编译**；实跑 `perf_event_open` → `EPERM`（`perf_event_paranoid=4`）；`make -C tools` |
| 无 root 替代 | 用户态 7 跳探针：真实 `CLOCK_MONOTONIC` + 真实 socket 阻塞唤醒 | `tools/usertrace_probe.py` | 已跑 30k 帧；**不是内核采集**，不能作调度/PMU 归因 |
| 无 root OS 调度采集 | 只读 `/proc` schedstat/status/stat → 每线程 NDJSON → Perfetto 计数器 JSON | `tools/linux_proc_collector.py` + `tools/proc_ndjson_to_perfetto.py` | `tests/test_linux_proc_collector.py`；真实 `det_rt_demo` 2.5 s 样本见 `docs/evidence/`；**OS 调度证据，非 GPU/DMA/7 跳** |

## 架构图

![RoboTraceOpt-v3 架构：三源采集 → 7 跳 DAG → 来源标记门禁 → Perfetto](docs/diagrams/04-robotraceopt.svg)

![证据门禁决策树：来源标记 + 次序统计量](docs/diagrams/07-evidence-gate.svg)

> 仓内图：`docs/diagrams/04-robotraceopt.svg`（架构）与 `docs/diagrams/07-evidence-gate.svg`（判定层展开）；PNG 预览同目录。
> 图源在交付包 `oss/docs/diagrams/src/`，由 `oss/docs/diagrams/build.sh` 重绘并复制到本仓（不要手改副本）。
> 图源不随本次文档更新重绘：图中仍可能显示旧测试数或旧 CLI 口径；当前口径以本文与
> [docs/AGENT-TRACE.md](docs/AGENT-TRACE.md) 为准（**40 项 / 9 组、`--synthetic` 必须显式、`--agent-events` 独立数据接口**）。

## 架构速查

```
 三源采集                                 骨架：7 跳因果 DAG（一帧一条路径）
 ┌──────────────────────────────┐
 │ eBPF CO-RE  (ringbuf 1<<20)  │          cam_sof ──▶ dma_sync ──▶ gpu_prefill
 │   sched_switch               │              │
 │   sched_wakeup               │          gpu_action ─▶ shm_swap ──▶ rt_wakeup
 │   direct_reclaim             │              │
 │   can_send (skb->len)        │              ▼
 ├──────────────────────────────┤          can_ack        （横轴 = 时间，竖排 = 因果序）
 │ 用户态打点                    │
 │   cam_sof / shm_swap / wakeup│   Event{ts_ns,frame_id,pid,cpu,hop}
 ├──────────────────────────────┤              │
 │ GPU 硬件时钟                  │              ▼
 │   fit_clock() 线性回归        │      build_paths()：按 frame 分组 → 按 ts 排序
 └──────────────────────────────┘              → 7 跳齐全且时间戳单调才 complete
                                               │
                    ┌──────────────────────────┼──────────────────────────┐
                    ▼                          ▼                          ▼
            每跳 mean / P99.9           evaluate() 三层证据门禁    TraceWriter → Perfetto
            总时延 P99.9                （次序统计量 + 来源门禁）    ph=X 切片 + ph=s/f 连线
```

## 构建与验证

```bash
./build.sh                                        # 编译三个二进制 + 跑 40 项断言
./build/rtopt_cli --synthetic --trace /tmp/trace.json
./build/rtopt_cli --synthetic --profile cache      # 演示"零抢占但 IPC 掉" → 候选原因 SuspectedCacheContention
./build/rtopt_cli --events in.csv --trace /tmp/trace.json   # CSV: ts_ns,frame_id,pid,cpu,hop
./build/rtopt_cli --agent-events tests/fixtures/agent_trace.ndjson --trace /tmp/agent_trace.json  # RUA 阶段部分时间线（数据接口）
python3 tests/test_agent_trace_cli.py             # Agent 阶段 CLI 端到端自检（含 Perfetto JSON 解析）
python3 tests/test_linux_proc_collector.py       # 无 root /proc 调度采集器 + Perfetto 转换自检
python3 tests/test_det_trace_converter.py        # det --export-trace → agent-events 转换自检
python3 tools/linux_proc_collector.py --help     # /proc 调度证据适配器（非 GPU/DMA/7 跳）
./build/chaos_bench --seconds 1
python3 tools/diagnosis_matrix.py             # 门禁诊断正确性矩阵自检（合成注入 + 缺源 CSV，非真实内核准确率）

# Linux 采集侧（不参与 build.sh；无 root 也能编译，运行需权限）
make -C bpf                                       # vmlinux.h → robo_causal.bpf.o → skeleton → loader；缺 libbpf 时自动拉到 third_party/
make -C bpf check                                 # 打印本机 paranoid / unprivileged_bpf_disabled / BTF / libbpf 位置
make -C tools && ./build/perf_collector --help    # PMU 采集器（需要 root/CAP_PERFMON）
python3 tools/usertrace_probe.py --frames 200 --out build/usertrace_200.csv  # 无 root 用户态 7 跳探针（占位语义，见文档）
```

> 输入必须显式指定：`rtopt_cli` 无参数不再默认跑合成器，而是打印 usage 并返回 64（退出码约定见
> [docs/AGENT-TRACE.md](docs/AGENT-TRACE.md) §6）。`--profile` / `--frames` 只适用于 `--synthetic`，
> `--trace-frames` 只适用于 `--synthetic` / `--events`；不适用组合是明确参数错误（64），不再警告后忽略。

**板端 / root 采集入口（交付包 `oss/board/`，仅本地包内有效）**：

```bash
# 本机 dry-run（x86 + ORT；含 RoboTraceOpt 构建/门禁/CSV/trace/usertrace；root 采集 4 项 SKIP）
cd ../board && ./run_board.sh --dry-run
# 板端（Orin 优先）跑完 00–04/06 后，root 下补真实采集（自动复用 board/out/latest），再重生成证据
sudo ./board/05_root_trace.sh && ./board/06_collect_evidence.sh
```

> 板端完整步骤、前置权限与证据回填见交付包 `../board/BOARD-RUNBOOK.md`（本仓库单独推 GitHub 时无 `board/`，以本 README 的 Linux 验证文档与 root 前置为准）。
> 板端 `05_root_trace.sh` 做三件事：PMU `perf_collector`（cycles/instructions/LLC→IPC）、eBPF `robo_loader`（ringbuf 真实内核事件）、ftrace/perf 短链（`sched:sched_switch`）；
> 需要 root 或 `CAP_BPF`+`CAP_PERFMON` + 可读 BTF/tracefs；**本机 dry-run 与无 root 环境均未取得真实内核数据**。

`build.sh` 用 `/usr/bin/clang++` 直编，`-std=c++20 -O2 -Wall -Wextra -Werror`，零告警；已在
Ubuntu 24.04 + clang 18.1.3 复跑（历史记录是 Apple clang 21 / macOS arm64）。
`.github/workflows/ci.yml` 在 ubuntu-24.04 + clang 上跑同一条脚本，外加门禁四分支冒烟（断言 verdict）、
CSV 采集路径、30k 用户态 CSV 必须 `InsufficientEvidence(2)`、轨迹 JSON 校验与 `chaos_bench`。
`CMakeLists.txt` 给 CI / Linux 用（Ubuntu 24.04 + cmake 3.28.3 已验证，`ctest` 1/1 通过）：

```bash
cmake -S . -B build && cmake --build build && ctest --test-dir build
```

### 门禁的六个 profile 分支都能跑到（合成 profile，注入输入显式标为已测，仅判定层演示；未声明受控干预/重复实验，只到候选原因）

| 命令 | 输入 | verdict | 退出码 |
|---|---|---|---|
| `--synthetic --profile nominal` | 30380 帧，P99.99 = 22.4 µs | `RefutedNominal` | 0 |
| `--synthetic --profile cache` | 0.2% 帧 +200 µs，零抢占，IPC 2.20→0.85 | `SuspectedCacheContention`（候选） | 0 |
| `--synthetic --profile preempt` | 同上尾延迟，另加 1200 次抢占 | `SuspectedSchedulerPreemption`（候选） | 0 |
| `--synthetic --profile queue` | 同上尾延迟，抢占=0、IPC 不变、回调排队等待 500 µs | `SuspectedApplicationQueueing`（候选） | 0 |
| `--synthetic --profile mixed` | 同上尾延迟，另加抢占 + IPC 下降 + 回调排队 | `ObservedTailLatency`（多因，拒绝单因） | 0 |
| `--synthetic --profile skew` | 同上尾延迟，跨时钟源残差 100 µs > 10 µs | `InsufficientEvidence` | 2 |
| `--synthetic --frames 200` | 196 个窗口 < 29956 | `InsufficientEvidence` | 2 |

`InsufficientEvidence` 的退出码是 `2`：1-1e-4 分位在 95% 置信度下至少需要 29956 个窗口，
样本不够时门禁必须回答"不知道"，而不是拿 196 个样本外推 P99.99。显式 `--synthetic` 且未给 `--frames` 时
合成器给 31000 帧，让默认合成运行落在确定结论上；`--frames 200` 用来看"证据不足"这条分支。

### 来源标记：缺值保持未知，不硬归因

`WindowStats` 的五个来源标记（`jitter_measured` / `drops_measured` / `clock_skew_measured` /
`preempt_measured` / `ipc_measured`）**默认全部 false（未测）**；`evaluate()` 只有在来源齐全时才下结论，
否则返回 `InsufficientEvidence`，并由 `evaluate_with_reason()` 给出可打印的 `reason`：

| 条件（来源齐全时） | verdict | `reason` 摘要 |
| --- | --- | --- |
| 样本 < 29956 | `InsufficientEvidence` | `too few samples ...` |
| 已测 drops > 0 / 已测对时误差 > 10 µs | `InsufficientEvidence` | `ringbuf drops > 0 ...` / `clock skew > 10us ...` |
| 任一来源未测（含只有整帧总延迟） | `InsufficientEvidence` | `... not measured` |
| 尾抖动 ≤ 50 µs | `RefutedNominal` | `measured tail jitter <= 50us: nominal` |
| 抢占 > 0 且 IPC 未显著下降（≥ 基线 65%），且无回调排队信号 | `SuspectedSchedulerPreemption`；若 `intervention_tested && reproduced` 且已测回调排队（`callback_wait_measured`，确认其未超阈值）则 `ConfirmedSchedulerPreemption`；未测排队时保持 `Suspected`，因为无法排除应用排队这一竞争原因 | `preemption > 0 with IPC not dropped ...` |
| 零抢占且 IPC < 基线 65%，且无回调排队信号 | `SuspectedCacheContention`；若 `intervention_tested && reproduced` 且已测回调排队（`callback_wait_measured`，确认其未超阈值）则 `ConfirmedCacheContention`；未测排队时保持 `Suspected` | `zero preemption with IPC dropped below 65% of baseline ...` |
| `callback_wait_measured && callback_queue_wait_ns > 50µs`，且抢占/IPC 正常 | `SuspectedApplicationQueueing`；若 `intervention_tested && reproduced` 则 `ConfirmedApplicationQueueing` | `callback queue wait > 50us ...` |
| 抢占 > 0 且 IPC 也 < 65%（混杂），回调排队与其它候选并存（多因素），或尾超阈值但无任何候选 | `ObservedTailLatency` | `mixed: ...` / `multiple candidate causes: ...` / `tail > 50us observed but neither ...` |

`--synthetic` 的六个 profile 分支由 `--profile` 注入尾延迟/IPC/抢占/排队，**显式标记为已测（仅用于判定层演示）**，
因此四分支命令与退出码不变；但未声明受控干预/重复实验，cache/preempt 只到 `Suspected*`。`--events` 的真实 CSV 只计样本数与完整帧比例，**jitter / drops / 对时 / 抢占 / IPC
全部标 `unknown`**，不再把整帧总延迟 P99.99 填进 `p9999_jitter_ns` 冒充调度抖动，报告会打印完整帧比例、
`unknown` 标注与 `reason`。30k 用户态探针 CSV 因此判 `InsufficientEvidence`（退出码 2）；`--profile` 与
`--events` / `--agent-events` 组合是明确参数错误（退出码 64），不再警告后忽略，也不注入合成值。

### 三层证据等级：Observed / Suspected / Confirmed

`Verdict` 自 2026-12-17 起分三层（`verdict_level()` 可打印等级）：

| 等级 | verdict | 含义 |
| --- | --- | --- |
| Observed | `ObservedTailLatency` | 观察到超阈值尾延迟，但原因未定（抢占与 IPC 同降混杂，或两者都不支持候选） |
| Suspected | `SuspectedCacheContention` / `SuspectedSchedulerPreemption` / `SuspectedApplicationQueueing` | 有测量信号支持某个候选原因，尚未做因果验证 |
| Confirmed | `ConfirmedCacheContention` / `ConfirmedSchedulerPreemption` / `ConfirmedApplicationQueueing` | 候选条件成立，`WindowStats.intervention_tested`（受控干预）与 `reproduced`（独立重复实验）同时为 true，且竞争候选（应用回调排队）已用 `callback_wait_measured` 采集并排除 |

`intervention_tested` / `reproduced` 默认 false（未做），所以仅凭 IPC 下降或抢占计数永远只到 `Suspected*`：
IPC 下降不单独证明缓存争用，抢占存在也不证明它是该次尾延迟主因。CLI 只从合成/CSV 输入得出 `Suspected*` / `ObservedTailLatency` / `RefutedNominal` / `InsufficientEvidence`，不会伪造 `Confirmed*`。

### Agent 阶段部分时间线（RUA 主导方向）

```bash
./build/rtopt_cli --agent-events tests/fixtures/agent_trace.ndjson --trace /tmp/agent_trace.json
```

输入是 NDJSON：每行一个真实阶段边界，必填 `run_id` / `step_id` / `action_id` / `observation_id` /
`phase` / `ts_ns`，可选 `end_ns` / `pid` / `cpu`；`phase ∈ plan, validate, dispatch, execute, observe, verify`。
输出按 `(run_id, step_id)` 排序，逐步打印 `present` / `missing` 阶段与耗时，并写出 Perfetto 兼容 JSON
（`ph=X` 切片、`phase_start_only` / `agent_step_incomplete` 瞬时标注、run/step 轨道元数据）。

- **阶段耗时聚合（2026-12-29）**：报告末尾追加 `phase latency summary`（每阶段
  `present/missing/samples/unknown_end_count` 与 nearest-rank `p50/p95/max` 毫秒）、`anomalous steps`
  （缺阶段 step 列表）与 `slow steps top-N`（按 `step.elapsed_ns`，只排名有 `end_ns` 的 step；
  `--top-n N` 默认 5，仅 `--agent-events` 可用）。缺 `end_ns` 计 `unknown_end_count` 不补 0，缺阶段
  不进入分位；口径见 [docs/AGENT-TRACE.md](docs/AGENT-TRACE.md) §5.1。
- **缺阶段不计 0**：`missing` 只列名字，不生成 phase 行；该 step 没有任何 `end_ns` 边界时
  `elapsed_ns` 为 `unknown`，有边界时也只是 `max(end_ns) − min(ts_ns)` 的**已观测边界跨度**。
- **不伪造因果/测量**：不输出 `ph=s/f` 因果 flow、不写 `"cat":"causal"`、不构造 `WindowStats`、
  不置任何 measured 标记、不打印 `verdict` / `level` / `gate` 行；Agent 输入不会进入旧门禁结论。
- **fail-closed**：重复同阶段、同一 step 的 `action_id` / `observation_id` 冲突、时间倒序/重叠、
  `end_ns < ts_ns`、缺失/空关联 id、NaN/小数/负数/溢出、畸形行、未知字段一律报错并返回 65，
  不输出部分报告、不写 trace。
- 定位与边界：这是**数据接口 / 时间线切片**，不是真实 RUA 采集器，也未接任何真实 agent 框架；
  schema 全文、示例、缺失语义与未验证边界见 [docs/AGENT-TRACE.md](docs/AGENT-TRACE.md)。

### 轨迹里的四种事件

| ph | 用途 | 本仓怎么用 |
|---|---|---|
| `X` | 切片（有起止） | 每跳一个 |
| `s` / `f` | 因果连线 | 同帧相邻两跳之间 |
| `C` | 计数器（画成曲线） | 每完整帧 `frame_latency_us`，可再挂 `llc_miss_rate` |
| `i` | 瞬时事件 | 缺跳帧打一个 `incomplete_frame` |

旧链路完整性只认 `PathResult.complete`：不完整帧（缺跳、重复 hop、时间倒序/相等）不画 `s/f` 因果连线，也不写有效帧延迟——不完整帧只打 `incomplete_frame` 标注，不写 `frame_latency_us` 计数器（不再用 0 冒充延迟样本）；`--trace` 写入失败（打不开、`fwrite`/`fflush`/`fclose` 失败）返回退出码 65。

200 帧的默认轨迹：297,364 字节 / 3992 个 `traceEvents` = 1396 切片 + 2392 条 flow（s/f 各 1196）
+ 200 个计数器 + 4 个瞬时事件（`json.load` 通过）。

`tools/perf_collector.c` 是 Linux 上的硬件 PMU 采集器，输出 IPC 直接喂给
`WindowStats::stressed_ipc`（并需置 `ipc_measured=true`）——否则那个字段只能手填，而手填的数字经不起追问。
无 `perf_event` 权限时它不会输出任何数字，而是以退出码 1 报 `EPERM`（2026-12-14 实跑即如此）。

`--frames` 与 `--profile` 都是合成器开关，只影响 `--synthetic`；与 `--events` / `--agent-events` 组合会返回
参数错误（退出码 64）。无参数运行返回 usage 错误（64），不会默认跑合成器。
CSV 只有时间戳：完整帧比例可以由 `complete / frames` 算出，但丢事件数、对时误差、抢占计数与 IPC 未知
（报告标 `unknown`）；整帧总延迟 P99.99 只作为帧时延展示，不能冒充调度抖动，因此 CSV 报告不做抢占/缓存归因。

## 状态

2026-12-14 在 Ubuntu 24.04 / x86_64 / clang 18.1.3（无 root）上的实测；逐条命令与原始输出摘要见
[docs/LINUX-VERIFY-2026-12-14.md](docs/LINUX-VERIFY-2026-12-14.md)。

| 组件 | 状态 | 证据 |
| --- | --- | --- |
| `./build.sh` + 测试 | **已验证（Linux 2026-12-14；macOS 2026-12-17 复跑）** | Ubuntu 24.04 / clang 18.1.3 零告警；2026-12-17 加入应用排队候选与多因拒判后 `ALL PASS (31 checks)`；加入 Agent 阶段测试与动态直方图后 `ALL PASS (40 checks)` / 9 组（macOS Apple clang 复跑） |
| `rtopt_cli --synthetic` | **已验证（Linux）** | 未给 `--frames` 时 31000 帧 → 30380 complete / 620 incomplete（合成器每 50 帧丢一跳），`RefutedNominal`，退出码 0；各 profile 退出码与旧版一致（cache/preempt 现为 `Suspected*`） |
| `rtopt_cli --trace` | **已验证（Linux）** | 截前 200 帧 → 297,364 字节 / 3992 个 `traceEvents`，`json.load` 通过 |
| `rtopt_cli --agent-events`（RUA 数据接口） | **已验证（macOS 2026-12-17；2026-12-29 Linux 复跑含阶段聚合 + det 真实 trace 转换样本）** | `tests/fixtures/agent_trace.ndjson`（11 行 / 2 run / 3 step）：完整链 `elapsed_ns=100000000`、缺阶段 `missing: validate,dispatch,verify`、只有起点边界 `elapsed_ns: unknown`；报告末尾阶段耗时聚合、异常步列表与慢步 Top-N；Perfetto JSON 18 个事件 `json.load` 通过；`tests/test_agent_trace_cli.py` 13/13。另：`det_trace_to_agent_events.py` 把 det `--export-trace`（真实 CLOCK_MONOTONIC 控制 1 kHz + ORT 推理事件，2 s 切片）转成 agent-events（bound_idle 5718 条 / bound_stress_infer 5422 条），`rtopt_cli` 输出 Perfetto JSON 9733 / 9431 个事件；`tests/test_det_trace_converter.py` 2/2；validate/dispatch/verify 全 missing，**仍不是 LLM/工具/机器人 agent 采集或因果归因** |
| 来源标记与缺值判定 | **已验证（Linux）** | 5 个来源默认未测；缺任一来源 → `InsufficientEvidence`；零抢占+IPC 正常 / 抢占+IPC 同降 → `ObservedTailLatency`；仅信号支持 → `Suspected*`；新增回调排队（`callback_wait_measured`）候选与多因拒绝单因；每结论带 `reason`；gate+provenance 断言覆盖三层证据等级、应用排队候选与多因拒判；`tools/diagnosis_matrix.py` 9/9 场景一致 |
| `rtopt_cli --events` | **已验证（Linux）** | fixture（13 事件）→ 1 complete / 1 incomplete（`complete_ratio: 50.000%`），退出码 2；30k 帧用户态探针 CSV → 30,000 complete（`100.000%`），`InsufficientEvidence`（`reason: jitter not measured`），退出码 2；不再用占位值归因 |
| `chaos_bench` | **已验证（Linux，降级路径）** | 见下：`policy=none`（`SCHED_FIFO`/`nice -10` 均被拒），两组都在 `SCHED_OTHER`，不是优先级 A/B |
| `bpf/robo_causal.bpf.o` + loader | **已编译；加载被权限阻塞** | `clang -target bpf` 编出 966 KB CO-RE 对象（`.BTF`/`.BTF.ext` + 4 个探针）；`bpftool gen skeleton` + 2.3 MB loader；实跑 libbpf 报 `Operation not permitted`，退出码 1 |
| `tools/perf_collector` | **已编译；PMU 被权限阻塞** | gcc 13 / clang 18 `-Werror` 零告警；实跑 `perf_event_open` → `Permission denied (errno=13)`，退出码 1 |
| ftrace / perf 真实短链 | **被权限阻塞** | `/sys/kernel/tracing` 为 root-only；`perf record -e sched:sched_switch` 报无权限读 tracefs，见文档 |
| `tools/usertrace_probe.py` | **已验证（用户态替代，非内核采集）** | 30k 帧：总时延 mean 315.543 µs / P99.9 686.340 µs / max 1739.639 µs；真实时间戳 + 真实 socket 唤醒，7 跳语义为占位 |
| `tools/linux_proc_collector.py` + `proc_ndjson_to_perfetto.py` | **已验证（Linux 2026-12-29，无 root，真实 OS 调度证据）** | `det_rt_demo` 采样 2.5 s / 50 ms：2.502 s、51 轮、80 行 NDJSON、2 个 tid（51 + 29 行）；Perfetto 83 个事件（80 `C` + 3 `M`，无 `X/s/f`/causal）；`tests/test_linux_proc_collector.py` 4/4；样本与复现见 [docs/evidence/README.md](docs/evidence/README.md)；**不是 GPU/DMA/CAN 证据或 7 跳 trace** |
| `bpf/robo_causal.bpf.c`（真实加载） | 待 root / 真机 | 需 root 或 `CAP_BPF`+`CAP_PERFMON`，且 `unprivileged_bpf_disabled` 放宽；本次未加载成功 |
| GPU 硬件时钟回归 | 待真机 | `fit_clock()` 只有合成数据单测（slope 1.0000005，残差 < 1 ns），无真实采样 |
| Orin 端到端 | 未采集 | 本机无 Orin / 无 Jetson；board 板端流程与 `05_root_trace.sh` 已就绪，待上板 |
| 板端 `05_root_trace.sh`（root） | 未验证（本机 dry-run SKIP / 无 root） | 交付包 `board/BOARD-RUNBOOK.md` §7；需要真机 root + CAP_BPF/CAP_PERFMON + tracefs/BTF |

## 实测：chaos_bench（Linux x86_64，2026-12-14；另附历史 macOS 结果）

`./build/chaos_bench --seconds 5` 与 `--seconds 1` 在 Ubuntu 24.04 / i9-13980HX 的一次输出
（1kHz 控制环，2 个 32 MB memset 风暴线程 + 1 个 `yield` 干扰线程，抖动 = |唤醒时刻 − 截止时刻|）：

| run | group | policy | samples | P50 | P99 | P99.9 | P99.99 | preempt |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 5 s | bare | none | 5000 | 128.98 µs | 262.65 µs | 382.27 µs | 784.69 µs | 0 |
| 5 s | guarded | none | 5000 | 56.97 µs | 147.17 µs | 296.32 µs | 1008.06 µs | 1 |
| 1 s | bare | none | 1000 | 69.71 µs | 175.14 µs | 219.58 µs | 234.31 µs | 0 |
| 1 s | guarded | none | 1000 | 58.66 µs | 134.18 µs | 191.86 µs | 221.19 µs | 0 |

**边界（必须一起读）**：

- `policy=none`：无 root 时 `sched_setscheduler(SCHED_FIFO)` 与 `setpriority(-10)` 都返回 `EPERM`
  （`RLIMIT_NICE=0`），`guarded` 退化为 `SCHED_OTHER`，与 `bare` 没有优先级差异；程序会打印同样的降级提示。
  所以这张表**不是**优先级 A/B，也不能读成「guarded 优化有效/无效」：两次 5 s 运行里谁的尾延迟更高并不固定
  （另一次 5 s：bare P50 58.11 µs / guarded P50 155.62 µs），符合风暴线程 + CFS 调度的随机性。
- 这里测的是 `sleep_until` 的**唤醒偏差**，不是 RT 调度上界；~57–129 µs 的 P50 是这台机器的
  CFS/timer 粒度与风暴负载下的表现，不跨机器比较，也不当作调度保证。

历史记录（macOS arm64，非 Linux、非 Orin；当时 `guarded` 用 `qos:user-interactive`）：

| group | policy | samples | P50 | P99 | P99.9 | P99.99 | preempt |
| --- | --- | --- | --- | --- | --- | --- | --- |
| bare | none | 1000 | 203.46 µs | 241.29 µs | 250.83 µs | 255.58 µs | 0 |
| guarded | qos:user-interactive | 1000 | 203.96 µs | 241.08 µs | 300.42 µs | 2247.42 µs | 1 |

这一跑里 `guarded` 的尾部反而更差：macOS 的 QoS 只是提示，压不住风暴线程的抢占。
不要把它读成"A/B 有优化效果"，它只是把两组都跑了一遍并把策略如实打出来。

`~200 µs` 的 P50 **是 macOS `sleep_until` 的调度粒度下限，不是本仓库优化出来的结果**；
这类数字每次运行都会浮动，不能跨机器比较。Linux 上同一个循环会先试 `SCHED_FIFO:80`，失败退
`nice -10`，再失败如实标 `none`，代码路径是 `#ifdef __linux__` 下的 `boost_priority()`。

**本仓库没有 Orin / Jetson / GPU 上的任何实测数据，README 里也不会出现。**

### 板端 / root 采集的证据边界

- 本机（Ubuntu 24.04 x86_64，无 root、无 GPU；2026-12-17 macOS 复跑）能证明的是：**编译通过、40 项断言、Agent 阶段 CLI 自检 13/13（格式 fixture，含阶段聚合）、det 真实 trace 转换自检 2/2、合成分支（nominal/cache/preempt/queue/mixed/skew）、诊断正确性矩阵 9/9 自检、CSV 缺来源判定、Perfetto 导出、用户态探针、无 root `/proc` 调度采集器与 2026-12-29 真实 `det_rt_demo` 样本（OS 调度证据，非 GPU/DMA/7 跳）、det `--export-trace` 真实 1 kHz 控制/推理事件转成 Agent 阶段输入、权限阻塞记录**。
- 不能证明的是：真实 eBPF 加载/attach、真实 PMU IPC/LLC、ftrace 短链、GPU 硬件时钟对时、Orin 端到端；这些都**待板端 root 采集**。
- 板端采集后按 `board/out/<run>/BOARD-EVIDENCE.md` §6/§7/§8 与本仓 `docs/LINUX-VERIFY-2026-12-14.md` 回填；**未实际采到的来源保持未测 → `InsufficientEvidence`**，
  不得用占位 IPC/抢占/整帧延迟换一个“确定结论”。

## 目录

```
include/robotrace/   7 个纯头文件库（event / histogram / clock_regress / admission_gate /
                     causal_dag / trace_json / agent_trace）—— 全部 header-only，无 .cpp
src/                 rtopt_cli（采集→报告→Perfetto）、chaos_bench（1kHz 抖动 A/B）
tests/test_all.cpp   40 项自写断言 / 9 组（含 6 项来源标记与缺值判定 + 三层证据等级 + 应用排队/多因拒判 + 7 项 Agent 阶段时间线断言 + 动态直方图长样本断言），零测试框架
tests/test_agent_trace_cli.py  Agent 阶段 CLI 端到端自检 13 例（std lib unittest：报告、阶段聚合、Perfetto JSON、fail-closed、参数契约）
tests/test_linux_proc_collector.py  无 root /proc 调度采集器 + Perfetto 转换自检 4 例（需要 Linux /proc）
tests/test_det_trace_converter.py  det --export-trace → agent-events 转换自检 2 例
tests/fixtures/agent_trace.ndjson  Agent 阶段 NDJSON 格式 fixture（完整链 / 缺阶段 / 只有起点边界；非真实采集）
bpf/                 Linux CO-RE 探针源码 + 用户态 loader + Makefile + setup_libbpf.sh（无 root 本地构建 libbpf）
tools/               perf_collector.c（PMU）+ usertrace_probe.py（无 root 用户态 7 跳探针）+ linux_proc_collector.py（无 root /proc 调度证据）+ proc_ndjson_to_perfetto.py + det_trace_to_agent_events.py + Makefile
docs/AGENT-TRACE.md  Agent 阶段输入 schema、示例、校验规则、缺失语义、Perfetto 约定与未验证边界
docs/LINUX-PROC-COLLECTOR.md  /proc 调度证据采集器用法、字段口径、Perfetto 转换与边界
docs/evidence/       2026-12-29 det_rt_demo 2.5 s 真实 /proc 样本 + Perfetto JSON + 复现说明
docs/DESIGN.md       机器人智能体跨层分析定位、Agent 阶段部分时间线设计、旧 7 跳 DAG、门禁次序统计量、来源标记与缺值未知、sched_ext 6.12+ 与 5.15 回退
docs/LINUX-VERIFY-2026-12-14.md   Linux 实测/阻塞/边界、与 §06 的对应、合回公开仓建议
third_party/         本地 libbpf 源码与构建产物（.gitignore，不入库）
```

关于 GitHub 语言占比：`.gitattributes` 把 `bpf/**` 标成 C、`docs/**` 标成 documentation，
所以仓库语言条主要是 C + C++；`tools/usertrace_probe.py` 会让语言条多一项 Python（辅助探针，非内核采集）。

## 许可

MIT，见 [LICENSE](LICENSE)。
