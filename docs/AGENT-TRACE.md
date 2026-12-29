# Agent 阶段部分时间线（RUA / CUA 通用）

> 定位：RoboTraceOpt 现定位为 **机器人/智能体跨层性能分析与诊断**（RUA 主导，CUA 共用执行运行时；该接口与领域无关）。
> 本文描述的 Agent 阶段入口是一条**独立、保守的数据接口**：读取 NDJSON 阶段事件、按
> `run_id` / `step_id` 配对，输出可读报告与 Perfetto 兼容 JSON。**它不是真实采集器，不做自动归因，
> 也不进入旧 `WindowStats` / 7 跳门禁。** 旧的 eBPF / PMU / 7 跳硬件控制链路径保留，语义未改。

## 1. 做什么 / 不做什么

做：

- 解析每行一个 JSON 对象的 NDJSON（空行忽略，空输入报错）；
- 用统一关联 id（`run_id`、`step_id`、`action_id`、`observation_id`）把阶段事件归到 run/step；
- 按规范阶段顺序列出每个 step 的 present / missing 阶段，只对真实存在的边界计算耗时；
- 导出 Perfetto 可加载的 JSON（切片 / 瞬时标注 / 轨道元数据）供时间线查看；
- 对重复阶段、关联冲突、倒序/重叠、`end_ns < ts_ns`、缺失/空关联 id、NaN/畸形行 fail-closed
  （明确报错、非零退出码、不输出部分报告、不写 trace）。

不做（未验证边界见第 8 节）：

- 不采集真实 agent / LLM / 工具 / 机器人运行数据；仓库没有接任何真实 RUA 框架；
- 不从阶段时间线推断因果：**不输出 `ph=s/f` 因果 flow，不输出 verdict，不构造 `WindowStats`，
  不置 `jitter_measured` / `drops_measured` / `clock_skew_measured` / `preempt_measured` /
  `ipc_measured` / `callback_wait_measured` 等任何 measured 标记**；
- 不做跨时钟域对时、缺失补值（不把缺失阶段当 0）、异常隔离续跑；
- 不修改旧 7 跳（`Hop` / `causal_dag.hpp` / `admission_gate.hpp`）语义。

## 2. 输入 schema（NDJSON）

每行一个扁平 JSON 对象（嵌套对象/数组不支持）；空行与纯空白行忽略；空输入是错误。
**未知字段、重复 key、尾随垃圾直接拒绝**。字段如下：

| 字段 | 类型 | 必填 | 约束 / 语义 |
|---|---|---|---|
| `run_id` | string | 是 | 非空、无控制字符；一次 run 的关联 id |
| `step_id` | string | 是 | 非空、无控制字符；run 内一步的关联 id |
| `action_id` | string | 是 | 非空、无控制字符；同一 `(run_id, step_id)` 内所有事件必须一致 |
| `observation_id` | string | 是 | 非空、无控制字符；同一 `(run_id, step_id)` 内所有事件必须一致 |
| `phase` | string | 是 | `plan` / `validate` / `dispatch` / `execute` / `observe` / `verify` |
| `ts_ns` | unsigned int | 是 | 阶段开始边界（纳秒）；只接受十进制整数，拒绝负数/小数/指数/NaN/溢出 |
| `end_ns` | unsigned int | 否 | 阶段结束边界；必须 `>= ts_ns`；缺失时该阶段时长为 `unknown`（不是 0） |
| `pid` | int | 否 | `0..2147483647`；原始进程 id，写进 Perfetto args（缺失时写 `"missing"`） |
| `cpu` | int | 否 | `0..2147483647`；原始 CPU 编号，写进 Perfetto args（缺失时写 `"missing"`） |

说明：

- 所有时间戳必须来自同一时钟域（由输入方保证；本工具不做对时或换算）。
- 字符串按 JSON 规则解码（支持 `\"`、`\\`、`\/`、`\b`、`\f`、`\n`、`\r`、`\t` 与非代理对的
  `\uXXXX`）；控制字符（`< 0x20`）不允许出现在 id 字段。
