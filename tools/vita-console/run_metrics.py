"""Pure console-run metrics for tools/vita-console/run.py: no console, network or lock.

- frames.tsv reading (read_frames_tsv), the measurement window (parse_window_spec, the log's frames=FIRST-LAST
  marker) and its coverage check, the per-run work_ms/fps/stall/stutter figures and phase timings
  (parse_run_metrics, format_phases_line);
- the A/B side: per-host ABBA schedules (build_ab_schedules) and the within-device comparison and its report
  (summarize_ab, format_ab_summary).

run.py re-exports every name here, so `run.<name>` keeps working for callers and tests.
"""

import csv
import re
import sys
from pathlib import Path

_TOOLS = str(Path(__file__).resolve().parent.parent)
if _TOOLS not in sys.path:
    sys.path.insert(0, _TOOLS)
import frames as frames_tsv  # noqa: E402  (tools/frames.py: the stutter figures)

DEFAULT_WINDOW_MARKER = r"\bframes=(\d+)-(\d+)\b"
DEFAULT_STALL_MS = 50.0

# ---- per-run frames.tsv and phase timing analysis ----

def _quantile(values, q):
    if not values:
        return 0.0
    v = sorted(values)
    return v[int(q * (len(v) - 1) + 0.5)]


def parse_window_spec(spec):
    m = re.fullmatch(r"\s*(\d+)\s*-\s*(\d+)\s*", spec or "")
    if not m:
        raise ValueError(f"invalid --window {spec!r}: expected FIRST-LAST (e.g. 510-1000)")
    lo, hi = int(m.group(1)), int(m.group(2))
    if lo > hi:
        raise ValueError(f"invalid --window {spec!r}: start {lo} > end {hi}")
    return lo, hi


def read_frames_tsv(path):
    """Reads frames.tsv as a list of float dicts (skipping a truncated last row on crash, matching tools/frames.py)."""
    rows = []
    skipped = 0
    with open(path, newline="", encoding="utf-8") as f:
        reader = csv.reader(f, delimiter="\t")
        header = next(reader, None)
        if not header or header == [""]:
            return rows, skipped
        for values in reader:
            if not values:
                continue
            if len(values) != len(header):
                skipped += 1
                continue
            try:
                rows.append({k: float(v) for k, v in zip(header, values)})
            except ValueError:
                skipped += 1
    return rows, skipped


def _format_frame_ranges(frames, max_ranges=6):
    """Formats sorted integer frame indices as compact ranges (e.g. '31-39', '12, 15-18')."""
    if not frames:
        return ""
    ranges = []
    start = prev = frames[0]
    for f in frames[1:]:
        if f == prev + 1:
            prev = f
        else:
            ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
            start = prev = f
    ranges.append(f"{start}" if start == prev else f"{start}-{prev}")
    if len(ranges) > max_ranges:
        return ", ".join(ranges[:max_ranges]) + f", ... (+{len(ranges) - max_ranges} more)"
    return ", ".join(ranges)


