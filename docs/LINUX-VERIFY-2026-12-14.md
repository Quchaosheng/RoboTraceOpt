# Linux 验证记录（2026-12-14，Ubuntu 24.04 / x86_64，无 root）

本文件记录 RoboTraceOpt v3 在 Linux 上的真实重跑结果：哪些通过、哪些只编译成功、哪些被内核权限
阻塞、以及在没有 root 时能拿到什么替代证据。所有数字来自本机实跑；**没有伪造 root、PMU、
ftrace 或 GPU 数据**。规划文档 §06 要求「先抓一条短链、隔离演示与实测、先定位再验证、量化工具
代价、后续加回归」，本文第 6 节逐项对照。

> **2026-12-17 口径说明**：判定层已改为三层证据等级（Observed / Suspected / Confirmed）。本文记录的是改动前的
> Linux 实测输出与当时的 verdict 名称；旧 `ConfirmedCacheContention` / `ConfirmedSchedulerPreemption` 在未同时声明
> 受控干预（`intervention_tested`）与独立重复实验（`reproduced`）时，现在返回 `Suspected*`；混杂或无候选返回
> `ObservedTailLatency`。测试数由 28 → 31（后续加入应用排队候选与多因拒判），详见 [README](../README.md) 与 [DESIGN](DESIGN.md)。

> **2026-12-17 RUA 方向补记**：RoboTraceOpt 定位更新为「机器人智能体跨层性能分析与诊断」，新增独立的
> `--agent-events` Agent 阶段部分时间线数据接口（数据接口/时间线切片，不是真实采集器或自动归因，见
> [AGENT-TRACE.md](AGENT-TRACE.md)）。本文件记录的 2026-12-14 Linux 实测仍是旧 7 跳/门禁路径的历史记录，未在
> Linux 重跑。当前 CLI 契约已变化：无参数不再默认跑 synthetic（usage 错误，退出码 64）；`--events` /
> `--agent-events` 与 `--profile` / `--frames` 等不适用组合是明确参数错误（64），不再是警告后忽略；测试数由
> 31 → 38（新增 7 项 Agent 时间线断言）/ 9 组，另有 `tests/test_agent_trace_cli.py` 9 个 CLI 端到端用例；
> `tools/diagnosis_matrix.py` 仍为 9/9。下文 2.3 / 4.4 等处「忽略并提示」「默认 synthetic」等描述仅代表当时行为。

> **2026-12-29 补记（无 root `/proc` 调度证据）**：新增 `tools/linux_proc_collector.py`（只读
> `/proc/<pid>/task/<tid>/{schedstat,status,stat}` 与 `/proc/<pid>/stat`，导出每线程 NDJSON）与
> `tools/proc_ndjson_to_perfetto.py`（只输出 Perfetto `M` 元数据 + `C` 计数器，不冒充 7 跳）。
> 用法、字段口径与边界见 [LINUX-PROC-COLLECTOR.md](LINUX-PROC-COLLECTOR.md)；2026-12-29 对
> `det-embodied-rt/build/det_rt_demo` 的 2.5 s 真实样本（80 行 / 2 tid）见
> [evidence/README.md](evidence/README.md)。该适配器只提供 OS 调度层证据；本文记录的 eBPF / PMU /
> ftrace 权限阻塞未改变，eBPF/ftrace 仍是需要 `CAP_BPF`/root 的增强源，旧 7 跳/门禁语义未改。

本文件最初为 task-3（Linux 验证）所写；随后 task-5 按 §06 第 2 步修复了 4.4 发现的「CSV 占位归因」，
相关语义、测试数（22→28）、30k CSV 结果与 CI 已在本文件中同步为修复后的最终状态。

## 0. 结论

- **C++ 主路径全绿**：`./build.sh` 零告警，`ALL PASS (28 checks)` / 8 组；`rtopt_cli` 四分支、
  CSV fixture、`--trace` JSON、CMake + ctest、`chaos_bench` 均在本机复跑通过。
- **Linux 专有采集器编译通过**：
  - `tools/perf_collector.c`：gcc 13 / clang 18 在 `-Wall -Wextra -Werror` 下零告警；`--help`、错误参数路径可用。
    实跑 `perf_event_open` 返回 `EPERM`（`errno=13`），退出码 1，**不打印任何计数器数字**。
  - `bpf/`：无 root 在 `third_party/` 构建 libbpf 1.3.0；用 bpftool v7.7.0 从本机 7.0 内核 BTF 生成
    `vmlinux.h`；clang 18 编出含 4 个探针的 CO-RE 对象（`.BTF`/`.BTF.ext` 齐备）；生成 skeleton 并编译
    用户态 loader（静态链接 libbpf，`-Werror` 干净）。实跑 loader 在加载阶段被 `EPERM` 拒绝。
- **真实内核短链没有抓到**：无 root / 无 `CAP_BPF` / 无 `CAP_PERFMON`；`perf_event_paranoid=4`、
  `unprivileged_bpf_disabled=2`、`/sys/kernel/tracing` 为 root-only；`trace-cmd`、`perf record`、
  `tracefs` 全部被拒。因此 **eBPF 真实事件、PMU 计数器、ftrace 调度链、GPU 时钟对时均未验证**。
- **无 root 可获得的是**：用户态实测时间戳 CSV（自写探针 `tools/usertrace_probe.py`，真实时钟 +
  真实 socket/线程唤醒，但 7 跳语义是占位）、合成门禁四分支、`chaos_bench` 的降级路径抖动。
  这些证据的边界在第 4、5 节逐条标注。
- **判定层修复（task-5，见 4.4）**：CSV 路径不再用占位值归因。`WindowStats` 增加五个来源标记
  （`jitter` / `drops` / `clock_skew` / `preempt` / `ipc`，**默认未测**）；`evaluate()` 在来源缺失、
  零抢占 + IPC 正常、抢占 + IPC 同降（混杂）等情形下返回 `InsufficientEvidence` 并给出 `reason`；
  `--synthetic` 四分支与退出码不变；`--events` 报告标 `unknown` 并补齐完整帧比例；30k 用户态 CSV
  现在返回 `InsufficientEvidence`（退出码 2），不再落到 `ConfirmedSchedulerPreemption`。

## 1. 环境

| 项 | 值 |
| --- | --- |
| 时间 | 2026-12-14 21:11 起（Asia/Shanghai；task-3 验证 + task-5 判定层修复复跑） |
| 主机 / 内核 | `chaosheng-ASUS-TUF-Gaming-F16-FX607JV` / `Linux 7.0.0-44-generic x86_64` |
| 发行版 | Ubuntu 24.04.4 LTS |
| CPU / 内存 / 磁盘 | 13th Gen Intel Core i9-13980HX，32 线程；15 GiB 内存；33 GB 可用 |
| 编译器 | clang 18.1.3（`/usr/bin/clang`、`/usr/bin/clang++`）；gcc 13.3.0 |
| 构建工具 | cmake 3.28.3、ctest、make、bpftool v7.7.0 |
| libbpf | 运行库 `libbpf1 1:1.3.0-2build2`；**无 `/usr/include/bpf` 头文件** → 本地构建到 `third_party/` |
| 权限 | `uid=1000`，无 sudo 使用；`ulimit -r`（RLIMIT_NICE）= 0 |
| 内核限制 | `kernel.perf_event_paranoid=4`、`kernel.unprivileged_bpf_disabled=2`、`kernel.kptr_restrict=1` |
| BTF / tracefs | `/sys/kernel/btf/vmlinux` 可读（7,134,362 B）；`/sys/kernel/tracing` 为 `drwx------ root root` |
| 网络 | 可用（仅用于下载 libbpf 源码，未推送任何内容） |

