# Linux `/proc` 调度证据样本（2026-12-29）

本目录保存 2026-12-29 用 `tools/linux_proc_collector.py` 对本机真实进程
`../det-embodied-rt/build/det_rt_demo` 采样 2.5 秒得到的真实 NDJSON，以及用
`tools/proc_ndjson_to_perfetto.py` 转出的 Perfetto 兼容 JSON。

边界先写在前面：**这是 OS 调度证据（schedstat / 上下文切换 / utime / stime / CPU），
不是 GPU / DMA / CAN 证据，也不是 7 跳 trace；没有使用 root、eBPF、ftrace 或 PMU。**
文件是一次真实采集的原始记录；每次重跑的时间戳、PID、数值都会不同，不应把这份样本当固定基线。

## 1. 环境

| 项 | 值 |
|---|---|
| 采集时间 | 2026-12-29 14:55（Asia/Shanghai） |
| 主机 | `chaosheng-ASUS-TUF-Gaming-F16-FX607JV-FX607JV` |
| 内核 | `Linux 7.0.0-44-generic x86_64` |
| 发行版 | Ubuntu 24.04.4 LTS |
| CPU | 13th Gen Intel Core i9-13980HX，32 线程 |
| 权限 | `uid=1000`，无 root；只读 `/proc/<pid>/task/<tid>/{schedstat,stat,status,comm}` 与 `/proc/<pid>/stat` |
| Python | 3.12.3（仅标准库） |
| 目标进程 | `../det-embodied-rt/build/det_rt_demo`（已有 build 产物，采样窗口内 2 个线程；该演示程序本身约运行 3.0 s） |

## 2. 实测命令

```bash
cd /home/chaosheng/Documents/deepseek-harness/default-workspace/github-publish/repos/RoboTraceOpt-v3

python3 tools/linux_proc_collector.py \
  --cmd ../det-embodied-rt/build/det_rt_demo \
  --duration 2.5 --interval-ms 50 \
  --out docs/evidence/linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.ndjson

python3 tools/proc_ndjson_to_perfetto.py \
  --input docs/evidence/linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.ndjson \
  --output docs/evidence/linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.perfetto.json
```

采集器摘要（stdout，实测原文）：

```text
=== linux_proc_collector summary ===
source        : /proc/<pid>/{stat,task/<tid>/{schedstat,stat,status,comm}}
scope         : OS scheduling evidence only (schedstat / ctxt switches / utime / stime / cpu); NOT GPU/DMA/CAN evidence; NOT a 7-hop trace
target        : pid=23944 comm=det_rt_demo cmd=../det-embodied-rt/build/det_rt_demo
clock         : CLOCK_MONOTONIC (ts_ns) + wall_ts_ns; values in ns unless noted
window        : 2.502 s, 51 sample rounds, interval 50 ms
rows          : 80  skipped_reads: 0
target exit   : -15
tids          : 2
  tid=23944 comm=det_rt_demo samples=51 cpu=8,12,14,16,17
    observed  run=74363410 ns (74.363 ms)  wait=0 ns (0.000 ms)  timeslices=2499
    observed  vol_csw=2500  nonvol_csw=0  task_utime_ticks=7  task_stime_ticks=0
    last      run_ns=74798158 wait_ns=10558 timeslices=2502 vol_csw=2501 nonvol_csw=1
  tid=23945 comm=det_rt_demo samples=29 cpu=8,12,14
    observed  run=478107540 ns (478.108 ms)  wait=4400634 ns (4.401 ms)  timeslices=3712
    observed  vol_csw=3708  nonvol_csw=4  task_utime_ticks=47  task_stime_ticks=0
    last      run_ns=498770069 wait_ns=4415677 timeslices=3829 vol_csw=3824 nonvol_csw=5
process utime/stime (from /proc/<pid>/stat, ticks @ 100 Hz): utime=58 (580.000 ms) stime=0 (0.000 ms)
note          : observed = last minus first cumulative counter in the captured window; schedstat is per-thread cumulative since task creation.
note          : ctxt switches and schedstat are OS scheduler signals; they do not prove GPU/DMA/CAN latency or causal attribution.
```

转换器输出（stderr，实测原文）：

```text
proc_ndjson_to_perfetto: rows=80 tids=2 span=2500.220 ms events=83 ph={"C": 80, "M": 3} (OS scheduling counters only; no X/s/f, not a 7-hop trace)
```

说明：

- `window 2.502 s / 51 sample rounds` 是采集循环实际经过的时间；`span 2500.220 ms` 是首末行 `ts_ns` 差；
  两者都来自本次运行，不保证每次完全相同。
- `rows 80 = 51 + 29`：主线程 `tid=23944` 全程采样 51 次；第二线程 `tid=23945` 在窗口中途出现，
  从首次出现起采样 29 次（其首条 `delta_valid=false`，`*_delta` 为 `null`，不补 0）。