- 规范阶段顺序：`plan → validate → dispatch → execute → observe → verify`。
- 一个 `(run_id, step_id)` 只描述一个 action 与一个 observation；同一 step 内出现不同
  `action_id` / `observation_id` 视为关联冲突并失败。
- 格式 fixture 见 [`tests/fixtures/agent_trace.ndjson`](../tests/fixtures/agent_trace.ndjson)：
  3 个 step 分别覆盖完整链、缺阶段 + 部分缺 `end_ns`、只有起点边界。

## 3. CLI 用法与示例

```bash
./build.sh
./build/rtopt_cli --agent-events tests/fixtures/agent_trace.ndjson
./build/rtopt_cli --agent-events tests/fixtures/agent_trace.ndjson --trace /tmp/agent_trace.json
python3 tests/test_agent_trace_cli.py
```

输入示例（一行一个阶段边界；行顺序可以乱序）：

```jsonl
{"run_id":"run-001","step_id":"step-1","action_id":"act-0001","observation_id":"obs-0001","phase":"plan","ts_ns":1000000000,"end_ns":1010000000,"pid":4242,"cpu":3}
{"run_id":"run-001","step_id":"step-1","action_id":"act-0001","observation_id":"obs-0001","phase":"validate","ts_ns":1010000000,"end_ns":1015000000,"pid":4242,"cpu":3}
{"run_id":"run-001","step_id":"step-2","action_id":"act-0002","observation_id":"obs-0002","phase":"plan","ts_ns":2000000000,"end_ns":2004000000,"pid":4242,"cpu":2}
{"run_id":"run-001","step_id":"step-2","action_id":"act-0002","observation_id":"obs-0002","phase":"observe","ts_ns":2050000000}
```

报告示例（fixture 的 stdout 节选）：

```text
=== RoboTraceOpt agent trace report ===
source        : tests/fixtures/agent_trace.ndjson
scope         : agent phase partial timeline (data interface + timeline slice only; not measured WindowStats; no causal verdict)
events        : 11  runs: 2  steps: 3
phase_order   : plan validate dispatch execute observe verify

run run-001  steps=2
  elapsed_ns: 1050000000 (observed boundary span)
  step step-1  action_id=act-0001  observation_id=obs-0001
    present : plan,validate,dispatch,execute,observe,verify
    missing : none
    phase   : plan ts_ns=1000000000 end_ns=1010000000 dur_ns=10000000
    ...
    elapsed_ns: 100000000 (observed boundary span)
  step step-2  action_id=act-0002  observation_id=obs-0002
    present : plan,execute,observe
    missing : validate,dispatch,verify
    phase   : plan ts_ns=2000000000 end_ns=2004000000 dur_ns=4000000
    phase   : execute ts_ns=2010000000 end_ns=2050000000 dur_ns=40000000
    phase   : observe ts_ns=2050000000 end_ns=unknown dur_ns=unknown
    elapsed_ns: 50000000 (observed boundary span)

run run-002  steps=1
  elapsed_ns: unknown (no end boundary observed)
  step step-1  action_id=act-0101  observation_id=obs-0101
    present : plan,validate
    missing : dispatch,execute,observe,verify
    phase   : plan ts_ns=3000000000 end_ns=unknown dur_ns=unknown
    phase   : validate ts_ns=3001000000 end_ns=unknown dur_ns=unknown
    elapsed_ns: unknown (no end boundary observed)
```

Agent 模式**不会**打印 `gate` / `verdict` / `level` 行，也不会构造 `WindowStats` 或调用 `evaluate()`。

阶段耗时聚合与异常步摘要追加在同一份 stdout 的末尾（原有逐步明细不变）：

