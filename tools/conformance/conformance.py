"""The Unity conformance suite: small probes run once in Unity's own player to record what Unity does (the goldens,
checked in), and in Radical on every test run, compared line by line. docs/conformance.md.

    python -I tools/conformance/conformance.py player            # Unity's editor builds the probes' player
    python -I tools/conformance/conformance.py goldens [ID...]   # Unity's player writes tests/conformance/goldens
    python -I tools/conformance/conformance.py build [--variant default|mono|all]   # Radical's dn2cpp build of it
    python -I tools/conformance/conformance.py test [ID...]      # radical.exe runs the probes and compares (ctest)
    python -I tools/conformance/conformance.py list
    python -I tools/conformance/conformance.py check             # the case files, probe docs and goldens agree
    python -I tools/conformance/conformance.py docs              # the probe table and the xfail list (Markdown)

Unity is only the oracle: `player` and `goldens` need the Unity editor; `build` and `test` need only the player that
`player` made (its scene data and its managed assemblies) and Radical. Nothing of the player is checked in: it holds
Unity's engine modules and class libraries.

Where things are: the probes' Unity sources in tests/conformance/unity, one file per run in
tests/conformance/cases/<id>.json, one per probe describing it in tests/conformance/probes/<probe>.md, the goldens in
tests/conformance/goldens, everything built or run in <work> (--work, default this checkout's work/conformance). The
player is looked for in --player, RADICAL_CONFORMANCE_PLAYER, <work>/player, then the main checkout's
work/conformance/player (worktrees share it), and must have been built from the probe sources as they are now.
The Unity editor: --unity, RADICAL_UNITY_EDITOR, else the version's standard install folders. Mono.Cecil (Radical's
build): --cecil, else the vita-port-kit's (VITA_PORT_KIT_HOME, else %LOCALAPPDATA%/vita-port-kit).

`test` exits 0 when every run matches its golden and every xfail run differs, 1 otherwise, and 77 (ctest's skip) when
nothing could run: no player or no Radical build of it. With --strict, even one skipped test fails.
"""

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from contextlib import ExitStack
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from assembly_inputs import GA_INPUTS  # noqa: E402

SUITE = ROOT / "tests" / "conformance"
UNITY_SRC = SUITE / "unity"
GOLDENS = SUITE / "goldens"
CASES = SUITE / "cases"
PROBE_DOCS = SUITE / "probes"
UNITY_VERSION = "6000.3.23f1"
PRODUCT = "RadicalConformance"
DATA = PRODUCT + "_Data"
MANAGED = DATA + "/Managed"
STAMP = "conformance-player.json"
SKIP = 77
# Windows process flags: below-normal / idle priority (the PC is shared), no console window.
BELOW_NORMAL, IDLE, NO_WINDOW = 0x00004000, 0x00000040, 0x08000000
# The pack's assemblies, the dn2cpp root first.
PACK_ASSEMBLIES = ["Assembly-CSharp", "Unity.Timeline", "UnityEngine.UI"]


def fail(msg, code=1):
    print(f"conformance: {msg}", file=sys.stderr)
    sys.exit(code)


def flags(priority):
    return priority | NO_WINDOW if os.name == "nt" else 0


def main_checkout():
    try:
        out = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                             capture_output=True, text=True, check=True).stdout.strip()
        return Path(out).parent
    except (OSError, subprocess.CalledProcessError):
        return ROOT


# A case file's fields (docs/conformance.md, "How a run works"); its id is the file's name.
CASE_FIELDS = {"probe": str, "case": str, "fps": int, "ulps": int, "build": str, "golden": str, "graphics": bool,
               "xfail": str, "opt_in": bool, "pose": bool}
BUILDS = {"default": [], "mono": ["--dn2cpp-float-semantics", "mono"]}
BUILD_ARGS = ["--backend", "dn2cpp", "--arch", "x64"]


def runs():
    """Every run, from tests/conformance/cases/<id>.json, in id order."""
    out = []
    for f in sorted(CASES.glob("*.json"), key=lambda f: f.stem):
        try:
            r = json.loads(f.read_text(encoding="utf-8"))
        except (OSError, ValueError) as e:
            fail(f"{f.relative_to(ROOT).as_posix()}: {e}")
        if not isinstance(r, dict) or "id" in r:
            fail(f"{f.relative_to(ROOT).as_posix()}: a JSON object without an id (the file name is the id)")
        out.append(dict(r, id=f.stem))
    return out


def pick(ids):
    all_runs = runs()
    if not ids:
        return all_runs
    known = {r["id"] for r in all_runs}
    bad = [i for i in ids if i not in known]
    if bad:
        fail(f"unknown run {', '.join(bad)} (known: {', '.join(sorted(known))})")
    return [r for r in all_runs if r["id"] in ids]


# The small 2020 project shares the runner and editor helpers, but uses the
# older managed API and a separate set of probes and recordings.
LEGACY_VERSION = "2020.3.49f1"
COMMON = UNITY_SRC / "Assets" / "Conformance"
SHARED = ("Runner.cs", "Conf.cs", "ConformanceProbeAttribute.cs", "Probe.cs",
          "Editor/ConformanceBuild.cs", "Editor/ConformanceBuildAttributes.cs")


