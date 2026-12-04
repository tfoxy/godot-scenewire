#!/usr/bin/env python3
"""Summarize __latProbe() rows in milliseconds; optional trace joins are heuristic."""
import argparse
import csv
import io
import json
import math
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys

SEGMENTS = ("rx_to_handler", "accept", "wait_raf", "message_apply", "apply", "before_draw", "cover",
            "exec_prep", "exec_issue", "exec_blit", "task_total", "gpu_ms",
            "rx_to_task_end", "U", "U_cap", "gpu_task_ms", "task_end_to_present")


def number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def delta(row, end, start):
    a, b = row.get(end), row.get(start)
    return a - b if number(a) and number(b) else None


def merge_dumps(dumps):
    """Join successive drains whose timestamps share a performance time origin."""
    drains = iter(dumps)
    first = next(drains)
    origin = first["origin"]
    merged = {
        "origin": origin,
        "messages": list(first["messages"]),
        "frames": list(first["frames"]),
    }
    for drain in drains:
        if drain["origin"] != origin:
            raise ValueError("probe dumps have different origins")
        merged["messages"].extend(drain["messages"])
        merged["frames"].extend(drain["frames"])
    return merged


def samples(data):
    """Return frame samples followed by one apply sample per joined message."""
    by_seq = {}
    for message in data["messages"]:
        if message.get("seq") is not None:
            by_seq.setdefault(message["seq"], []).append(message)
    output = []
    message_applies = []
    seen_applies = set()
    for frame in data["frames"]:
        row = {"frame": frame["frame"]}
        limit = frame.get("t_draw1", frame.get("t_task_end"))
        joined = []
        for seq in frame.get("seqs", []):
            candidates = [m for m in by_seq.get(seq, [])
                          if number(m.get("t_accept_end")) and
                          (not number(limit) or m["t_accept_end"] <= limit)]
            if candidates:
                message = max(candidates, key=lambda m: m["t_accept_end"])
                joined.append(message)
                if message.get("applied_in_message") and id(message) not in seen_applies:
                    seen_applies.add(id(message))
                    elapsed = delta(message, "t_apply1", "t_apply0")
                    if elapsed is not None:
                        message_applies.append({"message_apply": elapsed})
        if joined:
            latest = max(joined, key=lambda m: m["t_accept_end"])
            anchor = latest.get("ev_ts")
            if not number(anchor):
                anchor = latest.get("t_handler")
            row["rx_to_handler"] = delta(latest, "t_handler", "ev_ts")
            row["accept"] = delta(latest, "t_accept_end", "t_handler")
            if number(frame.get("t_frame_start")):
                row["wait_raf"] = frame["t_frame_start"] - max(m["t_accept_end"] for m in joined)
            if number(anchor) and number(frame.get("t_task_end")):
                row["rx_to_task_end"] = frame["t_task_end"] - anchor
        row["apply"] = delta(frame, "t_apply1", "t_apply0")
        row["before_draw"] = delta(frame, "t_before_draw1", "t_apply1")
        row["task_total"] = delta(frame, "t_task_end", "t_frame_start")
        for name in ("cover", "exec_prep", "exec_issue", "exec_blit"):
            row[name] = frame.get(name + "_ms")
        row["gpu_ms"] = frame.get("gpu_ms")
        before = delta(frame, "t_draw0", "t_apply0")
        first_cover = frame.get("first_cover_ms", row["cover"])
        first_prep = frame.get("first_exec_prep_ms", row["exec_prep"])
        first_calls = frame.get("first_calls", frame.get("calls", 1))
        if number(before) and number(first_cover) and number(first_prep) and first_calls != 0:
            row["U"] = before + first_cover + first_prep
            if number(row["gpu_ms"]):
                row["U_cap"] = min(row["U"], row["gpu_ms"])
        output.append(row)
    return output + message_applies


def trace_events(path):
    if path.suffix == ".json":
        doc = json.loads(path.read_text())
        return doc.get("traceEvents", []) if isinstance(doc, dict) else doc
    root = Path(__file__).resolve().parents[2]
    candidates = [shutil.which("trace_processor_shell"),
                  str(Path.home() / ".local/bin/trace_processor_shell")]
    candidates += [str(p) for p in (root / "artifacts/perf/native-ab5-20261127/harness").glob("**/trace_processor_shell")]
    shell = next((p for p in candidates if p and Path(p).is_file()), None)
    if shell is None:
        print("Trace skipped: trace_processor_shell unavailable; task-end results only.", file=sys.stderr)
        return []
    # Slice and thread_track retain both User Timing marks and CrGpuMain task names.
    query = """SELECT s.name, s.ts / 1000.0 AS ts, max(s.dur, 0) / 1000.0 AS dur,
      coalesce(t.name, '') AS thread, coalesce(t.utid, 0) AS tid
      FROM slice s LEFT JOIN thread_track tt ON s.track_id = tt.id
      LEFT JOIN thread t ON tt.utid = t.utid
      WHERE s.name GLOB 'lat:f*' OR t.name = 'CrGpuMain'
         OR s.name GLOB '*Present*' OR s.name GLOB '*Displayed*'"""
    result = subprocess.run([shell, "--csv", "-Q", query, str(path)],
                            capture_output=True, text=True, timeout=120, check=True)
    events = []
    for r in csv.DictReader(io.StringIO(result.stdout)):
        try:
            events.append({"name": r["name"], "ts": float(r["ts"]),
                           "dur": float(r["dur"]), "tid": r["tid"],
                           "thread": r["thread"], "ph": "X"})
        except (KeyError, ValueError):
            continue
    return events


