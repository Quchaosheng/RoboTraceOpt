#!/usr/bin/env python3
"""Linux /proc 无 root 调度证据采集器（纯标准库）。

采样目标进程每个线程的：
  * /proc/<pid>/task/<tid>/schedstat  -> run_ns / wait_ns / timeslices（累计值）
  * /proc/<pid>/task/<tid>/status     -> voluntary_ctxt_switches / nonvoluntary_ctxt_switches
  * /proc/<pid>/task/<tid>/stat       -> 每线程 utime/stime ticks 与当前 CPU
  * /proc/<pid>/stat                  -> 进程级 utime/stime ticks
导出真实 NDJSON（每行一个线程一次采样）。

边界（必须一起读）：
  * 采集的是 OS 调度证据（线程累计运行/排队时间、时间片计数、上下文切换、CPU 编号、
    utime/stime），不是 GPU / DMA / CAN 证据，也不冒充 7 跳 trace；
  * 不构造 WindowStats、不调用 evaluate()、不输出因果 verdict；
  * 首次采样的增量未知，写 null（delta_valid=false），不补 0；
  * schedstat 是任务创建以来的累计值，需要区间增量请用 *_delta 或自行首尾相减。
"""
from __future__ import annotations

import argparse
import json
import os
import shlex
import subprocess
import sys
import time
from typing import Any, Iterable, TextIO

CLK_TCK = os.sysconf("SC_CLK_TCK")
PROC_ROOT = "/proc"


def read_text(path: str) -> str:
    with open(path, "r", encoding="utf-8", errors="replace") as fp:
        return fp.read()


def parse_proc_stat(text: str) -> dict[str, Any]:
    """解析 /proc/<pid>/stat（进程或线程）。

    comm 可能含空格和括号，所以用最后一个 ')' 定位；其后字段从 field 3 (state) 开始：
      rest[0]  = state       (field 3)
      rest[11] = utime ticks (field 14)
      rest[12] = stime ticks (field 15)
      rest[36] = processor   (field 39)
    """
    lpar = text.rfind("(")
    rpar = text.rfind(")")
    if lpar < 0 or rpar < 0 or rpar < lpar:
        raise ValueError("malformed proc stat: missing comm parentheses")
    comm = text[lpar + 1 : rpar]
    rest = text[rpar + 1 :].split()
    if len(rest) < 37:
        raise ValueError("malformed proc stat: too few fields")
    return {
        "comm": comm,
        "state": rest[0],
        "utime_ticks": int(rest[11]),
        "stime_ticks": int(rest[12]),
        "processor": int(rest[36]),
    }


def parse_schedstat(text: str) -> tuple[int, int, int]:
    """/proc/<pid>/task/<tid>/schedstat: run_ns wait_ns timeslices。"""
    parts = text.split()
    if len(parts) < 3:
        raise ValueError("malformed schedstat: expected 3 fields")
    return int(parts[0]), int(parts[1]), int(parts[2])


def parse_csw(text: str) -> tuple[int, int]:
    """/proc/<pid>/task/<tid>/status 的 voluntary / nonvoluntary 上下文切换计数。"""
    vol = None
    nonvol = None
    for line in text.splitlines():
        if line.startswith("voluntary_ctxt_switches:"):
            vol = int(line.split(":", 1)[1].strip())
        elif line.startswith("nonvoluntary_ctxt_switches:"):
            nonvol = int(line.split(":", 1)[1].strip())
    if vol is None or nonvol is None:
        raise ValueError("malformed status: context switch counters not found")
    return vol, nonvol


def read_comm(pid: int, tid: int) -> str:
    return read_text(f"{PROC_ROOT}/{pid}/task/{tid}/comm").strip()


def read_proc_comm(pid: int) -> str:
    try:
        return read_text(f"{PROC_ROOT}/{pid}/comm").strip()
    except OSError:
        return "?"


def list_tids(pid: int) -> list[int]:
    names = os.listdir(f"{PROC_ROOT}/{pid}/task")
    tids = []
    for name in names:
        if name.isdigit():
            tids.append(int(name))
    tids.sort()
    return tids