def parse_run_metrics(dest, window=None, window_marker=DEFAULT_WINDOW_MARKER, stall_ms=DEFAULT_STALL_MS,
                      lock_wait_s=0.0, deploy_s=0.0, verify_s=0.0, wall_s=0.0, fetch_s=0.0):
    """Extracts per-run frames.tsv stats (p50/p90/p99/max work_ms, fps, stalls), validates full coverage of the
    requested [lo, hi] measurement window, and computes phase timings."""
    dest = Path(dest)
    log_path = dest / "radical.log"
    log_text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.is_file() else ""
    tsv_path = dest / "frames.tsv"
    has_tsv = tsv_path.is_file()
    rows, skipped = read_frames_tsv(tsv_path) if has_tsv else ([], 0)

    lo = hi = None
    window_source = "none"
    if window is not None:
        lo, hi = window if isinstance(window, tuple) else parse_window_spec(window)
        window_source = "arg"
    elif window_marker:
        matches = list(re.finditer(window_marker, log_text))
        if matches:
            lo, hi = int(matches[-1].group(1)), int(matches[-1].group(2))
            window_source = "log"
    if lo is None and rows:
        last_f = int(rows[-1]["frame"])
        lo = 10 if last_f >= 10 else int(rows[0]["frame"])
        hi = last_f
        window_source = "default"

    # Boot to frame 0 end (on-device process start -> frame 0 end)
    m_boot = re.search(r"start-up: frame 0 ended ([0-9]+) ms after the process started", log_text)
    boot_to_frame0_s = int(m_boot.group(1)) / 1000.0 if m_boot else None
    if boot_to_frame0_s is None and rows and int(rows[0]["frame"]) == 0:
        boot_to_frame0_s = (rows[0]["work_ms"] + rows[0].get("host_ms", 0.0)) / 1000.0

    m_done = re.search(r"done in ([0-9.]+) s, exit code", log_text)
    app_done_s = float(m_done.group(1)) if m_done else None

    sel = [r for r in rows if lo is not None and lo <= r["frame"] <= hi]
    work = [r["work_ms"] for r in sel]
    scene_warp_s = (
        sum(r["work_ms"] + r.get("host_ms", 0.0) for r in rows if lo is not None and 1 <= r["frame"] < lo) / 1000.0
        if rows and lo is not None else 0.0
    )
    measurement_window_s = (
        sum(r["work_ms"] + r.get("host_ms", 0.0) for r in sel) / 1000.0
        if sel else 0.0
    )
    fps = (len(sel) / measurement_window_s) if measurement_window_s > 0 else 0.0
    stalls = sum(1 for w in work if w > stall_ms)
    stalls_100 = sum(1 for w in work if w > 100.0)
    watchdog = (dest / "stall.txt").is_file()

    # Validate full contiguous coverage of [lo, hi] so missing or truncated windows never silently produce deltas.
    requested_window = f"{lo}-{hi}" if lo is not None else ""
    window_expected = (hi - lo + 1) if lo is not None else 0
    if not has_tsv:
        window_complete = False
        missing_frame_count = window_expected
        missing_frames = requested_window
        window_error = "frames.tsv is missing"
    elif not rows or lo is None:
        window_complete = False
        missing_frame_count = window_expected
        missing_frames = requested_window
        window_error = "frames.tsv has no valid frame rows"
    else:
        present = {int(r["frame"]) for r in sel}
        missing = [f for f in range(lo, hi + 1) if f not in present]
        missing_frame_count = len(missing)
        missing_frames = _format_frame_ranges(missing)
        if missing:
            window_complete = False
            window_error = (
                f"incomplete measurement window {lo}-{hi}: got {len(present)}/{window_expected} frames "
                f"(missing {missing_frames})"
            )
        elif measurement_window_s <= 0.0:
            window_complete = False
            window_error = f"measurement window {lo}-{hi} has zero total duration"
        else:
            window_complete = True
            window_error = None

    return {
        "frames_range": f"{int(sel[0]['frame'])}-{int(sel[-1]['frame'])}" if sel else requested_window,
        "window_requested": requested_window,
        "window_expected": window_expected,
        "window_complete": window_complete,
        "missing_frame_count": missing_frame_count,
        "missing_frames": missing_frames,
        "window_error": window_error,
        "window_source": window_source,
        "frame_count": len(sel),
        "skipped_rows": skipped,
        "work_p50": _quantile(work, 0.50),
        "work_p90": _quantile(work, 0.90),
        "work_p99": _quantile(work, 0.99),
        "work_mean": (sum(work) / len(work)) if work else 0.0,
        "work_max": max(work) if work else 0.0,
        "fps": fps,
        "stutter": frames_tsv.stutter(sel, frames_tsv.run_shots(tsv_path)),
        "stall_ms": stall_ms,
        "stalls": stalls,
        "stalls_100ms": stalls_100,
        "watchdog_stalls": watchdog,
        "phases": {
            "lock_wait_s": round(lock_wait_s, 3),
            "deploy_s": round(deploy_s, 3),
            "verify_s": round(verify_s, 3),
            "boot_to_frame0_s": round(boot_to_frame0_s, 3) if boot_to_frame0_s is not None else None,
            "scene_warp_s": round(scene_warp_s, 3),
            "measurement_window_s": round(measurement_window_s, 3),
            "app_done_s": round(app_done_s, 3) if app_done_s is not None else None,
            "wall_s": round(wall_s, 3),
            "fetch_s": round(fetch_s, 3),
        },
    }


def format_phases_line(phases):
    boot = f"{phases['boot_to_frame0_s']:.1f}s" if phases.get("boot_to_frame0_s") is not None else "n/a"
    return (
        f"lock {phases.get('lock_wait_s', 0.0):.1f}s | deploy {phases.get('deploy_s', 0.0):.1f}s"
        f" | verify {phases.get('verify_s', 0.0):.1f}s | boot {boot}"
        f" | warp {phases.get('scene_warp_s', 0.0):.1f}s | window {phases.get('measurement_window_s', 0.0):.1f}s"
        f" | wall {phases.get('wall_s', 0.0):.1f}s"
    )


# ---- A/B scheduling and per-device comparison ----

def _invert_schedule(seq):
    return ["B" if s == "A" else "A" for s in seq]


