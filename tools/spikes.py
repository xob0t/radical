"""Classifies a run's slow frames (stutters) by what made them slow, from its frames.tsv and radical.log.

    python -I -B tools/spikes.py <run folder or frames.tsv> [<more> ...] [--window FIRST-LAST] [--ms 33]
        [--frames] [--markdown]

A spike is a frame whose work (work_ms) is over --ms (default 33: two vblanks at 60 Hz), and, with the PS Vita's
display columns (disp_missed), the frame that most likely made each repeated picture: the slowest of it and the two
frames before (the display queue holds two). Each spike's time over the window's median frame is split among classes:

  gpu-wait      the main thread waiting for the GPU or the display (gpu_wait_ms, the Vita): a GPU frame over budget,
                or a display queue full after the CPU's frames came faster than the GPU's; not CPU work
  io            first uses read from the card or disk: the profile's io:, load <class>, win32io:, audio: clip read,
                scene: first-use preload and texture pack: counters, and the record's texture pack page loads and waits
                and audio reads (tp_main_load_ms, tp_wait_ms, au_read_ms, au_open_ms)
  gc            the collector: the world stopped (gc_pause_ms, the Vita) or its time (gc_ms)
  instantiate   Object.Instantiate (player: Instantiate, its total: the clones' Awake and OnEnable), scene activation
                (player: Awake and OnEnable, player: Start, player: async scene ops, scene: ...)
  catch-up      FixedUpdate steps past the first in the frame (fixed_steps > 1; in a record from before that column, the
                profile's player: coroutines FixedUpdate calls): that share of everything the steps ran
  physics       Physics2D outside a catch-up (physics2d: ...)
  ui            canvas rebuilds (render: prepare_canvases, render: overlay_canvases)
  gpu-memory    device memory: GXM blocks made and buffers cleared (gxm_block_ms, gxm_clear_ms), texture prewarm
  audio         the main thread's audio calls and the frame's mix (au_main_ms less its reads, player: audio frame end)
  script        a script's own time (script: <class>.<message>, the largest named)
  render        the rest of rendering (render: ..., player: render)
  destroy       player: pending destroys, player: graveyard
  other         what the profile names that none of the above takes
  over-budget   a frame under --ms, picked because the display repeated a picture after it, with no profile: a steady
                frame a few ms over the vblank, not a burst (the frame rate's problem rather than a stutter's)
  unexplained   the spike's time over the median that nothing above accounts for (no profile for the frame: run with
                RADICAL_PROFILE=1 RADICAL_PROFILE_ICALLS=0 RADICAL_PROFILE_SLOW_MS=<the --ms>, so each slow frame's
                counters are in the log)

The frame's class is its largest share. The table ranks the classes by their spikes' time over the median: count,
total, worst frame. Counter self times are used, so nothing counts twice; player: Instantiate and player: FixedUpdate
use their totals (what ran inside them), less the script and io counters inside, which are taken by their own class
first. Several runs (folders) add up.
"""

import argparse
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import frames as frames_tsv  # noqa: E402

CLASSES = ('gpu-wait', 'io', 'gc', 'instantiate', 'catch-up', 'physics', 'ui', 'gpu-memory', 'audio', 'script', 'render',
           'destroy', 'other', 'over-budget', 'unexplained')

PROFILE_HEAD = re.compile(r'profile\s+frame (\d+): ([0-9.]+) ms of work;')
PROFILE_LINE = re.compile(r'profile\s+([0-9.]+) ms self\s+([0-9.]+) ms total\s+(\d+) calls\s+(.+?)\s*$')
PROFILE_REST = re.compile(r'profile\s+([0-9.]+) ms self\s+(\d+) calls\s+\((\d+) more counters\)')
SLOW_GC = re.compile(r'slow frame (\d+): [0-9.]+ ms; GC used [0-9.]+ to [0-9.]+ MiB \(a collection ran\)')