def sample_once(
    pid: int, prev: dict[int, dict[str, int]]
) -> tuple[list[dict[str, Any]], dict[int, dict[str, int]], int] | None:
    """采样一次；目标进程不存在返回 None。

    返回 (rows, new_prev, skipped_reads)。线程在采样中途退出时跳过该 tid，
    skipped_reads 记录这类瞬时读取失败（不是目标进程消失）。
    """
    try:
        proc_stat_text = read_text(f"{PROC_ROOT}/{pid}/stat")
    except OSError:
        return None
    proc_stat = parse_proc_stat(proc_stat_text)
    try:
        tids = list_tids(pid)
    except OSError:
        return None

    ts_ns = time.monotonic_ns()
    wall_ts_ns = time.time_ns()
    rows: list[dict[str, Any]] = []
    new_prev: dict[int, dict[str, int]] = {}
    skipped = 0
    for tid in tids:
        base = f"{PROC_ROOT}/{pid}/task/{tid}"
        try:
            sched_text = read_text(f"{base}/schedstat")
            status_text = read_text(f"{base}/status")
            task_stat_text = read_text(f"{base}/stat")
            comm = read_text(f"{base}/comm").strip()
        except OSError:
            # 线程可能在遍历 task 目录后立即退出：跳过，不伪造数据。
            skipped += 1
            continue
        run_ns, wait_ns, timeslices = parse_schedstat(sched_text)
        vol_csw, nonvol_csw = parse_csw(status_text)
        task_stat = parse_proc_stat(task_stat_text)

        cur = {
            "run_ns": run_ns,
            "wait_ns": wait_ns,
            "timeslices": timeslices,
            "vol_csw": vol_csw,
            "nonvol_csw": nonvol_csw,
        }
        old = prev.get(tid)
        if old is None:
            delta_valid = False
            run_d = wait_d = ts_d = vol_d = nonvol_d = None
        else:
            delta_valid = True
            # 正常情况单调不减；若内核/任务复用导致回退，保留真实差值为负并在文档说明。
            run_d = run_ns - old["run_ns"]
            wait_d = wait_ns - old["wait_ns"]
            ts_d = timeslices - old["timeslices"]
            vol_d = vol_csw - old["vol_csw"]
            nonvol_d = nonvol_csw - old["nonvol_csw"]

        rows.append(
            {
                "ts_ns": ts_ns,
                "wall_ts_ns": wall_ts_ns,
                "clock": "CLOCK_MONOTONIC",
                "source": "linux-proc-schedstat",
                "pid": pid,
                "tid": tid,
                "comm": comm,
                "state": task_stat["state"],
                "cpu": task_stat["processor"],
                "run_ns": run_ns,
                "wait_ns": wait_ns,
                "timeslices": timeslices,
                "vol_csw": vol_csw,
                "nonvol_csw": nonvol_csw,
                "delta_valid": delta_valid,
                "run_ns_delta": run_d,
                "wait_ns_delta": wait_d,
                "timeslices_delta": ts_d,
                "vol_csw_delta": vol_d,
                "nonvol_csw_delta": nonvol_d,
                "utime_ticks": proc_stat["utime_ticks"],
                "stime_ticks": proc_stat["stime_ticks"],
                "task_utime_ticks": task_stat["utime_ticks"],
                "task_stime_ticks": task_stat["stime_ticks"],
                "clk_tck": CLK_TCK,
            }
        )
        new_prev[tid] = cur
    return rows, new_prev, skipped


