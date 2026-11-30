"""Runs the shipped GameAssembly.dll and one built from recovered IL on the same input, and finds where they part.

    python -I tools/recovered/compare.py run  --game <game folder> [--name N] --frames F [--input-script S]
                                              [--shots a,b,..] [--work DIR] [--build <work>/recovered-build/x64]
                                              [--plugins DIR] [--trace-frames a-b]
    python -I tools/recovered/compare.py diff [--name N] [--work DIR]

`run` makes two deterministic runs (RADICAL_FIXED_DT=1), hidden and silent, of radical.exe with the user's game
data: one with the game's own GameAssembly.dll, one with --game-assembly/--il2cpp-data from the recovered build.
Each writes, under <work>/recovered/compare/<name>/<shipped|recovered>/ (--work: default this repo's work/, which
the output must be inside): the icall trace (RADICAL_ICALL_TRACE, one
line per call with normalized arguments, by frame), the log, and screenshots of the given frames. Then it diffs.

`diff` compares, in this order, and reports the first divergence of each:
  - the icall traces, frame by frame: the first frame whose calls differ, the first differing call with a few
    calls of context, and how many frames differ in all; draw calls (Graphics, GL, Mesh, Material, Texture,
    RenderTexture) are also reported on their own, as the normalized draw commands;
  - the "progress" lines Radical logs (key managed state, and the cameras);
  - managed exceptions and stubbed icalls (from each log);
  - screenshots, byte for byte (Radical's PNG writer is deterministic, so equal frames give equal files).

Verdict and exit code: 0 identical, 1 diverged, 3 inconclusive. Equality is reported only when both runs
exited 0 from a positive --frames, both traces exist with at least one frame, and no compared frame holds a
value the trace can't normalize (<unsupported:..>); a missing run, a failed child, an empty trace, a missing
screenshot or such a frame makes the result inconclusive.

Steam: the shipped run uses real Steam through Valve's steam_api64.dll. A recovered build normally has Steam taken
out of the game's code by its game pack's passes, so the two runs part on purpose where the game starts Steam (the
pack's docs say where). Before running, the tool checks the game's installed <x>_Data/Plugins/x86_64/steam_api64.dll,
always, and the one in --plugins if given: each must have Authenticode
status Valid (PowerShell exiting 0) and a signer whose O= attribute is exactly "Valve Corp.". Otherwise it
refuses: Radical does no Steam emulation (AGENTS.md), and radical.exe makes the same check itself.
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
DRAW = re.compile(r"^UnityEngine\.(Graphics|GL|Mesh|Material|MaterialPropertyBlock|Texture2D|Texture|RenderTexture|Shader)::")


VALVE_ORG = "Valve Corp."
# PowerShell prints the status, then the signer's subject one attribute per line (X500DistinguishedName.Format
# with line breaks), so the organization is compared as a whole attribute, not as a substring of the DN.
SIG_SCRIPT = ("$ErrorActionPreference = 'Stop'; "
              "$s = Get-AuthenticodeSignature -LiteralPath $env:RADICAL_CHECK_FILE; "
              "Write-Output ('STATUS=' + $s.Status.ToString()); "
              "if ($s.SignerCertificate) { Write-Output $s.SignerCertificate.SubjectName.Format($true) }")


def parse_signature(returncode, stdout):
    """(ok, why) from the PowerShell check's exit code and output: ok needs exit 0, STATUS=Valid and an O= attribute
    exactly equal to Valve's organization."""
    if returncode != 0:
        return False, f"signature check failed (PowerShell exit {returncode})"
    lines = [l.strip() for l in stdout.splitlines() if l.strip()]
    status = next((l[len("STATUS="):] for l in lines if l.startswith("STATUS=")), None)
    if status != "Valid":
        return False, f"Authenticode status {status or 'missing'}"
    orgs = [l[2:] for l in lines if l.startswith("O=")]
    if orgs != [VALVE_ORG]:
        return False, f"valid signature, but the signer's organization is {orgs or 'missing'}, not {VALVE_ORG}"
    return True, f"valid, signed by O={VALVE_ORG}"


def valve_signed(dll):
    """(ok, why): whether the file carries a valid Authenticode signature by O=Valve Corp."""
    env = dict(os.environ, RADICAL_CHECK_FILE=str(dll))
    r = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", SIG_SCRIPT], capture_output=True,
                       text=True, env=env)
    return parse_signature(r.returncode, r.stdout)


