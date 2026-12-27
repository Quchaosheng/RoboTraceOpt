#!/usr/bin/env python3
"""诊断正确性矩阵自检：核对门禁在已知输入条件下的 verdict / level / 退出码。

覆盖 9 个场景：正常、调度抢占候选、缓存/内存干扰候选、应用回调排队候选、
多因素混杂（拒绝单因）、跨时钟源误差过大、关键来源缺失（用户态 30k CSV）、
样本不足（200 帧），以及缺源 CSV。

边界（必须和结果一起读）：
  * 前三类与多因素/时钟误差场景使用 `--synthetic` 注入的合成输入，只验证规则接线；
  * 用户态 CSV 场景只有时间戳，没有内核调度/PMU 来源，因此门禁必须拒绝归因；
  * 这些**不是**真实 Linux 内核采集下的现场诊断准确率。真实实验需要在有
    root/CAP_BPF/CAP_PERFMON 的 Linux 主机上补齐来源后另行统计。

用法：
  python3 tools/diagnosis_matrix.py                 # 运行并打印矩阵
  python3 tools/diagnosis_matrix.py --json out.json # 额外写 JSON
退出码：0 = 所有场景与预期一致；1 = 有不一致。
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CAUSAL_PREFIXES = ("Suspected", "Confirmed")
NON_CAUSAL = ("RefutedNominal", "ObservedTailLatency", "InsufficientEvidence")


def _parse_report(stdout: str) -> tuple[str | None, str | None, str | None]:
    verdict = level = reason = None
    for line in stdout.splitlines():
        parts = line.strip().split(None, 1)
        if not parts:
            continue
        if parts[0] == "verdict":
            verdict = parts[1] if len(parts) > 1 else None
        elif parts[0] == "level":
            level = parts[1] if len(parts) > 1 else None
        elif parts[0] == "reason":
            reason = parts[1] if len(parts) > 1 else ""
    return verdict, level, reason


def _run(cli: Path, scenario: dict, cwd: Path) -> dict:
    proc = subprocess.run(
        [str(cli), *scenario["args"]],
        cwd=str(cwd),
        capture_output=True,
        text=True,
        check=False,
    )
    verdict, level, reason = _parse_report(proc.stdout)
    reason_ok = True
    if scenario.get("reason_contains"):
        reason_ok = reason is not None and scenario["reason_contains"] in reason
    ok = (
        verdict == scenario["verdict"]
        and level == scenario["level"]
        and proc.returncode == scenario["exit"]
        and reason_ok
    )
    return {
        "name": scenario["name"],
        "args": scenario["args"],
        "note": scenario["note"],
        "expected_verdict": scenario["verdict"],
        "expected_level": scenario["level"],
        "expected_exit": scenario["exit"],
        "actual_verdict": verdict,
        "actual_level": level,
        "actual_exit": proc.returncode,
        "reason": reason,
        "matched": ok,
        "false_attribution": (not scenario["verdict"].startswith(CAUSAL_PREFIXES) and bool(verdict)
                              and verdict.startswith(CAUSAL_PREFIXES)),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cli", default=str(ROOT / "build" / "rtopt_cli"), help="rtopt_cli path (default build/rtopt_cli)")
    ap.add_argument("--json", default=None, help="also write the matrix result to this JSON file")
    args = ap.parse_args()
    cli = Path(args.cli)
    if not cli.is_file():
        print(f"[FAIL] rtopt_cli not found: {cli}（先运行 ./build.sh）", file=sys.stderr)
        return 1
    if not (ROOT / "tests" / "fixtures" / "sample_events.csv").is_file():
        print("[FAIL] tests/fixtures/sample_events.csv not found", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="rtopt_matrix_") as tmp:
        tmp_path = Path(tmp)
        csv_path = tmp_path / "usertrace_30k.csv"
        probe = subprocess.run(
            [sys.executable, "tools/usertrace_probe.py", "--frames", "30000", "--period-us", "0",
             "--out", str(csv_path)],
            cwd=str(ROOT), capture_output=True, text=True, check=False,
        )
        if probe.returncode != 0 or not csv_path.is_file():
            print(f"[FAIL] usertrace_probe.py failed (exit {probe.returncode}): {probe.stderr[-300:]}",
                  file=sys.stderr)
            return 1

        scenarios = [
            {"name": "nominal", "args": ["--synthetic", "--profile", "nominal"],
             "verdict": "RefutedNominal", "level": "None", "exit": 0,
             "note": "尾延迟 <= 50us，无异常"},
            {"name": "scheduler_contention", "args": ["--synthetic", "--profile", "preempt"],
             "verdict": "SuspectedSchedulerPreemption", "level": "Suspected", "exit": 0,
             "note": "抢占计数 > 0、IPC 未显著下降"},
            {"name": "memory_interference", "args": ["--synthetic", "--profile", "cache"],
             "verdict": "SuspectedCacheContention", "level": "Suspected", "exit": 0,
             "note": "零抢占、IPC 降到基线 65% 以下"},
            {"name": "callback_backlog", "args": ["--synthetic", "--profile", "queue"],
             "verdict": "SuspectedApplicationQueueing", "level": "Suspected", "exit": 0,
             "note": "回调排队等待 > 50us，抢占/IPC 正常"},
            {"name": "multiple_factors", "args": ["--synthetic", "--profile", "mixed"],
             "verdict": "ObservedTailLatency", "level": "Observed", "exit": 0,
             "reason_contains": "multiple candidate causes",
             "note": "抢占 + IPC 下降 + 回调排队同时存在，拒绝单因"},
            {"name": "clock_skew_too_large", "args": ["--synthetic", "--profile", "skew"],
             "verdict": "InsufficientEvidence", "level": "None", "exit": 2,
             "reason_contains": "clock skew > 10us",
             "note": "跨时钟源残差 > 10us，拒绝跨域归因"},
            {"name": "missing_kernel_sources", "args": ["--events", str(csv_path)],
             "verdict": "InsufficientEvidence", "level": "None", "exit": 2,
             "reason_contains": "jitter not measured",
             "note": "30k 用户态帧只有时间戳，缺内核调度/PMU 来源"},
            {"name": "incomplete_csv_missing_hop", "args": ["--events", "tests/fixtures/sample_events.csv"],
             "verdict": "InsufficientEvidence", "level": "None", "exit": 2,
             "note": "缺跳帧 + 缺来源"},
            {"name": "too_few_samples", "args": ["--synthetic", "--frames", "200"],
             "verdict": "InsufficientEvidence", "level": "None", "exit": 2,
             "reason_contains": "too few samples",
             "note": "样本不足以支撑 P99.99 门禁"},
        ]
        results = [_run(cli, scenario, ROOT) for scenario in scenarios]

    matched = sum(1 for r in results if r["matched"])
    false_attribution = sum(1 for r in results if r["false_attribution"])
    refused = sum(1 for r in results if r["actual_verdict"] in NON_CAUSAL)
    causal = sum(1 for r in results if r["actual_verdict"] and r["actual_verdict"].startswith(CAUSAL_PREFIXES))

    header = f"{'scenario':<30} {'expected':<34} {'actual':<34} {'level':<10} {'exit':>4}  ok"
    print(header)
    print("-" * len(header))
    for r in results:
        print(f"{r['name']:<30} {r['expected_verdict']:<34} {str(r['actual_verdict']):<34} "
              f"{str(r['actual_level']):<10} {r['actual_exit']:>4}  {'PASS' if r['matched'] else 'FAIL'}")
        if not r["matched"]:
            print(f"    expected level={r['expected_level']} exit={r['expected_exit']} reason={r['reason']!r}")
    print()
    print(f"gate matrix: {matched}/{len(results)} matched; causal verdicts={causal}; "
          f"refused/observed/nominal={refused}; false_attribution={false_attribution}")
    print("NOTE: synthetic-injected gate self-check + timestamp-only CSV; "
          "not real-kernel diagnostic accuracy.")

    summary = {
        "schema": "rtopt-diagnosis-matrix/1",
        "scope": "synthetic-injected gate self-check + user-space CSV missing-source check; NOT real-kernel accuracy",
        "total": len(results),
        "matched": matched,
        "causal_verdicts": causal,
        "non_causal_or_refused": refused,
        "false_attribution": false_attribution,
        "cases": results,
    }
    if args.json:
        out = Path(args.json)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"wrote {out}")
    return 0 if matched == len(results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