def summarize(rows: list[dict[str, Any]], *, pid: int, comm: str, cmd: str | None,
              elapsed_s: float, interval_ms: float, sample_rounds: int,
              skipped_reads: int, target_exit: int | None) -> str:
    """生成可读摘要；数字全部由实际采到的行计算，不估算、不补值。"""
    lines: list[str] = []
    lines.append("=== linux_proc_collector summary ===")
    lines.append("source        : /proc/<pid>/{stat,task/<tid>/{schedstat,stat,status,comm}}")
    lines.append(
        "scope         : OS scheduling evidence only (schedstat / ctxt switches / utime / stime / cpu); "
        "NOT GPU/DMA/CAN evidence; NOT a 7-hop trace"
    )
    target = f"pid={pid} comm={comm}"
    if cmd:
        target += f" cmd={cmd}"
    lines.append(f"target        : {target}")
    lines.append("clock         : CLOCK_MONOTONIC (ts_ns) + wall_ts_ns; values in ns unless noted")
    lines.append(
        f"window        : {elapsed_s:.3f} s, {sample_rounds} sample rounds, interval {interval_ms:g} ms"
    )
    lines.append(f"rows          : {len(rows)}  skipped_reads: {skipped_reads}")
    if target_exit is not None:
        lines.append(f"target exit   : {target_exit}")
    if not rows:
        lines.append("no samples captured (target exited before first sample or unreadable /proc)")
        return "\n".join(lines) + "\n"

    by_tid: dict[int, list[dict[str, Any]]] = {}
    for row in rows:
        by_tid.setdefault(row["tid"], []).append(row)

    lines.append(f"tids          : {len(by_tid)}")
    for tid in sorted(by_tid):
        trs = by_tid[tid]
        first = trs[0]
        last = trs[-1]
        cpus = sorted({r["cpu"] for r in trs})
        run_obs = last["run_ns"] - first["run_ns"]
        wait_obs = last["wait_ns"] - first["wait_ns"]
        ts_obs = last["timeslices"] - first["timeslices"]
        vol_obs = last["vol_csw"] - first["vol_csw"]
        nonvol_obs = last["nonvol_csw"] - first["nonvol_csw"]
        lines.append(
            f"  tid={tid} comm={last['comm']} samples={len(trs)} cpu={','.join(map(str, cpus))}"
        )
        lines.append(
            f"    observed  run={run_obs} ns ({run_obs / 1e6:.3f} ms)  "
            f"wait={wait_obs} ns ({wait_obs / 1e6:.3f} ms)  timeslices={ts_obs}"
        )
        lines.append(
            f"    observed  vol_csw={vol_obs}  nonvol_csw={nonvol_obs}  "
            f"task_utime_ticks={last['task_utime_ticks'] - first['task_utime_ticks']}  "
            f"task_stime_ticks={last['task_stime_ticks'] - first['task_stime_ticks']}"
        )
        lines.append(
            f"    last      run_ns={last['run_ns']} wait_ns={last['wait_ns']} "
            f"timeslices={last['timeslices']} vol_csw={last['vol_csw']} "
            f"nonvol_csw={last['nonvol_csw']}"
        )
    proc_first = rows[0]
    proc_last = rows[-1]
    lines.append(
        "process utime/stime (from /proc/<pid>/stat, ticks @ "
        f"{CLK_TCK} Hz): utime={proc_last['utime_ticks'] - proc_first['utime_ticks']} "
        f"({(proc_last['utime_ticks'] - proc_first['utime_ticks']) / CLK_TCK * 1000:.3f} ms) "
        f"stime={proc_last['stime_ticks'] - proc_first['stime_ticks']} "
        f"({(proc_last['stime_ticks'] - proc_first['stime_ticks']) / CLK_TCK * 1000:.3f} ms)"
    )
    lines.append(
        "note          : observed = last minus first cumulative counter in the captured window; "
        "schedstat is per-thread cumulative since task creation."
    )
    lines.append(
        "note          : ctxt switches and schedstat are OS scheduler signals; they do not prove "
        "GPU/DMA/CAN latency or causal attribution."
    )
    return "\n".join(lines) + "\n"