def union_ms(intervals):
    total, end = 0.0, -math.inf
    for start, stop in sorted(intervals):
        total += max(0, stop - max(start, end))
        end = max(end, stop)
    return total


def align_trace(rows, frames, events):
    """Timestamp windows only: no claim of compositor frame identity or causality."""
    names = {(e.get("pid"), e.get("tid")): e.get("args", {}).get("name")
             for e in events if e.get("ph") == "M" and e.get("name") == "thread_name"}
    marks = {}
    tasks, presents = [], []
    for event in events:
        name, ts = event.get("name", ""), event.get("ts")
        if not number(ts):
            continue
        ms = ts / 1000
        match = re.fullmatch(r"lat:f(\d+):([se])", name)
        if match:
            marks.setdefault(int(match[1]), {})[match[2]] = ms
        thread = event.get("thread", names.get((event.get("pid"), event.get("tid"))))
        if thread == "CrGpuMain" and event.get("ph") == "X" and number(event.get("dur")):
            tasks.append((ms, ms + event["dur"] / 1000))
        if re.search(r"FramePresented|FrameDisplayed|BufferPresented|PresentationFeedback", name, re.I):
            presents.append(ms)
    starts = sorted(v["s"] for v in marks.values() if "s" in v)
    matched = 0
    for row, frame in zip(rows, frames):
        mark = marks.get(row["frame"], {})
        if "s" not in mark or "e" not in mark:
            continue
        matched += 1
        start, end = mark["s"], mark["e"]
        next_start = next((s for s in starts if s > start), end)
        # Assign GPU-thread slices by their start timestamp, unioning nested slices.
        assigned = [(a, b) for a, b in tasks if start <= a < max(end, next_start)]
        if assigned:
            row["gpu_task_ms"] = union_ms(assigned)
        present = next((p for p in sorted(presents) if end <= p <= end + 200), None)
        if present is not None:
            # End mark follows t_task_end by the mark call's own overhead.
            task_end = start + frame["t_task_end"] - frame["t_frame_start"]
            row["task_end_to_present"] = present - task_end
    print(f"Trace BEST-EFFORT: {matched}/{len(frames)} frames matched by User Timing marks; "
          "GPU slices use frame timestamp windows, present is the next candidate within 200 ms. "
          "These joins do not establish frame identity.", file=sys.stderr)


def percentile(values, p):
    ordered = sorted(values)
    at = (len(ordered) - 1) * p
    lo, hi = math.floor(at), math.ceil(at)
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (at - lo)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rows", type=Path, nargs="+",
                        help="probe dumps from the same page in drain order")
    parser.add_argument("--trace", type=Path)
    args = parser.parse_args()
    try:
        data = merge_dumps(json.loads(path.read_text()) for path in args.rows)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    rows = samples(data)
    if args.trace:
        try:
            events = trace_events(args.trace)
            if events:
                align_trace(rows, data["frames"], events)
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            print(f"Trace skipped: {exc}; task-end results only.", file=sys.stderr)
    else:
        print("No trace: latency ends at the rAF task end; GPU query time is separate.")
    print(f"{len(data['messages'])} messages, {len(data['frames'])} drawn frames; all values in ms")
    print(f"{'segment':<24} {'n':>6} {'p50':>10} {'p95':>10} {'mean':>10}")
    for key in SEGMENTS:
        values = [r[key] for r in rows if number(r.get(key))]
        if values:
            print(f"{key:<24} {len(values):>6} {percentile(values, .5):>10.3f} "
                  f"{percentile(values, .95):>10.3f} {statistics.fmean(values):>10.3f}")
    print("U = (t_draw0 - t_apply0) + first_cover_ms + first_exec_prep_ms (first draw). "
          "U_cap = min(U, gpu_ms).")
    print("Missing apply/GPU fields and frames without matched seqs remain missing, not zero.")


if __name__ == "__main__":
    main()