def _balanced_abba(pairs, start_b=False):
    seq = []
    for i in range(pairs):
        pair = ["B", "A"] if ((i % 2 == 1) ^ start_b) else ["A", "B"]
        seq.extend(pair)
    return seq


def build_ab_schedules(hosts, order="auto", pairs=2):
    """Builds per-host state schedules.
    - order='auto':
        * 1 host: balanced ABBA of length 2*pairs (default pairs=2 -> ['A','B','B','A'])
        * 2+ hosts: split `pairs` across hosts (at least 1 pair per host so each compares against itself),
          alternating start state (e.g. 2 hosts, pairs=2 -> host 0: ['A','B'], host 1: ['B','A']).
    - explicit order (e.g. 'abba', 'ab', 'A,B,B,A'):
        * host 0 runs as given, odd-indexed hosts run inverted (A <-> B) to balance order drift."""
    if not hosts:
        raise ValueError("build_ab_schedules requires at least one host")
    if pairs < 1:
        raise ValueError("--pairs must be >= 1")
    norm = (order or "auto").strip().lower()
    if norm == "auto":
        n = len(hosts)
        if n == 1:
            return {hosts[0]: _balanced_abba(pairs, start_b=False)}
        out = {}
        base, rem = divmod(max(pairs, n), n)
        for idx, h in enumerate(hosts):
            hp = base + (1 if idx < rem else 0)
            out[h] = _balanced_abba(hp, start_b=(idx % 2 == 1))
        return out

    tokens = [t.strip().upper() for t in re.split(r"[\s,]+", norm) if t.strip()]
    if len(tokens) == 1 and re.fullmatch(r"[AB]+", tokens[0]):
        seq = list(tokens[0])
    elif tokens and all(t in ("A", "B") for t in tokens):
        seq = tokens
    else:
        raise ValueError(f"invalid --order {order!r}: use auto, abba, baab, ab, ba, or comma-separated A/B")
    if "A" not in seq or "B" not in seq:
        raise ValueError(f"--order {order!r} must include both A and B")
    return {h: (list(seq) if idx % 2 == 0 else _invert_schedule(seq)) for idx, h in enumerate(hosts)}


def _mean(vals):
    return sum(vals) / len(vals) if vals else 0.0


def _pct_delta(a, b):
    return ((b - a) / a * 100.0) if a else 0.0


def _run_valid_for_ab(r):
    if r.get("rc") != 0:
        return False
    m = r.get("metrics")
    if not isinstance(m, dict):
        return False
    if not m.get("window_complete", True):
        return False
    if m.get("frame_count", 0) <= 0:
        return False
    return True


def _agg_stutter(sts):
    """The A/B state's stutter figures over its runs: the mean dropped frames a minute and 1% low, the longest frame
    interval and picture on screen. Empty when a run has none (a record from before frames_tsv.stutter)."""
    if not sts or any(not st for st in sts):
        return {}
    shown = [st["shown_max_ms"] for st in sts if st.get("shown_max_ms") is not None]
    return {
        "dropped_per_min": _mean([st["dropped_per_min"] for st in sts]),
        "dropped_source": sts[0]["dropped_source"],
        "low1_fps": _mean([st["low1_fps"] for st in sts]),
        "frame_max": max(st["frame_max"] for st in sts),
        "shown_max_ms": max(shown) if shown else None,
    }


def _sub_or_none(b, a):
    return None if a is None or b is None else b - a


def _stutter_cells(s):
    if s.get("dropped_per_min") is None:
        return ""
    shown = f", on screen max {s['shown_max_ms']:.1f}ms" if s.get("shown_max_ms") is not None else ""
    return (f" dropped={s['dropped_per_min']:.1f}/min ({s['dropped_source']}) 1%low={s['low1_fps']:.1f}fps"
            f" frame max {s['frame_max']:.1f}ms{shown}")


