"""Runs the shipped GameAssembly.dll and one built from recovered IL on the same input, and finds where they part.

    python -I tools/recovered/compare.py run  [--name N] [--frames F] [--input-script S] [--shots a,b,..]
                                              [--build work/recovered-build/x64] [--plugins DIR] [--trace-frames a-b]
    python -I tools/recovered/compare.py diff [--name N]

`run` makes two deterministic runs (RADICAL_FIXED_DT=1), hidden and silent, of radical.exe with the user's game
data: one with the game's own GameAssembly.dll, one with --game-assembly/--il2cpp-data from the recovered build.
Each writes, under work/recovered/compare/<name>/<shipped|recovered>/: the icall trace (RADICAL_ICALL_TRACE, one
line per call with normalized arguments, by frame), the log, and screenshots of the given frames. Then it diffs.

`diff` compares, in this order, and reports the first divergence of each:
  - the icall traces, frame by frame: the first frame whose calls differ, the first differing call with a few
    calls of context, and how many frames differ in all; draw calls (Graphics, GL, Mesh, Material, Texture,
    RenderTexture) are also reported on their own, as the normalized draw commands;
  - the "progress" lines Radical logs (key managed state: Main.app, Main.stageRef, SteamManager's state, the
    cameras);
  - managed exceptions and stubbed icalls (from each log);
  - screenshots, byte for byte (Radical's PNG writer is deterministic, so equal frames give equal files).

Steam: the runs use real Steam through Valve's steam_api64.dll. The tool refuses a plugins folder whose
steam_api64.dll does not carry Valve's valid Authenticode signature (a Steam emulator, for instance): Radical
does no Steam emulation. --plugins names another folder (it must hold InControlNative.dll and
XInputInterface64.dll too) when the game's own folder can't be used.
"""

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "coverage"))
import common  # noqa: E402  (tools/coverage: output folders, child environment)

REPO = HERE.parents[1]
WORK = REPO / "work"
STEAM_GAME = Path(r"C:\Program Files (x86)\Steam\steamapps\common\Terminator 2D NO FATE")
DRAW = re.compile(r"^UnityEngine\.(Graphics|GL|Mesh|Material|MaterialPropertyBlock|Texture2D|Texture|RenderTexture|Shader)::")


def valve_signed(dll):
    """True if the file carries a valid Authenticode signature by Valve Corp."""
    ps = ("$s = Get-AuthenticodeSignature -LiteralPath $env:RADICAL_CHECK_FILE; "
          "Write-Output ($s.Status.ToString() + '|' + $s.SignerCertificate.Subject)")
    env = dict(os.environ, RADICAL_CHECK_FILE=str(dll))
    out = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps], capture_output=True,
                         text=True, env=env).stdout.strip()
    status, _, subject = out.partition("|")
    return status == "Valid" and "O=Valve Corp." in subject, out


def plugins_dir(game, given):
    data = next(game.glob("*_Data"), None)
    d = Path(given).resolve() if given else (data / "Plugins" / "x86_64" if data else None)
    if not d or not (d / "steam_api64.dll").is_file():
        sys.exit(f"no steam_api64.dll in {d}")
    ok, what = valve_signed(d / "steam_api64.dll")
    if not ok:
        sys.exit(f"refusing {d / 'steam_api64.dll'}: not validly signed by Valve ({what}). Radical uses real Steam and "
                 "no emulator; restore Valve's steam_api64.dll (Steam: Verify integrity of game files), or pass "
                 "--plugins with a folder holding Valve's.")
    return d


def run_one(kind, out, a, plugins):
    exe = REPO / "build" / "radical.exe"
    out.mkdir(parents=True, exist_ok=True)
    (out / common.MARKER).write_text("made by tools/recovered/compare.py\n")
    extra = {"RADICAL_ICALL_TRACE": out / "trace.txt"}
    if a.trace_frames:
        extra["RADICAL_ICALL_TRACE_FRAMES"] = a.trace_frames
    if a.shots:
        extra["RADICAL_RENDER_SHOT"] = a.shots
        extra["RADICAL_RENDER_PROBE_DIR"] = out / "render"
    if a.input_script:
        extra["RADICAL_INPUT_SCRIPT"] = Path(a.input_script).resolve()
    env = common.child_env(**extra)
    cmd = [str(exe), "--game", str(a.game), "--frames", str(int(a.frames)), "--work", str(out),
           "--schemas", str(WORK / "typetrees"), "--plugins", str(plugins)]
    if kind == "recovered":
        build = Path(a.build).resolve()
        cmd += ["--game-assembly", str(build / "GameAssembly.dll"), "--il2cpp-data", str(build / "Data" / "il2cpp_data")]
    with open(out / "stdout.txt", "w", encoding="utf-8", errors="replace") as f:
        rc = subprocess.run(cmd, env=env, stdout=f, stderr=subprocess.STDOUT, timeout=3600).returncode
    print(f"{kind}: exit {rc}", flush=True)
    return rc