- `target exit: -15`：`--cmd` 在 2.5 s 窗口结束后对仍存活的子进程发 `SIGTERM` 回收，不是目标自身退出码；
  本样本没有修改目标调度策略或优先级。
- `wait_ns` 是 schedstat 的运行队列等待累计值；`sleep` 类进程通常接近 0，不代表阻塞/睡眠时长。
- 进程级 `utime/stime` 来自 `/proc/<pid>/stat`（tick @ 100 Hz）；`observed` 是窗口内首尾累计值之差，
  不是整机或 GPU 指标。

## 3. 产物与校验

| 文件 | 大小 | 内容 |
|---|---|---|
| [`linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.ndjson`](linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.ndjson) | 38,123 B | 80 行真实 NDJSON（2 个 tid） |
| [`linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.perfetto.json`](linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.perfetto.json) | 24,532 B | 83 个 `traceEvents`：`C` 计数器 80 + `M` 元数据 3；无 `X`/`s`/`f`/`causal` |

SHA-256（本次文件）：

```text
1012a6f66eb8f9e2b6ef7b80d1411bdab9cc1e59997f648a0c0bfd149d19fcab  linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.ndjson
175be0f7ba0baa0a14c4dcf38fa0f163c880f6100f6970a4839be417acd10d39  linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.perfetto.json
```

已做的结构校验（不是 Perfetto UI 渲染）：

```bash
python3 - <<'PY'
import json
from collections import Counter
p = "docs/evidence/linux-proc-sched_2026-12-29_x86_64_ubuntu24.04_i9-13980hx_det_rt_demo.perfetto.json"
d = json.load(open(p))
ev = d["traceEvents"]
print(len(ev), Counter(e["ph"] for e in ev))
print("pids", sorted({e["pid"] for e in ev if e["ph"] == "C"}),
      "tids", sorted({e["tid"] for e in ev if e["ph"] == "C"}))
print("names", sorted({e["name"] for e in ev if e["ph"] == "C"}))
PY
```

实测结果：`83 Counter({'C': 80, 'M': 3})`、`pids [23944] tids [23944, 23945]`、`names ['proc_sched']`；
`json.load` 通过；无 `s`/`f` flow、无 `"cat":"causal"`、无 7 跳 hop 名。**未在 Perfetto UI 打开渲染**
（本机没有 Perfetto 二进制），只验证 JSON 可解析与事件类型符合转换器约定。

## 4. 如何复现

1. 确认 `../det-embodied-rt/build/det_rt_demo` 存在且可执行（本机已有 build 产物；若不存在，可把
   `--cmd` 换成 `sleep 3`，字段与格式相同，但调度数值不同）。
2. 在仓库根目录执行第 2 节的采集命令（无 root 即可；需要内核提供可读的
   `/proc/<pid>/task/<tid>/schedstat`，即 `CONFIG_SCHEDSTATS`）。
3. 执行第 2 节的转换命令。
4. 用 `python3 tests/test_linux_proc_collector.py` 验证采集器/转换器的字段与结构契约（4 个用例）。

若本机没有 `det-embodied-rt`，可复现一个最小样本：

```bash
python3 tools/linux_proc_collector.py --cmd sleep 3 --duration 2.5 --interval-ms 50 --out /tmp/sched_sleep.ndjson
python3 tools/proc_ndjson_to_perfetto.py --input /tmp/sched_sleep.ndjson --output /tmp/sched_sleep.perfetto.json
```

重跑会生成新的时间戳/PID/数值；不要用重跑结果覆盖本目录的日期样本，除非有意生成新证据并更新本 README。

## 5. 边界（必须一起读）

- **只证明 OS 调度层**：schedstat、上下文切换、utime/stime、最近 CPU 是真实内核计数；不证明 GPU 推理、
  DMA 传输、CAN 发送/回执或相机帧延迟。
- **不是 7 跳 trace**：没有 `cam_sof` → … → `can_ack` 语义，不写 `Hop`/`PathResult`，不进入
  `WindowStats`/`evaluate()`，不输出因果 verdict。
- **没有用 root 采集**：eBPF（`bpf/`）、PMU（`tools/perf_collector.c`）、ftrace/perf 的真实加载仍受
  `CAP_BPF`/`CAP_PERFMON`/tracefs 权限限制，记录见
  [`../LINUX-VERIFY-2026-12-14.md`](../LINUX-VERIFY-2026-12-14.md)；该 `/proc` 适配器是**无 root 的
  真实调度证据补充**，不是这些增强源的替代品。
- **未测采样开销**：没有做采集开/关对照，不给出采集器 CPU/延迟影响百分比。
- **未做跨机器比较**：本机一次样本，数值不应当作 Orin/GPU 或跨机器基线。

相关文档：[`../LINUX-PROC-COLLECTOR.md`](../LINUX-PROC-COLLECTOR.md)（采集器用法与字段口径）。