原始采集命令与输出保存在 `/tmp/rtopt-ev/`（临时目录，不入库）；本文数字均可在同机重跑复现。

## 2. C++ 主路径验证

### 2.1 `./build.sh`

```console
$ ./build.sh
...
[PASS] trace: empty writer still closes json
ALL PASS (28 checks)
$ echo $?
0
```

- clang 18.1.3，`-std=c++20 -O2 -Wall -Wextra -Werror`，零告警。
- 测试计数演进：旧文档 21 项 → task-3 实为 22 项 → task-5 新增 6 项来源/缺值断言后为 **28 项 / 8 组**
  （`test_gate` 6、`test_provenance` 6、`test_gate_derivation` 1、`test_histogram` 4、`test_clock_robust` 1、
  `test_clock_fit` 2、`test_dag` 5、`test_trace` 3）。README/CI 已统一为 28。

### 2.2 `rtopt_cli` 四分支（`--synthetic`，合成数据）

| 命令 | 退出码 | 关键输出 | verdict |
| --- | --- | --- | --- |
| `--synthetic --profile nominal` | 0 | 31000 帧请求 / 216380 事件；30380 complete / 620 incomplete；总时延 mean 21.999 µs、P99.9 22.383 µs；P99.99 jitter 22394 ns | `RefutedNominal` |
| `--synthetic --profile cache` | 0 | 同为 30380/620；`shm_swap` P99.9 206.978 µs；总时延 mean 22.407 µs、P99.9 222.016 µs；P99.99 jitter 222290 ns；`ipc=2.20/0.85`、`preempt=0` | `ConfirmedCacheContention` |
| `--synthetic --profile preempt` | 0 | 尾延迟同上；`preempt=1200`、`ipc=2.20/2.10` | `ConfirmedSchedulerPreemption` |
| `--synthetic --frames 200` | **2** | 196 complete / 4 incomplete；samples=196；提示 `need >= 29956 windows` | `InsufficientEvidence` |

说明：这四行由 `--profile` 注入预设的尾延迟/IPC/抢占数，**是合成演示，不是实测**；它们验证的是
判定层分支与退出码契约。`--synthetic` 在代码里显式把 jitter/drops/clock_skew/preempt/ipc 标为已测
（gate 行标注 `[synthetic-injected, marked measured for gate demo]`），这是唯一允许「注入值当已测」的路径，
且只用于判定层演示。样本量阈值 29956 由 `min_samples_for(1e-4, 0.95)` 推导，单测另有 29955/29956 边界。
task-5 修复后四分支 verdict 与退出码保持不变（0/0/0/2），报告新增 `reason` 行。

### 2.3 CSV fixture（`--events`）

```console
$ ./build/rtopt_cli --events tests/fixtures/sample_events.csv; echo $?
...
events    : 13
frames    : 2  complete: 1  incomplete: 1  complete_ratio: 50.000%
...
total latency  mean = 22.000 us  p99.9 = 22.000 us  p99.99 = 22.000 us  max = 22.000 us  (n=1)
gate       samples=1; jitter=unknown (frame latency is not scheduling jitter); drops=unknown; skew=unknown; preempt=unknown; ipc=unknown
verdict    InsufficientEvidence
reason     too few samples for target quantile
note       : CSV 只携带时间戳：完整帧比例 50.000%；丢事件数、对时误差、抢占计数、IPC 均未采集（unknown）。
             整帧总延迟不能冒充调度抖动，因此不做抢占/缓存归因。
           need >= 29956 windows for 1-1e-4 quantile at 95% confidence
2
```

fixture 的 frame 2 缺 `hop=4`，正确判 incomplete；1 个完整帧不足以支撑 P99.99，先命中样本不足，退出码 2。
CSV 路径的 gate 行全部标 `unknown`（不再出现占位 `ipc=1.00/1.00`、`preempt=0`、`drops=0`、`skew=0`）；
`--profile cache` 与 `--events` 同用时会被忽略并在 stderr 提示（实测退出码 2，报告与不加 profile 一致）。

### 2.4 `--trace` JSON

```console
$ ./build/rtopt_cli --synthetic --trace /tmp/rtopt-ev/trace.json; echo $?
...
trace: /tmp/rtopt-ev/trace.json (297364 bytes, 1396 events, 200 frames)
0
$ python3 -c "import json,collections; d=json.load(open('/tmp/rtopt-ev/trace.json')); \
  print(len(d['traceEvents']), collections.Counter(e['ph'] for e in d['traceEvents']))"
3992 Counter({'f': 1196, 's': 1196, 'X': 1396, 'C': 200, 'i': 4})
```

- 200 帧轨迹：**297,364 字节**，`traceEvents=3992`；按 `ph` 拆为
  `X` 切片 1396、`s`/`f` 连线各 1196（合计 2392）、`C` 计数器 200、`i` 瞬时事件 4。
  与各跳计数吻合：196 完整帧 × 7 + 4 缺跳帧 × 6 = 1396 个切片；4 个缺跳帧各 1 个 `incomplete_frame`。
- README 旧写「277 KB / 3788 个 traceEvents」与旧拆分（未计入新增的 200 计数器 + 4 瞬时事件）不一致，
  本次已更正。`json.load` 通过；切片/flow/转义/NaN 守卫另有单测。
- CSV 轨迹（fixture）：`2,779 字节 / 38 个 traceEvents`（`X`13、`s`11、`f`11、`C`2、`i`1），`json.load` 通过。
- **未做**：没有把 JSON 导入 Perfetto UI 做人工时间线检查；这里只验证了结构、计数与 JSON 可解析性。

### 2.5 CMake + ctest

```console
$ cmake -S . -B /tmp/rtopt-ev/cmake-build2 && cmake --build /tmp/rtopt-ev/cmake-build2
...
[100%] Built target test_all
$ ctest --test-dir /tmp/rtopt-ev/cmake-build2 --output-on-failure
1/1 Test #1: test_all .........................   Passed    0.00 sec
100% tests passed, 0 tests failed out of 1
```

cmake 3.28.3 配置/构建/测试全部通过，三个目标（`rtopt_cli`、`chaos_bench`、`test_all`）均编译成功。
README 旧写「本机没有 cmake，未验证」，已更新。

### 2.6 `chaos_bench`（Linux 实跑，降级路径）

本机 `./build/chaos_bench --seconds 5` 与 `--seconds 1`（1kHz 控制环 + 2 个 32 MB memset 风暴线程 +
1 个 `yield` 干扰线程；抖动 = |唤醒时刻 − 截止时刻|）：