def read_profiles(log_text):
    """{frame: {'counters': {name: (self_ms, total_ms, calls)}, 'rest_ms': ms, 'gc_ran': bool}} from the log's
    slow-frame profiles (core/profile.cpp's "frame N: ... by self time" blocks)."""
    out = {}
    cur = None
    for line in log_text.splitlines():
        m = PROFILE_HEAD.search(line)
        if m:
            cur = out.setdefault(int(m.group(1)), {'counters': {}, 'rest_ms': 0.0, 'gc_ran': False})
            cur['counters'] = {}
            continue
        if cur is not None:
            m = PROFILE_LINE.search(line)
            if m:
                name = re.sub(r'^script: \[[^\]]*\] ', 'script: ', m.group(4))
                self_ms, total_ms, calls = float(m.group(1)), float(m.group(2)), int(m.group(3))
                prev = cur['counters'].get(name)
                if prev:  # the same class's counter from two assemblies
                    self_ms, total_ms, calls = prev[0] + self_ms, prev[1] + total_ms, prev[2] + calls
                cur['counters'][name] = (self_ms, total_ms, calls)
                continue
            m = PROFILE_REST.search(line)
            if m:
                cur['rest_ms'] = float(m.group(1))
                continue
            cur = None
    for m in SLOW_GC.finditer(log_text):
        out.setdefault(int(m.group(1)), {'counters': {}, 'rest_ms': 0.0, 'gc_ran': False})['gc_ran'] = True
    return out


def counter_class(name):
    """The class a profile counter's self time goes to (see the module's doc)."""
    if name.startswith(('io:', 'load ', 'win32io:', 'audio: clip read', 'scene: first-use preload', 'texture pack:')):
        return 'io'
    if name.startswith(('player: Instantiate', 'player: Awake and OnEnable', 'player: Start', 'player: async scene ops',
                        'scene:', 'player: first scene load')):
        return 'instantiate'
    if name.startswith(('render: prepare_canvases', 'render: overlay_canvases')):
        return 'ui'
    if name.startswith('render: scene_texture_prewarm'):
        return 'gpu-memory'
    if name.startswith('physics2d:'):
        return 'physics'
    if name.startswith('player: audio frame end'):
        return 'audio'
    if name.startswith('script:'):
        return 'script'
    if name.startswith(('render:', 'player: render')):
        return 'render'
    if name.startswith(('player: pending destroys', 'player: graveyard')):
        return 'destroy'
    return 'other'


