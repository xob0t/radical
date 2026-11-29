#!/usr/bin/env python3
"""Compares two sets of level runs made by run_levels.py (same levels, same script, two builds):
the screenshots byte for byte, and the performance figures the logs carry.

  python -I tools/coverage/compare_runs.py work/cov-before work/cov-after [--levels 0,7,10,15]

For each level folder present in both: how many screenshots (render/*.png) are byte-identical,
and which differ or are missing; then a table of figures, before -> after:
  start-up   ms from process start to the end of frames 0 and 100 ("stats start-up" lines)
  work       the level's frame CPU p50 / p99 (result.json, from the 300-frame windows)
  private    peak private bytes during the level (result.json)
  mesh heap  the last mem line's Mesh objects plus mesh blobs, with heap overhead (MiB)
  draws      device draws per frame, averaged over the level's windows, and their maximum
  batches    batched draws per frame (when the log has them)
  buffers    device buffers alive at the end (vertex + index)
Exit code 1 if any screenshot differs or is missing on one side.
"""

import argparse
import json
import re
import sys
from pathlib import Path

DRAW_RE = re.compile(r"^I stats\s+frames (\d+)-(\d+): per frame DrawMesh ([\d.]+) \(max (\d+)\), DrawMeshNow ([\d.]+), "
                     r"device draws ([\d.]+) \(max (\d+)\)(?:, batches ([\d.]+) of ([\d.]+) draws)?")
START_RE = re.compile(r"^I stats\s+start-up: frame (\d+) ended (\d+) ms")
MESH_RE = re.compile(r"Mesh objects [\d.]+ MiB native \(\d+ heap blocks, ([\d.]+) MiB with heap overhead\)"
                     r"(?:, mesh blobs \d+ \(\d+ uploaded\), ([\d.]+) MiB with heap overhead)?")
BUF_RE = re.compile(r"device buffers (\d+) vertex \+ (\d+) index")


def figures(d):
    res = json.loads((d / "result.json").read_text()) if (d / "result.json").exists() else {}
    log = (d / "run" / "radical.log").read_text(encoding="utf-8", errors="replace")
    start, end = res.get("level_start", 0), res.get("level_end", 1 << 30)
    f = {"work": (res.get("work_p50"), res.get("work_p99")), "private": res.get("private_max_mib")}
    draws, dmax, batches = [], 0, []
    last_mem = None
    for line in log.splitlines():
        m = START_RE.match(line)
        if m:
            f["start" + m.group(1)] = int(m.group(2))
        m = DRAW_RE.match(line)
        if m and int(m.group(1)) >= start and int(m.group(2)) <= end:
            draws.append(float(m.group(6)))
            dmax = max(dmax, int(m.group(7)))
            if m.group(8):
                batches.append(float(m.group(8)))
        if line.startswith("I mem"):
            last_mem = line
    f["draws"] = (round(sum(draws) / len(draws), 1) if draws else None, dmax)
    f["batches"] = round(sum(batches) / len(batches), 1) if batches else None
    if last_mem:
        m = MESH_RE.search(last_mem)
        if m:
            f["mesh"] = round(float(m.group(1)) + float(m.group(2) or 0), 2)
        m = BUF_RE.search(last_mem)
        if m:
            f["buffers"] = f"{m.group(1)} + {m.group(2)}"
    return f


def compare_shots(a, b):
    sa = {p.name: p for p in (a / "render").glob("*.png")}
    sb = {p.name: p for p in (b / "render").glob("*.png")}
    same = [n for n in sa if n in sb and sa[n].read_bytes() == sb[n].read_bytes()]
    diff = sorted(n for n in sa if n in sb and n not in same)
    missing = sorted(set(sa) ^ set(sb))
    return len(same), diff, missing


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("before", type=Path)
    ap.add_argument("after", type=Path)
    ap.add_argument("--levels", default=None, help="Level Training positions (default: every level in both)")
    args = ap.parse_args()
    dirs = sorted(p.name for p in args.before.iterdir() if p.is_dir() and (args.after / p.name / "run").exists()
                  and (p / "run").exists() and p.name != "save")
    if args.levels:
        want = {int(x) for x in args.levels.split(",")}
        dirs = [d for d in dirs if int(d.split("-")[0]) in want]
    bad = False
    rows = []
    for d in dirs:
        a, b = args.before / d, args.after / d
        n, diff, missing = compare_shots(a, b)
        status = f"{n} identical" + (f", {len(diff)} DIFFER: {', '.join(diff[:6])}" if diff else "") + \
                 (f", {len(missing)} on one side only" if missing else "")
        print(f"{d}: screenshots {status}")
        bad |= bool(diff or missing or n == 0)
        fa, fb = figures(a), figures(b)

        def pair(key, fmt=str):
            va, vb = fa.get(key), fb.get(key)
            return f"{fmt(va)} -> {fmt(vb)}"

        rows.append(f"| {d} | {pair('start0')} | {pair('start100')} | {pair('work', lambda w: f'{w[0]} / {w[1]}' if w else '?')} | "
                    f"{pair('private')} | {pair('mesh')} | {pair('draws', lambda x: f'{x[0]} ({x[1]})' if x else '?')} | "
                    f"{pair('batches')} | {pair('buffers')} |")
    print()
    print("| Level | Frame 0 ends (ms) | Frame 100 ends (ms) | Work p50 / p99 (ms) | Private max (MiB) | Mesh heap (MiB) | "
          "Device draws / frame (max) | Batches / frame | Device buffers at end |")
    print("|---|---|---|---|---|---|---|---|---|")
    for r in rows:
        print(r)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
