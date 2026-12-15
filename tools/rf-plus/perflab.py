#!/usr/bin/env python3
# Licensed under GPLv3 or any later version
"""Convert PerfLab 1/2 Vulkan sessions to JSON, window CSV and optional long-frame CSV."""
import argparse
import csv
import json
import math
from pathlib import Path

TAG = "[PerfLab1] "
TAG2 = "[PerfLab2] "
LONG_FRAME = "[PerfLab2Frame] "
UPLOAD = ("calls", "bytes", "max", "end", "capacity", "wraps", "grows", "waits", "wait_us")
FRAME_KEYS = ("id", "tick", "us", "gap", "paused", "guest", "off", "schedule", "gpu",
              "upload", "readback", "compile", "pipe", "render", "present", "limiter", "compose")
TIMERS = ("glsl", "module", "frag", "pipe", "wait")
MEMORY = ("rss", "pool_used", "pool_reserved", "vma_used", "vma_reserved")
THRESHOLDS = (16700, 33300, 50000, 100000)


def unpack(line):
    tag = TAG2 if TAG2 in line else TAG
    tokens = line.split(tag, 1)[1].strip().split()
    fields = dict(token.split("=", 1) for token in tokens)
    if len(fields) != len(tokens):
        raise ValueError("duplicate field")
    row = {key: int(fields.pop(key)) for key in ("seq", "us", "end", "rss", "drop", "n")}
    if row["end"] not in (0, 1) or row["rss"] < -1 or row["us"] < 0 or row["drop"] < 0:
        raise ValueError("invalid sample")
    for key in ("pool", "vma", "fs", "pl", *TIMERS):
        values = list(map(int, fields.pop(key).split(",")))
        suffixes = ("used", "reserved") if key in ("pool", "vma") else ("hit", "miss")
        if key in TIMERS:
            suffixes = ("calls", "sum_us", "max_us")
        if len(values) != len(suffixes) or min(values) < 0:
            raise ValueError("bad counters for " + key)
        if key in TIMERS and not values[2] <= values[1] <= values[0] * values[2]:
            raise ValueError("invalid duration for " + key)
        if key in ("pool", "vma") and values[0] > values[1]:
            raise ValueError("invalid memory for " + key)
        row.update({key + "_" + k: v for k, v in zip(suffixes, values)})
    # Older logs predate the fast path. These hits are already included in pl_hit.
    row["pl_fast"] = int(fields.pop("fast", "0"))
    if not 0 <= row["pl_fast"] <= row["pl_hit"]:
        raise ValueError("invalid recent pipeline hits")
    if tag == TAG2:
        row["last_frame"] = int(fields.pop("last"))
        values = list(map(int, fields.pop("upload").split(",")))
        if (len(values) != len(UPLOAD) or min(values) < 0 or row["last_frame"] < 0
                or values[2] > values[1] or values[2] > values[3] or values[3] > values[4]
                or values[5] + values[6] > values[0]):
            raise ValueError("invalid upload counters")
        row.update({"upload_" + key: value for key, value in zip(UPLOAD, values)})
        if "pending" in fields:
            pending = int(fields.pop("pending"))
            if not 0 <= pending <= row["upload_capacity"]:
                raise ValueError("invalid pending upload span")
            row["upload_pending"] = pending
    raw = fields.pop("frames")
    frames = [] if raw == "-" else list(map(int, raw.split(",")))
    if fields or len(frames) != row["n"] or len(frames) > 240 or any(t < 0 for t in frames):
        raise ValueError("incomplete or invalid frame list")
    row["frames"] = frames
    return row


def parse(lines, allow_partial=False):
    rows = []
    truncated = False
    for line_no, line in enumerate(lines, 1):
        if truncated:
            raise ValueError(f"line {line_no}: data after incomplete record")
        if TAG not in line and TAG2 not in line:
            continue
        try:
            row = unpack(line)
        except (KeyError, ValueError) as exc:
            # File iteration can yield one unfinished record when the process stopped
            # before its final flush. Never skip corrupt records inside a session.
            if allow_partial and not line.endswith("\n") and rows and not rows[-1]["end"]:
                truncated = True
                continue
            raise ValueError(f"line {line_no}: {exc}") from exc
        if row["seq"] != len(rows) or (rows and (rows[-1]["end"] or row["us"] < rows[-1]["us"])):
            raise ValueError(f"line {line_no}: missing, reordered or mixed sessions")
        if rows and ("last_frame" in row) != ("last_frame" in rows[0]):
            raise ValueError("mixed PerfLab versions")
        if rows and ("upload_pending" in row) != ("upload_pending" in rows[0]):
            raise ValueError("inconsistent upload instrumentation")
        rows.append(row)
    if not rows:
        raise ValueError("no PerfLab records")
    return rows