def read_trace(path):
    """{frame: [lines]}, in order."""
    frames, cur = {}, None
    if not path.is_file():
        return frames
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("frame "):
                cur = int(line.split()[1])
                frames[cur] = []
            elif cur is not None:
                frames[cur].append(line)
    return frames


def first_difference(a, b):
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return i
    return None if len(a) == len(b) else min(len(a), len(b))


def compare_traces(sa, ra, label, keep=lambda l: True, out=print, context=4):
    frames = sorted(set(sa) | set(ra))
    differing = []
    first = None
    for fr in frames:
        s = [l for l in sa.get(fr, []) if keep(l)]
        r = [l for l in ra.get(fr, []) if keep(l)]
        i = first_difference(s, r)
        if i is None:
            continue
        differing.append(fr)
        if first is None:
            first = (fr, i, s, r)
    if first is None:
        out(f"{label}: identical over {len(frames)} frames")
        return None
    fr, i, s, r = first
    out(f"{label}: first divergence in frame {fr}, call {i} ({len(s)} calls shipped, {len(r)} recovered); "
        f"{len(differing)} of {len(frames)} frames differ")
    for j in range(max(0, i - context), i):
        out(f"    = {s[j][:220]}")
    out(f"    shipped:   {s[i][:220] if i < len(s) else '(end of frame)'}")
    out(f"    recovered: {r[i][:220] if i < len(r) else '(end of frame)'}")
    return fr


def log_lines(path, pattern):
    if not path.is_file():
        return []
    rx = re.compile(pattern)
    return [l.rstrip("\n") for l in open(path, encoding="utf-8", errors="replace") if rx.search(l)]


def diff(root, out=print):
    s, r = root / "shipped", root / "recovered"
    st, rt = read_trace(s / "trace.txt"), read_trace(r / "trace.txt")
    result = {"trace": compare_traces(st, rt, "icall trace", out=out),
              "draws": compare_traces(st, rt, "draw commands", keep=lambda l: bool(DRAW.match(l)), out=out)}
    sp = [l.split(" ", 2)[-1] for l in log_lines(s / "run" / "radical.log", r"^I progress ")]
    rp = [l.split(" ", 2)[-1] for l in log_lines(r / "run" / "radical.log", r"^I progress ")]
    i = first_difference(sp, rp)
    if i is None:
        out(f"managed state (progress lines): identical ({len(sp)} lines)")
    else:
        out(f"managed state (progress lines): first difference at line {i}")
        out(f"    shipped:   {sp[i] if i < len(sp) else '(none)'}")
        out(f"    recovered: {rp[i] if i < len(rp) else '(none)'}")
    for what, pat in (("exceptions", r"^E managed  exception in"), ("stubs", r"STUB "), ("errors", r"^E ")):
        a_, b_ = log_lines(s / "run" / "radical.log", pat), log_lines(r / "run" / "radical.log", pat)
        out(f"{what}: shipped {len(a_)}, recovered {len(b_)}")
        for l in b_[:6]:
            if l not in a_:
                out(f"    recovered only: {l[:220]}")
    shots_s = sorted((s / "render").glob("shot-*.png")) if (s / "render").is_dir() else []
    same = differ = 0
    for p in shots_s:
        q = r / "render" / p.name
        if q.is_file() and q.read_bytes() == p.read_bytes():
            same += 1
        else:
            differ += 1
            out(f"screenshot differs or is missing: {p.name}")
    out(f"screenshots: {same} identical, {differ} different or missing")
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("command", choices=["run", "diff"])
    ap.add_argument("--name", default="default")
    ap.add_argument("--frames", type=int, default=600)
    ap.add_argument("--input-script")
    ap.add_argument("--shots", default="")
    ap.add_argument("--trace-frames", default="")
    ap.add_argument("--build", default=str(WORK / "recovered-build" / "x64"))
    ap.add_argument("--plugins")
    ap.add_argument("--game", default=str(STEAM_GAME))
    a = ap.parse_args()
    a.game = Path(a.game)
    root = common.output_dir(WORK / "recovered" / "compare" / a.name)
    if a.command == "run":
        plugins = plugins_dir(a.game, a.plugins)
        root = common.fresh_dir(root)
        codes = {k: run_one(k, root / k, a, plugins) for k in ("shipped", "recovered")}
        (root / "runs.json").write_text(json.dumps({"frames": a.frames, "input": a.input_script, "exit": codes}, indent=2))
    lines = []
    diff(root, out=lambda l: (print(l), lines.append(l)))
    (root / "diff.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
