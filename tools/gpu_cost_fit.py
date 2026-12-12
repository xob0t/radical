"""Fits the Vita GPU time estimate (RADICAL_GPU_COST, docs/gpu-cost.md) to console GPU profiles, and says how well it
predicts.

    python -I tools/gpu_cost_fit.py fit <pc run>=<console run>[@first-last] ... [--features a,b,...] [--smooth N]
    python -I tools/gpu_cost_fit.py check <pc run>=<console run>[@first-last] ...

<pc run> is a PC run of a route with RADICAL_GPU_COST=1 (its folder, or the gpu-cost.tsv in it); <console run> the same
route on a console with RADICAL_GPU_PROFILE=gpu (hardware scene times; its gpu-profile.tsv, gpu_frame_ms). Frames are
matched by number: both runs play the route's input with RADICAL_FIXED_DT, so frame N is the same moment of the game
(close enough: the console's play can part a little from the PC's in a fight). @first-last limits a pair to those frames.

fit: non-negative least squares of the console's ms on the PC's features, over every matched frame (or over N-frame
means with --smooth N), and prints the coefficients for runtime/gfx/gpu_cost.cpp. check: the error of the estimate the
runs already carry (est_ms) against the console, per pair and per frame. Standard library only.
"""

import argparse
import csv
import math
import sys
from pathlib import Path

FEATURES = ["mpx", "mpx_blend", "mpx_instr", "mpx_tex", "mpx_dep", "draws", "kvert", "passes", "mpass", "mpx_clear",
            "mpx_copy"]


def read_tsv(path, name):
    p = Path(path)
    if p.is_dir():
        hits = sorted(p.rglob(name))
        if not hits:
            raise SystemExit(f"no {name} under {p}")
        p = hits[0]
    with open(p, encoding="utf-8", errors="replace", newline="") as fh:
        return list(csv.DictReader(fh, delimiter="\t"))


def load_pair(spec):
    rng = None
    if "@" in spec:
        spec, r = spec.rsplit("@", 1)
        lo, hi = r.split("-")
        rng = (int(lo), int(hi))
    pc, console = spec.split("=", 1)
    feats = {int(r["frame"]): r for r in read_tsv(pc, "gpu-cost.tsv")}
    prof = {int(r["frame"]): float(r["gpu_frame_ms"]) for r in read_tsv(console, "gpu-profile.tsv")}
    frames = sorted(f for f in prof if f in feats and (rng is None or rng[0] <= f <= rng[1]))
    return {"name": Path(pc).name, "frames": frames, "feats": feats, "ms": prof}


def nnls(rows, ys, iters=20000):
    """min |X b - y|^2 with b >= 0 (projected coordinate descent; a handful of features)."""
    n = len(rows[0])
    xtx = [[sum(r[i] * r[j] for r in rows) for j in range(n)] for i in range(n)]
    xty = [sum(r[i] * y for r, y in zip(rows, ys)) for i in range(n)]
    b = [0.0] * n
    for _ in range(iters):
        delta = 0.0
        for i in range(n):
            if xtx[i][i] <= 0:
                continue
            g = xty[i] - sum(xtx[i][j] * b[j] for j in range(n) if j != i)
            v = max(0.0, g / xtx[i][i])
            delta = max(delta, abs(v - b[i]))
            b[i] = v
        if delta < 1e-12:
            break
    return b


def stats(pred, ys):
    err = [p - y for p, y in zip(pred, ys)]
    abs_err = sorted(abs(e) for e in err)
    rel = sorted(abs(e) / y for e, y in zip(err, ys) if y > 0)
    my = sum(ys) / len(ys)
    ss_res = sum(e * e for e in err)
    ss_tot = sum((y - my) ** 2 for y in ys) or 1.0

    def q(v, p):
        return v[min(len(v) - 1, int(p * (len(v) - 1) + 0.5))] if v else 0.0
    return {"n": len(ys), "r2": 1 - ss_res / ss_tot, "mae": sum(abs_err) / len(ys), "p90_abs": q(abs_err, 0.9),
            "median_rel": q(rel, 0.5), "bias": sum(err) / len(ys)}


