#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""无 root 的替代采集：用户态 7 跳探针（真实时间戳 + 占位语义）。

背景：本仓库的目标是内核 eBPF / PMU / ftrace 的真实采样，但在
perf_event_paranoid=4、unprivileged_bpf_disabled=2 且没有 root 的机器上，
这些采集器只能编译、不能加载（见 docs/LINUX-VERIFY-2026-12-14.md）。

本脚本用「真实单调时钟 + 真实线程/套接字交互」生成一份与
rtopt_cli --events 兼容的 CSV，用来验证关联层/判定层/导出层在
真实抖动数据上的行为。**必须说清边界**：

- 实测：每个时间戳都由 time.monotonic_ns() 在真实执行路径上读取；
  shm 交换/RT 唤醒/CAN ack 三段是真实的跨线程 socketpair 传输、真实
  阻塞唤醒与真实回执往返，包含真实的调度与拷贝开销。
- 占位：dma_sync / gpu_prefill / gpu_action 没有相机、GPU 与 DMA，
  由用户态 memcpy 与整数运算代替；can_ack 是 AF_UNIX 回执，不是
  SocketCAN 仲裁。**它不是 PMU、不是 eBPF、不是 ftrace，也不能证明
  任何调度上界或硬件归因。**
- 生成的数据行是「用户态负载实测」，不是合成器生成的假数字；但
  「7 跳语义」是模拟的。导出到 Perfetto 时请保留这一说明。

用法：
  python3 tools/usertrace_probe.py --frames 200 --out build/usertrace_200.csv
  python3 tools/usertrace_probe.py --frames 30000 --period-us 1000 --out build/usertrace_30k.csv
  ./build/rtopt_cli --events build/usertrace_30k.csv --trace build/usertrace_trace.json

