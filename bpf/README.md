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
- 本仓库没有 loader：`bpf/` 只到 `.bpf.o` + skeleton 为止，加载与读 ringbuf 属于部署侧。