| run | group | policy | samples | P50 | P99 | P99.9 | P99.99 | preempt |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 5 s | bare | none | 5000 | 128.98 µs | 262.65 µs | 382.27 µs | 784.69 µs | 0 |
| 5 s | guarded | none | 5000 | 56.97 µs | 147.17 µs | 296.32 µs | 1008.06 µs | 1 |
| 1 s | bare | none | 1000 | 69.71 µs | 175.14 µs | 219.58 µs | 234.31 µs | 0 |
| 1 s | guarded | none | 1000 | 58.66 µs | 134.18 µs | 191.86 µs | 221.19 µs | 0 |

另一次 5 s 运行（用于观察波动）：bare P50 58.11 µs / P99.99 1959.43 µs / preempt 1；
guarded P50 155.62 µs / P99.99 414.85 µs / preempt 0。

**边界**（程序也会打印后两条提示）：

- `policy=none`：`chrt -f 80 true` 报 `failed to set pid 0's policy: Operation not permitted`；
  `renice -n -10 -p $$` 报 `Permission denied`（`RLIMIT_NICE=0`）。`boost_priority()` 先试
  `SCHED_FIFO:80`、再试 `nice:-10`，两者都失败后如实返回 `none`。所以 `guarded` 与 `bare` 都在
  `SCHED_OTHER` 下，**这不是优先级 A/B**；两次 5 s 运行谁高谁低也不固定。
- 这里测的是 `sleep_until` 的唤醒偏差，不是 RT 调度上界；量级受本机 CFS/timer 粒度、风暴线程与
  CPU 调频影响。不跨机器比较，也不能当成任何优化结论。
- 本次同时给 `chaos_bench` 加了降级路径提示（仅输出，不改测量逻辑）：当 Linux 上 `guarded.policy == "none"` 时
  明确打印「两组均在 SCHED_OTHER 下运行，本次不是优先级 A/B」。
- 历史 macOS 结果仍保留在 README，仅作历史记录，不参与本次 Linux 对比。

## 3. Linux 专有采集器

### 3.1 `tools/perf_collector.c`（PMU / IPC）

编译（新增 `tools/Makefile`，产物进 `build/`，不参与 `build.sh`）：

```console
$ make -C tools
cc -O2 -g -Wall -Wextra -Werror -o ../build/perf_collector perf_collector.c
$ clang -O2 -g -Wall -Wextra -Werror -o /tmp/rtopt-ev/perf_collector_clang2 tools/perf_collector.c
$ echo $?
0
```

- **gcc 13.3.0 与 clang 18.1.3 在 `-Werror` 下均零告警**（旧版 `-Werror` 也干净；本次新增 `--help`/错误信息后重新验证）。
- 用法路径：

```console
$ ./build/perf_collector --help; echo $?
usage: perf_collector [--pid TID] [--ms N]
  用 perf_event_open 读 cycles / instructions / LLC-misses，输出 IPC。
  --pid TID  目标线程（默认 0 = 当前进程主线程）
  --ms N     采样窗口毫秒数（默认 2000）
  --help     打印本帮助
  需要 root / CAP_PERFMON，且 kernel.perf_event_paranoid 允许硬件事件；
  权限不足时不会输出任何伪造数字，而是以退出码 1 报 EPERM。
0
$ ./build/perf_collector --bogus; echo $?      # 打印 usage 到 stderr
2
```

- 实跑（默认 `--pid 0`，以及 `--pid 1` 都试了）：

```console
$ ./build/perf_collector --ms 100; echo $?
perf_event_open 失败：Permission denied (errno=13, pid=0)
常见原因：需要 root 或 CAP_PERFMON；容器里被 seccomp 拦掉；
paranoid 级别过高（sudo sysctl kernel.perf_event_paranoid=1）。
当前 perf_event_paranoid 见 /proc/sys/kernel/perf_event_paranoid。
1
$ ./build/perf_collector --pid 1 --ms 100; echo $?
perf_event_open 失败：Permission denied (errno=13, pid=1)
...
1
```

- 结论：**编译、帮助、错误路径已验证；PMU 采集因权限阻塞，没有产生任何 cycles/instructions/LLC/IPC 数字**。
  `perf_event_paranoid=4` 且无 `CAP_PERFMON`；即使权限放开，`exclude_kernel=0` 也需要 paranoid ≤ 1。

### 3.2 `bpf/`：本地 libbpf → vmlinux.h → CO-RE 对象 → skeleton → loader

(1) **本地 libbpf（不污染系统）**：系统只有运行库 `libbpf1 1.3.0`，没有 `/usr/include/bpf`。
新增 `bpf/setup_libbpf.sh`，从 GitHub release 下载 libbpf v1.3.0 源码到 `third_party/`（已 `.gitignore`），
`make -C src` 约 3 秒编出静态库，并整理成前缀布局 `third_party/libbpf-prefix/{include/bpf,lib}`。
`make -C bpf` 缺头文件时会自动调用它；也可 `make -C bpf setup-libbpf` 单独执行。

```console
$ make -C bpf
...
./setup_libbpf.sh
下载 libbpf v1.3.0 → third_party/libbpf-v1.3.0.tar.gz
构建 libbpf v1.3.0（静态库，3~10 秒）
libbpf v1.3.0 已就绪：third_party/libbpf-prefix（include/bpf + lib/libbpf.a）
bpftool btf dump file /sys/kernel/btf/vmlinux format c > vmlinux.h
clang -O2 -g -target bpf -D__TARGET_ARCH_x86 -I. -I../third_party/libbpf-prefix/include -Wno-missing-declarations -c robo_causal.bpf.c -o robo_causal.bpf.o
bpftool gen skeleton robo_causal.bpf.o > robo_causal.skel.h
cc -O2 -g -Wall -Wextra -Werror -I. -I../third_party/libbpf-prefix/include -o loader/robo_loader loader/robo_loader.c ../third_party/libbpf-prefix/lib/libbpf.a -lelf -lz
```

(2) **vmlinux.h**：`bpftool v7.7.0 btf dump file /sys/kernel/btf/vmlinux format c` → 3,506,258 B（3.4 MB），
来自本机 7.0.0-44 内核 BTF。内核 7.x 的 `vmlinux.h` 自带少量匿名前置声明，会触发
`-Wmissing-declarations`；这是内核头文件噪声，非本仓代码问题，Makefile 用 `-Wno-missing-declarations` 抑制，
BPF 对象本身编译零错误。

(3) **BPF 对象**：`bpf/robo_causal.bpf.o`，988,368 B（`ls -lh` 966 KB），ELF eBPF relocatable，未 strip。
`readelf -SW` 确认 4 个程序段都在，且 `.BTF`/`.BTF.ext` 齐备：

```text
[ 3] tp_btf/sched_switch                       PROGBITS  AX
[ 5] tp_btf/sched_wakeup                       PROGBITS  AX
[ 7] tp_btf/mm_vmscan_direct_reclaim_begin     PROGBITS  AX
[ 9] kprobe/can_send                           PROGBITS  AX
[23] .BTF                                      PROGBITS  size 0x8a71
[25] .BTF.ext                                  PROGBITS
```

