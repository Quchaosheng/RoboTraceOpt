# RoboTraceOpt

把一个**具身机器人单帧控制链**拆成 7 跳，用内核 eBPF 探针 + 用户态打点 + GPU 硬件时钟三源采集，
再在用户态做乱序重排、分位数判定和 Perfetto 可视化。目标不是"测出某个数字"，
而是让"这一帧为什么慢"从猜测变成可复现的因果结论。

零第三方依赖：C++20 标准库 + 一套 Linux CO-RE 的 C 源码，无 cmake/cargo/网络也能用
`build.sh` 一键编译并跑完全部测试。

## 分层（4 层，每层都能单独验证）

| 层 | 职责 | 代码 | 怎么验证 |
|---|---|---|---|
| 采集层 | 内核探针 → ringbuf 事件（`sched_switch` / 直接回收 / CAN 发送） | `bpf/robo_causal.bpf.c` + `bpf/loader/` | **需 Linux + libbpf**，本机未编译；`make` 一键构建 |
| 关联层 | 乱序事件 → 7 跳单帧路径，缺跳/倒序判 incomplete | `causal_dag.hpp` | `test_all.cpp` |
| 判定层 | 次序统计量证据门禁 + 跨钟源线性回归 | `admission_gate.hpp` / `clock_regress.hpp` | 单测 + CLI 四分支 |
| 导出层 | Perfetto 兼容 JSON（切片 / 因果连线 / 计数器 / 瞬时事件四种） | `trace_json.hpp` | `--trace` + `json.load` |
| PMU 采集 | `perf_event_open` 读 cycles / instructions / LLC-miss → IPC | `tools/perf_collector.c` | **需 Linux + root**，本机未编译 |

## 架构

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
            每跳 mean / P99.9           evaluate() 四种 Verdict     TraceWriter → Perfetto
            总时延 P99.9                （次序统计量置信门禁）        ph=X 切片 + ph=s/f 连线
