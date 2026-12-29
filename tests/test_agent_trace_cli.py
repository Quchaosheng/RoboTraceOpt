#!/usr/bin/env python3
"""CLI 端到端自检：Agent 阶段部分时间线 + 显式输入/参数错误契约。

只用标准库；需要先运行 ./build.sh 生成 build/rtopt_cli（或用 RTOPT_CLI 指定路径）。
用法：python3 tests/test_agent_trace_cli.py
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
CLI = Path(os.environ.get("RTOPT_CLI", ROOT / "build" / "rtopt_cli"))
AGENT_FIXTURE = ROOT / "tests" / "fixtures" / "agent_trace.ndjson"
CSV_FIXTURE = ROOT / "tests" / "fixtures" / "sample_events.csv"


def run_cli(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(CLI), *args],
        cwd=str(ROOT),
        capture_output=True,
        text=True,
        check=False,
    )


def ndjson_line(**fields) -> str:
    return json.dumps(fields, ensure_ascii=False)


def agent_fields(**overrides) -> dict:
    base = {
        "run_id": "r1",
        "step_id": "s1",
        "action_id": "a1",
        "observation_id": "o1",
        "phase": "plan",
        "ts_ns": 1000,
    }
    base.update(overrides)
    return base


class AgentTraceCliTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if not CLI.is_file():
            raise unittest.SkipTest(f"rtopt_cli not found: {CLI} (run ./build.sh first)")
        assert AGENT_FIXTURE.is_file(), f"missing fixture: {AGENT_FIXTURE}"
        assert CSV_FIXTURE.is_file(), f"missing fixture: {CSV_FIXTURE}"

    def assert_rejected_agent(self, content: str, expect: str) -> None:
        with tempfile.TemporaryDirectory(prefix="rtopt_agent_bad_") as tmp:
            bad = Path(tmp) / "bad.ndjson"
            out = Path(tmp) / "trace.json"
            bad.write_text(content, encoding="utf-8")
            proc = run_cli("--agent-events", str(bad), "--trace", str(out))
            self.assertEqual(proc.returncode, 65, proc.stderr)
            self.assertEqual(proc.stdout, "")
            self.assertIn("agent-events rejected", proc.stderr)
            self.assertIn(expect, proc.stderr)
            self.assertFalse(out.exists(), "失败输入不得写出 trace")

    def test_fixture_report(self) -> None:
        proc = run_cli("--agent-events", "tests/fixtures/agent_trace.ndjson")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        out = proc.stdout
        self.assertIn("events        : 11  runs: 2  steps: 3", out)
        self.assertIn("present : plan,validate,dispatch,execute,observe,verify", out)
        self.assertIn("missing : none", out)
        self.assertIn("missing : validate,dispatch,verify", out)
        self.assertIn("missing : dispatch,execute,observe,verify", out)
        self.assertIn("elapsed_ns: 100000000 (observed boundary span)", out)
        self.assertIn("elapsed_ns: 50000000 (observed boundary span)", out)
        self.assertIn("elapsed_ns: unknown (no end boundary observed)", out)
        self.assertIn("phase   : plan ts_ns=1000000000 end_ns=1010000000 dur_ns=10000000", out)
        self.assertIn("phase   : observe ts_ns=2050000000 end_ns=unknown dur_ns=unknown", out)
        # Agent 路径不得输出旧门禁的 verdict/level/gate 结论行。
        lines = out.splitlines()
        self.assertFalse([line for line in lines if line.startswith(("verdict", "level", "gate"))])
        self.assertNotIn("measured", "\n".join(line for line in lines if not line.startswith("scope")))

    def test_fixture_trace_json(self) -> None:
        with tempfile.TemporaryDirectory(prefix="rtopt_agent_ok_") as tmp:
            out = Path(tmp) / "trace.json"
            proc = run_cli("--agent-events", "tests/fixtures/agent_trace.ndjson", "--trace", str(out))
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("trace:", proc.stdout)
            raw = out.read_text(encoding="utf-8")
            self.assertNotIn("NaN", raw)
            data = json.loads(raw)
            self.assertEqual(set(data.keys()), {"traceEvents"})
            events = data["traceEvents"]
            self.assertIsInstance(events, list)
            phs = [e["ph"] for e in events]
            self.assertEqual(set(phs), {"M", "X", "i"})
            self.assertNotIn("s", phs)  # 不输出因果 flow start
            self.assertNotIn("f", phs)  # 不输出因果 flow finish
            self.assertFalse([e for e in events if e.get("cat") == "causal"])
            self.assertEqual(sum(1 for e in events if e["name"] == "process_name"), 2)
            self.assertEqual(sum(1 for e in events if e["name"] == "thread_name"), 3)
            slices = [e for e in events if e["ph"] == "X"]
            self.assertEqual(len(slices), 8)  # step-1 六阶段 + step-2 的 plan/execute
            instants = [e for e in events if e["ph"] == "i"]
            self.assertEqual(len(instants), 5)  # 3 个 phase_start_only + 2 个 agent_step_incomplete
            for ev in slices + instants:
                args = ev["args"]
                for key in ("run_id", "step_id", "action_id", "observation_id"):
                    self.assertTrue(args.get(key), f"missing {key} in {ev}")
            plan = next(e for e in slices if e["name"] == "plan" and e["pid"] == 1)
            self.assertEqual(plan["ts"], 1000000)
            self.assertEqual(plan["dur"], 10000)
            self.assertEqual(plan["tid"], 1)
            self.assertEqual(plan["args"]["run_id"], "run-001")
            self.assertEqual(plan["args"]["step_id"], "step-1")
            self.assertEqual(plan["args"]["action_id"], "act-0001")
            self.assertEqual(plan["args"]["observation_id"], "obs-0001")
            self.assertEqual(plan["args"]["source_pid"], 4242)
            self.assertEqual(plan["args"]["source_cpu"], 3)
            self.assertEqual(plan["args"]["duration_ns"], 10000000)
            observe_only = next(
                e for e in instants
                if e["name"] == "phase_start_only" and e["args"].get("phase") == "observe"
                and e["args"].get("run_id") == "run-001"
            )
            self.assertEqual(observe_only["args"]["end_ns"], "missing")
            self.assertEqual(observe_only["args"]["duration_ns"], "unknown")
            self.assertEqual(observe_only["args"]["source_pid"], "missing")
            self.assertEqual(observe_only["args"]["source_cpu"], "missing")
            incomplete = [e for e in instants if e["name"] == "agent_step_incomplete"]
            self.assertEqual(len(incomplete), 2)
            missing_by_step = {
                (e["args"]["run_id"], e["args"]["step_id"]): e["args"]["missing_phases"]
                for e in incomplete
            }
            self.assertEqual(missing_by_step[("run-001", "step-2")], "validate,dispatch,verify")
            self.assertEqual(
                missing_by_step[("run-002", "step-1")], "dispatch,execute,observe,verify"
            )
            for ev in incomplete:
                self.assertEqual(ev["args"]["status"], "missing")
            # 只有起点边界的 run-002 不得出现伪造的 X 切片。
            self.assertFalse(
                [e for e in slices if e["args"].get("run_id") == "run-002"]
            )

    def test_no_args_is_usage_error(self) -> None:
        proc = run_cli()
        self.assertEqual(proc.returncode, 64)
        self.assertEqual(proc.stdout, "")
        self.assertIn("no input selected", proc.stderr)
        self.assertIn("usage: rtopt_cli", proc.stderr)
        self.assertNotIn("verdict", proc.stdout)

    def test_help(self) -> None:
        proc = run_cli("--help")
        self.assertEqual(proc.returncode, 0)
        self.assertIn("usage: rtopt_cli", proc.stdout)
        self.assertIn("--agent-events", proc.stdout)
        self.assertIn("--synthetic", proc.stdout)

    def test_explicit_synthetic_and_legacy_events_unchanged(self) -> None:
        nom = run_cli("--synthetic", "--profile", "nominal")
        self.assertEqual(nom.returncode, 0, nom.stderr)
        self.assertIn("verdict    RefutedNominal", nom.stdout)
        self.assertIn("source    : synthetic [profile=nominal]", nom.stdout)

        cache = run_cli("--synthetic", "--profile", "cache")
        self.assertEqual(cache.returncode, 0, cache.stderr)
        self.assertIn("verdict    SuspectedCacheContention", cache.stdout)

        few = run_cli("--synthetic", "--frames", "200")
        self.assertEqual(few.returncode, 2, few.stderr)
        self.assertIn("verdict    InsufficientEvidence", few.stdout)

        with tempfile.TemporaryDirectory(prefix="rtopt_legacy_trace_") as tmp:
            out = Path(tmp) / "trace.json"
            tr = run_cli("--synthetic", "--trace", str(out))
            self.assertEqual(tr.returncode, 0, tr.stderr)
            data = json.loads(out.read_text(encoding="utf-8"))
            self.assertGreater(len(data["traceEvents"]), 0)
            self.assertTrue(any(e["ph"] == "X" for e in data["traceEvents"]))

        csv = run_cli("--events", "tests/fixtures/sample_events.csv")
        self.assertEqual(csv.returncode, 2, csv.stderr)
        self.assertIn("complete: 1  incomplete: 1", csv.stdout)
        self.assertIn("verdict    InsufficientEvidence", csv.stdout)
        self.assertIn("jitter=unknown", csv.stdout)

    def test_legacy_trace_matches_report_completeness_and_fails_on_write_error(self) -> None:
        # 重复 hop：报告判 incomplete；Perfetto 必须同样标 incomplete_frame，且不为该帧画因果 flow。
        good_rows = [
            (1000 + h * 100, 7, 1, h % 2, h) for h in range(7)
        ]
        duplicate_rows = [
            (1000, 9, 1, 0, 0),
            (1100, 9, 1, 0, 1),
            (1200, 9, 1, 0, 1),
            (1300, 9, 1, 0, 2),
            (1400, 9, 1, 0, 3),
            (1500, 9, 1, 0, 4),
            (1600, 9, 1, 0, 5),
            (1700, 9, 1, 0, 6),
        ]
        reversed_rows = [(1300, 8, 1, 0, 0), (1200, 8, 1, 0, 1)] + [
            (1400 + h * 100, 8, 1, 0, h) for h in range(2, 7)
        ]
        with tempfile.TemporaryDirectory(prefix="rtopt_legacy_consistency_") as tmp:
            csv_path = Path(tmp) / "dup.csv"
            csv_path.write_text(
                "ts_ns,frame_id,pid,cpu,hop\n"
                + "\n".join(f"{ts},{fid},{pid},{cpu},{hop}" for ts, fid, pid, cpu, hop in good_rows + duplicate_rows + reversed_rows)
                + "\n",
                encoding="utf-8",
            )
            out = Path(tmp) / "trace.json"
            proc = run_cli("--events", str(csv_path), "--trace", str(out))
            self.assertEqual(proc.returncode, 2, proc.stderr)  # 1 个完整帧 < 门禁样本数，同时 trace 已写出
            self.assertIn("frames    : 3  complete: 1  incomplete: 2", proc.stdout)
            data = json.loads(out.read_text(encoding="utf-8"))
            events = data["traceEvents"]
            instants = [e for e in events if e.get("name") == "incomplete_frame"]
            self.assertEqual([(e["ts"], e["ph"]) for e in instants], [(1, "i"), (1, "i")])
            self.assertFalse(any(e.get("ph") in ("s", "f") and e.get("id") in (8, 9) for e in events))
            flows = [e for e in events if e.get("ph") in ("s", "f")]
            self.assertEqual(len(flows), 12)
            self.assertTrue(all(e["id"] == 7 for e in flows))
            latency = {e["args"]["frame_latency_us"] for e in events if e.get("name") == "frame_latency_us"}
            self.assertEqual(latency, {0.6})
            # 不完整帧不以 0 时长冒充延迟样本：只有一个完整帧的计数器。
            self.assertEqual(
                sum(1 for e in events if e.get("name") == "frame_latency_us"),
                1,
            )

            # 导出路径不可写：退出码非零且 stderr 说明原因。
            dir_as_trace = Path(tmp) / "a_directory"
            dir_as_trace.mkdir()
            bad = run_cli("--synthetic", "--trace", str(dir_as_trace))
            self.assertEqual(bad.returncode, 65)
            self.assertIn("cannot open", bad.stderr)

    def test_inapplicable_arguments_are_errors(self) -> None:
        cases = [
            (["--events", "tests/fixtures/sample_events.csv", "--profile", "cache"],
             "--profile=cache only applies to --synthetic"),
            (["--events", "tests/fixtures/sample_events.csv", "--profile", "nominal"],
             "--profile=nominal only applies to --synthetic"),
            (["--events", "tests/fixtures/sample_events.csv", "--frames", "10"],
             "--frames only applies to --synthetic"),
            (["--agent-events", "tests/fixtures/agent_trace.ndjson", "--profile", "cache"],
             "--profile=cache only applies to --synthetic"),
            (["--agent-events", "tests/fixtures/agent_trace.ndjson", "--frames", "10"],
             "--frames only applies to --synthetic"),
            (["--agent-events", "tests/fixtures/agent_trace.ndjson", "--trace-frames", "5"],
             "--trace-frames does not apply to --agent-events"),
            (["--synthetic", "--top-n", "3"], "--top-n only applies to --agent-events"),
            (["--events", "tests/fixtures/sample_events.csv", "--top-n", "3"],
             "--top-n only applies to --agent-events"),
            (["--agent-events", "tests/fixtures/agent_trace.ndjson", "--top-n", "abc"],
             "requires a non-negative decimal integer"),
            (["--agent-events", "tests/fixtures/agent_trace.ndjson", "--top-n", "-1"],
             "requires a non-negative decimal integer"),
            (["--agent-events", "tests/fixtures/agent_trace.ndjson", "--top-n"], "usage: rtopt_cli"),
            (["--synthetic", "--events", "tests/fixtures/sample_events.csv"],
             "conflicting inputs"),
            (["--events", "tests/fixtures/sample_events.csv", "--agent-events",
              "tests/fixtures/agent_trace.ndjson"], "conflicting inputs"),
            (["--synthetic", "--agent-events", "tests/fixtures/agent_trace.ndjson"],
             "conflicting inputs"),
            (["--trace", "/tmp/rtopt_should_not_exist.json"], "no input selected"),
            (["--bogus"], "usage: rtopt_cli"),
            (["--agent-events"], "usage: rtopt_cli"),
            (["--synthetic", "--profile", "bogus"], "usage: rtopt_cli"),
        ]
        for args, needle in cases:
            proc = run_cli(*args)
            self.assertEqual(proc.returncode, 64, f"{args}: rc={proc.returncode} stderr={proc.stderr}")
            self.assertEqual(proc.stdout, "", args)
            self.assertIn(needle, proc.stderr, args)

    def test_numeric_counts_are_strictly_validated(self) -> None:
        cases = [
            ["--synthetic", "--frames", "abc"],
            ["--synthetic", "--frames", "-1"],
            ["--synthetic", "--frames", "+10"],
            ["--synthetic", "--frames", ""],
            ["--synthetic", "--frames", "10x"],
            ["--synthetic", "--frames", "1.5"],
            ["--synthetic", "--frames", "999999999999999999999999999999999999999"],
            ["--synthetic", "--trace-frames", "abc"],
            ["--synthetic", "--trace-frames", "-1"],
            ["--synthetic", "--trace-frames", "999999999999999999999999999999999999999"],
        ]
        for args in cases:
            proc = run_cli(*args)
            self.assertEqual(proc.returncode, 64, f"{args}: rc={proc.returncode} stderr={proc.stderr}")
            self.assertIn("requires a non-negative decimal integer", proc.stderr, args)
            self.assertNotIn("verdict", proc.stdout, args)

        # 0 仍是合法计数（由既有语义决定是否回退默认值），不能在参数层被拒。
        zero = run_cli("--synthetic", "--frames", "0")
        self.assertNotEqual(zero.returncode, 64, zero.stderr)

    def test_agent_malformed_and_conflicting_inputs_fail_nonzero(self) -> None:
        cases = [
            # 重复同阶段（含完全相同的重复行）
            (ndjson_line(**agent_fields(phase="plan", ts_ns=1000, end_ns=2000)) + "\n" +
             ndjson_line(**agent_fields(phase="plan", ts_ns=3000, end_ns=4000)) + "\n",
             "duplicate phase 'plan'"),
            (ndjson_line(**agent_fields(phase="plan", ts_ns=1000, end_ns=2000)) + "\n" +
             ndjson_line(**agent_fields(phase="plan", ts_ns=1000, end_ns=2000)) + "\n",
             "duplicate phase 'plan'"),
            # 关联冲突
            (ndjson_line(**agent_fields(phase="plan", ts_ns=1000, end_ns=2000)) + "\n" +
             ndjson_line(**agent_fields(phase="validate", action_id="a2", ts_ns=2000, end_ns=3000)) + "\n",
             "correlation conflict"),
            (ndjson_line(**agent_fields(phase="plan", ts_ns=1000, end_ns=2000)) + "\n" +
             ndjson_line(**agent_fields(phase="validate", observation_id="o2", ts_ns=2000, end_ns=3000)) + "\n",
             "correlation conflict"),
            # 时间倒序 / 重叠 / end_ns < ts_ns
            (ndjson_line(**agent_fields(phase="plan", ts_ns=1000, end_ns=2000)) + "\n" +
             ndjson_line(**agent_fields(phase="validate", ts_ns=1500, end_ns=2500)) + "\n",
             "time reversal/overlap"),
            (ndjson_line(**agent_fields(phase="dispatch", ts_ns=3000, end_ns=4000)) + "\n" +
             ndjson_line(**agent_fields(phase="execute", ts_ns=2500, end_ns=2800)) + "\n",
             "time reversal"),
            (ndjson_line(**agent_fields(phase="plan", ts_ns=2000, end_ns=1000)) + "\n",
             "end_ns < ts_ns"),
            # 缺失/空关联 id 与未知 phase
            (json.dumps({k: v for k, v in agent_fields().items() if k != "run_id"}) + "\n",
             "missing required field run_id"),
            (json.dumps({k: v for k, v in agent_fields().items() if k != "step_id"}) + "\n",
             "missing required field step_id"),
            (json.dumps({k: v for k, v in agent_fields().items() if k != "action_id"}) + "\n",
             "missing required field action_id"),
            (json.dumps({k: v for k, v in agent_fields().items() if k != "observation_id"}) + "\n",
             "missing required field observation_id"),
            (ndjson_line(**agent_fields(observation_id="")) + "\n",
             "field observation_id must not be empty"),
            (ndjson_line(**agent_fields(phase="think")) + "\n",
             "unknown phase 'think'"),
            # NaN / 非整数 / 畸形 JSON / 未知字段
            ('{"run_id":"r1","step_id":"s1","action_id":"a1","observation_id":"o1",'
             '"phase":"plan","ts_ns":NaN}\n', "field ts_ns must be an unsigned integer"),
            (ndjson_line(**agent_fields(ts_ns=1.5)) + "\n",
             "field ts_ns must be an unsigned integer"),
            (ndjson_line(**agent_fields(ts_ns=-5)) + "\n",
             "field ts_ns must be an unsigned integer"),
            ('{"run_id":"r1","step_id":"s1","action_id":"a1","observation_id":"o1",'
             '"phase":"plan","ts_ns":1000,"end_ns":NaN}\n',
             "field end_ns must be an unsigned integer"),
            ("{not json}\n", "expected a string key"),
            ('{"run_id":"r1","step_id":"s1","action_id":"a1","observation_id":"o1",'
             '"phase":"plan","ts_ns":1000} extra\n', "trailing characters after JSON object"),
            (ndjson_line(**agent_fields(extra=1)) + "\n", "unknown field 'extra'"),
            ("", "no agent events"),
            ("\n\n   \n", "no agent events"),
        ]
        for content, expect in cases:
            self.assert_rejected_agent(content, expect)

        with tempfile.TemporaryDirectory(prefix="rtopt_agent_missing_") as tmp:
            missing = Path(tmp) / "does-not-exist.ndjson"
            proc = run_cli("--agent-events", str(missing))
            self.assertEqual(proc.returncode, 65)
            self.assertEqual(proc.stdout, "")
            self.assertIn("cannot read file", proc.stderr)

    def test_agent_unknown_and_malformed_lines_rejected_with_line_number(self) -> None:
        # 第二行是坏行：第一行合法也不得部分输出/写出 trace（整体 fail-closed，报错带行号）。
        good = ndjson_line(**agent_fields(phase="plan", ts_ns=1000, end_ns=2000))
        bad = '{"run_id":"r1","step_id":"s1","action_id":"a1","observation_id":"o1",' \
              '"phase":"validate","ts_ns":NaN}'
        with tempfile.TemporaryDirectory(prefix="rtopt_agent_line_") as tmp:
            src = Path(tmp) / "bad_line2.ndjson"
            out = Path(tmp) / "trace.json"
            src.write_text(good + "\n" + bad + "\n", encoding="utf-8")
            proc = run_cli("--agent-events", str(src), "--trace", str(out))
            self.assertEqual(proc.returncode, 65)
            self.assertEqual(proc.stdout, "")
            self.assertIn("line 2", proc.stderr)
            self.assertFalse(out.exists())

    def test_agent_partial_boundaries_and_trace(self) -> None:
        lines = [
            ndjson_line(**agent_fields(run_id="rA", step_id="s1", phase="plan", ts_ns=1000)),
            ndjson_line(**agent_fields(run_id="rA", step_id="s1", phase="validate",
                                       ts_ns=2000, end_ns=3000)),
            ndjson_line(**agent_fields(run_id="rB", step_id="s1", phase="plan", ts_ns=5000)),
        ]
        with tempfile.TemporaryDirectory(prefix="rtopt_agent_partial_") as tmp:
            src = Path(tmp) / "partial.ndjson"
            out = Path(tmp) / "trace.json"
            src.write_text("\n".join(lines) + "\n", encoding="utf-8")
            proc = run_cli("--agent-events", str(src), "--trace", str(out))
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("present : plan,validate", proc.stdout)
            self.assertIn("missing : dispatch,execute,observe,verify", proc.stdout)
            self.assertIn("elapsed_ns: 2000 (observed boundary span)", proc.stdout)
            self.assertIn("phase   : plan ts_ns=1000 end_ns=unknown dur_ns=unknown", proc.stdout)
            self.assertIn("elapsed_ns: unknown (no end boundary observed)", proc.stdout)
            data = json.loads(out.read_text(encoding="utf-8"))
            events = data["traceEvents"]
            slices = [e for e in events if e["ph"] == "X"]
            instants = [e for e in events if e["ph"] == "i"]
            self.assertEqual(len(slices), 1)
            self.assertEqual(slices[0]["name"], "validate")
            self.assertEqual(slices[0]["ts"], 2)
            self.assertEqual(slices[0]["dur"], 1)
            start_only = [e for e in instants if e["name"] == "phase_start_only"]
            self.assertEqual(len(start_only), 2)
            self.assertEqual({e["args"]["run_id"] for e in start_only}, {"rA", "rB"})
            for ev in start_only:
                self.assertEqual(ev["args"]["end_ns"], "missing")
                self.assertNotIn("dur", ev)  # 缺 end_ns 不造 0 时长切片
            # rA 有缺失阶段 → 标注；rB 同样有缺失阶段 → 标注。
            incomplete = [e for e in instants if e["name"] == "agent_step_incomplete"]
            self.assertEqual(len(incomplete), 2)
            r_a = next(e for e in incomplete if e["args"]["run_id"] == "rA")
            self.assertEqual(r_a["ts"], 1)  # 锚在首个真实观测边界（plan ts=1000ns）
            self.assertEqual(r_a["args"]["missing_phases"], "dispatch,execute,observe,verify")

    def test_fixture_phase_latency_summary(self) -> None:
        proc = run_cli("--agent-events", "tests/fixtures/agent_trace.ndjson")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        out = proc.stdout
        self.assertIn(
            "phase latency summary (ms; nearest-rank p50/p95 over present phases with end_ns; "
            "missing phases excluded; present without end_ns counted as unknown_end_count, not 0):",
            out,
        )
        table = parse_phase_latency_table(out)
        self.assertEqual(
            table["plan"],
            {"present": "3", "missing": "0", "samples": "2", "unknown_end_count": "1",
             "p50_ms": "4.000", "p95_ms": "10.000", "max_ms": "10.000"},
        )
        self.assertEqual(
            table["validate"],
            {"present": "2", "missing": "1", "samples": "1", "unknown_end_count": "1",
             "p50_ms": "5.000", "p95_ms": "5.000", "max_ms": "5.000"},
        )
        self.assertEqual(
            table["dispatch"],
            {"present": "1", "missing": "2", "samples": "1", "unknown_end_count": "0",
             "p50_ms": "5.000", "p95_ms": "5.000", "max_ms": "5.000"},
        )
        self.assertEqual(
            table["execute"],
            {"present": "2", "missing": "1", "samples": "2", "unknown_end_count": "0",
             "p50_ms": "40.000", "p95_ms": "70.000", "max_ms": "70.000"},
        )
        self.assertEqual(
            table["observe"],
            {"present": "2", "missing": "1", "samples": "1", "unknown_end_count": "1",
             "p50_ms": "5.000", "p95_ms": "5.000", "max_ms": "5.000"},
        )
        self.assertEqual(
            table["verify"],
            {"present": "1", "missing": "2", "samples": "1", "unknown_end_count": "0",
             "p50_ms": "5.000", "p95_ms": "5.000", "max_ms": "5.000"},
        )
        self.assertIn(
            "anomalous steps (missing phases):\n"
            "  run-001 / step-2 : missing=validate,dispatch,verify\n"
            "  run-002 / step-1 : missing=dispatch,execute,observe,verify\n",
            out,
        )
        self.assertIn(
            "slow steps top-5 (by step.elapsed_ns, descending; only steps with an observed end boundary are ranked):",
            out,
        )
        self.assertIn("  1. run-001 / step-1  elapsed_ns=100000000 (100.000 ms)", out)
        self.assertIn("  2. run-001 / step-2  elapsed_ns=50000000 (50.000 ms)", out)
        self.assertIn("  counts: with_elapsed=2  listed=2  elapsed_unknown=1", out)
        # 聚合摘要同样不能出现旧门禁行，也不能把 unknown 写成 0。
        lines = out.splitlines()
        self.assertFalse([line for line in lines if line.startswith(("verdict", "level", "gate"))])
        self.assertNotIn("p50_ms=0", out)

    def test_phase_latency_nearest_rank_unknown_and_top_n(self) -> None:
        lines = []
        # s01..s20：plan 耗时 1..20 ms；20 个样本的 nearest-rank p50=10ms、p95=19ms、max=20ms。
        for i in range(1, 21):
            ts = 1_000_000_000 + i * 100_000_000
            lines.append(ndjson_line(
                **agent_fields(run_id="r", step_id=f"s{i:02d}", phase="plan",
                               ts_ns=ts, end_ns=ts + i * 1_000_000)
            ))
        # s21：plan 只有起点（unknown_end_count +1）；execute 5ms。
        lines.append(ndjson_line(
            **agent_fields(run_id="r", step_id="s21", phase="plan", ts_ns=5_000_000_000)
        ))
        lines.append(ndjson_line(
            **agent_fields(run_id="r", step_id="s21", phase="execute",
                           ts_ns=5_001_000_000, end_ns=5_006_000_000)
        ))
        # s22：只有 execute 2ms，plan 缺失（不参与时长统计）。
        lines.append(ndjson_line(
            **agent_fields(run_id="r", step_id="s22", phase="execute",
                           ts_ns=6_000_000_000, end_ns=6_002_000_000)
        ))
        with tempfile.TemporaryDirectory(prefix="rtopt_agent_agg_") as tmp:
            src = Path(tmp) / "agg.ndjson"
            src.write_text("\n".join(lines) + "\n", encoding="utf-8")

            proc = run_cli("--agent-events", str(src))
            self.assertEqual(proc.returncode, 0, proc.stderr)
            table = parse_phase_latency_table(proc.stdout)
            self.assertEqual(
                table["plan"],
                {"present": "21", "missing": "1", "samples": "20", "unknown_end_count": "1",
                 "p50_ms": "10.000", "p95_ms": "19.000", "max_ms": "20.000"},
            )
            self.assertEqual(
                table["execute"],
                {"present": "2", "missing": "20", "samples": "2", "unknown_end_count": "0",
                 "p50_ms": "2.000", "p95_ms": "5.000", "max_ms": "5.000"},
            )
            # 无样本阶段：p50/p95/max 写 unknown，不补 0。
            self.assertEqual(
                table["validate"],
                {"present": "0", "missing": "22", "samples": "0", "unknown_end_count": "0",
                 "p50_ms": "unknown", "p95_ms": "unknown", "max_ms": "unknown"},
            )
            self.assertIn(
                "  r / s21 : missing=validate,dispatch,observe,verify\n"
                "  r / s22 : missing=plan,validate,dispatch,observe,verify\n",
                proc.stdout,
            )
            self.assertIn("  1. r / s20  elapsed_ns=20000000 (20.000 ms)", proc.stdout)
            self.assertIn("  5. r / s16  elapsed_ns=16000000 (16.000 ms)", proc.stdout)
            self.assertIn("  counts: with_elapsed=22  listed=5  elapsed_unknown=0", proc.stdout)

            # --top-n 可参数化：只列前 3 个，计数仍如实给出。
            top3 = run_cli("--agent-events", str(src), "--top-n", "3")
            self.assertEqual(top3.returncode, 0, top3.stderr)
            self.assertIn("slow steps top-3", top3.stdout)
            self.assertIn("  1. r / s20  elapsed_ns=20000000 (20.000 ms)", top3.stdout)
            self.assertIn("  3. r / s18  elapsed_ns=18000000 (18.000 ms)", top3.stdout)
            self.assertNotIn("  4. r / s17", top3.stdout)
            self.assertIn("  counts: with_elapsed=22  listed=3  elapsed_unknown=0", top3.stdout)

            # --top-n 0：不列慢步，但计数不丢。
            top0 = run_cli("--agent-events", str(src), "--top-n", "0")
            self.assertEqual(top0.returncode, 0, top0.stderr)
            self.assertIn("slow steps top-0", top0.stdout)
            self.assertIn("  none\n  counts: with_elapsed=22  listed=0  elapsed_unknown=0", top0.stdout)


def parse_phase_latency_table(stdout: str) -> dict[str, dict[str, str]]:
    lines = stdout.splitlines()
    header_index = None
    for i, line in enumerate(lines):
        parts = line.split()
        if parts and parts[0] == "phase" and "p50_ms" in parts and "unknown_end_count" in parts:
            header_index = i
            break
    if header_index is None:
        raise AssertionError(f"phase latency table header not found in:\n{stdout}")
    header = lines[header_index].split()
    table: dict[str, dict[str, str]] = {}
    for line in lines[header_index + 1:]:
        parts = line.split()
        if not parts:
            break
        if len(parts) != len(header):
            raise AssertionError(f"unexpected phase latency row: {line!r}")
        table[parts[0]] = dict(zip(header[1:], parts[1:]))
    return table


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(AgentTraceCliTest)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