列：ts_ns,frame_id,pid,cpu,hop（与 tests/fixtures/sample_events.csv 相同）。
"""
from __future__ import annotations

import argparse
import ctypes
import os
import socket
import struct
import threading
import time

HOP_COUNT = 7
HOP_CAM_SOF = 0
HOP_DMA_SYNC = 1
HOP_GPU_PREFILL = 2
HOP_GPU_ACTION = 3
HOP_SHM_SWAP = 4
HOP_RT_WAKEUP = 5
HOP_CAN_ACK = 6

try:
    _libc = ctypes.CDLL("libc.so.6", use_errno=True)
    _libc.sched_getcpu.restype = ctypes.c_int
except OSError:  # pragma: no cover - 非 glibc 环境回退到 0
    _libc = None


def current_cpu() -> int:
    """真实当前 CPU 编号（sched_getcpu）；取不到时回退 0 并在文档说明。"""
    if _libc is not None:
        cpu = int(_libc.sched_getcpu())
        if cpu >= 0:
            return cpu
    return 0


def compute_stand_in(rounds: int, seed: int) -> int:
    """GPU 推理的 CPU 占位：固定轮数整数运算，不代表任何模型耗时。"""
    acc = seed & 0xFFFFFFFF
    for _ in range(rounds):
        acc = (acc * 1664525 + 1013904223) & 0xFFFFFFFF
    return acc


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("worker 连接意外关闭")
        buf.extend(chunk)
    return bytes(buf)


def worker_loop(conn: socket.socket) -> None:
    """工作线程：阻塞 recv 上真实唤醒，回传唤醒时间戳；再回一次 CAN 占位回执。"""
    try:
        while True:
            msg = conn.recv(8192)
            if not msg or msg == b"Q":
                break
            t_wake = time.monotonic_ns()
            cpu = current_cpu()
            tid = threading.get_native_id()
            conn.sendall(struct.pack("<QIi", t_wake, tid, cpu))
            can = recv_exact(conn, 64)
            if not can:
                break
            conn.sendall(b"A")  # 占位：CAN 仲裁回执
    except (OSError, RuntimeError):
        pass


def main() -> int:
    ap = argparse.ArgumentParser(description="无 root 用户态 7 跳探针（真实时间戳，占位语义）")
    ap.add_argument("--frames", type=int, default=200, help="记录帧数（默认 200）")
    ap.add_argument("--period-us", type=int, default=1000, help="控制环周期微秒，0=不控速（默认 1000=1kHz）")
    ap.add_argument("--work", type=int, default=240, help="gpu_prefill 占位运算轮数（默认 240）")
    ap.add_argument("--warmup", type=int, default=50, help="预热帧数，不写入 CSV（默认 50）")
    ap.add_argument("--drop-every", type=int, default=0, help="每 N 帧人为丢掉 hop4，模拟缺跳/丢事件（0=不丢）")
    ap.add_argument("--out", required=True, help="输出 CSV 路径")
    args = ap.parse_args()

    if args.frames <= 0:
        ap.error("--frames 必须为正整数")
    if args.period_us < 0:
        ap.error("--period-us 不能为负")

    out_dir = os.path.dirname(os.path.abspath(args.out))
    os.makedirs(out_dir, exist_ok=True)

    a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    worker = threading.Thread(target=worker_loop, args=(b,), name="rt-worker", daemon=True)
    worker.start()

    payload = b"\x5a" * 4096  # 共享内存交换的占位数据块（4 KiB）
    can_frame = b"\x11" * 64   # CAN 帧占位（64 B）
    period_ns = args.period_us * 1000
    main_tid = threading.get_native_id()
    next_deadline = time.monotonic_ns()

    def run_frame(fid: int, emit) -> None:
        nonlocal next_deadline
        t0 = time.monotonic_ns()
        cpu0 = current_cpu()
        emit(t0, fid, main_tid, cpu0, HOP_CAM_SOF)
        # dma_sync 占位：64 KiB 用户态拷贝
        buf = bytes(payload) * 16
        _ = buf[0] + buf[-1]
        t1 = time.monotonic_ns()
        emit(t1, fid, main_tid, current_cpu(), HOP_DMA_SYNC)
        # gpu_prefill / gpu_action 占位：整数运算
        _ = compute_stand_in(args.work, fid)
        t2 = time.monotonic_ns()
        emit(t2, fid, main_tid, current_cpu(), HOP_GPU_PREFILL)
        _ = compute_stand_in(args.work // 2, fid ^ 0x5A5A)
        t3 = time.monotonic_ns()
        emit(t3, fid, main_tid, current_cpu(), HOP_GPU_ACTION)
        # shm_swap 占位：向工作线程发送 4 KiB（发送前打点 = 进入本跳）
        t4 = time.monotonic_ns()
        emit(t4, fid, main_tid, current_cpu(), HOP_SHM_SWAP)
        a.sendall(payload)
        t_wake, wtid, wcpu = struct.unpack("<QIi", recv_exact(a, 16))
        # rt_wakeup：工作线程从阻塞 recv 唤醒时刻（真实调度唤醒时间戳）
        emit(t_wake, fid, wtid, wcpu, HOP_RT_WAKEUP)
        # can_ack 占位：AF_UNIX 回执往返完成时刻
        a.sendall(can_frame)
        recv_exact(a, 1)
        t6 = time.monotonic_ns()
        emit(t6, fid, main_tid, current_cpu(), HOP_CAN_ACK)

    def emit_to_file(f, ts, fid, pid, cpu, hop):
        f.write(f"{ts},{fid},{pid},{cpu},{hop}\n")

    # 预热：走完整路径但不写 CSV，避免首帧建连/缺页混进尾部分布。
    with open(args.out, "w", encoding="utf-8") as f:
        f.write("ts_ns,frame_id,pid,cpu,hop\n")
        for fid in range(args.warmup):
            run_frame(fid, lambda *e: None)
        for i in range(args.frames):
            fid = args.warmup + i
            dropped = args.drop_every > 0 and (i % args.drop_every == args.drop_every - 1)

            def emit(ts, fid_, pid, cpu, hop, _dropped=dropped):
                if _dropped and hop == HOP_SHM_SWAP:
                    return
                emit_to_file(f, ts, fid_, pid, cpu, hop)

            if period_ns:
                next_deadline += period_ns
                now = time.monotonic_ns()
                if next_deadline > now:
                    time.sleep((next_deadline - now) / 1e9)
                else:
                    next_deadline = now
            run_frame(fid, emit)

    a.sendall(b"Q")
    a.close()
    b.close()
    worker.join(timeout=2.0)
    print(f"wrote {args.frames} frames (warmup {args.warmup}, period {args.period_us} us, "
          f"drop_every {args.drop_every}) -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
