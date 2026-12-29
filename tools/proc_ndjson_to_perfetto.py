#!/usr/bin/env python3
"""把 linux_proc_collector.py 的 NDJSON 转成 Perfetto 兼容 JSON（纯标准库）。

输入：每行一个线程采样（ts_ns/pid/tid/run_ns/wait_ns/timeslices/vol_csw/nonvol_csw/cpu...）。
输出：{"traceEvents":[...]}，只包含：
  * M 元数据（process_name / thread_name，使用真实 pid/tid）
  * C 计数器（每个线程每次采样的调度计数，args 中为数值）
不输出 X 切片、s/f 因果 flow、7 跳 hop 名，也不写 "cat":"causal"：
这是 OS 调度证据的时间序列，不是 7 跳 trace。
"""
from __future__ import annotations

import argparse
import json
import sys
from typing import Any

REQUIRED_INT_FIELDS = (
    "ts_ns",
    "pid",
    "tid",
    "run_ns",
    "wait_ns",
    "timeslices",
    "vol_csw",
    "nonvol_csw",
    "cpu",
)
OPTIONAL_INT_FIELDS = (
    "run_ns_delta",
    "wait_ns_delta",
    "timeslices_delta",
    "vol_csw_delta",
    "nonvol_csw_delta",
    "utime_ticks",
    "stime_ticks",
    "task_utime_ticks",
    "task_stime_ticks",
)


def _reject_constant(value: str) -> Any:
    raise ValueError(f"non-finite JSON number not allowed: {value}")


def _is_int(v: Any) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


def load_ndjson(path: str) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    with open(path, "r", encoding="utf-8") as fp:
        for line_no, raw in enumerate(fp, 1):
            line = raw.strip()
            if not line:
                continue
            try:
                obj = json.loads(line, parse_constant=_reject_constant)
            except (json.JSONDecodeError, ValueError) as exc:
                raise ValueError(f"line {line_no}: malformed JSON: {exc}") from exc
            if not isinstance(obj, dict):
                raise ValueError(f"line {line_no}: expected a JSON object")
            for key in REQUIRED_INT_FIELDS:
                if key not in obj:
                    raise ValueError(f"line {line_no}: missing field {key}")
                if not _is_int(obj[key]):
                    raise ValueError(f"line {line_no}: field {key} must be an integer")
                if obj[key] < 0:
                    raise ValueError(f"line {line_no}: field {key} must be >= 0")
            for key in OPTIONAL_INT_FIELDS:
                if key in obj and obj[key] is not None and not _is_int(obj[key]):
                    raise ValueError(f"line {line_no}: field {key} must be an integer or null")
            rows.append(obj)
    if not rows:
        raise ValueError("no sample rows in input")
    return rows


def convert(rows: list[dict[str, Any]]) -> dict[str, Any]:
    rows = sorted(rows, key=lambda r: (r["ts_ns"], r["pid"], r["tid"]))
    base_ts = rows[0]["ts_ns"]
    events: list[dict[str, Any]] = []

    # 每个真实进程/线程一个轨道；编号直接用采集到的 pid/tid（不是展示用假编号）。
    pid_comm: dict[int, str] = {}
    tid_comm: dict[tuple[int, int], str] = {}
    for row in rows:
        pid_comm.setdefault(row["pid"], str(row.get("comm", "?")))
        tid_comm.setdefault((row["pid"], row["tid"]), str(row.get("comm", "?")))
    for pid in sorted(pid_comm):
        events.append(
            {
                "name": "process_name",
                "ph": "M",
                "pid": pid,
                "args": {"name": f"pid {pid} ({pid_comm[pid]})"},
            }
        )
    for pid, tid in sorted(tid_comm):
        events.append(
            {
                "name": "thread_name",
                "ph": "M",
                "pid": pid,
                "tid": tid,
                "args": {"name": f"tid {tid} ({tid_comm[(pid, tid)]})"},
            }
        )

    counter_keys = (
        "run_ns",
        "wait_ns",
        "timeslices",
        "vol_csw",
        "nonvol_csw",
        "cpu",
        "run_ns_delta",
        "wait_ns_delta",
        "timeslices_delta",
        "vol_csw_delta",
        "nonvol_csw_delta",
        "utime_ticks",
        "stime_ticks",
    )
    for row in rows:
        args: dict[str, int] = {}
        for key in counter_keys:
            val = row.get(key)
            if val is not None:
                args[key] = val
        events.append(
            {
                "name": "proc_sched",
                "ph": "C",
                "ts": (row["ts_ns"] - base_ts) // 1000,
                "pid": row["pid"],
                "tid": row["tid"],
                "args": args,
            }
        )
    return {"traceEvents": events}


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="proc_ndjson_to_perfetto.py",
        description=(
            "把 linux_proc_collector.py 的 NDJSON 转为 Perfetto 兼容 JSON；"
            "只输出 OS 调度计数器（ph=C）与轨道元数据（ph=M），不冒充 7 跳 trace。"
        ),
        epilog=(
            "示例:\n"
            "  python3 tools/proc_ndjson_to_perfetto.py --input sched.ndjson --output sched.perfetto.json\n"
            "退出码: 0 成功；1 输入/输出错误；2 参数错误。"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument("--input", required=True, metavar="FILE", help="linux_proc_collector NDJSON 输入")
    p.add_argument("--output", metavar="FILE", help="Perfetto JSON 输出（缺省 stdout）")
    p.add_argument("--no-summary", action="store_true", help="不打印摘要")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        rows = load_ndjson(args.input)
        doc = convert(rows)
    except (OSError, ValueError) as exc:
        print(f"proc_ndjson_to_perfetto: {exc}", file=sys.stderr)
        return 1
    text = json.dumps(doc, ensure_ascii=False, separators=(",", ":"))
    if args.output:
        try:
            with open(args.output, "w", encoding="utf-8") as fp:
                fp.write(text)
                fp.write("\n")
        except OSError as exc:
            print(f"proc_ndjson_to_perfetto: cannot write {args.output}: {exc}", file=sys.stderr)
            return 1
    else:
        sys.stdout.write(text + "\n")
    if not args.no_summary:
        events = doc["traceEvents"]
        ph_counts: dict[str, int] = {}
        for ev in events:
            ph_counts[ev["ph"]] = ph_counts.get(ev["ph"], 0) + 1
        span_ns = rows[-1]["ts_ns"] - rows[0]["ts_ns"] if len(rows) > 1 else 0
        tids = {(r["pid"], r["tid"]) for r in rows}
        print(
            "proc_ndjson_to_perfetto: "
            f"rows={len(rows)} tids={len(tids)} span={span_ns / 1e6:.3f} ms "
            f"events={len(events)} ph={json.dumps(ph_counts, sort_keys=True)} "
            "(OS scheduling counters only; no X/s/f, not a 7-hop trace)",
            file=sys.stderr,
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