def sources_digest():
    """Hash the active project, package manifest and any shared sources by path and bytes."""
    h = hashlib.sha256()
    h.update(b"manifest\0" + json.dumps(MANIFEST, sort_keys=True).encode() + b"\0")
    for f in sorted(p for p in UNITY_SRC.rglob("*") if p.is_file()):
        h.update(f.relative_to(UNITY_SRC).as_posix().encode() + b"\0")
        h.update(f.read_bytes().replace(b"\r\n", b"\n") + b"\0")
    if UNITY_VERSION == LEGACY_VERSION:
        for name in SHARED:
            h.update(name.encode() + b"\0" + (COMMON / name).read_bytes().replace(b"\r\n", b"\n") + b"\0")
    return h.hexdigest()


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# ---- locating things ------------------------------------------------------------------------------------------------

def unity_editor(arg):
    editor_var = "RADICAL_UNITY_2020_EDITOR" if UNITY_VERSION == LEGACY_VERSION else "RADICAL_UNITY_EDITOR"
    cands = [arg, os.environ.get(editor_var)]
    local = os.environ.get("LOCALAPPDATA")
    if local:
        cands.append(str(Path(local) / "Unity" / "Editors" / UNITY_VERSION / "Editor" / "Unity.exe"))
    cands.append(str(Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Unity" / "Hub" / "Editor" /
                     UNITY_VERSION / "Editor" / "Unity.exe"))
    for c in cands:
        if c and Path(c).is_file():
            return Path(c)
    fail(f"no Unity {UNITY_VERSION} editor: pass --unity or set {editor_var}")


def cecil(arg):
    if arg:
        return Path(arg)
    kit = os.environ.get("VITA_PORT_KIT_HOME")
    if not kit and os.environ.get("LOCALAPPDATA"):
        kit = str(Path(os.environ["LOCALAPPDATA"]) / "vita-port-kit")
    if kit:
        for d in sorted(Path(kit).glob("mono.cecil-*"), reverse=True):
            if (d / "Mono.Cecil.dll").is_file():
                return d / "Mono.Cecil.dll"
    fail("no Mono.Cecil.dll: pass --cecil (Mono.Cecil 0.10.0-beta6, docs/game-pack.md)")


def player_ok(p):
    stamp = p / STAMP
    if not (p / (PRODUCT + ".exe")).is_file() or not stamp.is_file():
        return False
    recorded = json.loads(stamp.read_text(encoding="utf-8"))
    return recorded.get("sources") == sources_digest() and recorded.get("unity") == UNITY_VERSION


def find_player(a, required=True):
    """The player built from the current probe sources."""
    cands = []
    player_var = "RADICAL_CONFORMANCE_2020_PLAYER" if UNITY_VERSION == LEGACY_VERSION else "RADICAL_CONFORMANCE_PLAYER"
    if a.player:
        cands.append(Path(a.player))
    elif os.environ.get(player_var):
        cands.append(Path(os.environ[player_var]))
    else:
        cands += [a.work / "player", main_checkout() / "work" / project_dir() / "player"]
    for c in cands:
        if player_ok(c):
            return c.resolve()
    if required:
        stale = [str(c) for c in cands if (c / STAMP).is_file()]
        why = f" ({', '.join(stale)}: built from other probe sources)" if stale else ""
        fail(f"no conformance player{why}: run `conformance.py player` (needs Unity {UNITY_VERSION})", SKIP)
    return None


def schemas(arg):
    cands = [Path(arg)] if arg else [ROOT / "work" / "typetrees", main_checkout() / "work" / "typetrees"]
    for c in cands:
        if (c / f"{UNITY_VERSION}.bin").is_file():
            return c
    fail(f"no {UNITY_VERSION}.bin type-tree schema: python -I tools/typetrees/gen_schema.py {UNITY_VERSION}, "
         "or pass --schemas", SKIP)


def radical_exe(arg):
    p = Path(arg) if arg else ROOT / "build" / ("radical.exe" if os.name == "nt" else "radical")
    if not p.is_file():
        fail(f"no {p}: build Radical (cmake --build build), or pass --radical-exe", SKIP)
    return p


# ---- player: Unity's editor builds the probes ------------------------------------------------------------------------

MANIFEST = {
    "dependencies": {
        "com.unity.timeline": "1.8.13",
        "com.unity.ugui": "2.0.0",
        "com.unity.modules.ai": "1.0.0",
        "com.unity.modules.animation": "1.0.0",
        "com.unity.modules.audio": "1.0.0",
        "com.unity.modules.director": "1.0.0",
        "com.unity.modules.jsonserialize": "1.0.0",
        "com.unity.modules.physics": "1.0.0",
        "com.unity.modules.physics2d": "1.0.0",
        "com.unity.modules.ui": "1.0.0",
    }
}