def samples(pairs, features, smooth):
    xs, ys, tags = [], [], []
    for p in pairs:
        fr = p["frames"]
        step = max(1, smooth)
        for i in range(0, len(fr) - step + 1, step):
            chunk = fr[i:i + step]
            xs.append([sum(float(p["feats"][f][k]) for f in chunk) / len(chunk) for k in features])
            ys.append(sum(p["ms"][f] for f in chunk) / len(chunk))
            tags.append((p["name"], chunk[0]))
    return xs, ys, tags


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("what", choices=("fit", "check"))
    ap.add_argument("pairs", nargs="+")
    ap.add_argument("--features", default=",".join(FEATURES))
    ap.add_argument("--smooth", type=int, default=1, help="fit N-frame means (default 1: every frame)")
    ap.add_argument("--intercept", action="store_true", help="also fit a constant ms a frame")
    ap.add_argument("--fit-below", type=float, metavar="MS", help="fit only on samples whose console time is under MS "
                    "(the ordinary frames); every sample is still scored")
    ap.add_argument("--relative", action="store_true", help="minimise relative error (each sample weighted 1/ms), so "
                    "a few very slow frames don't outweigh the ordinary ones")
    a = ap.parse_args(argv)
    pairs = [load_pair(s) for s in a.pairs]
    for p in pairs:
        if not p["frames"]:
            raise SystemExit(f"{p['name']}: no frame in both runs")
    feats = [f for f in a.features.split(",") if f]
    if a.what == "fit":
        xs, ys, tags = samples(pairs, feats, a.smooth)
        names = feats + (["const"] if a.intercept else [])
        rows = [x + ([1.0] if a.intercept else []) for x in xs]
        # Scale columns so the descent converges evenly.
        scale = [max(1e-9, math.sqrt(sum(r[i] ** 2 for r in rows) / len(rows))) for i in range(len(names))]
        w = [1.0 / max(y, 1.0) for y in ys] if a.relative else [1.0] * len(ys)
        if a.fit_below:
            w = [wi if y < a.fit_below else 0.0 for wi, y in zip(w, ys)]
        b = nnls([[r[i] / scale[i] * wi for i in range(len(names))] for r, wi in zip(rows, w)],
                 [y * wi for y, wi in zip(ys, w)])
        coef = [b[i] / scale[i] for i in range(len(names))]
        print("coefficients (ms per unit):")
        for n, c in zip(names, coef):
            print(f"  {n:<10} {c:.6g}")
        pred_all = [sum(c * v for c, v in zip(coef, r)) for r in rows]
        s = stats(pred_all, ys)
        print(f"all: n {s['n']}, R^2 {s['r2']:.3f}, mean |err| {s['mae']:.2f} ms, p90 |err| {s['p90_abs']:.2f} ms, "
              f"median |err|/y {100 * s['median_rel']:.0f}%, bias {s['bias']:+.2f} ms")
        for p in pairs:
            idx = [i for i, t in enumerate(tags) if t[0] == p["name"]]
            s = stats([pred_all[i] for i in idx], [ys[i] for i in idx])
            worst_c = max(idx, key=lambda i: ys[i])
            worst_p = max(idx, key=lambda i: pred_all[i])
            print(f"{p['name']}: n {s['n']}, mean |err| {s['mae']:.2f} ms, median rel {100 * s['median_rel']:.0f}%, "
                  f"bias {s['bias']:+.2f}; console mean {sum(ys[i] for i in idx) / len(idx):.2f} ms, est mean "
                  f"{sum(pred_all[i] for i in idx) / len(idx):.2f}; console max {ys[worst_c]:.1f} at f{tags[worst_c][1]}, "
                  f"est max {pred_all[worst_p]:.1f} at f{tags[worst_p][1]}")
    else:
        for p in pairs:
            ys = [p["ms"][f] for f in p["frames"]]
            pred = [float(p["feats"][f]["est_ms"]) for f in p["frames"]]
            s = stats(pred, ys)
            print(f"{p['name']}: n {s['n']}, R^2 {s['r2']:.3f}, mean |err| {s['mae']:.2f} ms, p90 |err| "
                  f"{s['p90_abs']:.2f} ms, median rel {100 * s['median_rel']:.0f}%, bias {s['bias']:+.2f} ms; "
                  f"console mean {sum(ys) / len(ys):.2f}, est mean {sum(pred) / len(pred):.2f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
