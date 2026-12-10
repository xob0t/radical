"""Summarizes a run's per-frame record (frames.tsv, written beside the icall report by every host; player/stats.h).

    python -I -B tools/frames.py <frames.tsv> [first-last ...] [--markdown]

For each range of frames (default: the whole run from frame 10): what the player sees (stutter(): the frame interval's
p50, p99 and max, the 1% low in fps, frames over 33 and 50 ms, and the dropped frames, from the Vita's display flips or
estimated from the frame interval, in all and a minute), the frame work time (p50, p99, max; the texture
pack's end-of-frame trim is part of it, and trim_ms shows it alone), the texture pack's pages (resident at the end and
at most, drawn per frame, the frames that loaded pages, loads and load time per such frame; with loading ahead, the
loads read on the main thread and those of pages the worker prepared, the main thread's worst load time in a frame, the
worker's pages and time, and the pages it prepared that no draw took; with the split columns, where each thread's
time went: reading, SHA-256 and decoding, LZ4 and RGBA 4444's expansion), the GC collections when the host records
them (the Vita's gc_collections, gc_ms and gc_pause_ms: how many, the collector's own time and the time the world was
stopped, in all and the most in one frame; with gc_stops and gc_stop_max_ms, the stops and the longest one; with
gc_slice_ms, the player's frame slices for the incremental GC; with gc_alloc_kib, what managed code allocated, in all
and per frame p50 and max), audio when the record has its au_ columns (the play calls; the main thread's time in audio
icalls, in all and its worst frame; the clips read and the streams opened on the main thread and on the streamer
thread, and their time; the voices started and the longest delay from a Play to its first sample; the most voices
waiting for their data at a frame's end), and the peak of every other column the host added (the Vita's heaps: c_heap_used_mib,
gc_heap_mib, cdram_used_mib, ...; host_ms is the time those took, outside work_ms). Quantiles are nearest rank, as the
log's.

The record is written while the run goes, in flushed chunks (Radical's runtime/player/frame_record.h), so a run that
crashed leaves the frames up to its last chunk, and a row cut short at the end. A file with no header (empty), or a
header and no rows, is reported as such: exit 1 for no header, 0 with "no frames" for a header alone. A last row cut
short is left out, and said so.
"""

import argparse
import csv
import sys

sys.dont_write_bytecode = True


def quantile(values, q):
    if not values:
        return 0.0
    v = sorted(values)
    return v[int(q * (len(v) - 1) + 0.5)]


class NoHeader(Exception):
    pass


def read(path):
    """The rows as dicts of floats. Raises NoHeader for an empty file. A row with fewer or more values than the header,
    or one that isn't numbers, is skipped and counted (a crash can cut the last row short)."""
    with open(path, newline='', encoding='utf-8') as f:
        reader = csv.reader(f, delimiter='\t')
        header = next(reader, None)
        if not header or header == ['']:
            raise NoHeader(path)
        rows, skipped = [], 0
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
    read.skipped = skipped
    return rows


# tp_*_open_ms (since texture pack manifest format 7's change): opening a page's own file, checking it and closing it,
# 0 for pages in a container; tp_*_read_ms is the device's reads alone. Before, tp_*_read_ms included all of it.
# tp_worker_gated_ms: the worker's reads held back while the main thread read.
SPLIT = ('tp_main_open_ms', 'tp_main_read_ms', 'tp_main_hash_ms', 'tp_main_decode_ms', 'tp_worker_open_ms',
         'tp_worker_read_ms', 'tp_worker_hash_ms', 'tp_worker_decode_ms', 'tp_worker_gated_ms')


VBLANK_MS = 1000.0 / 59.94  # the PS Vita's display; a PC's is close enough for counting repeats
TOOLING_LAG = 3  # frames after a screenshot whose display figures it may still hold (the display queue's two, and one)