def long_frames(lines):
    for line in lines:
        if LONG_FRAME not in line:
            continue
        tokens = line.split(LONG_FRAME, 1)[1].split()
        fields = dict(token.split("=", 1) for token in tokens)
        if len(fields) != len(tokens):
            raise ValueError("duplicate frame field")
        event = {key: int(fields.pop(key)) for key in FRAME_KEYS}
        event["prev2_us"], event["prev1_us"] = map(int, fields.pop("prev").split(","))
        event["io_calls"], event["io_us"], event["io_peak_us"] = map(int, fields.pop("io").split(","))
        if (fields or event["gap"] not in (0, 1) or event["paused"] not in (0, 1)
                # Native threshold uses ns. A 100000001 ns frame logs 100000 us.
                or event["us"] < 100000 or not 0 <= event["io_peak_us"] <= event["io_us"]):
            raise ValueError("invalid long frame")
        yield event


def frame_stats(frames):
    samples = sorted(frames)
    result = {"intervals": len(samples)}
    for p in (50, 95, 99, 100):
        result[f"p{p}_us"] = samples[math.ceil(p * len(samples) / 100) - 1] if samples else None
    for limit in THRESHOLDS:
        result[f"over_{limit}_us"] = sum(t > limit for t in samples)
    return result


def summarize(rows):
    result = {"windows": len(rows), "elapsed_us": rows[-1]["us"],
              "finished": bool(rows[-1]["end"]), "dropped": sum(r["drop"] for r in rows)}
    result.update(frame_stats(t for r in rows for t in r["frames"]))
    for k in MEMORY:
        result[k + "_peak_bytes"] = max((r[k] for r in rows if r[k] >= 0), default=None)
    for k in TIMERS:
        for suffix in ("_calls", "_sum_us", "_max_us"):
            result[k + suffix] = (max if suffix == "_max_us" else sum)(r[k + suffix] for r in rows)
    for k in ("fs", "pl"):
        hits = sum(r[k + "_hit"] for r in rows)
        misses = sum(r[k + "_miss"] for r in rows)
        result[k + "_hit"] = hits
        result[k + "_miss"] = misses
        result[k + "_hit_pct"] = round(hits * 100 / (hits + misses), 3) if hits + misses else None
    result["pl_fast"] = sum(r["pl_fast"] for r in rows)
    requests = result["pl_hit"] + result["pl_miss"]
    result["pl_fast_pct"] = round(result["pl_fast"] * 100 / requests, 3) if requests else None
    if "last_frame" in rows[0]:
        for name in UPLOAD:
            key = "upload_" + name
            reduce = max if name in ("max", "end", "capacity") else sum
            result[key] = reduce(r[key] for r in rows)
        if all("upload_pending" in r for r in rows):
            result["upload_pending"] = max(r["upload_pending"] for r in rows)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--partial", action="store_true",
                        help="allow a missing final window or dropped intervals for diagnosis")
    args = parser.parse_args()
    datasets = {}
    for path in args.logs:
        if path.stem in datasets:
            parser.error("use distinct log names")
        try:
            with path.open(encoding="utf-8", errors="replace") as source:
                rows = parse(source, args.partial)
                source.seek(0)
                events = list(long_frames(source))
        except (OSError, ValueError, KeyError) as exc:
            parser.error(f"{path}: {exc}")
        summary = summarize(rows)
        if not args.partial and (not summary["finished"] or summary["dropped"] or not summary["intervals"]):
            parser.error(f"{path}: incomplete run, inspect with --partial")
        if "last_frame" in rows[0]:
            summary["long_frame_events"] = len(events)
            summary["paused_events"] = sum(e["paused"] for e in events)
        datasets[path.stem] = rows, summary, events
    args.out.mkdir(exist_ok=True, parents=True)
    for name, (rows, summary, events) in datasets.items():
        if "last_frame" in rows[0]:
            with (args.out / (name + "-long.csv")).open("w", newline="", encoding="utf-8") as output:
                keys = (*FRAME_KEYS, "prev2_us", "prev1_us", "io_calls", "io_us", "io_peak_us")
                writer = csv.DictWriter(output, fieldnames=keys)
                writer.writeheader()
                writer.writerows(events)
        print(name, json.dumps(summary))
        with (args.out / (name + ".csv")).open("w", newline="", encoding="utf-8") as output:
            for row in rows:
                data = dict(row)
                frames = data.pop("frames")
                data.update(frame_stats(frames))
                data["intervals_us"] = " ".join(map(str, frames))
                if row["seq"] == 0:
                    writer = csv.DictWriter(output, fieldnames=data)
                    writer.writeheader()
                writer.writerow(data)
    (args.out / "summary.json").write_text(
        json.dumps({name: pair[1] for name, pair in datasets.items()}, indent=2) + "\n",
        encoding="utf-8")


if __name__ == "__main__":
    main()