```text
phase latency summary (ms; nearest-rank p50/p95 over present phases with end_ns; missing phases excluded; present without end_ns counted as unknown_end_count, not 0):
phase       present  missing  samples  unknown_end_count     p50_ms     p95_ms     max_ms
plan              3        0        2                  1      4.000     10.000     10.000
validate          2        1        1                  1      5.000      5.000      5.000
dispatch          1        2        1                  0      5.000      5.000      5.000
execute           2        1        2                  0     40.000     70.000     70.000
observe           2        1        1                  1      5.000      5.000      5.000
verify            1        2        1                  0      5.000      5.000      5.000

anomalous steps (missing phases):
  run-001 / step-2 : missing=validate,dispatch,verify
  run-002 / step-1 : missing=dispatch,execute,observe,verify

slow steps top-5 (by step.elapsed_ns, descending; only steps with an observed end boundary are ranked):
  1. run-001 / step-1  elapsed_ns=100000000 (100.000 ms)
  2. run-001 / step-2  elapsed_ns=50000000 (50.000 ms)
  counts: with_elapsed=2  listed=2  elapsed_unknown=1
```

### 3.1 真实输入：从 `det-embodied-rt --export-trace` 转换（2026-12-29）

`tools/det_trace_to_agent_events.py` 把 `det_rt_act_runner --live --export-trace out.ndjson`
的 `CLOCK_MONOTONIC` 纳秒事件转成上面的 agent-events schema，作为一条**真实运行**（不是格式
fixture）的 Agent 阶段输入：

```bash
python3 tools/det_trace_to_agent_events.py --input det_live.ndjson \
  --output det.agent.ndjson [--max-duration-ms 2000]
./build/rtopt_cli --agent-events det.agent.ndjson --trace det.perfetto.json
```

映射（只做边界配对，不改写时间戳、不补缺失）：

| det 事件 | agent 阶段 |
|---|---|
| ctrl tick `servo_wake` → `rtc_tick.ts_ns` | `plan` |
| ctrl tick `rtc_tick` 自身跨度 | `execute` |
| ctrl tick `cmd_emit` 瞬时 | `observe`（只在命令真正下发时存在） |
| infer frame `obs_capture` → `infer_start` | `plan`（`step_id=frame-NNNNNN`） |
| infer frame `infer_start` → `infer_end` | `execute` |
| infer frame `infer_end` → `publish` | `observe` |

`validate` / `dispatch` / `verify` 不在 det trace 里，按缺失处理（`missing`，不补 0、不插值）。
不完整的 tick/frame（缺关键边界）跳过并在转换摘要里计数（`dropped_ticks` / `dropped_frames`）；
`ok:false` 的 `rtc_tick` 仍按时间边界参与（`ok` 不映射为阶段成败）。`--max-duration-ms N` 只保留
首个事件后 N ms 内完整 step，用于生成短证据。输出 NDJSON 可直接喂给 `rtopt_cli --agent-events`，
报告末尾的阶段聚合与慢步 Top-N 对所有 step 生效。

2026-12-29 本机真实样本（trace 来自 `det-embodied-rt` 8 s live A/B，切片 2 s）：
`bound_idle` → events=23805、agent_events=5718、ticks=2000、frames=7；
`bound_stress_infer` → events=23466、agent_events=5422、ticks=2000、frames=4；
样本与命令见 `docs/evidence/README.md` §6。这是 **det 1 kHz 控制循环与推理线程的真实
`CLOCK_MONOTONIC` 事件**，不是 LLM/工具调用的真实 agent 数据；映射只覆盖 plan/execute/observe。

## 4. 配对与校验规则（fail-closed）

1. 按 `(run_id, step_id)` 字典序（字节序）排序，再按规范阶段顺序排列；同一 step 内可乱序输入，
   但乱序只指**输入行顺序**，不豁免时间一致性检查。
2. 同一 `(run_id, step_id)` 内所有事件必须有相同 `action_id` 和 `observation_id`，否则
   `correlation conflict`。
3. 同一 `(run_id, step_id, phase)` 出现两次（即使内容完全相同）→ `duplicate phase`。
4. 阶段自身 `end_ns < ts_ns` → 解析或配对阶段即失败。
5. 同一 step 内，按规范顺序相邻的两个 present 阶段：后者 `ts_ns` 不得小于前者 `ts_ns`
   （`time reversal`）；前者有 `end_ns` 时，后者 `ts_ns` 不得小于前者 `end_ns`
   （`time reversal/overlap`）。时间戳相等允许（真实零时长边界）。