(4) **skeleton**：`bpftool gen skeleton` → `bpf/robo_causal.skel.h`，3,338,163 B。

(5) **loader 编译修复**：`bpf/loader/robo_loader.c` 原来只用 `<bpf/libbpf.h>`，调用 `bpf_map_lookup_elem`
时出现隐式声明告警（`-Werror` 会失败）。补 `#include <bpf/bpf.h>` 后 gcc `-Werror` 零告警，产物
`bpf/loader/robo_loader` 2,389,352 B（静态链接 `libbpf.a` + `-lelf -lz`）。

(6) **尝试加载（真实结果，退出码 1）**：

```console
$ ./bpf/loader/robo_loader; echo $?
libbpf: Failed to bump RLIMIT_MEMLOCK (err = -1), you might need to do it explicitly!
libbpf: Error in bpf_object__probe_loading():Operation not permitted(1). Couldn't load trivial BPF program. Make sure your kernel supports BPF (CONFIG_BPF_SYSCALL=y) and/or that RLIMIT_MEMLOCK is set to big enough value.
libbpf: failed to load object 'robo_causal_bpf'
libbpf: failed to load BPF skeleton 'robo_causal_bpf': -1
load 失败：Operation not permitted（root 权限？内核有 BTF？）
1
```

- 阻塞原因：`unprivileged_bpf_disabled=2`（且无 root / `CAP_BPF` / `CAP_PERFMON`），连 libbpf 的
  trivial 加载探测都返回 `EPERM`；`RLIMIT_MEMLOCK` 也无法提升。因此 4 个探针**没有 attach、没有事件**，
  ringbuf 丢包计数也没有真实数据。`bpftool prog` 同样返回 `Operation not permitted`。
- 尚未验证（需 root/真机）：`can_send` 是 kprobe、非稳定 ABI，在 7.0 内核上是否仍能 attach/签名是否变化；
  `tp_btf` 探针在目标内核上的 attach；ringbuf 丢包路径。
- `make -C bpf check` 可一次打印本机限制：

```console
$ make -C bpf check
perf_event_paranoid        = 4
unprivileged_bpf_disabled  = 2
effective uid              = 1000（0 才可加载 eBPF / 打开 PMU）
kernel BTF                 = 可读
libbpf 头文件              = 本地 third_party/libbpf-prefix（如缺先 make setup-libbpf）
```

### 3.3 ftrace / perf / root-only 探测（全部被拒）

| 试探 | 精确输出 | 退出码 |
| --- | --- | --- |
| `ls /sys/kernel/tracing` | `ls: cannot open directory '/sys/kernel/tracing': Permission denied` | 2 |
| `cat /sys/kernel/tracing/available_tracers` | `Permission denied` | 1 |
| `perf record -e sched:sched_switch -a -- sleep 0.2` | `event syntax error: 'sched:sched_switch' / can't access trace events / No permissions to read /sys/kernel/tracing//events/sched/sched_switch` | 129 |
| `trace-cmd record -e sched_switch -- sleep 0.1` | `trace-cmd: Permission denied / opening '/sys/kernel/tracing/tracing_on'` | 13 |
| `perf stat -e cycles,instructions true` | `Error: No supported events found. Access to performance monitoring and observability operations is limited.` | 1 |
| `bpftool feature probe` | `Error: missing CAP_SYS_ADMIN, CAP_BPF, CAP_NET_ADMIN, CAP_PERFMON, required for full feature probing` | 非 0 |
| `dmesg` | `dmesg: read kernel buffer failed: Operation not permitted` | 1 |
| `chrt -f 80 true` | `chrt: failed to set pid 0's policy: Operation not permitted` | 1 |
| `renice -n -10 -p $$` | `renice: failed to set priority for ...: Permission denied` | 1 |

结论：**没有权限抓真实内核短链**；`trace-cmd` 虽已安装，但 tracefs 仅 root 可写；`perf` 连事件都列不出。
若在允许的环境重试，需要：root 或 `CAP_PERFMON`/`CAP_BPF`/`CAP_SYS_ADMIN`，`perf_event_paranoid ≤ 1`
（只读内核 profiling 至少 ≤ 1），以及 tracefs 挂载可访问（或 `CAP_SYS_ADMIN`）。

## 4. 真实短链：阻塞与替代证据边界

### 4.1 目标（§06 第 1 步）

以「工作线程唤醒 → 真正上 CPU → 推理完成 → 动作应用」为起点抓一条真实短链；首版不强求七跳；
CAN 发送与设备回执分开标记；缺值保留未知；给出完整帧比例、丢事件数和对时误差。

### 4.2 本次为什么抓不到

- eBPF：`unprivileged_bpf_disabled=2` 且无 root/CAP_BPF → 加载即 `EPERM`（见 3.2）。
- PMU：`perf_event_paranoid=4` 且无 CAP_PERFMON → `perf_event_open` 即 `EPERM`（见 3.1）。
- ftrace/perf trace：tracefs root-only、`perf record` 无法读事件（见 3.3）。
- 无 GPU/Orin/Jetson、无相机/CAN 硬件；GPU 时钟回归只有合成单测。

所以**没有一条来自内核或硬件的真实短链**；任何「调度抖动 / 抢占次数 / IPC / LLC-miss / GPU 对时」
都不应写成本次实测结论。

### 4.3 无 root 能拿到的替代证据（边界）

| 证据 | 来源 | 实测/合成 | 能支持什么 | 不能支持什么 |
| --- | --- | --- | --- | --- |
| 用户态 7 跳 CSV | `tools/usertrace_probe.py` | **时间戳实测 + 7 跳语义占位** | 关联/导出路径在真实抖动与真实线程 ID/CPU 上工作；缺跳判 incomplete；30k 规模下因缺来源判 `InsufficientEvidence(2)` | 不是内核采集；无 PMU/抢占计数/丢包/对时；总时延含 Python/socket 开销；不能归因 |
| 30k 帧探针 CSV + 轨迹 | 同上 | 同上 | 30,000 完整帧、210,000 事件、200 帧轨迹 4000 事件；`json.load` 通过；`InsufficientEvidence(2)` | 同上 |
| 合成门禁四分支 | `rtopt_cli --synthetic --profile ...` | **合成**（`--profile` 注入，显式标为已测仅作判定层演示） | 判定分支、29956 样本阈值、退出码 2、Perfetto 四类事件 | 不是任何真实系统测量 |
| fixture CSV | `tests/fixtures/sample_events.csv` | 手写样例（非实测） | 缺跳 incomplete、CSV 解析、完整帧比例、`unknown` 标注、退出码 2 | 不是实测 |
| `chaos_bench` | 本机 1kHz 循环 + 风暴线程 | **实测抖动**（但降级策略） | CFS 下唤醒偏差量级、降级路径、策略如实上报 | 无 SCHED_FIFO，不是优先级 A/B，不是 RT 上界 |
| `fit_clock()` | 单测合成数据 | 合成 | 回归算法（slope/残差/鲁棒剔除） | 无真实 GPU 时钟样本 |
| 编译产物 | `perf_collector`、`.bpf.o`、skeleton、loader | 真实编译 | 代码可编译、BTF/CO-RE 骨架成立 | 未加载/未运行，不代表内核可用 |