def sync_tree(src, dst):
    """dst mirrors src (Unity's own .meta files for files still there are kept)."""
    dst.mkdir(parents=True, exist_ok=True)
    keep = set()
    for f in src.rglob("*"):
        rel = f.relative_to(src)
        keep.add(rel)
        out = dst / rel
        if f.is_dir():
            out.mkdir(parents=True, exist_ok=True)
        elif not out.is_file() or out.read_bytes() != f.read_bytes():
            out.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(f, out)
    for f in sorted(dst.rglob("*"), reverse=True):
        rel = f.relative_to(dst)
        base = rel.with_suffix("") if rel.suffix == ".meta" else rel
        if rel not in keep and base not in keep:
            shutil.rmtree(f) if f.is_dir() else f.unlink()


def write_if_changed(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.is_file() or path.read_text(encoding="utf-8") != text:
        path.write_text(text, encoding="utf-8")


def cmd_player(a):
    editor = unity_editor(a.unity)
    proj = a.work / "unity-project"
    sync_tree(UNITY_SRC / "Assets" / "Conformance", proj / "Assets" / "Conformance")
    if UNITY_VERSION == LEGACY_VERSION:
        for name in SHARED:
            write_if_changed(proj / "Assets" / "Shared" / name, (COMMON / name).read_text(encoding="utf-8"))
    write_if_changed(proj / "Packages" / "manifest.json", json.dumps(MANIFEST, indent=2) + "\n")
    write_if_changed(proj / "ProjectSettings" / "ProjectVersion.txt", f"m_EditorVersion: {UNITY_VERSION}\n")
    out = a.work / "player.new"
    if out.exists():
        shutil.rmtree(out)
    logs = a.work / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    log = logs / "editor-build.log"
    cmd = [str(editor), "-batchmode", "-nographics", "-quit", "-projectPath", str(proj), "-buildTarget", "win64",
           "-job-worker-count", "2" if UNITY_VERSION == LEGACY_VERSION else "4",
           "-executeMethod", "RadicalConformance.ConformanceBuild.Player",
           "-confOut", str(out), "-logFile", str(log)]
    print(f"player: Unity {UNITY_VERSION} builds {proj} (log {log})")
    t = time.time()
    rc = subprocess.run(cmd, creationflags=flags(BELOW_NORMAL)).returncode
    if rc != 0 or not (out / (PRODUCT + ".exe")).is_file():
        fail(f"the editor failed ({rc}): see {log}")
    # A MonoBehaviour in a file of another name has no MonoScript: the build succeeds, the scene's reference to it is
    # dropped and Unity's player then refuses the scene as corrupted.
    missing = [l for l in log.read_text(encoding="utf-8", errors="replace").splitlines()
               if "is missing or no valid script is attached" in l]
    if missing:
        fail("scripts missing from the scene (each MonoBehaviour needs a file of its own name):\n  " +
             "\n  ".join(missing))
    (out / STAMP).write_text(json.dumps({"sources": sources_digest(), "unity": UNITY_VERSION}, indent=1) + "\n",
                             encoding="utf-8")
    final = a.work / "player"
    if final.exists():
        shutil.rmtree(final)
    out.rename(final)
    print(f"player: {final} ({time.time() - t:.0f} s)")


# ---- goldens: Unity's player runs each probe -------------------------------------------------------------------------

def check_output(text):
    """Problems with a run's output: no END, ERROR lines, exceptions logged."""
    lines = text.splitlines()
    bad = [l for l in lines if l.startswith("ERROR") or l.startswith("LOG ")]
    if not lines or lines[-1] != "END":
        bad.append("(no END line: the probe didn't finish)")
    return bad


def cmd_goldens(a):
    player = find_player(a)
    exe = player / (PRODUCT + ".exe")
    logs = a.work / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    GOLDENS.mkdir(parents=True, exist_ok=True)
    failed = 0
    for r in pick(a.ids):
        if "golden" in r:
            continue  # another run's golden
        out = GOLDENS / f"{r['id']}.txt"
        tmp = a.work / "goldens.tmp" / f"{r['id']}.txt"
        tmp.parent.mkdir(parents=True, exist_ok=True)
        tmp.unlink(missing_ok=True)
        # -batchmode -nographics: no window, no GPU; the project has Unity's audio off and the Runner mutes the
        # listener. The player's working directory is the run folder. A "graphics" run needs cameras that render
        # (Renderer.isVisible), so the player gets its GPU and a window, on a desktop of its own that nobody sees
        # (hidden_launch.py).
        conf = ["-logFile", str(logs / f"unity-{r['id']}.log"),
                "-conf-probe", r["probe"], "-conf-case", r.get("case", "default"), "-conf-out", str(tmp),
                "-conf-fps", str(r["fps"])]
        if r.get("graphics"):
            ok = run_on_hidden_desktop([str(exe), "-screen-fullscreen", "0", "-screen-width", "320",
                                        "-screen-height", "180"] + conf, tmp.parent, 180)
        else:
            try:
                subprocess.run([str(exe), "-batchmode", "-nographics"] + conf, cwd=str(tmp.parent), timeout=180,
                               creationflags=flags(BELOW_NORMAL))
                ok = True
            except subprocess.TimeoutExpired:
                ok = False
        if not ok:
            print(f"  {r['id']}: Unity's player timed out")
            failed += 1
            continue
        text = tmp.read_text(encoding="utf-8") if tmp.is_file() else ""
        bad = check_output(text)
        if bad:
            print(f"  {r['id']}: not written: " + "; ".join(bad[:5]))
            failed += 1
            continue
        old = out.read_text(encoding="utf-8") if out.is_file() else None
        out.write_text(text, encoding="utf-8", newline="\n")
        print(f"  {r['id']}: {len(text.splitlines())} lines" + ("" if old is None else
                                                               " (unchanged)" if old == text else " (CHANGED)"))
    sys.exit(1 if failed else 0)


def run_on_hidden_desktop(argv, cwd, timeout_s):
    """Runs a player that renders where nobody sees it. False on timeout."""
    if os.name != "nt":
        fail("graphics runs record goldens on Windows only")
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import hidden_launch
    with hidden_launch.HiddenProcess(argv, cwd) as p:
        return p.wait(timeout_s) is not None


# ---- build: Radical's direct-Mono pipeline and dn2cpp on the player's assemblies -------------------------------------

def variants(r):
    return r.get("build", "default")


def build_dir(a, variant):
    return getattr(a, "build_root", a.work) / f"radical-{variant}"


def game_assembly(a, variant):
    return build_dir(a, variant) / "recovered-build" / "x64-dn2cpp" / "GameAssembly.dll"


def managed_files(player):
    return {f"{MANAGED}/{f.name}": sha256(f) for f in sorted((player / MANAGED).glob("*.dll"))}


def player_pack(player):
    """Portable build inputs, excluding the checkout-specific install path."""
    files = managed_files(player)
    stamp = hashlib.sha256(json.dumps(files, sort_keys=True).encode()).hexdigest()[:12]
    return {
        "format": 1,
        "name": "unity-conformance",
        "game": {"scripting": "mono", "managed_dir": MANAGED,
                 "builds": [{"name": f"conformance player {stamp}", "files": files}]},
        "assemblies": [{"name": n} for n in PACK_ASSEMBLIES],
    }


def write_pack(a, player, variant):
    pack = player_pack(player)
    pack["game"]["install"] = str(player)
    out = build_dir(a, variant) / "pack"
    out.mkdir(parents=True, exist_ok=True)
    text = json.dumps(pack, indent=2) + "\n"
    write_if_changed(out / "game-pack.json", text)
    return out


def assembly_key(player):
    """Include local edits, the pinned compiler and patch, and the player's managed inputs."""
    h = hashlib.sha256(json.dumps([player_pack(player), BUILD_ARGS, BUILDS], sort_keys=True).encode())
    h.update((player / STAMP).read_bytes())
    files = subprocess.check_output(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                                     "--", *GA_INPUTS], cwd=ROOT)
    for name in sorted(files.decode().split("\0")):
        if name and (ROOT / name).is_file():
            h.update(name.encode() + b"\0" + (ROOT / name).read_bytes() + b"\0")
    return h.hexdigest()