6. 缺失阶段不参与相邻检查；上面的「相邻」指相邻的 present 阶段。
7. 任意错误：stderr 打印 `rtopt_cli: agent-events rejected: ...`（解析/重复/冲突错误带行号或
   run/step/phase），**退出码 65**，stdout 不输出部分报告，不写出 trace 文件。

## 5. 缺失与耗时语义

- `present` 只列真实出现的阶段；`missing` 列出未出现的规范阶段（全部齐全时写 `none`）。
  缺失阶段没有 `phase` 行、不补 0、不插值、不推算时长。
- 阶段耗时 `dur_ns = end_ns - ts_ns`，仅当 `end_ns` 存在时计算；否则 `end_ns=unknown`
  `dur_ns=unknown`，该阶段仍是 present（只观测到开始边界）。
- step 的 `elapsed_ns`：仅当该 step 至少有一个 present 阶段带 `end_ns` 时，
  取 `max(end_ns) − min(ts_ns)`；否则打印 `unknown (no end boundary observed)`。
  它是**已观测边界跨度**，不是任务总时长；缺失阶段与无 `end_ns` 的阶段不会延长它。
- run 的 `elapsed_ns`：对该 run 所有 present 阶段做同样的边界跨度计算；没有任何 `end_ns` 时为
  `unknown`。
- 缺失/无边界不计 0，也不据此给任何阶段贴「慢」「瓶颈」或因果结论。

### 5.1 阶段耗时聚合与异常步摘要（2026-12-29 新增）

`format_agent_report()` 在逐步明细之后追加 `phase latency summary`、`anomalous steps` 与
`slow steps top-N` 三段；前三段之外的原报告行（source / scope / events / run / step / phase /
elapsed_ns）保持原格式不变。聚合由 `summarize_agent_timeline()`（`agent_trace.hpp`）计算，
只是描述统计，不构造 `WindowStats`、不调用 `evaluate()`、不输出 causal verdict。

| 字段 | 口径 |
|---|---|
| `present` | 该阶段在多少个 step 中 present |
| `missing` | 该阶段在多少个 step 中缺失（每个 step 都计入 `present` 或 `missing` 之一） |
| `samples` | present 且带 `end_ns` 的样本数；`dur_ns = end_ns - ts_ns` |
| `unknown_end_count` | present 但没有 `end_ns` 的样本数；时长保持 unknown，**不补 0** |
| `p50_ms` / `p95_ms` / `max_ms` | 对 `samples` 个 `dur_ns` 计算：p50/p95 使用与 `histogram.hpp` 相同的 nearest-rank 定义——升序样本下标 `ceil(q*n)-1`（q=0.50 / 0.95，q 截断到 [0,1]）；`max` 为最大样本；`n=0` 时三列都写 `unknown`，不写 `0.000` |

- **缺失阶段不参与时长统计**：只影响 `missing`，不进入 `samples`、p50/p95/max。
- **异常步列表**：列出所有存在缺失阶段的 step，格式 `run_id / step_id : missing=...`，按
  `(run_id, step_id)` 字典序；没有缺失 step 时写 `none`。
- **慢步 Top-N**：只对 `step.has_elapsed == true` 的 step 按 `elapsed_ns` 降序排名；同值按
  `run_id` / `step_id` 字典序稳定排序。`elapsed_ns` 是已观测边界跨度 `max(end_ns) - min(ts_ns)`，
  不是任务总时长。`elapsed_ns` 为 unknown 的 step 不参与排名，只在 `counts` 的
  `elapsed_unknown` 中计数。
- **`--top-n N`**：慢步列表长度，默认 5；N 必须是非负十进制整数（`--top-n 0` 不列条目但保留
  `counts`）；只适用于 `--agent-events`，与 `--synthetic` / `--events` 组合返回退出码 64。