### 4.4 修复：CSV 占位归因 → 来源标记 + 缺值保持未知（§06 第 2 步）

**问题（task-3 发现）**：`src/rtopt_cli.cpp` 在 `--events` 路径（真实 CSV）把
`baseline_ipc/stressed_ipc` 固定为 `1.0/1.0`、`preempt_switches=0`，`WindowStats` 的
`ringbuf_drops`、`max_clock_skew_ns` 也保持 0，并把整帧总延迟 P99.99 填进 `p9999_jitter_ns`。
按旧 `evaluate()`：样本 ≥ 29956 且 `p9999_jitter_ns > 50000` 时，若 `preempt==0` 且 stressed_ipc
未掉到 baseline 的 65% 以下，就直接返回 `ConfirmedSchedulerPreemption`。

30k 用户态探针因此触发：`p99.99_jitter=902138 ns`、`ipc=1.00/1.00`、`preempt=0` → 输出
`ConfirmedSchedulerPreemption`、退出码 0。**这不是抢占证据**：CSV 里根本没有抢占计数或 IPC；
90 万 ns 的 P99.99 来自 Python/socket 往返与 CFS 调度，与「调度抢占」不能画等号。这正是 §06 第 2 步
「导入真实事件时禁用合成 profile 和预设 IPC、抢占次数；缺值保留未知；不可用整帧总延迟冒充调度抖动；
仍有混杂就写不足以归因」要求避免的读法。

**修复（task-5）**：

- `WindowStats` 新增五个来源标记：`jitter_measured`、`drops_measured`、`clock_skew_measured`、
  `preempt_measured`、`ipc_measured`，**默认全部 false（未测）**；数值字段看起来再合理，只要未声明
  已测就不能下结论。
- `evaluate()` 语义：
  - 样本不足 / 已测 drops > 0 / 已测对时误差 > 10 µs / 任一来源未测 → `InsufficientEvidence`；
  - 已测尾抖动 ≤ 50 µs → `RefutedNominal`；
  - 已测抢占 > 0 且 IPC 未显著下降（≥ 基线 65%）→ `ConfirmedSchedulerPreemption`；
  - 已测零抢占且 IPC < 基线 65% → `ConfirmedCacheContention`；
  - **抢占 > 0 且 IPC 也 < 基线 65%（混杂）**，或尾超阈值但两者都不支持 → `InsufficientEvidence`。
  - 新增 `evaluate_with_reason()` 返回 `{verdict, reason}`；CLI 打印 `reason`，说明「为什么不知道」。
- `--synthetic`：显式把注入的 jitter/IPC/抢占/drops/skew 标为已测（**仅判定层演示**），四分支与退出码不变；
  gate 行标注 `[synthetic-injected, marked measured for gate demo]`。
- `--events`：只计 `samples` 与完整帧比例；jitter/drops/skew/preempt/ipc 全部保持未测，gate 行打印
  `jitter=unknown ... ipc=unknown`；不再把整帧总延迟填进 `p9999_jitter_ns`（P99.99 只在 `total latency`
  行作为帧时延展示）；`--profile` 与 `--events` 同用会被忽略并在 stderr 提示。报告末尾的 `note`
  由「占位提示」改为「完整帧比例 + unknown + 不做归因」。
- 单测：原 22 项适配来源标记（抢占用例改为 IPC 稳定；旧 `preempt+IPC掉` 的预期改为混杂不足），
  新增 `test_provenance` 6 项（默认未测保持未知、五个来源缺一、整帧总延迟不是抖动、零抢占+IPC 正常
  不归因、抢占+IPC 同降混杂不归因、每个结论都有 reason），共 **28 项 / 8 组**。
- CI：四分支步骤改为断言 verdict；CSV 步骤增加 `complete_ratio: 50.000%` 与 verdict 断言；新增
  30k 用户态 CSV 必须 `InsufficientEvidence(2)` 的冒烟（`--period-us 0`，本机约 6 s）。已本地模拟通过。

**证据（本机实跑，task-5 修复后）**：

```console
$ ./build/rtopt_cli --events build/usertrace_30k.csv; echo $?
...
frames    : 30000  complete: 30000  incomplete: 0  complete_ratio: 100.000%
...
total latency  mean = 315.543 us  p99.9 = 686.340 us  p99.99 = 902.138 us  max = 1739.639 us  (n=30000)
gate       samples=30000; jitter=unknown (frame latency is not scheduling jitter); drops=unknown; skew=unknown; preempt=unknown; ipc=unknown
verdict    InsufficientEvidence
reason     jitter not measured: total frame latency cannot stand in for scheduling jitter
note       : CSV 只携带时间戳：完整帧比例 100.000%；丢事件数、对时误差、抢占计数、IPC 均未采集（unknown）。
             整帧总延迟不能冒充调度抖动，因此不做抢占/缓存归因。
2
```

- 30k 用户态 CSV：**`InsufficientEvidence`，退出码 2**；报告不再出现占位 IPC/抢占数字，也不再输出
  `ConfirmedSchedulerPreemption`。
- 四分支实跑不变：nominal/cache/preempt 退出码 0、verdict 分别为 `RefutedNominal` /
  `ConfirmedCacheContention` / `ConfirmedSchedulerPreemption`；`--frames 200` 退出码 2
  （`reason: too few samples for target quantile`）。
- CSV fixture：1 complete / 1 incomplete、`complete_ratio: 50.000%`、退出码 2（见 2.3）。
- 新增单测全部通过：`ALL PASS (28 checks)`；CMake `ctest` 1/1 通过；`-Werror` 零告警、无 TODO/FIXME。

**残留与边界**：

- `--synthetic` 的 jitter 仍是合成 profile 的注入尾延迟（窗口抖动代理），只用于判定层四分支演示，
  不是真实调度抖动；真实采集接入前不能拿它当实测。
- CSV 没有 drops / 对时误差元数据，只能标 unknown；真实 eBPF/perf 采集接入时，需要从采集侧统计
  真实 drops/skew/preempt/IPC 并置位对应来源标记，否则门禁会（正确地）继续回答「证据不足」。
- 当前 `RefutedNominal` 也要求五个来源齐全（偏严格，避免用未知丢包/未知对时下的低尾延迟下结论）；
  如需让「仅测尾延迟」也能判 nominal，应单独评审并调整规则。
- `--events` 的 `--profile` 被忽略并提示，而不是返回参数错误；若希望严格拒绝，可后续改成 usage error。

## 5. 真实用户态负载：`tools/usertrace_probe.py`

脚本用真实 `CLOCK_MONOTONIC`（`time.monotonic_ns()`）逐跳打点，7 跳 ID 与 `event.hpp` 一致；
worker 线程、pid/tid、CPU 编号（`sched_getcpu`）均为真实值。逐跳含义：