def cmd_build(a, *, needed=None, leases=None):
    player = find_player(a)
    key = assembly_key(player)
    todo = needed if needed is not None else (BUILDS if a.variant == "all" else [a.variant])
    pinned = os.environ.get("RADICAL_DN2CPP_UNPINNED") != "1"

    def reusable(v):
        stamp = build_dir(a, v) / "assembly.sha256"
        if not game_assembly(a, v).is_file() or not (build_dir(a, v) / "pack/game-pack.json").is_file():
            return False
        try:
            return stamp.read_text() == key
        except FileNotFoundError:
            return False

    # A prepared main checkout can serve every worktree. Only read its builds, never its run directory.
    if needed and pinned and a.work == ROOT / "work" / project_dir():
        a.build_root = main_checkout() / "work" / project_dir()
        if all(reusable(v) for v in todo):
            # Windows keeps a shared stamp open for all readers. A build must unlink it before writing.
            if leases is not None and a.build_root != a.work:
                for v in todo:
                    try:
                        stamp = leases.enter_context((build_dir(a, v) / "assembly.sha256").open())
                    except FileNotFoundError:
                        fail("shared fixture changed during setup, rerun the tests")
                    if stamp.read() != key:
                        fail("shared fixture changed during setup, rerun the tests")
            return
        a.build_root = a.work
    for v in todo:
        stamp = build_dir(a, v) / "assembly.sha256"
        if needed is not None and pinned and reusable(v):
            continue
        stamp.unlink(missing_ok=True)
        pack = write_pack(a, player, v)
        cmd = [sys.executable, "-I", str(ROOT / "tools" / "recovered" / "build.py"), "--pack", str(pack),
               "--work", str(build_dir(a, v)), "--game", str(player), *BUILD_ARGS,
               "--cecil", str(cecil(a.cecil)), *BUILDS[v]]
        print(f"build {v}: tools/recovered/build.py (log {build_dir(a, v) / 'build.log'}) ...", flush=True)
        t = time.time()
        env = dict(os.environ)
        env.setdefault("RADICAL_BUILD_JOBS", "2" if UNITY_VERSION == LEGACY_VERSION else "8")
        log = build_dir(a, v) / "build.log"
        with log.open("wb") as out:
            rc = subprocess.run(cmd, env=env, stdout=out, stderr=subprocess.STDOUT,
                                creationflags=flags(IDLE)).returncode
        if rc != 0:
            tail = log.read_text(encoding="utf-8", errors="replace").splitlines()[-15:]
            fail(f"build {v} failed ({rc}), {log}:\n" + "\n".join(tail))
        if pinned:
            stamp.write_text(key)
        print(f"build {v}: {game_assembly(a, v)} ({time.time() - t:.0f} s)")