- **`counts`**：`with_elapsed` = 有 `elapsed_ns` 的 step 数，`listed` = 本段实际列出的条数，
  `elapsed_unknown` = 没有 `end_ns`、`elapsed_ns` 为 unknown 的 step 数。
- 这些数字只描述输入 NDJSON 中已观测的边界，不跨 run/机器比较，也不据此判断“慢的原因”。

## 6. CLI 输入选择与退出码

```text
usage: rtopt_cli --synthetic [--frames N] [--trace out.json] [--trace-frames N]
                 [--profile nominal|cache|preempt|queue|mixed|skew]
       rtopt_cli --events in.csv [--trace out.json] [--trace-frames N]
       rtopt_cli --agent-events in.ndjson [--trace out.json] [--top-n N]
       rtopt_cli --help
```

- **必须显式且唯一地指定** `--synthetic` / `--events` / `--agent-events` 之一；无参数不再默认运行
  合成器，而是打印 usage 并返回 64。多个输入同时出现也是 64。
- `--profile`、`--frames` 只适用于 `--synthetic`；与 `--events` / `--agent-events` 组合是明确参数
  错误（64），不再「stderr 警告后忽略」。
- `--trace-frames` 只适用于 `--synthetic` / `--events` 的旧 7 跳轨迹；与 `--agent-events` 组合
  返回 64（Agent 轨迹导出全部已观测 step）。
- `--trace` 需要配合某个输入使用；单独的 `--trace` 返回 64。
- `--top-n N` 只适用于 `--agent-events`（慢步 Top-N，默认 5）；与 `--synthetic` / `--events`
  组合、或值不是非负十进制整数时返回 64。
- Agent 模式使用 `--trace` 写出 Perfetto JSON；写文件失败返回 65。

| 退出码 | 含义 |
|---|---|
| 0 | Agent 输入合法（报告/trace 成功写出）；或旧路径门禁给出非 `InsufficientEvidence` 结论 |
| 2 | 旧 `--synthetic` / `--events` 门禁结论为 `InsufficientEvidence`（旧契约不变） |
| 64 | 参数/用法错误：无输入、输入冲突、不适用开关、未知 flag、非法 profile |
| 65 | Agent 输入/输出错误：文件不可读、空输入、畸形行、重复、冲突、倒序/重叠、end < start |

## 7. Perfetto 导出约定

- 轨道：每个 run 一个 Perfetto `pid`（`process_name = "run <run_id>"`），run 内每个 step 一个 `tid`
  （`thread_name` 含 `step_id` / `action_id` / `observation_id`）。这些轨道编号只是展示用，
  **不是**真实进程/线程 id；原始 `pid` / `cpu` 放在每个事件的 `args.source_pid` /
  `args.source_cpu`（缺失时为 `"missing"`）。
- present 且带 `end_ns` 的阶段 → `ph=X` 切片：`name=phase`，`ts=floor(ts_ns/1000)` 微秒，
  `dur=floor((end_ns-ts_ns)/1000)` 微秒。
- present 但没有 `end_ns` 的阶段 → `ph=i` 瞬时事件 `phase_start_only`，args 写
  `end_ns:"missing"`、`duration_ns:"unknown"`；**不生成 0 时长切片**（不会写 `dur`）。
- 有缺失阶段的 step → 在首个真实观测边界处放一个 `agent_step_incomplete` 瞬时标注，
  `args.missing_phases` 列出缺失阶段，`status:"missing"`。它只是「该 step 不完整」的注释，
  不表示缺失阶段发生在该时刻，也不是测量值。
- 每个阶段切片/瞬时事件（`phase_start_only`）的 `args` 都带 `run_id`、`step_id`、`action_id`、
  `observation_id`、`phase`、`status`、`start_ns`、`end_ns`、`duration_ns`。
- `agent_step_incomplete` 标注的 `args` 只带 `run_id`、`step_id`、`action_id`、`observation_id`、
  `status:"missing"`、`missing_phases`（缺失阶段列表）；它没有 `phase`/`start_ns`/`end_ns`/`duration_ns`，
  因为它不是某个阶段的测量值。