def write_rows(rows: Iterable[dict[str, Any]], stream: TextIO) -> None:
    for row in rows:
        stream.write(json.dumps(row, ensure_ascii=False, separators=(",", ":")) + "\n")
    stream.flush()


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="linux_proc_collector.py",
        description=(
            "无 root 采样 Linux 进程的 OS 调度证据（schedstat / ctxt switches / utime / stime），"
            "输出真实 NDJSON。只读 /proc；OS scheduling evidence only, NOT GPU/DMA/CAN evidence, "
            "not a 7-hop trace。"
        ),
        epilog=(
            "示例:\n"
            "  python3 tools/linux_proc_collector.py --pid 1234 --duration 2 --interval-ms 50 --out sched.ndjson\n"
            "  python3 tools/linux_proc_collector.py --cmd sleep 3 --duration 2 --interval-ms 50 --out sched.ndjson\n"
            "  python3 tools/linux_proc_collector.py --cmd \"python3 -c 'sum(range(10000000))'\" --duration 2\n"
            "\n"
            "字段: ts_ns, wall_ts_ns, pid, tid, comm, state, cpu, run_ns, wait_ns, timeslices,\n"
            "      vol_csw, nonvol_csw, *_delta（首次采样为 null，delta_valid=false）,\n"
            "      utime_ticks, stime_ticks（/proc/<pid>/stat）, task_utime_ticks, task_stime_ticks。\n"
            "退出码: 0 成功；1 运行/读取错误；2 参数错误。"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    target = p.add_mutually_exclusive_group(required=True)
    target.add_argument("--pid", type=int, help="已运行进程的 pid")
    target.add_argument(
        "--cmd",
        nargs="+",
        metavar="CMD",
        help="启动并采样该命令（放在其他选项之后；含空格的命令请整体加引号）",
    )
    p.add_argument("--duration", type=float, default=2.0, help="采样时长秒（默认 2.0）")
    p.add_argument("--interval-ms", type=float, default=100.0, help="采样周期毫秒（默认 100）")
    p.add_argument("--out", metavar="FILE", help="NDJSON 输出文件（缺省写 stdout；摘要改写到 stderr）")
    p.add_argument("--no-summary", action="store_true", help="不打印可读摘要")
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.duration <= 0:
        parser.error("--duration must be > 0")
    if args.interval_ms <= 0:
        parser.error("--interval-ms must be > 0")
    if args.pid is not None and args.pid <= 0:
        parser.error("--pid must be > 0")
    if not os.path.isdir(PROC_ROOT):
        print("linux_proc_collector: /proc is not available on this system", file=sys.stderr)
        return 1

    cmd_argv: list[str] | None = None
    cmd_display: str | None = None
    child: subprocess.Popen[bytes] | None = None
    if args.cmd is not None:
        # 既支持 --cmd sleep 3，也支持 --cmd "sleep 3"（整体引号）。
        cmd_argv = shlex.split(" ".join(args.cmd))
        if not cmd_argv:
            parser.error("--cmd must not be empty")
        cmd_display = shlex.join(cmd_argv)
        try:
            child = subprocess.Popen(cmd_argv)
        except OSError as exc:
            print(f"linux_proc_collector: cannot start command: {exc}", file=sys.stderr)
            return 1
        pid = child.pid
    else:
        pid = args.pid
        if not os.path.isdir(f"{PROC_ROOT}/{pid}"):
            print(f"linux_proc_collector: no such process: {pid}", file=sys.stderr)
            return 1

    comm = read_proc_comm(pid)
    out_fp: TextIO | None = None
    try:
        if args.out:
            out_fp = open(args.out, "w", encoding="utf-8")
            ndjson_out = out_fp
        else:
            ndjson_out = sys.stdout
    except OSError as exc:
        print(f"linux_proc_collector: cannot open output {args.out}: {exc}", file=sys.stderr)
        if child is not None and child.poll() is None:
            child.terminate()
        return 1

    prev: dict[int, dict[str, int]] = {}
    all_rows: list[dict[str, Any]] = []
    sample_rounds = 0
    skipped_reads = 0
    target_exit: int | None = None
    start = time.monotonic()
    deadline = start + args.duration
    interval_s = args.interval_ms / 1000.0
    next_t = start
    try:
        while True:
            result = sample_once(pid, prev)
            if result is None:
                break
            rows, prev, skipped = result
            skipped_reads += skipped
            sample_rounds += 1
            all_rows.extend(rows)
            write_rows(rows, ndjson_out)
            next_t += interval_s
            now = time.monotonic()
            if now >= deadline:
                break
            sleep_for = min(next_t, deadline) - now
            if sleep_for > 0:
                time.sleep(sleep_for)
            else:
                next_t = time.monotonic()
    except KeyboardInterrupt:
        print("linux_proc_collector: interrupted; keeping samples captured so far", file=sys.stderr)
    except OSError as exc:
        print(f"linux_proc_collector: sampling failed: {exc}", file=sys.stderr)
        if out_fp is not None:
            out_fp.close()
        if child is not None and child.poll() is None:
            child.terminate()
        return 1
    finally:
        if out_fp is not None:
            out_fp.close()

    if child is not None:
        # --cmd：采样窗口结束后回收子进程，避免留下孤儿。
        if child.poll() is None:
            child.terminate()
            try:
                child.wait(timeout=1.0)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
        target_exit = child.returncode

    elapsed_s = time.monotonic() - start
    if not args.no_summary:
        summary_stream = sys.stdout if args.out else sys.stderr
        summary_stream.write(
            summarize(
                all_rows,
                pid=pid,
                comm=comm,
                cmd=cmd_display,
                elapsed_s=elapsed_s,
                interval_ms=args.interval_ms,
                sample_rounds=sample_rounds,
                skipped_reads=skipped_reads,
                target_exit=target_exit,
            )
        )
    if not all_rows:
        print("linux_proc_collector: no samples captured", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