| hop | 语义 | 实际做了什么 | 性质 |
| --- | --- | --- | --- |
| 0 `cam_sof` | 帧起点 | 主线程打点 | 实测时间戳 |
| 1 `dma_sync` | DMA 传输 | 64 KiB 用户态字节拷贝 | 占位（无 DMA/相机） |
| 2 `gpu_prefill` | 推理预填充 | 固定轮数整数运算 | 占位（无 GPU/模型） |
| 3 `gpu_action` | 动作生成 | 固定轮数整数运算 | 占位（无 GPU/模型） |
| 4 `shm_swap` | 共享内存交换 | 向 worker `sendall` 4 KiB 前的打点 | 真实 socket 发送，语义占位 |
| 5 `rt_wakeup` | RT 线程唤醒 | worker 从阻塞 `recv` 返回后的时间戳（真实唤醒） | 真实跨线程唤醒 |
| 6 `can_ack` | CAN 回执 | AF_UNIX 64 B 发送 + 回执往返完成 | 占位（非 SocketCAN 仲裁） |

命令与结果：

```console
$ python3 tools/usertrace_probe.py --frames 30000 --period-us 1000 --out build/usertrace_30k.csv
wrote 30000 frames (warmup 50, period 1000 us, drop_every 0) -> build/usertrace_30k.csv
$ ./build/rtopt_cli --events build/usertrace_30k.csv --trace build/usertrace_30k_trace.json
```

- 输入：210,000 事件 / 30,000 帧（CSV 6.0 MB）；**30,000 complete / 0 incomplete**。
- 各跳进入时间均值：`cam_sof 0`、`dma_sync 20.553 µs`、`gpu_prefill 68.166 µs`、
  `gpu_action 34.439 µs`、`shm_swap 4.381 µs`、`rt_wakeup 94.243 µs`、`can_ack 93.761 µs`。
- 总时延：**mean 315.543 µs，P99.9 686.340 µs，P99.99 902.138 µs，max 1739.639 µs**（n=30000）；
  完整帧比例 100.000%（30000 complete / 0 incomplete）。
- 门禁（task-5 修复后）：`samples=30000`；jitter/drops/skew/preempt/ipc 全部 `unknown` →
  **`InsufficientEvidence`，退出码 2**，`reason: jitter not measured: total frame latency cannot stand in
  for scheduling jitter`。报告不再出现占位 IPC/抢占数字，也不再输出 `ConfirmedSchedulerPreemption`。
  这些时延数字主要是本探针的 Python/CFS/socket 开销，不是机器人链路性能，更不是调度上界。
- 轨迹（默认前 200 帧）：312,484 字节 / 4000 个 `traceEvents`（`X`1400、`s`1200、`f`1200、`C`200），`json.load` 通过
  （`--trace` 在判 `InsufficientEvidence` 前写出，退出码仍为 2）。
- CI 冒烟用的快速变体（`--frames 30000 --period-us 0`，约 5.8 s）：同样 30,000 complete / 100.000%，
  总时延 mean 182.709 µs / P99.9 776.870 µs / P99.99 2156.480 µs / max 3053.214 µs，仍是
  `InsufficientEvidence`（退出码 2）；仅用于验证「30k CSV 缺来源不得归因」，不作为性能数字。
- 缺跳变体（`--frames 500 --drop-every 50`，每 50 帧人为丢 hop4，**丢事件是人为注入**）：
  3,490 事件 / 500 帧 → **490 complete / 10 incomplete**（complete_ratio 98.000%），退出码 2（样本不足）；
  对应 200 帧轨迹 3992 事件（`X`1396、`s`1196、`f`1196、`C`200、`i`4），`json.load` 通过。
- 200 帧基础跑：200 complete / 0 incomplete（100.000%），总时延 mean 436.779 µs / P99.9 921.959 µs（n=200），
  退出码 2（样本不足）。

边界总结：**「真实」的是时钟、线程/CPU、socket 唤醒与回执往返；「占位」的是 7 跳对应的硬件/GPU/DMA/CAN
语义。** 它能验证关联/判定/导出在真实抖动上的行为，但不能替代内核采集，也不能用于简历中的真实根因数字。

## 6. 与规划文档 §06 的对应

### 6.1 四层（本仓分层）

| 层 | 本次验证 | 状态 / 缺口 |
| --- | --- | --- |
| 采集层（eBPF + 用户态 + GPU 时钟） | `.bpf.o` 4 探针 + skeleton + loader 编译；loader 加载 `EPERM`；PMU 编译、`EPERM`；用户态探针自采 30k 帧 | 内核/PMU/GPU 采集**未验证**；用户态 CSV 是替代演示，不是内核事件 |
| 关联层（乱序/缺跳/倒序 → 7 跳） | 28 项断言中的关联/DAG 断言覆盖乱序重排、重复 hop、缺跳、非单调、空输入；fixture 与 500 帧缺跳探针均正确判 incomplete；30k 真实抖动全 complete | 关联规则本身已验证；缺少真实多线程/多进程交叉的帧-线程关联验证 |
| 判定层（次序统计量 + 来源标记 + 时钟回归） | 四分支、29955/29956 边界、drops/skew 强制不足、5 来源缺一 / 零抢占+IPC 正常 / 抢占+IPC 混杂 → 不足、每结论带 reason、鲁棒回归（合成尖峰）通过；CSV 未知 → `InsufficientEvidence(2)`（4.4） | 真实 PMU/时钟对时缺失；`--synthetic` 的 jitter 仍是注入代理；未做真实受控干预 |
| 导出层（Perfetto JSON） | 200 帧 3992 事件、四类 `ph`（X/s/f/C/i）、转义/NaN 守卫、`json.load`；CSV 轨迹 38 事件 | 未导入 Perfetto UI 目视；无「一帧异常 + 一帧正常」的真实对照 |

### 6.2 五步（§06 的 1–5）

1. **先抓一条短链**：**未完成**（权限阻塞，见 3.3、4.2）。替代：用户态探针（真实时钟/真实唤醒，
   占位语义），不能当作工作线程真正上 CPU 或 GPU 推理完成的内核证据；CAN 发送与设备回执未分开。
2. **隔离演示与实测**：**判定层隔离已修复**（4.4）。`--synthetic` 显式标注注入输入已测（仅演示）；
   `--events` 只计样本数与完整帧比例，jitter/drops/skew/preempt/ipc 标 `unknown`、不把整帧总延迟当调度抖动、
   缺来源一律 `InsufficientEvidence(2)`；`--events` 忽略 `--profile`。**仍缺**：真实丢事件数与对时误差
   （CSV 只能 unknown，真实值需 eBPF/perf 采集接入并置来源标记）；真实 PMU/时钟样本。
3. **先定位，再验证**：**未完成**。没有真实慢帧可定位，也没有单变量干预与撤销复测；仅有合成
   cache/preempt profile 演示与门禁四分支/来源缺值断言。任何因果结论都还不能下。
4. **量化工具代价**：部分完成（见第 7 节）。用户态分析路径的 CPU/内存/产物大小已实测；eBPF/PMU
   探针自身开销（开/关采集对比尾延迟、丢帧、CPU 占用）因无法加载**无法测量**；未做 Perfetto 人工时间线。