- **不输出 `ph=s` / `ph=f` 因果 flow，不写 `"cat":"causal"`，不输出计数器**；时间线顺序只表示
  观测到的边界先后，不代表因果边。
- 纳秒 → 微秒只影响 Perfetto 显示取整；报告与 args 里的 `*_ns` 保留纳秒原值。

## 8. 测试与验证（2026-12-17 macOS 首轮；2026-12-29 Linux 加入聚合后复跑）

```bash
./build.sh                                # 零告警；ALL PASS (40 checks)
python3 tests/test_agent_trace_cli.py     # 13 个 CLI 端到端用例（含阶段聚合）
python3 tests/test_linux_proc_collector.py  # 4 个无 root /proc 采集器 + Perfetto 转换用例
python3 tests/test_det_trace_converter.py   # 2 个 det trace → agent-events 转换用例
./build/rtopt_cli --agent-events tests/fixtures/agent_trace.ndjson --trace /tmp/agent_trace.json
python3 -c "import json; d=json.load(open('/tmp/agent_trace.json')); print(len(d['traceEvents']))"
python3 tools/diagnosis_matrix.py         # 旧门禁自检 9/9，语义未变
```

覆盖：完整链、缺阶段、乱序输入、只有起点边界（时长 unknown）、重复/冲突、倒序/重叠、
`end_ns < ts_ns`、缺失/空/非法关联 id、NaN/小数/负数/溢出/畸形 JSON/未知字段、空输入、
无参数 usage 错误、不适用开关参数错误、旧 `--synthetic` / `--events` 行为回归、Perfetto JSON
`json.load` 解析与结构断言；2026-12-29 新增阶段聚合测试：fixture 的逐阶段
`present/missing/samples/unknown_end_count/p50/p95/max` 具体值（如 plan p50=4.000 ms、p95=10.000 ms，
execute p50=40.000 ms、p95=70.000 ms）、缺 `end_ns` 计 `unknown_end_count` 且不进分位、无样本阶段三列
写 `unknown`、nearest-rank 20 样本 p50=10.000 ms / p95=19.000 ms、异常步列表与慢步 Top-N
默认/`--top-n 3`/`--top-n 0` 排序及 `counts`。

## 9. 未验证边界

- **没有真实 RUA/LLM/工具调用采集数据**：没有接入任何真实 agent / LLM / 工具调用 / 机器人框架；
  `tests/fixtures/agent_trace.ndjson` 仍是手写格式样例。2026-12-29 起有一条来自
  `det-embodied-rt` 1 kHz 控制循环 + ORT 推理线程的真实 `CLOCK_MONOTONIC` trace（见 §3.1 与
  `docs/evidence/det-*.agent.ndjson.gz`），但它只映射 `plan`/`execute`/`observe`，不是 LLM 工具调用
  或机器人技能执行测量；其余阶段缺失。
- **不是自动归因**：没有因果边、没有干预/重复实验、没有 `WindowStats` measured 标记，不能据此
  给出「哪一阶段导致慢」的因果结论。
- **未在 Perfetto UI 实际打开渲染**：只验证了 JSON 可被 `json.load` 解析与结构符合约定；本机没有
  Perfetto 二进制。
- **未做跨进程/跨时钟域对时**：时间戳可比性由输入方保证。
- **模型范围有限**：一个 `(run_id, step_id)` 只支持一个 action 与一个 observation；多 action
  step、重试、并行分支、缺失阶段续跑未建模（冲突时直接拒绝）。
- **规模未验证**：一次性读入内存，无流式/背压；只在小 fixture 与少量合成用例上验证。
- **聚合只是描述统计**：p50/p95/max 与 Top-N 只基于输入里已观测的阶段边界；不补缺失/无 `end_ns`
  的样本，不做跨 run 汇总或因果归因，也不能据此给出具体瓶颈原因。
- **旧路径权限问题未解决**：真实 eBPF 加载 / PMU `perf_event_open` / ftrace / GPU 硬件时钟对时
  仍被本机权限阻塞，本次未改动旧 7 跳采集与判定语义。
