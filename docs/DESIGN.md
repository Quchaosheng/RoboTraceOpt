# DESIGN

> 图：[架构与采集/关联/判定/导出](diagrams/04-robotraceopt.svg)（`diagrams/04-robotraceopt.svg`）、
> [证据门禁决策树与来源口径](diagrams/07-evidence-gate.svg)（`diagrams/07-evidence-gate.svg`）；PNG 预览同目录。
> 图源在交付包 `oss/docs/diagrams/src/`，重绘见 `oss/docs/diagrams/README.md`；本文与图、README、`docs/LINUX-VERIFY-2026-12-14.md` 口径一致。

## 为什么按 7 跳切 DAG

见 [04-robotraceopt.svg](diagrams/04-robotraceopt.svg)：三源采集 → 乱序事件 → 7 跳单帧路径 → 来源标记门禁 → Perfetto。

一条控制帧的可观测边界刚好有 7 个，且每个边界都对应一种**独立的**延迟来源：

`cam_sof → dma_sync → gpu_prefill → gpu_action → shm_swap → rt_wakeup → can_ack`

- `cam_sof`：相机出帧中断，是整条链的时间原点，所以 `hop_ns[0]` 恒为 0。
- `dma_sync`：DMA 完成中断。它和 SOF 之间是**传输**耗时。
- `gpu_prefill` / `gpu_action`：推理被拆成预填充与动作两段，因为两者的瓶颈不同
  （前者吃显存带宽，后者吃 kernel launch 延迟）。合并成一跳就分不清是谁慢。
- `shm_swap`：跨进程共享内存交换，是唯一会引入 `sched_switch` 的边界。
- `rt_wakeup`：RT 线程被唤醒，是**调度器**唯一能独立影响的边界。
- `can_ack`：报文下发到仲裁确认，末端跳。

切得再细（比如拆 kernel launch）只会得到 0 ns 的分辨率；切得更粗则无法把
"GPU 慢"和"调度慢"分开，而这正是本仓库要回答的问题。

## 门禁为什么用次序统计量

要判定"抖动确实存在"，不能用均值或方差：控制环的坏样本是长尾，几百个周期里
可能只有一两个 50 ms 的离群点，均值和方差都会被它稀释掉。

用 P99.99 这类次序统计量则直接问"第 99.99 百分位的样本长什么样"。代价是样本量：
要在 95% 置信度下支撑 1e-4 分位，至少需要 `kMinSamplesForP9999 = 29956` 个样本
（约 2 的 n·p ≥ 3 的经验界）。样本不足时结论不是"没问题"，而是
`InsufficientEvidence` —— 门禁必须先能说"不知道"。

同一套次序统计量也用在 `chaos_bench` 和 CLI 报告上，避免"报告用分位数、判定用均值"。

## 来源标记：缺值保持未知，不硬归因（§06 第 2 步）

决策树与输入路径对照见 [07-evidence-gate.svg](diagrams/07-evidence-gate.svg)：先查样本量（≥29956），再查丢事件/对时，
再查 5 个来源标记是否齐全，最后才按“尾抖动 ≤50µs / 抢占 / IPC 65%”给出三层证据等级：`Observed`（只观察到尾延迟）/ `Suspected`（有候选原因信号）/ `Confirmed`（受控干预 + 重复实验）。缺来源或样本不足 → `InsufficientEvidence`（退出码 2）。

早期 `WindowStats` 只有数值字段：CSV 路径会把 `baseline_ipc/stressed_ipc` 置成 `1.00/1.00`、
`preempt_switches=0`、`ringbuf_drops=0`、`max_clock_skew_ns=0`，并把整帧总延迟的 P99.99 填进
`p9999_jitter_ns`。这些占位值与实测值在类型上无法区分，于是样本够多、尾延迟超过 50 µs 时，
`evaluate()` 会直接落到 `ConfirmedSchedulerPreemption`——这违反「隔离演示与实测、缺值保留未知、
不可用整帧总延迟冒充调度抖动」的约定，也是 2026-12-14 Linux 验证里发现的 4.4 问题。

修复方式是把**来源**和**数值**分开：

- `WindowStats` 增加五个来源标记：`jitter_measured`、`drops_measured`、`clock_skew_measured`、
  `preempt_measured`、`ipc_measured`，**默认全为 false（未测）**；调用方必须显式声明哪些是测得的。
- `evaluate()` 在来源不齐时一律返回 `InsufficientEvidence`；只有完整来源才进入
  `RefutedNominal` / `ObservedTailLatency` / `Suspected*` / `Confirmed*`。
- 判定条件（2026-12-17 起三层证据等级）：尾抖动 ≤ 50 µs → `RefutedNominal`；抢占 > 0 且 IPC 未显著下降（≥ 基线 65%）→
  `SuspectedSchedulerPreemption`；零抢占且 IPC < 基线 65% → `SuspectedCacheContention`；
  测得回调排队等待 > 50 µs（`callback_wait_measured`）且抢占/IPC 正常 → `SuspectedApplicationQueueing`；
  **抢占 > 0 且 IPC 也 < 基线 65%（混杂）**、回调排队与其他候选并存（多因素），或尾超阈值但无任何候选 →
  `ObservedTailLatency`（现象已观察、原因未定，拒绝单因归因）。
