#!/usr/bin/env python3
"""linux_proc_collector.py 的最小自检（纯标准库 unittest）。

验证：
  * 对当前进程可采样并产出完整字段的 NDJSON（--pid）；
  * 对 sleep 子进程用 --cmd 采样并产出完整字段（--cmd）；
  * 首条采样 delta_valid=false 且 *_delta 为 null（不补 0），后续采样增量可用；
  * proc_ndjson_to_perfetto.py 产出可解析的 Perfetto JSON（只有 M/C，无 X/s/f、无因果 flow）。
用法：python3 tests/test_linux_proc_collector.py
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
COLLECTOR = ROOT / "tools" / "linux_proc_collector.py"
CONVERTER = ROOT / "tools" / "proc_ndjson_to_perfetto.py"

REQUIRED_FIELDS = (
    "ts_ns",
    "wall_ts_ns",
    "pid",
    "tid",
    "comm",
    "state",
    "cpu",
    "run_ns",
    "wait_ns",
    "timeslices",
    "vol_csw",
    "nonvol_csw",
    "delta_valid",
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


def run(cmd: list[str], timeout: float = 20.0) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True, check=False, timeout=timeout)


@unittest.skipUnless(sys.platform.startswith("linux") and Path("/proc/self/schedstat").exists(),
                     "requires Linux /proc schedstat")
class LinuxProcCollectorTest(unittest.TestCase):
    def test_help(self) -> None:
        proc = run([sys.executable, str(COLLECTOR), "--help"])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("--pid", proc.stdout)
        self.assertIn("--cmd", proc.stdout)
        self.assertIn("schedstat", proc.stdout)
        self.assertIn("GPU/DMA/CAN", proc.stdout)
        self.assertIn("7-hop", proc.stdout)

    def test_pid_current_process_ndjson_fields(self) -> None:
        with tempfile.TemporaryDirectory(prefix="rtopt_proc_pid_") as tmp:
            out = Path(tmp) / "sched.ndjson"
            proc = run(
                [
                    sys.executable,
                    str(COLLECTOR),
                    "--pid",
                    str(os.getpid()),
                    "--duration",
                    "0.35",
                    "--interval-ms",
                    "100",
                    "--out",
                    str(out),
                ]
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            rows = [json.loads(line) for line in out.read_text(encoding="utf-8").splitlines() if line]
            self.assertGreaterEqual(len(rows), 2)
            self.assertEqual(proc.stdout.splitlines()[0], "=== linux_proc_collector summary ===")
            self.assertIn("rows          :", proc.stdout)
            for row in rows:
                for key in REQUIRED_FIELDS:
                    self.assertIn(key, row)
                self.assertEqual(row["pid"], os.getpid())
                self.assertGreater(row["tid"], 0)
                self.assertIsInstance(row["cpu"], int)
                self.assertGreaterEqual(row["run_ns"], 0)
                self.assertGreaterEqual(row["wait_ns"], 0)
                self.assertGreaterEqual(row["timeslices"], 0)
                self.assertGreaterEqual(row["vol_csw"], 0)
                self.assertGreaterEqual(row["nonvol_csw"], 0)
            first = rows[0]
            self.assertFalse(first["delta_valid"])
            for key in ("run_ns_delta", "wait_ns_delta", "timeslices_delta",
                        "vol_csw_delta", "nonvol_csw_delta"):
                self.assertIsNone(first[key])  # 首次采样增量未知，不补 0
            self.assertTrue(rows[-1]["delta_valid"])
            ts = [r["ts_ns"] for r in rows]
            self.assertEqual(ts, sorted(ts))

    def test_cmd_sleep_child_ndjson_and_converter(self) -> None:
        with tempfile.TemporaryDirectory(prefix="rtopt_proc_cmd_") as tmp:
            out = Path(tmp) / "sched.ndjson"
            proc = run(
                [
                    sys.executable,
                    str(COLLECTOR),
                    "--cmd",
                    "sleep",
                    "3",
                    "--duration",
                    "0.35",
                    "--interval-ms",
                    "100",
                    "--out",
                    str(out),
                ]
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("comm=sleep", proc.stdout)
            self.assertIn("cmd=sleep 3", proc.stdout)
            rows = [json.loads(line) for line in out.read_text(encoding="utf-8").splitlines() if line]
            self.assertGreaterEqual(len(rows), 2)
            self.assertEqual({r["comm"] for r in rows}, {"sleep"})
            self.assertEqual(len({r["pid"] for r in rows}), 1)
            for row in rows:
                for key in REQUIRED_FIELDS:
                    self.assertIn(key, row)

            perfetto = Path(tmp) / "sched.perfetto.json"
            conv = run([sys.executable, str(CONVERTER), "--input", str(out), "--output", str(perfetto)])
            self.assertEqual(conv.returncode, 0, conv.stderr)
            data = json.loads(perfetto.read_text(encoding="utf-8"))
            self.assertEqual(set(data.keys()), {"traceEvents"})
            events = data["traceEvents"]
            phs = {e["ph"] for e in events}
            self.assertEqual(phs, {"M", "C"})
            self.assertFalse([e for e in events if e.get("cat") == "causal"])
            self.assertEqual(sum(1 for e in events if e["ph"] == "C"), len(rows))
            self.assertEqual(sum(1 for e in events if e["ph"] == "M"), 2)  # process + thread
            for ev in events:
                if ev["ph"] == "C":
                    for key in ("run_ns", "wait_ns", "timeslices", "vol_csw", "nonvol_csw", "cpu"):
                        self.assertIn(key, ev["args"])
            # 输出中不得出现 7 跳语义。
            raw = perfetto.read_text(encoding="utf-8")
            self.assertNotIn("causal", raw)

    def test_bad_pid_and_bad_args(self) -> None:
        proc = run([sys.executable, str(COLLECTOR), "--pid", "999999999", "--duration", "0.1"])
        self.assertEqual(proc.returncode, 1)
        self.assertIn("no such process", proc.stderr)
        bad = run([sys.executable, str(COLLECTOR), "--pid", "1", "--duration", "0"])
        self.assertEqual(bad.returncode, 2)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(LinuxProcCollectorTest)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