def classify(row, prof, median, ms=float('inf')):
    """{class: ms} for one spike: its time over the median split among the classes, and the largest script."""
    excess = max(0.0, row['work_ms'] - median)
    shares = dict.fromkeys(CLASSES, 0.0)
    shares['gpu-wait'] += row.get('gpu_wait_ms', 0)
    shares['io'] += (row.get('tp_main_load_ms', 0) + row.get('tp_wait_ms', 0) + row.get('au_read_ms', 0)
                     + row.get('au_open_ms', 0))
    shares['gc'] += row.get('gc_pause_ms', 0) or row.get('gc_ms', 0)
    shares['gpu-memory'] += row.get('gxm_block_ms', 0) + row.get('gxm_clear_ms', 0)
    shares['audio'] += max(0.0, row.get('au_main_ms', 0) - row.get('au_read_ms', 0) - row.get('au_open_ms', 0))
    top_script = None
    if prof and prof['counters']:
        counters = prof['counters']
        steps = int(row['fixed_steps']) if 'fixed_steps' in row else int(
            counters.get('player: coroutines FixedUpdate', (0, 0, 1))[2])
        for name, (self_ms, total_ms, _calls) in counters.items():
            cls = counter_class(name)
            if name == 'render: present' and row.get('gpu_wait_ms', 0):
                continue  # its waits are gpu_wait_ms
            if cls == 'io' and (row.get('tp_main_load_ms', 0) or row.get('au_read_ms', 0)) and name.startswith(
                    ('texture pack:', 'audio: clip read')):
                continue  # already in the record's columns
            shares[cls] += self_ms
            if cls == 'script' and (top_script is None or self_ms > top_script[1]):
                top_script = (name[len('script: '):], self_ms)
        shares['other'] += prof.get('rest_ms', 0.0)
        if steps > 1:
            # Everything the steps ran (scripts' FixedUpdate, physics, fixed coroutines): the steps past the first are
            # the catch-up. FixedUpdate's work is the FixedUpdate counter's total when it was timed, else the fixed
            # step's own counters' (physics2d: fixed_update, the fixed coroutines, FixedUpdate dispatch).
            fu = counters.get('player: FixedUpdate')
            if fu:
                step_work = fu[1]
            else:
                step_work = sum(counters.get(n, (0, 0, 0))[1] for n in (
                    'physics2d: fixed_update', 'player: coroutines FixedUpdate', 'player: FixedUpdate dispatch'))
            catch = step_work * (steps - 1) / steps
            pool_classes = ('script', 'physics', 'other', 'render', 'io', 'instantiate')
            pool = sum(shares[c] for c in pool_classes)
            if catch > 0 and pool > 0:
                catch = min(pool, catch)
                for cls in pool_classes:
                    shares[cls] -= catch * shares[cls] / pool
                shares['catch-up'] += catch
    if not (prof and prof['counters']) and row['work_ms'] <= ms:
        # Picked for a repeat the display showed, under the spike threshold, and nothing measured: an over-budget frame.
        known_cols = sum(v for k, v in shares.items() if k != 'unexplained')
        shares['over-budget'] = max(0.0, excess - known_cols)
    known = sum(v for k, v in shares.items() if k != 'unexplained')
    total = max(excess, 0.0)
    if known > total and known > 0:
        # Shares measured against the whole frame: scale them to the spike's time over the median.
        f = total / known
        for k in shares:
            shares[k] *= f
    else:
        shares['unexplained'] = total - known
    return shares, top_script


def load_run(path):
    p = Path(path)
    tsv = p / 'frames.tsv' if p.is_dir() else p
    log = tsv.parent / 'radical.log'
    rows = frames_tsv.read(str(tsv))
    text = log.read_text(encoding='utf-8', errors='replace') if log.is_file() else ''
    return rows, text, str(tsv.parent), frames_tsv.run_shots(str(tsv))


def spikes(rows, lo, hi, ms, shots=()):
    """The spike frames (row indices) in [lo, hi]: work over `ms`, and the slowest of each missed vblank's frame and the
    two before it. Frames test tooling made (a screenshot and the few after it, frames.tooling_frames) are left out."""
    index = {int(r['frame']): i for i, r in enumerate(rows)}
    tooling = frames_tsv.tooling_frames(rows, shots)
    picked = set()
    for i, r in enumerate(rows):
        f = int(r['frame'])
        if not lo <= f <= hi or f in tooling:
            continue
        if r['work_ms'] > ms:
            picked.add(i)
        if r.get('disp_missed', 0) > 0:
            cands = [index[g] for g in (f - 2, f - 1, f) if g in index and lo <= g <= hi and g not in tooling]
            if cands:
                picked.add(max(cands, key=lambda j: rows[j]['work_ms']))
    return sorted(picked)


WINDOW_MARKERS = (re.compile(r'frames=(\d+)-(\d+)'),)


