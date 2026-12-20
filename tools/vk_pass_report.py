#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarize NXEMU_VK_PASS_CSV files for repeated runs of one replay.

Use --gpu-time and a fresh CSV path per process. NXEMU_VK_PASS_DETAIL=1
also timestamps copies and dispatches. Keep the two modes separate. Times are
intervals between markers, including dependencies and instrumentation overhead.
The final frame marker closes the preceding frame. Ignore the open tail.
"""
import argparse
import csv
from collections import Counter, defaultdict
from pathlib import Path
from statistics import median


def category(row, threshold):
    if row["marker"] == 1:
        return "submission start + uploads"
    if row["width"]:
        size = f'{row["width"]}x{row["height"]}'
        if row["draws"] == 0:
            count = "no draw"
        elif row["draws"] == 1:
            count = "single"
        else:
            count = "large" if row["draws"] >= threshold else "small"
        return f"render {size} {count}"
    if row["download_width"]:
        return f'download {row["download_width"]}x{row["download_height"]}'
    if row["dispatches"]:
        return "compute + copies" if row["copies"] else "compute"
    if row["copies"]:
        return "transfer " + row["transfer"]
    return "other intervals"


def summarize(path, warmup, threshold):
    totals = defaultdict(Counter)
    current = defaultdict(Counter)
    last_frame = last_tick = last_marker = 0
    fields = ("ns", "draws", "pipelines", "descriptors", "dynamic", "dispatches",
              "copies", "barriers", "all_dest", "queries")
    with path.open(newline="") as stream:
        for record in csv.DictReader(stream):
            row = {k: v if k == "transfer" else int(v) for k, v in record.items()}
            frame, tick, marker = row["frame"], row["tick"], row["marker"]
            if frame < last_frame or (frame > warmup and frame > last_frame + 1):
                raise ValueError(f"{path}: missing or unordered frame near {frame}")
            if frame >= warmup and last_tick:
                if tick == last_tick:
                    valid = marker == last_marker + 1
                else:
                    valid = tick == last_tick + 1 and marker == 1
                if not valid:
                    raise ValueError(f"{path}: missing interval near submission {tick}")
            last_tick, last_marker = tick, marker
            if frame != last_frame:
                if last_frame >= warmup:
                    for key, counts in current.items():
                        totals[key].update(counts)
                last_frame = frame
                current = defaultdict(Counter)
            if frame < warmup:
                continue
            counts = {field: row[field] for field in fields}
            counts["segments"] = 1
            current[category(row, threshold)].update(counts)
            current["total"].update(counts)
    frames = last_frame - warmup
    if frames <= 0:
        raise ValueError(f"{path}: no complete frames after warmup")
    return frames, {name: {k: v / frames for k, v in counts.items()}
                    for name, counts in totals.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", type=Path, nargs="+")
    parser.add_argument("--warmup", type=int, default=20)
    parser.add_argument("--large", type=int, default=64, help="draw calls per large pass")
    args = parser.parse_args()
    if args.warmup < 0 or args.large < 2:
        parser.error("invalid warmup or draw threshold")
    runs = [summarize(path, args.warmup, args.large) for path in args.paths]
    frames = {n for n, _ in runs}
    if len(frames) != 1:
        parser.error("different frame counts across runs")
    names = {name for _, groups in runs for name in groups}

    def metric(name, key):
        return median(groups.get(name, {}).get(key, 0) for _, groups in runs)

    print(f"{len(runs)} run(s), {frames.pop()} frames each, median of per-run averages")
    keys = ("segments", "draws", "pipelines", "descriptors", "dynamic", "dispatches",
            "copies", "barriers", "all_dest", "queries")
    print(f"{'interval':30} {'us/frame':>10} " + " ".join(f"{k:>11}" for k in keys))
    for name in sorted(names, key=lambda x: (-metric(x, "ns"), x)):
        values = " ".join(f"{metric(name, key):11.1f}" for key in keys)
        print(f"{name:30} {metric(name, 'ns') / 1000:10.2f} {values}")


if __name__ == "__main__":
    main()
