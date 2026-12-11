# bpf/ — 内核侧采集（Linux only）

本目录**不参与 macOS 构建**。`build.sh` 只编 C++20 部分；这里只保留可在 Linux 6.x 上
编译的 CO-RE 源码。

## 依赖

- Linux 6.x 内核（`tp_btf/*` 需要 BTF；`CONFIG_DEBUG_INFO_BTF=y`）
- clang ≥ 14（`-target bpf`）
- libbpf ≥ 1.0 + libbpf-dev
- bpftool（用于生成 `vmlinux.h` 和 skeleton）

## 生成 vmlinux.h

```bash
bpftool btf dump file /sys/kernel/btf/vmlinux format c > vmlinux.h
```

`vmlinux.h` 由内核生成，不入库。

## 编译

```bash
clang -O2 -g -target bpf -D__TARGET_ARCH_arm64 \
  -I. -I/usr/include/aarch64-linux-gnu \
  -c robo_causal.bpf.c -o robo_causal.bpf.o

bpftool gen skeleton robo_causal.bpf.o > robo_causal.skel.h
```

x86_64 主机把 `-D__TARGET_ARCH_arm64` 换成 `-D__TARGET_ARCH_x86`。

## 探针与事件

| 探针 | kind | 用途 |
| --- | --- | --- |
| `tp_btf/sched_switch` | 1 | 上下文切换：算 `preempt_switches`，也是调度抖动来源 |
| `tp_btf/sched_wakeup` | 2 | 唤醒延迟：RT 线程从可运行到真正上 CPU |
| `tp_btf/mm_vmscan_direct_reclaim_begin` | 3 | 直接回收：内存带宽风暴下抖动的第二来源 |
| `kprobe/can_send` | 4 | CAN 发送：末端跳的时间戳，`frame_hint` = skb 长度 |

事件结构固定 24 字节，`mono_ns` 取自 `bpf_ktime_get_ns()`（`CLOCK_MONOTONIC`），
与用户态 `CLOCK_MONOTONIC_RAW` 的差值交给 `fit_clock()` 做线性回归换算——
GPU 硬件时钟同理由 GPU 侧 API 读出后一起喂给回归。

## 需要注意

- `can_send` 是 kprobe，不是稳定 ABI：内核改签名就要改这里，CO-RE 只解决结构体布局。
- ringbuf 满了会丢事件；用户态必须把 `bpf_ringbuf` 丢包数计入 `WindowStats::ringbuf_drops`，
  否则门禁会给出假阳性结论。
- 丢包由内核侧计数：`emit()` 里 ringbuf 满了会累加 `robo_drops`（per-cpu 数组），
  `loader/robo_loader` 退出时汇总打印，直接对应 `WindowStats::ringbuf_drops`。

## 一键构建 + 运行

```bash
make                # vmlinux.h → .bpf.o → skeleton → loader/robo_loader
sudo ./loader/robo_loader     # Ctrl-C 停止并打印四类事件计数与丢包数
```

`loader/robo_loader.c` 是用户态 loader：skeleton 加载、attach 四个探针、`ring_buffer__poll`
消费事件。它只做采集，不做归因——归因在 C++ 侧（`causal_dag` + `admission_gate`）。