def prepare(a, leases):
    """Cold start the selected fixtures only. Explicit player and schema overrides are authoritative."""
    if os.environ.get("RADICAL_DN2CPP_UNPINNED") == "1":
        fail("unset RADICAL_DN2CPP_UNPINNED for the engine gate")
    cases = [r for r in pick(a.ids) if a.ids or a.all or not r.get("opt_in")]
    player_var = "RADICAL_CONFORMANCE_2020_PLAYER" if a.unity_2020 else "RADICAL_CONFORMANCE_PLAYER"
    if a.player or os.environ.get(player_var):
        find_player(a)
    elif not find_player(a, required=False):
        cmd_player(a)
    if not a.schemas and not any((root / "work" / "typetrees" / f"{UNITY_VERSION}.bin").is_file()
                                 for root in (ROOT, main_checkout())):
        if subprocess.call([sys.executable, "-I", ROOT / "tools/typetrees/gen_schema.py", UNITY_VERSION], cwd=ROOT):
            fail(f"could not generate {UNITY_VERSION} schema")
    cmd_build(a, needed=sorted({variants(r) for r in cases}), leases=leases)


# ---- test: radical.exe runs each probe and compares ------------------------------------------------------------------

def decode(tok):
    """A value as the golden writes it, made readable: f:/d: bits as numbers, p: as 1e-4 units."""
    try:
        if tok.startswith("f:"):
            return repr(struct.unpack("<f", struct.pack("<I", int(tok[2:], 16)))[0])
        if tok.startswith("d:"):
            return repr(struct.unpack("<d", struct.pack("<Q", int(tok[2:], 16)))[0])
        if tok.startswith("p:"):
            return str(int(tok[2:]) / 10000)
    except (ValueError, struct.error):
        pass
    return tok


def readable(line):
    out = []
    for word in line.split(" "):
        k, sep, v = word.partition("=")
        vals = v.split(",") if sep else []
        out.append(k + sep + ",".join(decode(x) for x in vals) if sep else decode(word))
    return " ".join(out)


def float_key(tok):
    """A float's bits as an integer that orders like the float (for ULP distances)."""
    v = int(tok[2:], 16)
    return v if v < 0x80000000 else 0x80000000 - v


def same_line(gl, rl, ulps):
    """Equal, or (ulps > 0) equal but for f: values at most `ulps` apart."""
    if gl == rl:
        return True
    if not ulps:
        return False
    gt, rt = gl.replace(",", " ").split(" "), rl.replace(",", " ").split(" ")
    if len(gt) != len(rt):
        return False
    for a, b in zip(gt, rt):
        if a == b:
            continue
        ka, _, va = a.rpartition("=")
        kb, _, vb = b.rpartition("=")
        if ka != kb or not (va.startswith("f:") and vb.startswith("f:")):
            return False
        try:
            if abs(float_key(va) - float_key(vb)) > ulps:
                return False
        except ValueError:
            return False
    return True


def trajectory_summary(golden, got):
    """Summarize p: vectors only when both runs recorded the same ticks. Never alters the verdict."""
    first, peak = {}, {}
    reference, candidate = golden.splitlines(), got.splitlines()
    if len(reference) != len(candidate):
        return []
    for left, right in zip(reference, candidate):
        if not left.startswith("frame tick="):
            continue
        if not right.startswith("frame tick="):
            return []
        a, b = (dict(word.split("=", 1) for word in row.split()[1:] if "=" in word) for row in (left, right))
        tick = a["tick"]
        if tick != b["tick"]:
            return []
        for key, v in a.items():
            if v == b.get(key) or not v.startswith("p:"):
                continue
            pair = (v.split(","), b.get(key, "").split(","))
            if len(pair[0]) != len(pair[1]) or not all(re.fullmatch(r"p:-?\d+", x) for vec in pair for x in vec):
                return []
            delta = math.sqrt(sum((int(x[2:]) - int(y[2:])) ** 2 for x, y in zip(*pair))) / 10000
            first.setdefault(key, tick)
            if key not in peak or delta > peak[key][0]:
                peak[key] = delta, tick
    return [f"    {k} first differs at tick {first[k]}, maximum error {d:.6f} at tick {t}"
            for k, (d, t) in peak.items()]