5. **后续加回归**：部分完成。已有正常/缓存/抢占/证据不足四分支，缺跳 fixture，缺跳探针；
   缺 GPU 背景负载、内存争用、混合干扰、长时间温漂/频漂；无真实误报/拒判/复现率。

## 7. 工具代价说明

本次**能测且已测**的代价（同一台机器；task-5 修复后重新测量）：

| 项 | 实测 | 说明 |
| --- | --- | --- |
| `rtopt_cli --synthetic`（31,000 帧分析，无轨迹） | wall 0.08 s，user 0.07 s，sys 0.01 s，max RSS ≈ 14.9 MB | 用户态重排 + 分位数 + 门禁；task-3 时为 0.06–0.08 s，量级相同 |
| 同上 + `--trace`（200 帧轨迹） | wall 0.13 s，user 0.11 s，sys 0.01 s，max RSS ≈ 14.9 MB | 轨迹写出 297,364 B |
| `rtopt_cli --events`（30k 帧 / 210k 事件 CSV） | wall 0.19 s，user 0.16 s，sys 0.02 s，max RSS 17.0 MB，退出码 2 | 读 6.0 MB CSV + 分析；无轨迹；退出码 2 是因为缺来源判 `InsufficientEvidence` |
| 轨迹体积 | 297,364 B / 200 帧 ≈ 1.49 KB/帧 | 只导出前 200 帧；全量 30k 帧会更大，故默认截断 |
| `chaos_bench --seconds 5` | 2 组 × 5 s + 线程启动/回收，总计约 11 s | 负载发生器自身代价，未单独拆分 |
| `usertrace_probe.py --frames 30000` | 1kHz 限速时按设计约 30 s；`--period-us 0` 实测 5.8 s | 前者模拟控制环节奏，后者用于 CI 冒烟 |

**未能测**：eBPF 探针的采集开销（开/关对比 CPU、尾延迟、丢帧）、PMU 的 `perf_event_open` 开销与多路复用、
ftrace 的 ring buffer 开销、GPU 时钟读取开销、Perfetto 导入后的渲染/交互代价。没有加载成功就没有
「采集开启 vs 关闭」的对照，**不能给出任何采集开销百分比**；这正是 §06 第 4 步要求的后续工作。

## 8. 合回公开仓 `Quchaosheng/RoboTraceOpt` 的建议

**公开仓现状（2026-12-14 浅克隆到 `/tmp/RoboTraceOpt-public`，未写回）**：

- `main` = `80251dd`（2026-11-30，`test: run the POSIX-only suites only on POSIX hosts`）；远程分支只有
  `main`；tags `v0.1.0`（`503f10f`）、`v0.2.0`（`3c45842`）；**没有 v3 分支**。
- 许可证 **Apache-2.0**；约 236 个 `.py`、35 个 `.cpp` + 27 个 `.hpp`（共 62 个 C++ 文件），另有
  `ros2_core/`、`diagnosis/`、`optimizer/`、`experiments/`、`reporting/`、`docs/` 等；README 明确是
  「应用层 + ROS 2 + Linux 证据图 + 受约束配置优化」的成熟多语言项目。
- 本地 `oss/RoboTraceOpt-v3`：23 个已跟踪文件 + 本次新增 4 个（`bpf/setup_libbpf.sh`、
  `tools/Makefile`、`tools/usertrace_probe.py`、本文件），提交后共 27 个；MIT 许可证、独立历史
  （根提交 `70541b3`，当前共 8 个提交；本次验证改动尚未提交），是 6 个纯头文件 + 3 个 C++ 源文件 +
  1 个 C 采集器 + 1 个 BPF 源/loader 的独立实验原型。

**建议（不覆盖、不强推、不混历史）**：

1. **保 `main` 不动**。不要在公开仓 `main` 上直接覆盖文件或 force push；v3 的目录结构、许可证与
   提交历史都和公开仓不同，直接合并会破坏公开仓现有测试/打包/ROS 2 结构。
2. **v3 以实验分支推送**，例如 `v3-causal-gate`（或先推个人 fork 再开 PR）。保留独立提交历史，
   在分支 README 首屏标注「实验分支，非 main 的替代品；与 main 的关系/差异」。本会话不推送、不提交。
3. **许可证与历史差异要先处理**：
   - main 为 **Apache-2.0**，v3 为 **MIT**。MIT 代码可被并入 Apache-2.0 项目（需保留版权与许可声明，
     并在 `NOTICE`/文档中注明来源），但若直接合入 `main`，新增文件应按项目许可证 Apache-2.0 发布，
     或取得版权人同意后重许可；不要把两个 LICENSE 混在同一个根目录里糊弄过去。
   - 历史独立：保留 v3 分支原提交，合并时用普通 merge/PR；不要 rebase 成公开仓历史或改写 `main`。
   - 提交信息/文档里保留「合成 vs 实测」边界，不要把本次未验证的内核/PMU/GPU 项写成已测。
4. **值得后续移植的改进**（按优先级）：
   - **7 跳事件模型 + 乱序/缺跳/非单调判 incomplete**（`event.hpp` + `causal_dag.hpp`）：与公开仓
     `diagnosis` 的 trace-stage 关联/证据图可以互补；建议作为 `cpp_core` 的新模块或适配器接入，
     而不是平行再造一套证据图。
   - **样本量阈值推导 + 来源标记 + InsufficientEvidence 契约**（`admission_gate.hpp`）：29956 由
     `min_samples_for(1e-4, 0.95)` 推出；5 个来源标记默认未测，缺来源 / 已测丢包>0 / 对时>10 µs /
     零抢占+IPC 正常 / 抢占+IPC 同降（混杂）都必须「不知道」，并由 `evaluate_with_reason()` 给出
     `reason`；与公开仓「证据不足弃权」的原则一致，可作为门禁子模块与测试。
   - **Perfetto JSON 导出**（`trace_json.hpp`）：X 切片 / s-f flow / C 计数器 / i 瞬时事件四类，
     转义与 NaN/Inf 守卫有单测；可作为公开仓 reporting 的一个导出器。
   - **CSV 事件入口与合成/实测分离**：`--events` 通道、`--profile` 仅合成（CSV 路径忽略并提示）、
     报告输出来源/`unknown`/完整帧比例/`reason`；4.4 所述 5 个来源标记与混杂不得归因的语义已实现，
     移植时应原样保留，避免再次出现占位归因。
   - **Linux 采集器构建与权限说明**：`bpf/Makefile` + `setup_libbpf.sh`（无 root 本地 libbpf）、
     `tools/Makefile`（PMU）、`perf_collector --help`/错误路径；公开仓已有 eBPF 调度记录/SocketCAN
     适配器，建议先核对接口避免重复，再把 v3 的 CO-RE 探针作为可选后端接入。
   - **`chaos_bench` + `usertrace_probe.py`**：可作无 root 的演示/回归夹具；需明确标注降级与占位语义。
