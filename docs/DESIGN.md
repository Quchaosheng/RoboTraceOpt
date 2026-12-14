# DESIGN

## 为什么按 7 跳切 DAG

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

早期 `WindowStats` 只有数值字段：CSV 路径会把 `baseline_ipc/stressed_ipc` 置成 `1.00/1.00`、
`preempt_switches=0`、`ringbuf_drops=0`、`max_clock_skew_ns=0`，并把整帧总延迟的 P99.99 填进
`p9999_jitter_ns`。这些占位值与实测值在类型上无法区分，于是样本够多、尾延迟超过 50 µs 时，
`evaluate()` 会直接落到 `ConfirmedSchedulerPreemption`——这违反「隔离演示与实测、缺值保留未知、
不可用整帧总延迟冒充调度抖动」的约定，也是 2026-12-14 Linux 验证里发现的 4.4 问题。

修复方式是把**来源**和**数值**分开：

- `WindowStats` 增加五个来源标记：`jitter_measured`、`drops_measured`、`clock_skew_measured`、
  `preempt_measured`、`ipc_measured`，**默认全为 false（未测）**；调用方必须显式声明哪些是测得的。
- `evaluate()` 在来源不齐时一律返回 `InsufficientEvidence`；只有完整来源才允许进入
  `RefutedNominal` / `ConfirmedSchedulerPreemption` / `ConfirmedCacheContention`。
- 判定条件：尾抖动 ≤ 50 µs → `RefutedNominal`；抢占 > 0 且 IPC 未显著下降（≥ 基线 65%）→
  `ConfirmedSchedulerPreemption`；零抢占且 IPC < 基线 65% → `ConfirmedCacheContention`；
  **抢占 > 0 且 IPC 也 < 基线 65%（混杂）**，或尾超阈值但两者都不支持 → `InsufficientEvidence`。
- 新增 `evaluate_with_reason()` 返回 `GateDecision{verdict, reason}`；CLI 把 `reason` 打进报告，
  让「为什么不知道」可审计（`too few samples` / `... not measured` / `mixed: ...` / `neither ...`）。
- `--synthetic` 四个 profile 由 `--profile` 注入尾延迟/IPC/抢占：显式把这些输入标为已测（**仅判定层演示**），
  因此四分支与退出码不变。`--events` 的真实 CSV 只计 samples 与完整帧比例；jitter、drops、对时、抢占、IPC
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