def joint_errors(left, right):
    """Compare complete local/world joint records. Non-pose fields must still match exactly."""
    a, b = left.split(), right.split()
    if len(a) != 7 or len(b) != 7 or a[0] != "joint" or a[:3] != b[:3]:
        return None
    distance = angle = 0.0
    for key, x, y in zip(("local", "rotation", "world", "orientation"), a[3:], b[3:]):
        rotation = key in ("rotation", "orientation")
        count = 4 if rotation else 3
        values = []
        for field in (x, y):
            name, _, data = field.partition("=")
            bits = data.split(",")
            if name != key or len(bits) != count or any(not re.fullmatch(r"f:[0-9a-fA-F]{8}", v) for v in bits):
                return None
            vec = [float(decode(v)) for v in bits]
            if not all(map(math.isfinite, vec)):
                return None
            if rotation:
                norm = math.hypot(*vec)
                if abs(norm - 1) > 1e-5:
                    return None
                vec = [v / norm for v in vec]
            values.append(vec)
        p, q = values
        if rotation:
            # Shortest arc, independent of quaternion sign. Use chord length near zero.
            chord = min(math.dist(p, q), math.dist(p, [-v for v in q]))
            angle = max(angle, math.degrees(4 * math.asin(chord / 2)))
        else:
            distance = max(distance, math.dist(p, q))
    return distance, angle


def differences(golden, got, ulps=0, limit=12, pose=False):
    g, r = golden.splitlines(), got.splitlines()
    diffs = []
    joints = 0
    max_distance = max_angle = 0.0
    for i in range(max(len(g), len(r))):
        gl = g[i] if i < len(g) else "(none)"
        rl = r[i] if i < len(r) else "(none)"
        if pose and gl.startswith("joint "):
            errors = joint_errors(gl, rl)
            if errors is not None:
                joints += 1
                max_distance = max(max_distance, errors[0])
                max_angle = max(max_angle, errors[1])
                if errors[0] <= 1e-5 and errors[1] <= 0.0002:
                    continue
            diffs.append(i)
        elif not same_line(gl, rl, ulps):
            diffs.append(i)
    lines = []
    if pose and diffs:
        lines.append(f"    {joints} joint samples, max distance {max_distance:.9g}, max angle {max_angle:.9g} degrees")
    for i in diffs[:limit]:
        gl = g[i] if i < len(g) else "(none)"
        rl = r[i] if i < len(r) else "(none)"
        lines.append(f"    line {i + 1}:\n      unity:   {readable(gl)}\n      radical: {readable(rl)}")
    if len(diffs) > limit:
        lines.append(f"    ... {len(diffs) - limit} more differing lines")
    return len(diffs), lines


def cmd_test(a):
    player = find_player(a)
    exe = radical_exe(a.radical_exe)
    sch = schemas(a.schemas)
    current = managed_files(player)
    cases = [r for r in pick(a.ids) if a.ids or a.all or not r.get("opt_in")]
    results = Counter()
    # Check each build once before launching its cases. Each probe owns a separate process and run directory.
    ready = {}
    for variant in sorted({variants(r) for r in cases}):
        ga = game_assembly(a, variant)
        pack = build_dir(a, variant) / "pack" / "game-pack.json"
        if not ga.is_file() or not pack.is_file():
            print(f"  skipped: no Radical build '{variant}' (conformance.py build --variant {variant})")
            results["skip"] += sum(variants(r) == variant for r in cases)
            continue
        if json.loads(pack.read_text(encoding="utf-8"))["game"]["builds"][0]["files"] != current:
            fail(f"Radical build '{variant}' is of another player (conformance.py build --variant {variant})")
        ready[variant] = ga

    # Keep local debug settings for ad hoc runs, but never let them change gate results.
    base_env = {k: v for k, v in os.environ.items() if not (a.strict and k.upper().startswith("RADICAL_"))}

    def run(r):
        rid = r["id"]
        ga = ready[variants(r)]
        golden_file = GOLDENS / f"{r.get('golden', rid)}.txt"
        if not golden_file.is_file():
            return "fail", f"no golden {golden_file.name} (conformance.py goldens {rid})"
        run_dir = a.work / "runs" / rid
        if run_dir.exists():
            shutil.rmtree(run_dir)
        run_dir.mkdir(parents=True)
        out = run_dir / "out.txt"
        golden = golden_file.read_text(encoding="utf-8")
        frames = max(200, 40 + sum(l.startswith("frame ") for l in golden.splitlines()))
        env = dict(base_env, RADICAL_WINDOW="hidden", RADICAL_AUDIO="null", RADICAL_FIXED_DT=str(r["fps"]))
        if a.strict:
            env.update(RADICAL_FRAMES="0", RADICAL_ICALL_REPORT="0", RADICAL_ICALL_COUNT="0",
                       RADICAL_LOG_COALESCE_MS="1000")
        if a.strict and not r.get("graphics"):
            env["RADICAL_GFX"] = "null"
        cmd = [str(exe), "--game", str(player), "--game-assembly", str(ga), "--work", str(run_dir / "work"),
               "--schemas", str(sch), "--frames", str(frames), "--",
               "-conf-probe", r["probe"], "-conf-case", r.get("case", "default"), "-conf-out", str(out)]
        with (run_dir / "stdout.txt").open("wb") as so:
            try:
                rc = subprocess.run(cmd, env=env, stdout=so, stderr=subprocess.STDOUT, timeout=300,
                                    creationflags=flags(IDLE)).returncode
            except subprocess.TimeoutExpired:
                rc = "timeout"
        # The probe flushes END before shutdown. Even a matching file can precede a crash.
        if rc != 0:
            return "fail", f"exit {rc}, {run_dir}"
        got = out.read_text(encoding="utf-8") if out.is_file() else ""
        bad = check_output(got)
        if bad:
            return "fail", f"{run_dir}\n" + "\n".join(bad[:12])
        n, lines = differences(golden, got, r.get("ulps", 0), limit=1 if "frame tick=" in golden else 12,
                               pose=r.get("pose", False))
        if "xfail" in r:
            if n:
                return "xfail", r["xfail"]
            return "xpass", f"matches Unity now; remove its xfail in cases/{rid}.json"
        if not n:
            return "pass", ""
        if "frame tick=" in golden:
            lines.extend(trajectory_summary(golden, got))
        return "fail", f"{n} lines differ, {run_dir}\n" + "\n".join(lines)

    selected = [r for r in cases if variants(r) in ready]
    start = time.monotonic()
    with ThreadPoolExecutor(max_workers=a.jobs) as pool:
        for r, (status, msg) in zip(selected, pool.map(run, selected)):
            results[status] += 1
            if status in ("fail", "xpass") or a.ids:
                print(f"  {r['id']}: {status.upper()}" + (f": {msg}" if msg else ""), flush=True)
    summary = ", ".join(f"{n} {k}" for k, n in results.items())
    print(f"conformance {UNITY_VERSION}: {summary or 'no cases'} ({time.monotonic() - start:.2f} s)")
    if results["fail"] or results["xpass"] or (a.strict and results["skip"]):
        sys.exit(1)
    if not (results["pass"] or results["xfail"]):
        sys.exit(SKIP)


