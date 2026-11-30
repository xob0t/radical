"""Summarizes a run's per-frame record (frames.tsv, written beside the icall report by every host; player/stats.h).

    python -I -B tools/frames.py <frames.tsv> [first-last ...] [--markdown]

For each range of frames (default: the whole run from frame 10): the frame work time (p50, p99, max), the texture
pack's pages (resident at the end and at most, drawn per frame, the frames that loaded pages, loads and load time per
such frame), and the peak of every column the host added (the Vita's heaps: c_heap_used_mib, gc_heap_mib,
cdram_used_mib, ...). Quantiles are nearest rank, as the log's.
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


def read(path):
    with open(path, newline='', encoding='utf-8') as f:
        rows = list(csv.DictReader(f, delimiter='\t'))
    return [{k: float(v) for k, v in r.items()} for r in rows]


def summarize(rows, first, last):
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
        'peaks': {},
    }
    base = {'frame', 'work_ms', 'draw_mesh', 'device_draws'}
    for k in sel[0]:
        if k not in base and not k.startswith('tp_'):
            out['peaks'][k] = max(r[k] for r in sel)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('tsv')
    ap.add_argument('ranges', nargs='*', help='first-last (frames, inclusive)')
    ap.add_argument('--markdown', action='store_true', help='one table row per range')
    a = ap.parse_args()
    rows = read(a.tsv)
    ranges = []
    for r in a.ranges or ['10-%d' % int(rows[-1]['frame'])]:
        lo, _, hi = r.partition('-')
        ranges.append((int(lo), int(hi)))
    for lo, hi in ranges:
        s = summarize(rows, lo, hi)
        if not s:
            print(f'{lo}-{hi}: no frames')
            continue
        peaks = ', '.join(f'{k} {v:.1f}' for k, v in s['peaks'].items())
        if a.markdown:
            print(f"| {s['frames']} | {s['work_p50']:.2f} / {s['work_p99']:.2f} / {s['work_max']:.1f} | "
                  f"{s['tp_resident_max']:.1f} | {s['tp_drawn_p50']:.0f} ({s['tp_drawn_max']:.0f}) | "
                  f"{s['tp_loads']:.0f} in {s['tp_load_frames']} frames (max {s['tp_loads_per_frame_max']:.0f}, "
                  f"{s['tp_load_ms_max']:.1f} ms) | {s['tp_evictions']:.0f} | {peaks} |")
        else:
            print(f"frames {s['frames']} ({s['count']}): work p50 {s['work_p50']:.2f} p99 {s['work_p99']:.2f} max "
                  f"{s['work_max']:.2f} ms; pages resident {s['tp_resident_end']:.1f} MiB at the end, at most "
                  f"{s['tp_resident_max']:.1f}; drawn per frame p50 {s['tp_drawn_p50']:.0f} max {s['tp_drawn_max']:.0f}; "
                  f"{s['tp_loads']:.0f} loads in {s['tp_load_frames']} frames (at most {s['tp_loads_per_frame_max']:.0f} "
                  f"a frame; load time per such frame p50 {s['tp_load_ms_p50']:.2f} max {s['tp_load_ms_max']:.2f} ms), "
                  f"{s['tp_evictions']:.0f} evictions, {s['tp_from_source']:.0f} draws from the source; peaks: {peaks}")


if __name__ == '__main__':
    main()