def tooling_frames(rows, shots=()):
    """Frames whose display figures test tooling made: a frame that spent time in it (excluded_ms, Radical's
    RADICAL_RENDER_SHOT read-back) or one of `shots` (for a record from before excluded_ms: the run's
    RADICAL_RENDER_SHOT frames), and the TOOLING_LAG frames after it, which the display queue's flips trail into."""
    marked = {int(r['frame']) for r in rows if r.get('excluded_ms', 0) > 0.5} | set(shots)
    return {f + k for f in marked for k in range(TOOLING_LAG + 1)}


def run_shots(tsv_path):
    """RADICAL_RENDER_SHOT's frames from the run.txt beside a console run's frames.tsv (empty when there is none)."""
    import os
    import re
    p = os.path.join(os.path.dirname(os.path.abspath(tsv_path)), 'run.txt')
    try:
        with open(p, encoding='utf-8') as f:
            m = re.search(r'RADICAL_RENDER_SHOT=([0-9,]+)', f.read())
    except OSError:
        return ()
    return tuple(int(v) for v in m.group(1).split(',') if v) if m else ()


def stutter(sel, shots=()):
    """What the player sees over rows `sel` (frames.tsv rows): the frame interval (frame_ms, the wall time from one
    frame's end to the next; work_ms in a record from before it), its p99, the 1% low (the frame rate over the slowest
    1% of frames, at least one) and the longest frame; and the dropped frames: with the Vita's disp_ columns, the
    vblanks that repeated a picture (disp_missed, from the display's own flips) and the longest a picture stayed on
    screen (disp_max_ms); without them, estimated from frame_ms as the vblanks each frame took past its first. Per
    minute of the frames' wall time. With the display columns there is also the on-screen 1% low: the same over the
    times the pictures stayed on screen (each row's longest, disp_max_ms, and its other flips sharing the rest of its
    vblanks), which leaves out the frame-interval jitter the display queue absorbed. The display's flips trail the frames by up to two (the display queue), so a range
    should start and end a few frames from a stall it is meant to count. A screenshot's frame and the few after it
    (tooling_frames) are left out of the display figures: the game didn't make those repeats."""
    if not sel:
        return None
    tooling = tooling_frames(sel, shots)
    col = 'frame_ms' if 'frame_ms' in sel[0] else 'work_ms'
    intervals = [r[col] for r in sel]
    slow = sorted(intervals, reverse=True)[:max(1, len(intervals) // 100)]
    seconds = sum(intervals) / 1000.0
    disp = 'disp_missed' in sel[0]
    if disp:
        game = [r for r in sel if int(r['frame']) not in tooling]
        dropped = sum(r['disp_missed'] for r in game)
        vblanks = sum(r.get('disp_vblanks', 0) for r in game)
        if vblanks > 0:
            seconds = vblanks * VBLANK_MS / 1000.0
        shown_max = max((r.get('disp_max_ms', 0) for r in game), default=0.0)
        # The pictures' times on screen: each row's longest, and the rest of its vblanks shared by its other flips.
        shown = []
        for r in game:
            flips, vb = int(r.get('disp_flips', 0)), r.get('disp_vblanks', 0)
            if flips <= 0 or vb <= 0:
                continue
            longest = r.get('disp_max_ms', 0)
            shown.append(longest)
            if flips > 1:
                shown += [max(0.0, vb * VBLANK_MS - longest) / (flips - 1)] * (flips - 1)
        slow_shown = sorted(shown, reverse=True)[:max(1, len(shown) // 100)]
        low1_shown = 1000.0 * len(slow_shown) / sum(slow_shown) if shown and sum(slow_shown) > 0 else None
    else:
        dropped = sum(max(0, round(v / VBLANK_MS) - 1) for v in intervals)
        shown_max = None
        low1_shown = None
    mean_slow = sum(slow) / len(slow)
    return {
        'interval_col': col,
        'frame_p50': quantile(intervals, 0.5),
        'frame_p99': quantile(intervals, 0.99),
        'frame_max': max(intervals),
        'low1_fps': 1000.0 / mean_slow if mean_slow > 0 else 0.0,
        'low1_shown_fps': low1_shown,
        'over_33': sum(1 for v in intervals if v > 2 * VBLANK_MS),
        'over_50': sum(1 for v in intervals if v > 50.0),
        'dropped_source': 'display' if disp else 'estimated',
        'dropped': dropped,
        'dropped_per_min': dropped / (seconds / 60.0) if seconds > 0 else 0.0,
        'shown_max_ms': shown_max,
        'seconds': seconds,
        'tooling_frames': len([r for r in sel if int(r['frame']) in tooling]),
    }


def stutter_text(st):
    """One line for stutter()'s figures."""
    shown = f", the longest on screen {st['shown_max_ms']:.1f} ms" if st['shown_max_ms'] is not None else ''
    low = f"1% low {st['low1_fps']:.1f} fps"
    if st.get('low1_shown_fps') is not None:
        low += f" (on screen {st['low1_shown_fps']:.1f})"
    return (f"frame interval ({st['interval_col']}) p50 {st['frame_p50']:.2f} p99 {st['frame_p99']:.2f} max "
            f"{st['frame_max']:.1f} ms, {low}, {st['over_33']} frames over 33 ms "
            f"({st['over_50']} over 50); {st['dropped']:.0f} dropped frames ({st['dropped_source']}), "
            f"{st['dropped_per_min']:.1f} a minute{shown}")


def summarize(rows, first, last, shots=()):
    sel = [r for r in rows if first <= r['frame'] <= last]
    if not sel:
        return None
    work = [r['work_ms'] for r in sel]
    loading = [r for r in sel if r.get('tp_loads', 0) > 0]
    out = {
        'frames': f'{int(sel[0]["frame"])}-{int(sel[-1]["frame"])}',
        'count': len(sel),
        'work_p50': quantile(work, 0.5),
        'work_p99': quantile(work, 0.99),
        'work_max': max(work),
        'tp_resident_end': sel[-1].get('tp_resident_mib', 0),
        'tp_resident_max': max(r.get('tp_resident_mib', 0) for r in sel),
        'tp_drawn_p50': quantile([r.get('tp_drawn', 0) for r in sel], 0.5),
        'tp_drawn_max': max(r.get('tp_drawn', 0) for r in sel),
        'tp_loads': sum(r.get('tp_loads', 0) for r in sel),
        'tp_evictions': sum(r.get('tp_evictions', 0) for r in sel),
        'tp_load_frames': len(loading),
        'tp_loads_per_frame_max': max((r['tp_loads'] for r in loading), default=0),
        'tp_load_ms_p50': quantile([r['tp_load_ms'] for r in loading], 0.5),
        'tp_load_ms_max': max((r['tp_load_ms'] for r in loading), default=0),
        'tp_from_source': sum(r.get('tp_from_source', 0) for r in sel),
        'preload': 'tp_preload_hits' in sel[0],
        'tp_main_loads': sum(r.get('tp_main_loads', 0) for r in sel),
        'tp_preload_hits': sum(r.get('tp_preload_hits', 0) for r in sel),
        'tp_preload_waits': sum(r.get('tp_preload_waits', 0) for r in sel),
        'tp_main_load_ms_max': max((r.get('tp_main_load_ms', 0) for r in sel), default=0),
        'tp_main_load_frames': sum(1 for r in sel if r.get('tp_main_loads', 0) > 0),
        'tp_preloaded': sum(r.get('tp_preloaded', 0) for r in sel),
        'tp_preload_wasted': sum(r.get('tp_preload_wasted', 0) for r in sel),
        'tp_worker_ms': sum(r.get('tp_worker_ms', 0) for r in sel),
        'tp_prepared_max': max((r.get('tp_prepared_mib', 0) for r in sel), default=0),
        'tp_hints_col': 'tp_hints' in sel[0],
        'tp_hints': sum(r.get('tp_hints', 0) for r in sel),
        'tp_preload_promoted': sum(r.get('tp_preload_promoted', 0) for r in sel),
        'split': 'tp_main_read_ms' in sel[0],
        **{k: sum(r.get(k, 0) for r in sel) for k in SPLIT},
        'gc': 'gc_collections' in sel[0],
        'gc_collections': sum(r.get('gc_collections', 0) for r in sel),
        'gc_frames': sum(1 for r in sel if r.get('gc_collections', 0) > 0),
        'gc_ms': sum(r.get('gc_ms', 0) for r in sel),
        'gc_ms_max': max((r.get('gc_ms', 0) for r in sel), default=0),
        'gc_pause_ms': sum(r.get('gc_pause_ms', 0) for r in sel),
        'gc_pause_ms_max': max((r.get('gc_pause_ms', 0) for r in sel), default=0),
        'gc_stops': 'gc_stops' in sel[0],
        'gc_stop_count': sum(r.get('gc_stops', 0) for r in sel),
        'gc_stop_max': max((r.get('gc_stop_max_ms', 0) for r in sel), default=0),
        'gc_slice': 'gc_slice_ms' in sel[0],
        'gc_slice_ms': sum(r.get('gc_slice_ms', 0) for r in sel),
        'gc_slice_ms_max': max((r.get('gc_slice_ms', 0) for r in sel), default=0),
        'gc_alloc': 'gc_alloc_kib' in sel[0],
        'gc_alloc_kib': sum(r.get('gc_alloc_kib', 0) for r in sel),
        'gc_alloc_kib_p50': quantile([r.get('gc_alloc_kib', 0) for r in sel], 0.5),
        'gc_alloc_kib_max': max((r.get('gc_alloc_kib', 0) for r in sel), default=0),
        'audio': 'au_plays' in sel[0],
        'stutter': stutter(sel, shots),
        'peaks': {},
    }
    if out['audio']:
        worst = max(sel, key=lambda r: r.get('au_main_ms', 0))
        out.update({
            'au_plays': sum(r.get('au_plays', 0) for r in sel),
            'au_main_ms': sum(r.get('au_main_ms', 0) for r in sel),
            'au_main_ms_max': worst.get('au_main_ms', 0),
            'au_main_worst_frame': int(worst['frame']),
            'au_clip_reads': sum(r.get('au_clip_reads', 0) for r in sel),
            'au_read_ms': sum(r.get('au_read_ms', 0) for r in sel),
            'au_opens': sum(r.get('au_opens', 0) for r in sel),
            'au_open_ms': sum(r.get('au_open_ms', 0) for r in sel),
            'au_file_ms': sum(r.get('au_file_ms', 0) for r in sel),
            'au_start_ms': sum(r.get('au_start_ms', 0) for r in sel),
            'au_worker_reads': sum(r.get('au_worker_reads', 0) for r in sel),
            'au_worker_opens': sum(r.get('au_worker_opens', 0) for r in sel),
            'au_worker_ms': sum(r.get('au_worker_ms', 0) for r in sel),
            'au_starts': sum(r.get('au_starts', 0) for r in sel),
            'au_start_delay_max': max((r.get('au_start_delay_ms', 0) for r in sel), default=0),
            'au_waiting_max': max((r.get('au_waiting', 0) for r in sel), default=0),
            'au_primes_col': 'au_primes' in sel[0],
            'au_primes': sum(r.get('au_primes', 0) for r in sel),
            'au_out_col': 'au_out_gaps' in sel[0],
            'au_out_gaps': sum(r.get('au_out_gaps', 0) for r in sel),
            'au_out_gap_ms': sum(r.get('au_out_gap_ms', 0) for r in sel),
            'au_mix_max_ms': max((r.get('au_mix_max_ms', 0) for r in sel), default=0),
        })
    base = {'frame', 'work_ms', 'frame_ms', 'excluded_ms', 'trim_ms', 'draw_mesh', 'device_draws', 'gc_collections', 'gc_ms', 'gc_pause_ms',
            'gc_stops', 'gc_stop_max_ms', 'gc_slice_ms', 'gc_alloc_kib'}
    for k in sel[0]:
        if k not in base and not k.startswith(('tp_', 'au_', 'disp_')):
            out['peaks'][k] = max(r[k] for r in sel)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('tsv')
    ap.add_argument('ranges', nargs='*', help='first-last (frames, inclusive)')
    ap.add_argument('--markdown', action='store_true', help='one table row per range')
    a = ap.parse_args(argv)
    try:
        rows = read(a.tsv)
    except NoHeader:
        print(f'{a.tsv}: empty, no header: the run recorded nothing (see its radical.log)')
        return 1
    if read.skipped:
        print(f'{a.tsv}: {read.skipped} row(s) cut short or malformed, left out (a run that crashed mid-row)')
    if not rows:
        print(f'{a.tsv}: a header and no frames')
        return 0
    ranges = []
    last = int(rows[-1]['frame'])
    default_first = 10 if last >= 10 else int(rows[0]['frame'])
    for r in a.ranges or [f'{default_first}-{last}']:
        lo, _, hi = r.partition('-')
        ranges.append((int(lo), int(hi)))
    shots = run_shots(a.tsv)
    for lo, hi in ranges:
        s = summarize(rows, lo, hi, shots)
        if not s:
            print(f'{lo}-{hi}: no frames')
            continue
        peaks = ', '.join(f'{k} {v:.1f}' for k, v in s['peaks'].items())
        ahead = ''
        if s['preload']:
            ahead = (f"; loading ahead: {s['tp_main_loads']:.0f} loads on the main thread (in {s['tp_main_load_frames']} "
                     f"frames, at most {s['tp_main_load_ms_max']:.2f} ms in one), {s['tp_preload_hits']:.0f} from pages "
                     f"prepared ahead ({s['tp_preload_waits']:.0f} waited for); the worker prepared {s['tp_preloaded']:.0f} "
                     f"({s['tp_worker_ms']:.0f} ms), {s['tp_preload_wasted']:.0f} wasted, at most "
                     f"{s['tp_prepared_max']:.1f} MiB prepared")
            if s['tp_hints_col']:
                ahead += f", {s['tp_hints']:.0f} hints ({s['tp_preload_promoted']:.0f} promoted)"
        if s['split']:
            ahead += (f"; main thread {s['tp_main_open_ms']:.0f} ms opening files, {s['tp_main_read_ms']:.0f} ms reading, "
                      f"{s['tp_main_hash_ms']:.0f} ms SHA-256, {s['tp_main_decode_ms']:.0f} ms decoding; worker "
                      f"{s['tp_worker_open_ms']:.0f} ms opening files, {s['tp_worker_read_ms']:.0f} ms reading, "
                      f"{s['tp_worker_hash_ms']:.0f} ms SHA-256, {s['tp_worker_decode_ms']:.0f} ms decoding, "
                      f"{s['tp_worker_gated_ms']:.0f} ms held back while the main thread read")
        gc = ''
        if s['gc']:
            gc = (f"; GC: {s['gc_collections']:.0f} collections in {s['gc_frames']} frames, {s['gc_ms']:.1f} ms "
                  f"(at most {s['gc_ms_max']:.1f} in a frame), the world stopped {s['gc_pause_ms']:.1f} ms (at most "
                  f"{s['gc_pause_ms_max']:.1f} in a frame)")
            if s['gc_stops']:
                gc += f" in {s['gc_stop_count']:.0f} stops (the longest {s['gc_stop_max']:.1f} ms)"
            if s['gc_slice']:
                gc += f", frame slices {s['gc_slice_ms']:.1f} ms (at most {s['gc_slice_ms_max']:.1f} in a frame)"
            if s['gc_alloc']:
                gc += (f", {s['gc_alloc_kib'] / 1024:.1f} MiB allocated (per frame p50 {s['gc_alloc_kib_p50']:.1f} KiB, "
                       f"max {s['gc_alloc_kib_max']:.0f} KiB)")
        if s['audio']:
            gc += (f"; audio: {s['au_plays']:.0f} plays, the main thread {s['au_main_ms']:.1f} ms in audio calls (at "
                   f"most {s['au_main_ms_max']:.1f} in a frame, frame {s['au_main_worst_frame']}; the engine's start "
                   f"{s['au_start_ms']:.1f}), {s['au_clip_reads']:.0f} clips read there ({s['au_read_ms']:.1f} ms) and "
                   f"{s['au_opens']:.0f} streams opened ({s['au_open_ms']:.1f} ms), the file {s['au_file_ms']:.1f} ms of "
                   f"it; the streamer read {s['au_worker_reads']:.0f} clips and opened {s['au_worker_opens']:.0f} streams "
                   f"({s['au_worker_ms']:.1f} ms); {s['au_starts']:.0f} voices started, the longest delay "
                   f"{s['au_start_delay_max']:.1f} ms; at most {s['au_waiting_max']:.0f} waiting for data")
            if s['au_primes_col']:
                gc += f"; {s['au_primes']:.0f} primed"
            if s['au_out_col']:
                gc += (f"; the output ran dry {s['au_out_gaps']:.0f} times ({s['au_out_gap_ms']:.1f} ms of silence), "
                       f"its longest mix {s['au_mix_max_ms']:.2f} ms")
        if a.markdown:
            cells = ''
            if s['preload']:
                cells = (f" {s['tp_main_loads']:.0f} / {s['tp_preload_hits']:.0f} ({s['tp_main_load_ms_max']:.1f} ms) | "
                         f"{s['tp_preloaded']:.0f} ({s['tp_preload_wasted']:.0f} wasted) |")
            if s['gc']:
                stop_max = s['gc_stop_max'] if s['gc_stops'] else s['gc_pause_ms_max']
                cells += (f" {s['gc_collections']:.0f}, {s['gc_ms']:.0f} ms ({s['gc_pause_ms']:.0f} stopped, max "
                          f"{stop_max:.1f}) |")
            st = s['stutter']
            print(f"| {s['frames']} | {s['work_p50']:.2f} / {s['work_p99']:.2f} / {s['work_max']:.1f} | "
                  f"{st['frame_p99']:.1f} / {st['frame_max']:.1f} | {st['low1_fps']:.1f} | "
                  f"{st['dropped_per_min']:.1f} ({st['dropped']:.0f}) | "
                  f"{s['tp_resident_max']:.1f} | {s['tp_drawn_p50']:.0f} ({s['tp_drawn_max']:.0f}) | "
                  f"{s['tp_loads']:.0f} in {s['tp_load_frames']} frames (max {s['tp_loads_per_frame_max']:.0f}, "
                  f"{s['tp_load_ms_max']:.1f} ms) | {s['tp_evictions']:.0f} |{cells} {peaks} |")
        else:
            print(f"frames {s['frames']} ({s['count']}): work p50 {s['work_p50']:.2f} p99 {s['work_p99']:.2f} max "
                  f"{s['work_max']:.2f} ms; pages resident {s['tp_resident_end']:.1f} MiB at the end, at most "
                  f"{s['tp_resident_max']:.1f}; drawn per frame p50 {s['tp_drawn_p50']:.0f} max {s['tp_drawn_max']:.0f}; "
                  f"{s['tp_loads']:.0f} loads in {s['tp_load_frames']} frames (at most {s['tp_loads_per_frame_max']:.0f} "
                  f"a frame; load time per such frame p50 {s['tp_load_ms_p50']:.2f} max {s['tp_load_ms_max']:.2f} ms), "
                  f"{s['tp_evictions']:.0f} evictions, {s['tp_from_source']:.0f} draws from the source{ahead}{gc}; peaks: {peaks}")
            print(f"  stutter: {stutter_text(s['stutter'])}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
