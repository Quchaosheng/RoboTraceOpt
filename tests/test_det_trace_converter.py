#!/usr/bin/env python3
"""det_rt_act_runner --export-trace NDJSON -> RoboTraceOpt --agent-events 转换自检。

只用标准库；若 build/rtopt_cli 存在则再跑一次端到端 agent-events 校验。
用法：python3 tests/test_det_trace_converter.py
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
TOOL = ROOT / "tools" / "det_trace_to_agent_events.py"
CLI = Path(os.environ.get("RTOPT_CLI", ROOT / "build" / "rtopt_cli"))


def trace_event(name: str, thread: str, ts: int, end: int | None = None, **extra) -> dict:
    base = {
        "ts_ns": ts,
        "end_ns": ts if end is None else end,
        "name": name,
        "thread": thread,
        "frame_id": 0,
        "generation": 0,
        "cpu": 2 if thread == "ctrl" else 3,
        "pid": 4242,
        "ok": True,
    }
    base.update(extra)
    return base


def write_trace(path: Path) -> None:
    events = [
        # tick 0: complete
        trace_event("servo_wake", "ctrl", 1000),
        trace_event("obs_capture", "infer", 1010, frame_id=1),
        trace_event("rtc_tick", "ctrl", 1011, 1020),
        trace_event("infer_start", "infer", 1050, frame_id=1),
        trace_event("cmd_emit", "ctrl", 1021),
        trace_event("infer_end", "infer", 5000, frame_id=1),
        # tick 1: fail-closed, no cmd_emit
        trace_event("servo_wake", "ctrl", 2000),
        trace_event("rtc_tick", "ctrl", 2002, 2005),
        trace_event("publish", "infer", 5010, frame_id=1),
        # incomplete frame 2 (no publish) -> dropped
        trace_event("obs_capture", "infer", 5100, frame_id=2),
        trace_event("infer_start", "infer", 5101, frame_id=2),
    ]
    with path.open("w", encoding="utf-8") as handle:
        for event in events:
            handle.write(json.dumps(event) + "\n")


class DetTraceConverterTest(unittest.TestCase):
    def test_converts_and_rtopt_accepts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            source = tmp_path / "trace.ndjson"
            output = tmp_path / "agent.ndjson"
            write_trace(source)
            proc = subprocess.run([
                sys.executable, str(TOOL), "--input", str(source), "--output", str(output)
            ], capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("ticks=2", proc.stdout)
            self.assertIn("frames=1", proc.stdout)
            self.assertIn("dropped_frames=1", proc.stdout)
            rows = [json.loads(line) for line in output.read_text(encoding="utf-8").splitlines()]
            by_step: dict[str, dict[str, list[dict]]] = {}
            for row in rows:
                by_step.setdefault(row["step_id"], {}).setdefault(row["phase"], []).append(row)
            self.assertEqual(set(by_step), {"tick-000000", "tick-000001", "frame-000000"})
            tick0 = by_step["tick-000000"]
            self.assertEqual(set(tick0), {"plan", "execute", "observe"})
            self.assertEqual(tick0["plan"][0]["ts_ns"], 1000)
            self.assertEqual(tick0["plan"][0]["end_ns"], 1011)
            self.assertEqual(tick0["execute"][0]["ts_ns"], 1011)
            self.assertEqual(tick0["execute"][0]["end_ns"], 1020)
            self.assertEqual(tick0["observe"][0]["ts_ns"], 1021)
            tick1 = by_step["tick-000001"]
            self.assertEqual(set(tick1), {"plan", "execute"})
            frame = by_step["frame-000000"]
            self.assertEqual(frame["execute"][0]["ts_ns"], 1050)
            self.assertEqual(frame["execute"][0]["end_ns"], 5000)
            for span in rows:
                self.assertEqual(span["run_id"], "det-4242")
                self.assertLessEqual(span["ts_ns"], span["end_ns"])
            if CLI.exists():
                cli = subprocess.run([str(CLI), "--agent-events", str(output)],
                                     capture_output=True, text=True, check=False)
                self.assertEqual(cli.returncode, 0, cli.stderr)
                self.assertIn("missing : validate,dispatch,verify", cli.stdout)
                self.assertIn("phase latency summary", cli.stdout)

    def test_rejects_malformed_and_empty(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            source = tmp_path / "trace.ndjson"
            output = tmp_path / "agent.ndjson"
            source.write_text("{not json}\n", encoding="utf-8")
            proc = subprocess.run([sys.executable, str(TOOL), "--input", str(source), "--output", str(output)],
                                  capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 2)
            self.assertIn("invalid JSON", proc.stderr)
            source.write_text("", encoding="utf-8")
            proc = subprocess.run([sys.executable, str(TOOL), "--input", str(source), "--output", str(output)],
                                  capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 2)
            self.assertIn("empty input", proc.stderr)


if __name__ == "__main__":
    unittest.main()
