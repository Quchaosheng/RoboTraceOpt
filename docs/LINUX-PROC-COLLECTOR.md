# 无 root Linux `/proc` 调度证据采集器

> 2026-12-29 新增。定位：**只读 `/proc` 的 OS 调度证据适配器**，用于在没有 root / `CAP_BPF` /
> `CAP_PERFMON` 时获取真实的内核调度计数；它**不是** GPU / DMA / CAN 证据，**不是** 7 跳 trace，
> 也不构造 `WindowStats` 或输出因果 verdict。eBPF / ftrace / PMU 仍是需要权限的增强源，边界见
> [LINUX-VERIFY-2026-12-14.md](LINUX-VERIFY-2026-12-14.md)。

## 1. 做什么

`tools/linux_proc_collector.py`（纯 Python 标准库，无第三方依赖）对目标进程的每个线程采样：

| 来源 | 字段 | 说明 |
|---|---|---|
| `/proc/<pid>/task/<tid>/schedstat` | `run_ns` / `wait_ns` / `timeslices` | 任务创建以来的**累计值**：在 CPU 上运行时间、在运行队列等待时间、时间片计数；纳秒口径（`run_ns`/`wait_ns`）与次数（`timeslices`） |
| `/proc/<pid>/task/<tid>/status` | `vol_csw` / `nonvol_csw` | 自愿 / 非自愿上下文切换的**累计次数** |
| `/proc/<pid>/task/<tid>/stat` | `task_utime_ticks` / `task_stime_ticks` / `cpu` / `state` / `comm` | 每线程用户态/内核态 tick、最近所在 CPU、状态、线程名 |
| `/proc/<pid>/stat` | `utime_ticks` / `stime_ticks` | 进程级用户态/内核态 tick（Linux 上为进程内所有线程合计），`clk_tck` 为每秒 tick 数（本机 100） |

每次采样为每个仍存活的线程写一行 NDJSON（`--out` 指定文件；缺省写 stdout）。同时输出可读摘要
（`--out` 时写 stdout，否则写 stderr），包含采样窗口、行数、每线程首尾差值与最后一次累计值。

## 2. 字段与口径（NDJSON）

| 字段 | 类型 | 口径 |
|---|---|---|
| `ts_ns` | int | 采样时刻，`CLOCK_MONOTONIC` 纳秒 |
| `wall_ts_ns` | int | 采样时刻，`CLOCK_REALTIME` 纳秒（便于和外部日志对时；不用于区间计算） |
| `clock` / `source` | string | `CLOCK_MONOTONIC` / `linux-proc-schedstat` |
| `pid` / `tid` | int | 真实 OS 进程/线程 id（不是展示用编号） |
| `comm` | string | 线程名（`task/<tid>/comm`） |
| `state` / `cpu` | string / int | 任务状态（`R`/`S` 等）与 `task/<tid>/stat` field 39 的最近 CPU |
| `run_ns` / `wait_ns` / `timeslices` | int | schedstat 累计值，原样读取 |
| `vol_csw` / `nonvol_csw` | int | status 累计切换次数，原样读取 |
| `delta_valid` | bool | 该 `tid` 是否有上一条采样可做差 |
| `run_ns_delta` / `wait_ns_delta` / `timeslices_delta` / `vol_csw_delta` / `nonvol_csw_delta` | int 或 null | 与同一 `tid` 上一条采样的差；**首次采样（含新出现线程）为 null，不补 0** |
| `utime_ticks` / `stime_ticks` | int | `/proc/<pid>/stat` field 14/15（进程级累计 ticks） |
| `task_utime_ticks` / `task_stime_ticks` | int | `/proc/<pid>/task/<tid>/stat` field 14/15（每线程累计 ticks） |
| `clk_tck` | int | `os.sysconf("SC_CLK_TCK")`；tick → 毫秒换算用 `ticks / clk_tck * 1000` |

说明：

- `schedstat` 的 `wait_ns` 是**运行队列等待**，不是睡眠/阻塞时长；`sleep` 进程的该值通常接近 0。
- `schedstat` / `vol_csw` / `nonvol_csw` 都是累计计数；区间变化看 `*_delta` 或首尾相减。若采样窗口内
  `tid` 被内核复用导致计数回退，脚本保留真实差值（可能为负），不做静默截断。