```

## 构建与验证

```bash
./build.sh                                        # 编译三个二进制 + 跑 21 项断言
./build/rtopt_cli --synthetic --trace /tmp/trace.json
./build/rtopt_cli --synthetic --profile cache      # 演示"零抢占但 IPC 掉"的缓存污染结论
./build/rtopt_cli --events in.csv --trace /tmp/trace.json   # CSV: ts_ns,frame_id,pid,cpu,hop
./build/chaos_bench --seconds 1
```

`build.sh` 用 `/usr/bin/clang++` 直编，`-std=c++20 -O2 -Wall -Wextra -Werror`，零告警。
`.github/workflows/ci.yml` 在 ubuntu-24.04 + clang 上跑同一条脚本，外加门禁四分支冒烟与轨迹 JSON 校验。
`CMakeLists.txt` 只给 CI / Linux 用（本机没有 cmake，未验证）：

```bash
cmake -S . -B build && cmake --build build && ctest --test-dir build
```

### 门禁的四个分支都能跑到

| 命令 | 输入 | verdict | 退出码 |
|---|---|---|---|
| `--synthetic --profile nominal` | 30380 帧，P99.99 = 22.4 µs | `RefutedNominal` | 0 |
| `--synthetic --profile cache` | 0.2% 帧 +200 µs，零抢占，IPC 2.20→0.85 | `ConfirmedCacheContention` | 0 |
| `--synthetic --profile preempt` | 同上尾延迟，另加 1200 次抢占 | `ConfirmedSchedulerPreemption` | 0 |
| `--synthetic --frames 200` | 196 个窗口 < 29956 | `InsufficientEvidence` | 2 |

`InsufficientEvidence` 的退出码是 `2`：1-1e-4 分位在 95% 置信度下至少需要 29956 个窗口，
样本不够时门禁必须回答"不知道"，而不是拿 196 个样本外推 P99.99。默认合成数据给 31000 帧，
就是为了让第一次运行落在确定结论上；`--frames 200` 用来看"证据不足"这条分支。

### 轨迹里的四种事件

| ph | 用途 | 本仓怎么用 |
|---|---|---|
| `X` | 切片（有起止） | 每跳一个 |
| `s` / `f` | 因果连线 | 同帧相邻两跳之间 |
| `C` | 计数器（画成曲线） | 每帧 `frame_latency_us`，可再挂 `llc_miss_rate` |
| `i` | 瞬时事件 | 缺跳帧打一个 `incomplete_frame` |

200 帧的默认轨迹：1396 个切片 + 2392 个 flow + 200 个计数器 + 4 个瞬时事件。

`tools/perf_collector.c` 是 Linux 上的硬件 PMU 采集器，输出 IPC 直接喂给
`WindowStats::stressed_ipc`——否则那个字段只能手填，而手填的数字经不起追问。

`--frames` 与 `--profile` 都是合成器开关，只影响 `--synthetic`，不影响真实 CSV 采集路径。

## 状态

| 组件 | 状态 | 证据 |
| --- | --- | --- |
| `./build.sh` + 测试 | **已验证** | Apple clang 21 / macOS arm64，零告警，`ALL PASS (21 checks)` |
| `rtopt_cli --synthetic` | **已验证** | 默认 31000 帧 → 30380 complete / 620 incomplete（合成器每 50 帧丢一跳） |
| `rtopt_cli --trace` | **已验证** | 截前 200 帧 → 277 KB / 3788 个 `traceEvents`，`json.load` 通过 |
| `rtopt_cli --events` | **已验证** | 手写 9 行 CSV → 1 complete / 1 incomplete |
| `chaos_bench` | **已验证（仅 macOS）** | 见下，本机一次实跑 |
| `bpf/robo_causal.bpf.c` | 待真机 | 需 Linux 6.x + BTF + libbpf + bpftool，本机是 macOS，未编译 |
| GPU 硬件时钟回归 | 待真机 | `fit_clock()` 只有合成数据单测（slope 1.0000005，残差 < 1 ns），无真实采样 |
| Orin 端到端 | 未采集 | 本机无 Orin / 无 Jetson |

## 本机实测：chaos_bench（macOS arm64，非 Linux，非 Orin）

`./build/chaos_bench --seconds 1` 在本机的一次输出（1kHz 控制环，2 个 32 MB memset 风暴线程
+ 1 个 `yield` 干扰线程，抖动 = |唤醒时刻 − 截止时刻|）：

| group | policy | samples | P50 | P99 | P99.9 | P99.99 | preempt |
| --- | --- | --- | --- | --- | --- | --- | --- |
| bare | none | 1000 | 203.46 µs | 241.29 µs | 250.83 µs | 255.58 µs | 0 |
| guarded | qos:user-interactive | 1000 | 203.96 µs | 241.08 µs | 300.42 µs | 2247.42 µs | 1 |

这一跑里 `guarded` 的尾部反而更差：macOS 的 QoS 只是提示，压不住风暴线程的抢占。
不要把它读成"A/B 有优化效果"，它只是把两组都跑了一遍并把策略如实打出来。

`~200 µs` 的 P50 **是 macOS `sleep_until` 的调度粒度下限，不是本仓库优化出来的结果**；
这类数字每次运行都会浮动，不能跨机器比较。Linux 上同一个循环切到 `SCHED_FIFO`（无 root
则退 `nice -10`），代码路径是 `#ifdef __linux__` 下的 `boost_priority()`。

**本仓库没有 Orin / Jetson / GPU 上的任何实测数据，README 里也不会出现。**

## 目录

```
include/robotrace/   6 个纯头文件库（event / histogram / clock_regress / admission_gate /
                     causal_dag / trace_json）—— 全部 header-only，无 .cpp
src/                 rtopt_cli（采集→报告→Perfetto）、chaos_bench（1kHz 抖动 A/B）
tests/test_all.cpp   21 项自写断言，零测试框架
bpf/                 Linux CO-RE 探针源码 + 用户态 loader + Makefile（本机不参与编译）
docs/DESIGN.md       7 跳为什么这么切、门禁为什么用次序统计量、sched_ext 6.12+ 与 5.15 回退
```

关于 GitHub 语言占比：`.gitattributes` 把 `bpf/**` 标成 C、`docs/**` 标成 documentation，
所以仓库语言条是 C + C++ 两类，不含 C++ 之外的误判。

## 许可

MIT，见 [LICENSE](LICENSE)。