- 只有 `WindowStats.intervention_tested`（受控干预）与 `reproduced`（独立重复实验）同时为 true，
  候选原因才升级为 `Confirmed*`（scheduler / cache / application queueing 均可确认）；两个标记默认 false。
  IPC 下降不单独证明缓存争用，抢占存在也不证明它是该次尾延迟主因，因此仅凭这些信号永远只到 `Suspected*`。
- 新增 `evaluate_with_reason()` 返回 `GateDecision{verdict, reason}`；CLI 把 `reason` 打进报告，
  让「为什么不知道」可审计（`too few samples` / `... not measured` / `mixed: ...` / `neither ...`）。
- `--synthetic` 四个 profile 由 `--profile` 注入尾延迟/IPC/抢占：显式把这些输入标为已测（**仅判定层演示**），
  四分支退出码不变；未声明受控干预/重复实验，cache/preempt 只到 `Suspected*`。`--events` 的真实 CSV 只计 samples 与完整帧比例；jitter、drops、对时、抢占、IPC
  全部保持未测，报告标 `unknown`，不再把整帧总延迟填进 `p9999_jitter_ns`。`--events` 还忽略 `--profile`
  并提示，避免合成 profile 混进真实数据。

边界：真实采集接入后，`jitter_measured` 必须来自真正的窗口/调度抖动测量（例如唤醒到运行的偏差），
`drops_measured` / `clock_skew_measured` 必须来自采集侧统计；用户态 CSV 没有这些信息，只能得到
`InsufficientEvidence`（30k 用户态探针即如此，退出码 2），不能靠占位值换一个「确定结论」。

## 时钟回归为什么要残差上界

GPU 硬件时钟和 `CLOCK_MONOTONIC_RAW` 是两个晶振：斜率差 1e-6 在 10 秒窗口上就是
10 µs，和要检测的阈值同量级。只报斜率不够 —— 拟合优度差的回归（采样点集中在
短窗口、或中途时钟跳变）斜率看起来正常，外推却错得离谱。

所以 `ClockFit` 带 `max_residual_ns`，并且门禁直接用它：残差超过 10 µs 就判
`InsufficientEvidence`。回归模型的可信区间比斜率本身更重要。

## sched_ext 与 5.15 回退

`sched_ext`（`SCHED_EXT` / BPF 可编程调度器）在 **6.12** 合入主线；带
`CONFIG_SCHED_CLASS_EXT=y` 的 6.5+ 也可能存在但非稳定 ABI。

- 6.12+：可以用 `sched_ext` 写死"CAN 线程优先于 storm 线程"的策略，
  抖动归因能直接落到调度策略上。
- 5.15（如 Jetson Orin 的出厂内核）：没有 `sched_ext`，退化为
  `SCHED_FIFO` + `nice`，`chaos_bench` 的 `boost_priority()` 就是这条路径；
  失败时只做 QoS/`nice` 尽力而为，并在输出里如实标注所用策略。

`#ifdef __linux__` 不是装饰：本仓库在 macOS 上也能编译运行，只是走 QoS 分支。

## 板端 / root 运行与证据边界

- **采集侧**：本机无 root、无 GPU，eBPF 加载 `EPERM`（`unprivileged_bpf_disabled=2`）、`perf_event_open` `EPERM`（`perf_event_paranoid=4`）、
  tracefs root-only、`SCHED_FIFO`/`nice` 被拒；因此本机只有**编译通过 + 用户态 30k 探针 + 判定/导出验证**，没有真实内核 7 跳短链与 PMU IPC。
- **板端**：交付包 `oss/board/` 的 `run_board.sh` 00→06 会在 `04_bench` 里构建/运行本仓库的 `rtopt_cli`、`chaos_bench` 与用户态探针；
  `sudo ./board/05_root_trace.sh`（自动复用 `board/out/latest`）在真机 root 下采 PMU/eBPF/ftrace，`06_collect_evidence.sh` 汇总进 `BOARD-EVIDENCE.md` §6/§7。
  脚本不自动 `sudo`、不伪造失败；非 root 或 dry-run 如实记 SKIP。完整步骤/失败表/红线见 `board/BOARD-RUNBOOK.md`。
- **口径**：只有真实采集到的数值才能把来源标记置 true；CSV/占位/整帧延迟只能得到 `InsufficientEvidence`。
  `chaos_bench` 在无 root 时应读作 `policy=none`/`SCHED_OTHER` 降级路径，不是优先级 A/B。
- **测试与数字**：31 项 / 8 组（2026-12-17 三层证据等级 + 应用排队候选/多因拒判）；合成 profile 退出码保持（cache/preempt/queue → `Suspected*`，mixed/skew 见 CLI 表）；`tools/diagnosis_matrix.py` 为合成注入自检 9/9，不是真实内核准确率；真实采集/Orin 数字未出前不写进结论或简历。