def case_problems(r):
    """What is wrong with one run's case file."""
    bad = []
    for k, v in r.items():
        if k == "id":
            continue
        if k not in CASE_FIELDS:
            bad.append(f"unknown field {k!r}")
        elif type(v) is not CASE_FIELDS[k]:
            bad.append(f"{k} must be of type {CASE_FIELDS[k].__name__}")
    for k in ("probe", "fps"):
        if k not in r:
            bad.append(f"no {k}")
    if r.get("build", "default") not in BUILDS:
        bad.append(f"build must be one of {', '.join(BUILDS)}")
    if isinstance(r.get("fps"), int) and r["fps"] <= 0:
        bad.append("fps must be positive")
    if isinstance(r.get("ulps"), int) and r["ulps"] < 0:
        bad.append("ulps must not be negative")
    if "xfail" in r and not str(r["xfail"]).strip():
        bad.append("an xfail needs its reason")
    if r.get("graphics") is False:
        bad.append("leave graphics out instead of false")
    return bad


def declared_probes():
    """The probes the Unity sources declare: [ConformanceProbe("<name>")] on a Probe subclass."""
    names = {}
    pat = re.compile(r'^[ \t]*\[\s*ConformanceProbe\s*\(\s*"([^"]+)"\s*\)\s*\]', re.M)  # not in comments
    for f in sorted(UNITY_SRC.rglob("*.cs")):
        for name in pat.findall(f.read_text(encoding="utf-8")):
            names.setdefault(name, []).append(f.relative_to(ROOT).as_posix())
    return names


def cmd_check(a):
    """The case files, the probe docs, the probes the Unity sources declare and the goldens agree. Needs nothing
    built."""
    problems = []
    all_runs = runs()
    ids = {r["id"] for r in all_runs}
    declared = declared_probes()
    for name, files in declared.items():
        if len(files) > 1:
            problems.append(f"probe {name} is declared more than once: {', '.join(files)}")
    used = {}
    for r in all_runs:
        where = f"cases/{r['id']}.json"
        problems += [f"{where}: {p}" for p in case_problems(r)]
        probe = r.get("probe")
        used.setdefault(probe, []).append(r["id"])
        if probe not in declared:
            problems.append(f"{where}: no [ConformanceProbe(\"{probe}\")] in tests/conformance/unity")
        if "golden" in r:
            if r["golden"] not in ids:
                problems.append(f"{where}: golden {r['golden']} is no run")
            elif r["golden"] == r["id"]:
                problems.append(f"{where}: golden names the run itself")
            elif "golden" in next(o for o in all_runs if o["id"] == r["golden"]):
                problems.append(f"{where}: golden {r['golden']} uses another run's golden itself")
        elif not (GOLDENS / f"{r['id']}.txt").is_file():
            problems.append(f"{where}: no golden goldens/{r['id']}.txt (conformance.py goldens {r['id']})")
    for name in sorted(declared):
        if name not in used:
            problems.append(f"probe {name} has no case in tests/conformance/cases")
        if not (PROBE_DOCS / f"{name}.md").is_file():
            problems.append(f"probe {name} has no tests/conformance/probes/{name}.md")
    for f in sorted(PROBE_DOCS.glob("*")):
        if f.suffix != ".md" or f.stem not in declared:
            problems.append(f"tests/conformance/probes/{f.name}: no such probe")
    for f in sorted(GOLDENS.glob("*")):
        if f.suffix != ".txt" or f.stem not in ids or "golden" in next(r for r in all_runs if r["id"] == f.stem):
            problems.append(f"goldens/{f.name}: no run records it")
    for f in sorted(CASES.glob("*")):
        if f.suffix != ".json":
            problems.append(f"cases/{f.name}: not a case file (cases/<id>.json)")
    for p in problems:
        print(f"  {p}")
    print(f"conformance: {len(all_runs)} runs of {len(used)} probes: "
          + (f"{len(problems)} problems" if problems else "ok"))
    sys.exit(1 if problems else 0)