def plugins_dir(game, given):
    """The plugins folder the runs use, after checking Steam: the game's installed steam_api64.dll must be Valve's,
    always, and so must the one in --plugins if given. radical.exe makes the same check itself."""
    data = next(game.glob("*_Data"), None)
    installed = data / "Plugins" / "x86_64" if data else None
    if not installed or not (installed / "steam_api64.dll").is_file():
        sys.exit(f"no steam_api64.dll in {installed}")
    ok, why = valve_signed(installed / "steam_api64.dll")
    if not ok:
        sys.exit(f"refusing to run: the game's {installed / 'steam_api64.dll'} is not Valve's ({why}). Radical does no "
                 "Steam emulation (AGENTS.md); have it restored (Steam: Verify integrity of game files).")
    if not given:
        return installed
    d = Path(given).resolve()
    if not (d / "steam_api64.dll").is_file():
        sys.exit(f"--plugins {d} has no steam_api64.dll")
    ok, why = valve_signed(d / "steam_api64.dll")
    if not ok:
        sys.exit(f"refusing --plugins {d}: its steam_api64.dll is not Valve's ({why})")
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
           "--schemas", str(REPO / "work" / "typetrees"), "--plugins", str(plugins)]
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


UNSUPPORTED = "<unsupported:"


def compare_traces(sa, ra, label, keep=lambda l: True, out=print, context=4):
    """Compares two traces frame by frame. Returns (verdict, first divergent frame or None, inconclusive frames):
    verdict "identical", "diverged" or "inconclusive". A frame in which either trace prints an <unsupported:..>
    value can't be called equal; it is counted as inconclusive, not identical."""
    frames = sorted(set(sa) | set(ra))
    differing, unknown = [], []
    first = None
    for fr in frames:
        s = [l for l in sa.get(fr, []) if keep(l)]
        r = [l for l in ra.get(fr, []) if keep(l)]
        i = first_difference(s, r)
        missing = (fr in sa) != (fr in ra)
        if i is None and not missing:
            if any(UNSUPPORTED in l for l in s) or any(UNSUPPORTED in l for l in r):
                unknown.append(fr)
            continue
        differing.append(fr)
        if first is None:
            first = (fr, i if i is not None else 0, s, r, missing)
    if first is None:
        if unknown:
            out(f"{label}: inconclusive: no difference, but {len(unknown)} of {len(frames)} frames hold values the trace "
                f"can't normalize (first: frame {unknown[0]})")
            return "inconclusive", None, unknown
        out(f"{label}: identical over {len(frames)} frames")
        return "identical", None, unknown
    fr, i, s, r, missing = first
    if missing:
        out(f"{label}: frame {fr} is in only one trace ({'shipped' if fr in sa else 'recovered'}); "
            f"{len(differing)} of {len(frames)} frames differ")
        return "diverged", fr, unknown
    out(f"{label}: first divergence in frame {fr}, call {i} ({len(s)} calls shipped, {len(r)} recovered); "
        f"{len(differing)} of {len(frames)} frames differ" + (f", {len(unknown)} inconclusive" if unknown else ""))
    for j in range(max(0, i - context), i):
        out(f"    = {s[j][:220]}")
    out(f"    shipped:   {s[i][:220] if i < len(s) else '(end of frame)'}")
    out(f"    recovered: {r[i][:220] if i < len(r) else '(end of frame)'}")
    return "diverged", fr, unknown


def log_lines(path, pattern):
    if not path.is_file():
        return []
    rx = re.compile(pattern)
    with open(path, encoding="utf-8", errors="replace") as f:
        return [l.rstrip("\n") for l in f if rx.search(l)]