def default_window(rows, text):
    for rx in WINDOW_MARKERS:
        found = list(rx.finditer(text))
        if found:
            return int(found[-1].group(1)), int(found[-1].group(2))
    last = int(rows[-1]['frame'])
    return (10 if last >= 10 else int(rows[0]['frame'])), last


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('runs', nargs='+', help='run folders (frames.tsv and radical.log) or frames.tsv files')
    ap.add_argument('--window', help='FIRST-LAST frames (default: the log\'s last frames=LO-HI marker, else 10-end)')
    ap.add_argument('--ms', type=float, default=33.0, help='work_ms over this is a spike (default 33)')
    ap.add_argument('--frames', action='store_true', help='one line per spike')
    ap.add_argument('--markdown', action='store_true', help='the class table in Markdown')
    a = ap.parse_args(argv)
    totals = {c: {'count': 0, 'ms': 0.0, 'worst': (0.0, '')} for c in CLASSES}
    scripts = {}
    n_spikes = 0
    for run in a.runs:
        if not (Path(run) / 'frames.tsv').is_file() and not str(run).endswith('.tsv'):
            print(f'{run}: no frames.tsv')
            continue
        rows, text, name, shots = load_run(run)
        if not rows:
            print(f'{name}: no frames')
            continue
        if a.window:
            lo, _, hi = a.window.partition('-')
            lo, hi = int(lo), int(hi)
        else:
            lo, hi = default_window(rows, text)
        sel = [r for r in rows if lo <= r['frame'] <= hi]
        median = frames_tsv.quantile([r['work_ms'] for r in sel], 0.5)
        profiles = read_profiles(text)
        picked = spikes(rows, lo, hi, a.ms, shots)
        st = frames_tsv.stutter(sel, shots)
        print(f'{name}: frames {lo}-{hi}, work median {median:.1f} ms, {len(picked)} spikes'
              + (f'; {frames_tsv.stutter_text(st)}' if st else ''))
        for i in picked:
            r = rows[i]
            f = int(r['frame'])
            shares, top_script = classify(r, profiles.get(f), median, a.ms)
            cls = max(shares, key=shares.get)
            excess = sum(shares.values())
            n_spikes += 1
            t = totals[cls]
            t['count'] += 1
            t['ms'] += excess
            if excess > t['worst'][0]:
                t['worst'] = (excess, f'{Path(name).name} f{f}')
            if cls == 'script' and top_script:
                s = scripts.setdefault(top_script[0], [0, 0.0])
                s[0] += 1
                s[1] += excess
            if a.frames:
                parts = ', '.join(f'{k} {v:.1f}' for k, v in sorted(shares.items(), key=lambda kv: -kv[1]) if v >= 0.5)
                extra = f' (script {top_script[0]} {top_script[1]:.1f} ms)' if top_script else ''
                prof = '' if f in profiles and profiles[f]['counters'] else ' [no profile]'
                print(f'  f{f}: work {r["work_ms"]:.1f} ms (+{excess:.1f}), fixed steps {int(r.get("fixed_steps", -1))}, '
                      f'instantiated {int(r.get("instantiated", 0))}, loaded {int(r.get("objects_loaded", 0))}: '
                      f'{cls}; {parts}{extra}{prof}')
    ranked = sorted((c for c in CLASSES if totals[c]['count']), key=lambda c: -totals[c]['ms'])
    print(f'\n{n_spikes} spikes by class (time over the median frame):')
    if a.markdown:
        print('| Class | Spikes | Total ms | Worst |')
        print('|---|---:|---:|---|')
    for c in ranked:
        t = totals[c]
        if a.markdown:
            print(f"| {c} | {t['count']} | {t['ms']:.0f} | {t['worst'][0]:.1f} ms ({t['worst'][1]}) |")
        else:
            print(f"  {c:12s} {t['count']:4d} spikes {t['ms']:8.1f} ms  worst {t['worst'][0]:.1f} ms ({t['worst'][1]})")
    if scripts:
        print('scripts behind script spikes:')
        for k, (n, ms) in sorted(scripts.items(), key=lambda kv: -kv[1][1])[:12]:
            print(f'  {k}: {n} spikes, {ms:.1f} ms')
    return 0


if __name__ == '__main__':
    sys.exit(main())