def run_label(r):
    extra = []
    if r.get("build", "default") != "default":
        extra.append(f"{r['build']} build")
    if "golden" in r:
        extra.append(f"{r['golden']}'s golden")
    if "xfail" in r:
        extra.append("xfail")
    return f"`{r['id']}`" + (f" ({', '.join(extra)})" if extra else "")


def cmd_docs(a):
    """The probe table and the known differences, made from the probe docs and the case files (docs/conformance.md
    keeps the prose; this is the generated part, printed rather than checked in so probe PRs never conflict over it)."""
    by_probe = {}
    for r in runs():
        by_probe.setdefault(r["probe"], []).append(r)
    out = ["| Probe | What it checks | Runs |", "|---|---|---|"]
    for probe in sorted(by_probe):
        doc = PROBE_DOCS / f"{probe}.md"
        text = doc.read_text(encoding="utf-8").strip() if doc.is_file() else "(no tests/conformance/probes doc)"
        text = "<br>".join(" ".join(p.split()) for p in text.split("\n\n")).replace("|", "\\|")
        out.append(f"| `{probe}` | {text} | {', '.join(run_label(r) for r in by_probe[probe])} |")
    xfails = [r for rs in by_probe.values() for r in rs if "xfail" in r]
    out += ["", "Known differences (xfail):", ""]
    out += [f"- `{r['id']}`: {r['xfail']}" for r in sorted(xfails, key=lambda r: r["id"])] or ["- none"]
    print("\n".join(out))


def cmd_list(a):
    for r in runs():
        extra = f" build={r['build']}" if "build" in r else ""
        extra += f" golden={r['golden']}" if "golden" in r else ""
        extra += f" xfail: {r['xfail']}" if "xfail" in r else ""
        extra = (f" case={r['case']}" if "case" in r else "") + (f" ulps={r['ulps']}" if "ulps" in r else "") + extra
        print(f"{r['id']:<18} probe={r['probe']} fps={r['fps']}{extra}")


def project_dir():
    return "conformance-2020" if UNITY_VERSION == LEGACY_VERSION else "conformance"


def use_2020():
    global UNITY_SRC, UNITY_VERSION, CASES, PROBE_DOCS, GOLDENS, MANIFEST, PACK_ASSEMBLIES
    UNITY_VERSION = LEGACY_VERSION
    suite = SUITE / "2020"
    UNITY_SRC = suite / "unity"
    CASES, PROBE_DOCS, GOLDENS = suite / "cases", suite / "probes", suite / "goldens"
    MANIFEST = {"dependencies": {k: v for k, v in MANIFEST["dependencies"].items()
                                 if k not in ("com.unity.timeline", "com.unity.ugui")}}
    PACK_ASSEMBLIES = ["Assembly-CSharp"]


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", choices=["player", "goldens", "build", "test", "list", "check", "docs"])
    ap.add_argument("ids", nargs="*", help="goldens/test: only these runs (tests/conformance/cases/<id>.json)")
    ap.add_argument("--unity-2020", action="store_true", help="use the separate Unity 2020.3 PC project")
    ap.add_argument("--work", type=Path)
    ap.add_argument("--player", help="the conformance player folder")
    ap.add_argument("--unity", help="Unity.exe for the selected project (player)")
    ap.add_argument("--cecil", help="Mono.Cecil.dll (build)")
    ap.add_argument("--variant", choices=["default", "mono", "all"], help="build: which Radical build")
    ap.add_argument("--radical-exe", help="test: radical.exe (default: build/radical.exe)")
    ap.add_argument("--schemas", help="test: the type-tree schemas folder")
    ap.add_argument("--all", action="store_true", help="test: include opt-in physics and navigation probes")
    ap.add_argument("--strict", action="store_true", help="test: fail on missing fixtures and skips")
    ap.add_argument("--jobs", type=int, default=4, help="test: parallel Radical processes (default 4)")
    a = ap.parse_args(argv)
    if a.jobs < 1:
        ap.error("--jobs must be positive")
    if a.unity_2020:
        use_2020()
    if a.variant is None:
        a.variant = "mono" if a.unity_2020 else "all"
    if a.work is None:
        a.work = ROOT / "work" / project_dir()
    a.work = a.work.resolve()
    try:
        with ExitStack() as leases:
            if a.command == "test" and a.strict:
                prepare(a, leases)
            {"player": cmd_player, "goldens": cmd_goldens, "build": cmd_build, "test": cmd_test, "list": cmd_list,
             "check": cmd_check, "docs": cmd_docs}[a.command](a)
    except SystemExit as exc:
        if a.strict and exc.code == SKIP:
            sys.exit(1)
        raise


if __name__ == "__main__":
    main()
