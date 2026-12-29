#!/usr/bin/env python3
"""把 det_rt_act_runner --export-trace 的 NDJSON 转成 RoboTraceOpt agent-events NDJSON。

输入（det-embodied-rt，CLOCK_MONOTONIC 纳秒）：
  {"ts_ns":..,"end_ns":..,"name":"servo_wake|rtc_tick|cmd_emit|obs_capture|infer_start|infer_end|publish",
   "thread":"ctrl|infer","frame_id":..,"generation":..,"cpu":..,"pid":..,"ok":..}

输出（RoboTraceOpt --agent-events 的 6 阶段 schema）：
  {"run_id":"det-<pid>","step_id":"tick-000123|frame-000001","action_id":..,"observation_id":..,
   "phase":"plan|execute|observe","ts_ns":..,"end_ns":..,"pid":..,"cpu":..}

映射（只做边界配对，不改写时间戳，不补 0）：
  ctrl  tick N : plan = servo_wake -> rtc_tick 起点；execute = rtc_tick 自身跨度；
                 observe = cmd_emit 瞬时（仅在命令真正下发时存在）。
  infer frame F: plan = obs_capture -> infer_start；execute = infer_start -> infer_end；
                 observe = infer_end -> publish。
  RoboTraceOpt 的 validate/dispatch/verify 与对应 step 的缺失阶段保持 missing。
不完整的 tick/frame（缺关键边界）跳过并在摘要里计数；`ok:false` 不影响时间边界。
"""
from __future__ import annotations

import argparse
import json
import sys


def fail(message: str) -> "NoReturn":  # type: ignore[name-defined]
    print(f"det_trace_to_agent_events: {message}", file=sys.stderr)
    raise SystemExit(2)


def parse_args() -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--input", required=True, help="det_rt_act_runner --export-trace NDJSON")
    ap.add_argument("--output", required=True, help="RoboTraceOpt --agent-events NDJSON")
    ap.add_argument("--max-duration-ms", type=float, default=0.0, help=">0 时只保留首个事件后该时长内的完整 step")
    return ap.parse_args()


def load_events(path: str) -> list[dict]:
    events: list[dict] = []
    with open(path, encoding="utf-8") as handle:
        for line_no, line in enumerate(handle, 1):
            if not line.strip():
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError as exc:
                fail(f"{path}:{line_no}: invalid JSON: {exc}")
            if not isinstance(event, dict):
                fail(f"{path}:{line_no}: expected object")
            for key in ("ts_ns", "end_ns", "name", "thread", "pid", "cpu"):
                if key not in event:
                    fail(f"{path}:{line_no}: missing field {key!r}")
            events.append(event)
    if not events:
        fail("empty input")
    return events


def emit_step(out: list[dict], run_id: str, step_id: str, action_id: str, observation_id: str,
              phases: list[tuple[str, int, int, int, int]]) -> None:
    for phase, ts_ns, end_ns, pid, cpu in phases:
        if end_ns < ts_ns:
            continue  # 真实边界倒挂的 step 不做修补，也不产出非法 span
        out.append({
            "run_id": run_id, "step_id": step_id, "action_id": action_id, "observation_id": observation_id,
            "phase": phase, "ts_ns": ts_ns, "end_ns": end_ns, "pid": pid, "cpu": cpu,
        })


def convert(events: list[dict], max_duration_ms: float) -> tuple[list[dict], dict]:
    run_id = f"det-{events[0]['pid']}"
    start_ts = min(int(e["ts_ns"]) for e in events)
    limit = start_ts + int(max_duration_ms * 1e6) if max_duration_ms > 0 else None
    out: list[dict] = []
    dropped_ticks = dropped_frames = 0

    ctrl = [e for e in events if e.get("thread") == "ctrl"]
    groups: list[list[dict]] = []
    for event in ctrl:
        if event["name"] == "servo_wake":
            groups.append([])
        if groups:
            groups[-1].append(event)
    tick_index = 0
    for group in groups:
        wake = next((e for e in group if e["name"] == "servo_wake"), None)
        tick = next((e for e in group if e["name"] == "rtc_tick"), None)
        emit = next((e for e in group if e["name"] == "cmd_emit"), None)
        if wake is None or tick is None:
            dropped_ticks += 1
            continue
        if limit is not None and int(wake["ts_ns"]) > limit:
            continue
        phases: list[tuple[str, int, int, int, int]] = []
        if int(tick["ts_ns"]) >= int(wake["ts_ns"]):
            phases.append(("plan", int(wake["ts_ns"]), int(tick["ts_ns"]), int(wake["pid"]), int(wake["cpu"])))
        phases.append(("execute", int(tick["ts_ns"]), int(tick["end_ns"]), int(tick["pid"]), int(tick["cpu"])))
        if emit is not None:
            phases.append(("observe", int(emit["ts_ns"]), int(emit["end_ns"]), int(emit["pid"]), int(emit["cpu"])))
        emit_step(out, run_id, f"tick-{tick_index:06d}", f"rtc-tick-{tick_index:06d}", "latest-tribuf",
                  phases)
        tick_index += 1

    frames: dict[int, dict[str, dict]] = {}
    for event in events:
        if event.get("thread") == "infer":
            frames.setdefault(int(event["frame_id"]), {})[event["name"]] = event
    frame_index = 0
    for frame_id in sorted(frames):
        frame = frames[frame_id]
        obs, start, end, pub = (frame.get(k) for k in ("obs_capture", "infer_start", "infer_end", "publish"))
        if not all((obs, start, end, pub)):
            dropped_frames += 1
            continue
        if limit is not None and int(obs["ts_ns"]) > limit:
            continue
        phases = [
            ("plan", int(obs["ts_ns"]), int(start["ts_ns"]), int(obs["pid"]), int(obs["cpu"])),
            ("execute", int(start["ts_ns"]), int(end["ts_ns"]), int(start["pid"]), int(start["cpu"])),
            ("observe", int(end["ts_ns"]), int(pub["ts_ns"]), int(end["pid"]), int(end["cpu"])),
        ]
        emit_step(out, run_id, f"frame-{frame_index:06d}", f"act-{frame_id:06d}", f"obs-{frame_id:06d}", phases)
        frame_index += 1

    summary = {
        "events": len(events), "agent_events": len(out), "ticks": tick_index, "frames": frame_index,
        "dropped_ticks": dropped_ticks, "dropped_frames": dropped_frames,
    }
    return out, summary


def main() -> int:
    args = parse_args()
    events = load_events(args.input)
    out, summary = convert(events, args.max_duration_ms)
    if not out:
        fail("no complete tick/frame groups found")
    with open(args.output, "w", encoding="utf-8") as handle:
        for event in out:
            handle.write(json.dumps(event, separators=(",", ":")) + "\n")
    print("det_trace_to_agent_events: " + " ".join(f"{k}={v}" for k, v in summary.items()))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
