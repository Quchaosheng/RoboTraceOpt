#!/usr/bin/env python3
"""生成合成 CSV 轨迹并给 rtopt_cli 计时（百万帧级离线基准）。

用法：
    python3 tools/trace_bench.py --frames 1000000 --out /tmp/rtopt_million.csv
    python3 tools/trace_bench.py --frames 200000 --trace /tmp/t.json   # 只测导出
输出：单行 JSON（frames/events/csv_mb/wall_s/max_rss_mb/returncode），包含 --trace 时另含 trace_events。
注意：这是本机合成输入的离线基线，不是板端实时性能，也不是真实采集数据。
"""
from __future__ import annotations

import argparse
import json
import os
import resource
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLI = Path(os.environ.get("RTOPT_CLI", ROOT / "build" / "rtopt_cli"))
HOPS = [0, 1500, 4000, 9000, 16000, 18000, 22000]


def write_csv(path: Path, frames: int) -> int:
    n = 0
    with path.open("w", encoding="utf-8", buffering=1 << 20) as out:
        out.write("ts_ns,frame_id,pid,cpu,hop\n")
        for f in range(frames):
            base = 1_000_000_000 + f * 20_000_000
            for h, off in enumerate(HOPS):
                if f % 50 == 7 and h == 4:
                    continue  # 少量丢跳 → incomplete
                out.write(f"{base + off},{f},{1000 + h % 3},{h % 8},{h}\n")
                n += 1
    return n


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--frames", type=int, default=200_000)
    ap.add_argument("--out", default=None, help="CSV 输出路径；默认放临时目录并在结束时删除")
    ap.add_argument("--trace", default=None, help="同时导出 Perfetto JSON 到该路径")
    ap.add_argument("--trace-frames", type=int, default=200)
    args = ap.parse_args()
    if not CLI.is_file():
        print(f"missing CLI: {CLI} (run ./build.sh)", file=sys.stderr)
        return 1

    tmp = None
    if args.out is None:
        tmp = tempfile.TemporaryDirectory(prefix="rtopt-bench-")
        csv_path = Path(tmp.name) / "events.csv"
    else:
        csv_path = Path(args.out)
    t0 = time.perf_counter()
    events = write_csv(csv_path, args.frames)
    gen_s = time.perf_counter() - t0
    argv = [str(CLI), "--events", str(csv_path)]
    if args.trace is not None:
        argv += ["--trace", args.trace, "--trace-frames", str(args.trace_frames)]
    t1 = time.perf_counter()
    proc = subprocess.run(argv, capture_output=True, text=True)
    wall_s = time.perf_counter() - t1
    rss_kb = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    result = {
        "frames": args.frames,
        "events": events,
        "csv_mb": round(csv_path.stat().st_size / 1e6, 1),
        "generate_s": round(gen_s, 2),
        "cli_wall_s": round(wall_s, 2),
        "us_per_frame": round(wall_s / max(args.frames, 1) * 1e6, 2),
        "child_max_rss_mb": round(rss_kb / (1024 * 1024 if sys.platform == "darwin" else 1024), 1),
        "returncode": proc.returncode,
    }
    complete = next((line for line in proc.stdout.splitlines() if line.startswith("frames")), "")
    result["report_frames_line"] = complete.strip()
    if args.trace is not None and Path(args.trace).is_file():
        result["trace_mb"] = round(Path(args.trace).stat().st_size / 1e6, 2)
        result["trace_events"] = json.loads(Path(args.trace).read_text(encoding="utf-8"))["traceEvents"].__len__()
    if proc.returncode not in (0, 2):
        result["stderr"] = proc.stderr[-400:]
    print(json.dumps(result, ensure_ascii=False))
    if tmp is not None:
        tmp.cleanup()
    return 0 if proc.returncode in (0, 2) else 1


if __name__ == "__main__":
    raise SystemExit(main())