5. **哪些证据还不够，不能随 v3 一起宣称**：
   - eBPF 真实加载/attach/ringbuf 丢包；PMU cycles/instructions/LLC/IPC；ftrace 真实调度链；
   - GPU 硬件时钟回归与真实对时误差；Orin/Jetson 端到端；真实相机/DMA/CAN 发送与设备回执分离；
   - 真实受控干预与撤销复测；采集开销开/关对照；Perfetto 人工时间线检查；
   - 长期温漂/频漂与混合干扰回归；真实误报/拒判/复现率。
   - 合成 profile 的尾延迟/IPC/抢占是**注入值**，只能演示判定分支；CSV 的 jitter/drops/skew/preempt/ipc
     是 `unknown`，不能把合成 `Confirmed*` 或旧版 CSV `Confirmed*` 当作真实归因。
   这些都需要 root/真机或专门实验条件（下一节）。
6. **建议 PR 拆分顺序**（每步都能独立评审、失败可回退）：
   1) 纯 C++ 头文件（事件模型、DAG、门禁含来源标记与 reason、轨迹导出）+ 单测 + CSV fixture，先不碰采集器；
   2) 把 7 跳/证据不足语义适配到公开仓现有的 diagnosis/证据图与 reporting，而不是替换；
   3) 可选 Linux 采集器与构建脚本（`perf_collector`、`bpf/`），文档写清 root 要求与本次阻塞；
   4) 在具备 root/PMU/GPU 的机器上补真实短链与开销证据，再更新 README 的状态表述。
   公开仓维护者若只接受小改动，优先 1)–2)，采集器留作分支/后续工作。

## 9. 还需 root / 真机才能做的事

- **eBPF 加载与采集**：root 或 `CAP_BPF`+`CAP_PERFMON`，`unprivileged_bpf_disabled` 放宽；验证 4 个探针
  attach（尤其 7.0 内核上的 `kprobe/can_send` 签名/内联情况）、真实 `sched_switch`/`sched_wakeup`/
  `direct_reclaim`/`can_send` 事件、ringbuf 丢包计数与 `WindowStats::ringbuf_drops` 对齐。
- **PMU/IPC**：`CAP_PERFMON` 或 root + `perf_event_paranoid ≤ 1`，在目标 CPU 上核对 x86/ARM 事件定义，
  获取真实 cycles/instructions/LLC-miss，并在采集侧置位 `ipc_measured`（连同真实 baseline/stressed IPC）。
- **ftrace / perf / ros2_tracing 真实短链**：root/CAP_SYS_ADMIN 访问 tracefs；按 §06 第 1 步抓
  「唤醒 → 上 CPU → 推理完成 → 动作应用」，CAN 发送与设备回执分开标记。
- **GPU/真机**：Orin/Jetson 或带 GPU 的 Linux，才能做 GPU 硬件时钟与 `CLOCK_MONOTONIC_RAW` 的真实
  `fit_clock()` 采样、真实 `gpu_prefill`/`gpu_action` 分段、相机/DMA/共享内存与 CAN 链路。
- **真实优先级 A/B**：root/CAP_SYS_NICE 下重跑 `chaos_bench`，让 `guarded` 真正进入 `SCHED_FIFO`；
  以及 6.12+ 内核上的 `sched_ext` 实验；当前降级结果不能替代。
- **受控干预与撤销**：正常/CPU 竞争/输入积压/GPU 背景负载，再内存争用/混合干扰；报告误报、拒判、复现率。
- **采集开销**：同一负载下采集关闭 vs 开启对照（CPU、尾延迟、丢帧），Perfetto 人工时间线（一帧异常 +
  一帧正常），并做长时间温漂/频漂实验。
- **真实采集的 provenance**：eBPF/perf 接入后，必须从采集侧统计真实 jitter、ringbuf drops、对时误差、
  抢占切换与 IPC，并置位对应来源标记；否则门禁会（正确地）继续判 `InsufficientEvidence`。
- **判定层残留评审（无需 root）**：`RefutedNominal` 目前要求五个来源齐全（偏严）；CSV 没有 drops/对时
  元数据；`--events` 与 `--profile` 同用是「忽略 + 提示」而非参数错误；这些可在后续单独评审。

## 10. 本次改动清单

- `bpf/setup_libbpf.sh`（新增）：无 root 下载/构建 libbpf v1.3.0 到 `third_party/`（忽略目录）。
- `bpf/Makefile`：自动发现系统/本地 libbpf；自动生成 `vmlinux.h`；`-Werror` 编 loader；新增
  `setup-libbpf`、`check`、`distclean`；最小 libbpf 路径可复现。
- `bpf/loader/robo_loader.c`：补 `#include <bpf/bpf.h>`，修 `bpf_map_lookup_elem` 隐式声明告警。
- `tools/Makefile`（新增）：编译 `build/perf_collector`，`-Werror`。
- `tools/perf_collector.c`：新增 `--help`/`-h`、参数校验、错误信息带 `errno` 数值与 `pid`；不伪造输出。
- `tools/usertrace_probe.py`（新增）：无 root 用户态 7 跳探针（真实时钟 + 真实 socket 唤醒，占位语义）。
- `src/chaos_bench.cpp`：Linux `guarded.policy == "none"` 时打印降级说明，避免把 `SCHED_OTHER` 观测误读成 A/B。
- `include/robotrace/admission_gate.hpp`（task-5）：`WindowStats` 增加 5 个来源标记（默认未测）；
  `evaluate()` 在缺来源 / 混杂 / 零抢占+IPC 正常时返回 `InsufficientEvidence`；新增
  `evaluate_with_reason()` 与 `GateDecision{verdict, reason}`；`kIpcDropRatio = 0.65`。
- `tests/test_all.cpp`（task-5）：原有断言适配来源标记，新增 `test_provenance` 6 项；22 → **28 项 / 8 组**。
- `src/rtopt_cli.cpp`：`--events` 只计 samples/完整帧比例，jitter/drops/skew/preempt/ipc 标 `unknown`、
  不再把整帧总延迟填进 `p9999_jitter_ns`、打印 `reason` 与完整帧比例、忽略 `--profile` 并提示；
  `--synthetic` 显式标记注入输入已测，四分支/退出码不变；`total latency` 行增加 P99.99 展示；
  只有样本不足时才打印 `need >= 29956`。
- `README.md`：测试数 21→22→28；trace 数字 3788/277KB→3992/297,364B；Linux 状态表与实测；
  CMake/ctest 已验证；新增「来源标记：缺值保持未知」规则表与 CSV 边界；目录与语言说明；
  历史 macOS 数据保留并标注。
- `docs/DESIGN.md`：新增「来源标记：缺值保持未知，不硬归因（§06 第 2 步）」一节。
- `.github/workflows/ci.yml`：测试数注释 28；四分支改为断言 verdict；CSV 步骤增加 complete_ratio 与
  verdict 断言；新增 30k 用户态 CSV 必须 `InsufficientEvidence(2)` 的冒烟。
- `docs/LINUX-VERIFY-2026-12-14.md`（新增）：本文件。
- `.gitignore`：增加 `third_party/`。