def summarize_ab(device_results, label_a="A", label_b="B", wall_total_s=0.0):
    """Compares each device ONLY against itself, excluding failed or incomplete-window runs, then combines
    within-device deltas across devices."""
    per_device = []
    for dev in device_results:
        host = dev["host"]
        runs = dev.get("runs", [])
        ok_runs = [r for r in runs if _run_valid_for_ab(r)]
        a_runs = [r for r in ok_runs if r["state"] == "A"]
        b_runs = [r for r in ok_runs if r["state"] == "B"]

        def agg(items):
            if not items:
                return None
            ms = [r["metrics"] for r in items]
            return {
                "n": len(items),
                "work_p50": _mean([m["work_p50"] for m in ms]),
                "work_p90": _mean([m["work_p90"] for m in ms]),
                "work_p99": _mean([m["work_p99"] for m in ms]),
                "work_max": max(m["work_max"] for m in ms),
                "fps": _mean([m["fps"] for m in ms]),
                "stalls_mean": _mean([m["stalls"] for m in ms]),
                "stalls_total": sum(m["stalls"] for m in ms),
                "p50_runs": [m["work_p50"] for m in ms],
                "fps_runs": [m["fps"] for m in ms],
                **_agg_stutter([m.get("stutter") for m in ms]),
            }

        sa, sb = agg(a_runs), agg(b_runs)
        delta = None
        pairs_weight = min(len(a_runs), len(b_runs))
        if sa and sb:
            delta = {
                "pairs": pairs_weight,
                "work_p50_ms": sb["work_p50"] - sa["work_p50"],
                "work_p50_pct": _pct_delta(sa["work_p50"], sb["work_p50"]),
                "work_p90_ms": sb["work_p90"] - sa["work_p90"],
                "work_p90_pct": _pct_delta(sa["work_p90"], sb["work_p90"]),
                "fps": sb["fps"] - sa["fps"],
                "fps_pct": _pct_delta(sa["fps"], sb["fps"]),
                "stalls": sb["stalls_mean"] - sa["stalls_mean"],
                "dropped_per_min": _sub_or_none(sb.get("dropped_per_min"), sa.get("dropped_per_min")),
                "low1_fps": _sub_or_none(sb.get("low1_fps"), sa.get("low1_fps")),
            }
        device_time_s = dev.get("device_time_s")
        if device_time_s is None:
            dep_s = (dev.get("deploy") or {}).get("elapsed_s", 0.0)
            ver_s = (dev.get("integrity") or {}).get("verify_s", 0.0)
            device_time_s = dep_s + ver_s + sum(
                ((r.get("metrics") or {}).get("phases", {}).get("wall_s", 0.0)
                 + (r.get("metrics") or {}).get("phases", {}).get("fetch_s", 0.0))
                for r in runs
            )
        per_device.append({
            "host": host,
            "deploy": dev.get("deploy"),
            "integrity": dev.get("integrity"),
            "lock_wait_s": dev.get("lock_wait_s", 0.0),
            "device_time_s": round(device_time_s, 3),
            "aborted": bool(dev.get("aborted")),
            "runs": runs,
            "A": sa,
            "B": sb,
            "delta": delta,
        })

    deltas = [d["delta"] for d in per_device if d["delta"] and d["delta"]["pairs"] > 0]
    combined = None
    if deltas:
        total_w = sum(d["pairs"] for d in deltas)
        combined = {
            "devices": len(deltas),
            "pairs": total_w,
            "work_p50_ms": sum(d["work_p50_ms"] * d["pairs"] for d in deltas) / total_w,
            "work_p50_pct": sum(d["work_p50_pct"] * d["pairs"] for d in deltas) / total_w,
            "work_p90_ms": sum(d["work_p90_ms"] * d["pairs"] for d in deltas) / total_w,
            "work_p90_pct": sum(d["work_p90_pct"] * d["pairs"] for d in deltas) / total_w,
            "fps": sum(d["fps"] * d["pairs"] for d in deltas) / total_w,
            "fps_pct": sum(d["fps_pct"] * d["pairs"] for d in deltas) / total_w,
            "stalls": sum(d["stalls"] * d["pairs"] for d in deltas) / total_w,
        }

    total_device_s = sum(d["device_time_s"] for d in per_device)
    all_ok = bool(per_device) and all(
        (not d.get("aborted")) and d["runs"] and all(_run_valid_for_ab(r) for r in d["runs"])
        and d["delta"] is not None
        for d in per_device
    )
    return {
        "label_a": label_a,
        "label_b": label_b,
        "all_passed": all_ok,
        "wall_total_s": round(wall_total_s, 3),
        "device_total_s": round(total_device_s, 3),
        "per_device": per_device,
        "combined_delta": combined,
    }