def preconditions(root):
    """Why the two runs can't be compared, or [] if they can: both must have run (runs.json with a positive frame
    count and exit 0 from both) and written a trace with at least one frame."""
    why = []
    info = {}
    try:
        info = json.loads((root / "runs.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        why.append("no runs.json: the runs weren't made by `compare.py run`")
    frames = info.get("frames")
    if not isinstance(frames, int) or frames <= 0:
        why.append(f"no positive frame count (frames {frames!r})")
    for kind in ("shipped", "recovered"):
        rc = info.get("exit", {}).get(kind)
        if rc != 0:
            why.append(f"the {kind} run exited {rc!r}, not 0")
        trace = root / kind / "trace.txt"
        if not trace.is_file():
            why.append(f"no {kind} trace ({trace})")
        elif not read_trace(trace):
            why.append(f"the {kind} trace has no frame")
    return why, info


def diff(root, out=print):
    """Compares the two runs under root. Returns "identical", "diverged" or "inconclusive"."""
    why, info = preconditions(root)
    if why:
        out("inconclusive: " + "; ".join(why))
        return "inconclusive"
    s, r = root / "shipped", root / "recovered"
    st, rt = read_trace(s / "trace.txt"), read_trace(r / "trace.txt")
    verdicts = [compare_traces(st, rt, "icall trace", out=out)[0],
                compare_traces(st, rt, "draw commands", keep=lambda l: bool(DRAW.match(l)), out=out)[0]]
    sp = [l.split(" ", 2)[-1] for l in log_lines(s / "run" / "radical.log", r"^I progress ")]
    rp = [l.split(" ", 2)[-1] for l in log_lines(r / "run" / "radical.log", r"^I progress ")]
    i = first_difference(sp, rp)
    if not sp and not rp:
        out("managed state (progress lines): none in either log")
        verdicts.append("inconclusive")
    elif i is None:
        out(f"managed state (progress lines): identical ({len(sp)} lines)")
    else:
        verdicts.append("diverged")
        out(f"managed state (progress lines): first difference at line {i}")
        out(f"    shipped:   {sp[i] if i < len(sp) else '(none)'}")
        out(f"    recovered: {rp[i] if i < len(rp) else '(none)'}")
    for what, pat in (("exceptions", r"^E managed  exception in"), ("stubs", r"STUB "), ("errors", r"^E ")):
        a_, b_ = log_lines(s / "run" / "radical.log", pat), log_lines(r / "run" / "radical.log", pat)
        out(f"{what}: shipped {len(a_)}, recovered {len(b_)}")
        if a_ != b_:
            verdicts.append("diverged")
        for l in b_[:6]:
            if l not in a_:
                out(f"    recovered only: {l[:220]}")
    wanted = [f for f in str(info.get("shots") or "").split(",") if f.strip()]
    same = differ = 0
    for f in wanted:
        names = [f"shot-{int(f)}-backbuffer.png"]
        for name in names:
            p, q = s / "render" / name, r / "render" / name
            if not p.is_file() or not q.is_file():
                out(f"screenshot missing: {name} ({'shipped' if not p.is_file() else 'recovered'})")
                verdicts.append("inconclusive")
            elif p.read_bytes() == q.read_bytes():
                same += 1
            else:
                differ += 1
                out(f"screenshot differs: {name}")
                verdicts.append("diverged")
    out(f"screenshots: {same} identical, {differ} different, of {len(wanted)} asked for")
    verdict = "diverged" if "diverged" in verdicts else "inconclusive" if "inconclusive" in verdicts else "identical"
    out(f"verdict: {verdict}")
    return verdict


EXIT = {"identical": 0, "diverged": 1, "inconclusive": 3}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("command", choices=["run", "diff"])
    ap.add_argument("--name", default="default")
    ap.add_argument("--frames", type=int)
    ap.add_argument("--input-script")
    ap.add_argument("--shots", default="")
    ap.add_argument("--trace-frames", default="")
    ap.add_argument("--work", help="the work folder: the output goes under it (default: this repo's work/)")
    ap.add_argument("--build", help="the recovered build (default: <work>/recovered-build/x64)")
    ap.add_argument("--plugins")
    ap.add_argument("--game", help="the game install (run only)")
    ap.add_argument("--root", help=argparse.SUPPRESS)  # diff only: a folder of runs elsewhere under work/ (tests)
    a = ap.parse_args()
    work = Path(a.work).resolve() if a.work else WORK
    common.set_work(work)
    a.build = a.build or str(work / "recovered-build" / "x64")
    root = common.output_dir(Path(a.root) if a.root else work / "recovered" / "compare" / a.name)
    if a.command == "run":
        if a.frames is None or a.frames <= 0:
            sys.exit("run needs an explicit positive --frames")
        if not a.game:
            sys.exit("run needs --game")
        a.game = Path(a.game)
        plugins = plugins_dir(a.game, a.plugins)
        root = common.fresh_dir(root)
        codes = {k: run_one(k, root / k, a, plugins) for k in ("shipped", "recovered")}
        (root / "runs.json").write_text(json.dumps({"frames": a.frames, "input": a.input_script, "shots": a.shots,
                                                     "exit": codes}, indent=2))
    lines = []
    verdict = diff(root, out=lambda l: (print(l), lines.append(l)))
    (root / "diff.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    sys.exit(EXIT[verdict])


if __name__ == "__main__":
    main()