- 只记录 `/proc` 真实读到的值；读取失败（线程在采样中途退出）会跳过该行并计入摘要 `skipped_reads`，
  目标进程消失则结束采样。

## 3. 用法

```bash
python3 tools/linux_proc_collector.py --help

# 采样已运行进程（不发送信号，不改目标优先级）
python3 tools/linux_proc_collector.py --pid 1234 --duration 2 --interval-ms 50 --out sched.ndjson

# 启动命令并采样；窗口结束后回收自己启动的子进程
python3 tools/linux_proc_collector.py --cmd sleep 3 --duration 2.5 --interval-ms 50 --out sched.ndjson

# 含空格的命令整体加引号；--cmd 之后不要再跟其他选项（或把选项放在 --cmd 之前）
python3 tools/linux_proc_collector.py --duration 2 --cmd "python3 -c 'sum(range(10000000))'"

# NDJSON 转 Perfetto 兼容 JSON（只输出 M 元数据 + C 计数器）
python3 tools/proc_ndjson_to_perfetto.py --input sched.ndjson --output sched.perfetto.json
```

- `--pid PID` 与 `--cmd CMD...` 二选一；`--duration` 默认 2.0 s，`--interval-ms` 默认 100 ms，必须 > 0。
- `--cmd` 启动的子进程在采样窗口结束时收到 `SIGTERM`（1 s 未退出再 `SIGKILL`）；摘要的
  `target exit` 会如实打印（例如 `-15`）。
- 退出码：0 成功；1 运行/读取错误；2 参数错误。
- 测试：`python3 tests/test_linux_proc_collector.py`（当前进程 `--pid`、`sleep` 子进程 `--cmd`、
  字段完整性、首次增量 null、Perfetto 输出仅 `M`/`C`）。

## 4. Perfetto 转换边界

`tools/proc_ndjson_to_perfetto.py` 把 NDJSON 转成 `{"traceEvents":[...]}`：

- `ph=M`：`process_name` / `thread_name`（使用真实 `pid`/`tid`）；
- `ph=C`：`proc_sched` 计数器，`ts` 为相对首条采样的微秒数，`args` 为 `run_ns`、`wait_ns`、
  `timeslices`、`vol_csw`、`nonvol_csw`、`cpu` 以及非 null 的 `*_delta`、`utime_ticks`、`stime_ticks`；
- **不输出** `ph=X` 切片、`ph=s`/`ph=f` 因果 flow、7 跳 hop 名、`"cat":"causal"`，不冒充旧 7 跳 CSV/Perfetto 契约；
- 只验证了 `json.load` 可解析与结构断言；未在 Perfetto UI 实际打开渲染（本机无 Perfetto 二进制）。

## 5. 能证明 / 不能证明

能证明：

- 目标进程在采样窗口内真实的内核调度累计计数与变化：哪些线程在跑、运行队列等待、时间片、
  上下文切换、最近 CPU、进程/线程 utime/stime；
- 无需 root，只读 `/proc`，不改目标调度策略，不加载 eBPF、不打开 PMU、不访问 tracefs。

不能证明（保持未知）：

- 不是 GPU / DMA / CAN / 相机链路证据；没有 GPU 硬件时钟、DMA 同步、CAN 回执；
- 不是 7 跳 trace：没有 `cam_sof`/`dma_sync`/`gpu_prefill`/`gpu_action`/`shm_swap`/`rt_wakeup`/`can_ack` 语义，
  不写 `Hop`/`PathResult`，不进入 `WindowStats`/`evaluate()`；
- 不能从调度计数单独推断尾延迟主因或因果结论；schedstat 是内核累计计数器，不是硬件时间戳；
- 不能替代 root/CAP_BPF 下的 eBPF / ftrace 内核事件、PMU cycles/instructions/LLC/IPC；
- 未做采样器自身开销（读取 `/proc` 的 CPU/延迟影响）的对照测量，不给出开销百分比。

## 6. 实测样本

2026-12-29 用该采集器对 `../det-embodied-rt/build/det_rt_demo` 采样 2.5 s（50 ms 周期，2 个线程，
80 行 NDJSON）的真实结果、复现命令、文件校验和与边界见 [evidence/README.md](evidence/README.md)。