def format_ab_summary(summary):
    la, lb = summary["label_a"], summary["label_b"]
    lines = ["=== Vita Console A/B Summary ==="]
    for dev in summary["per_device"]:
        host = dev["host"]
        dep = dev.get("deploy") or {}
        integ = dev.get("integrity") or {}
        lines.append(
            f"\nDevice {host}: deploy={dep.get('method', '?')} ({dep.get('elapsed_s', 0.0):.1f}s: {dep.get('reason', '')})"
            f", lock_wait={dev.get('lock_wait_s', 0.0):.1f}s, device_time={dev.get('device_time_s', 0.0):.1f}s"
        )
        if integ:
            lines.append(
                f"  verified: build={integ.get('build_id') or '-'} eboot={(integ.get('eboot_sha256') or '-')[:16]}"
                f" shader={(integ.get('shader_cache_sha256') or 'none')[:16]}"
                f" stage={(integ.get('stage_digest') or 'none')[:16]}"
                f" subst={(integ.get('texture_subst_sha256') or 'none')[:16]}"
            )
        lines.append("  runs:")
        for r in dev["runs"]:
            m = r.get("metrics")
            st_lbl = la if r["state"] == "A" else lb
            valid = _run_valid_for_ab(r)
            why = r.get("why") or (m.get("window_error") if isinstance(m, dict) else None)
            status = "PASS" if valid else f"FAIL({why or r['rc']})"
            if not isinstance(m, dict):
                lines.append(f"    #{r['index']} [{r['state']}:{st_lbl}] {status}")
                continue
            p = m["phases"]
            boot = f"{p['boot_to_frame0_s']:.1f}s" if p.get("boot_to_frame0_s") is not None else "n/a"
            miss = f" MISSING={m['missing_frames']}" if m.get("missing_frame_count") else ""
            lines.append(
                f"    #{r['index']} [{r['state']}:{st_lbl}] {status} frames={m['frames_range']} (n={m['frame_count']}{miss})"
                f" p50={m['work_p50']:.2f}ms p90={m['work_p90']:.2f}ms fps={m['fps']:.2f}"
                f" stalls(>{m['stall_ms']:.0f}ms)={m['stalls']} (max {m['work_max']:.1f}ms)"
            )
            if m.get("stutter"):
                lines.append(f"        stutter: {frames_tsv.stutter_text(m['stutter'])}")
            lines.append(
                f"        phases: lock={p['lock_wait_s']:.1f}s deploy={p['deploy_s']:.1f}s"
                f" verify={p['verify_s']:.1f}s boot={boot} warp={p['scene_warp_s']:.1f}s"
                f" window={p['measurement_window_s']:.1f}s wall={p['wall_s']:.1f}s fetch={p['fetch_s']:.1f}s"
            )
        sa, sb, d = dev["A"], dev["B"], dev["delta"]
        if sa:
            lines.append(
                f"  State A ({la}, n={sa['n']}): p50={sa['work_p50']:.2f}ms p90={sa['work_p90']:.2f}ms"
                f" fps={sa['fps']:.2f} stalls={sa['stalls_mean']:.1f}/run ({sa['stalls_total']} total, max {sa['work_max']:.1f}ms)"
                + _stutter_cells(sa)
            )
        if sb:
            lines.append(
                f"  State B ({lb}, n={sb['n']}): p50={sb['work_p50']:.2f}ms p90={sb['work_p90']:.2f}ms"
                f" fps={sb['fps']:.2f} stalls={sb['stalls_mean']:.1f}/run ({sb['stalls_total']} total, max {sb['work_max']:.1f}ms)"
                + _stutter_cells(sb)
            )
        if d:
            lines.append(
                f"  Within-device delta ({lb} - {la} on {host}):"
                f" p50 {d['work_p50_ms']:+.2f}ms ({d['work_p50_pct']:+.2f}%),"
                f" p90 {d['work_p90_ms']:+.2f}ms ({d['work_p90_pct']:+.2f}%),"
                f" fps {d['fps']:+.2f} ({d['fps_pct']:+.2f}%),"
                f" stalls {d['stalls']:+.1f}/run"
                + (f", dropped {d['dropped_per_min']:+.1f}/min, 1% low {d['low1_fps']:+.1f} fps"
                   if d.get("dropped_per_min") is not None else "")
            )

    comb = summary.get("combined_delta")
    if comb and len(summary["per_device"]) > 1:
        lines.append(
            f"\nCombined within-device delta ({lb} - {la}, {comb['devices']} consoles, {comb['pairs']} balanced pairs):"
            f" p50 {comb['work_p50_ms']:+.2f}ms ({comb['work_p50_pct']:+.2f}%),"
            f" p90 {comb['work_p90_ms']:+.2f}ms ({comb['work_p90_pct']:+.2f}%),"
            f" fps {comb['fps']:+.2f} ({comb['fps_pct']:+.2f}%),"
            f" stalls {comb['stalls']:+.1f}/run"
        )
    lines.append(
        f"\nTotal wall: {summary['wall_total_s']:.1f} s | Total device time: {summary['device_total_s']:.1f} s"
        f" | Status: {'PASS' if summary['all_passed'] else 'FAIL'}"
    )
    return "\n".join(lines)
