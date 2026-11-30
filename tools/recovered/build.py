"""Builds T2D's code from Rewind-recovered IL into a GameAssembly.dll that radical.exe can run on PC.

    python -I tools/recovered/build.py [--arch x64|x86] [--config Release|Master] [stage ...]

Stages, in order (all of them when none is named):

    recover   Rewind (the T2D port's fork and its 6000.0.60f1 signature library) decompiles the shipped
              GameAssembly.dll and global-metadata.dat into work/recovered/rewind. Before it reads the game,
              the install must pass the ownership check (check_game: Valve's steam_api64.dll, the build the
              rules were written for). Rewind is given exactly the two files the check hashed, not the folder.
              --rewind-output <dir> takes an existing output instead (the port's work/recover/assemblies, made
              the same way; not a folder in the game install), copying only the game assemblies and what they
              reference; then the game isn't read.
    repair    The T2D port's repair engine on Rewind's IL as Rewind wrote it, with no 2018.2 retargeting:
              the port's rules and family patterns on Assembly-CSharp, the family patterns on InControl,
              this repo's own rules (tools/recovered/rules), and on Assembly-CSharp the platform pass
              (repairs/Platform.cs), which takes Steamworks out of the game's code. Writes work/recovered/il
              and the gap lists (gaps-<assembly>.txt, method and marker count).
    link      UnityLinker 6000.0.60f1 on Assembly-CSharp and InControl, against the IL2CPP Windows player's
              own engine modules and the unityaot-win32 class libraries, into work/recovered/<arch>/linked.
              Steamworks isn't a root and isn't on the search path: nothing names it after the platform pass.
    il2cpp    il2cpp.exe 6000.0.60f1 converts and compiles (Bee, with the installed MSVC) for
              WindowsDesktop <arch>, null and bounds checks on as the editor sets them.
    package   work/recovered-build/<arch>: GameAssembly.dll, baselib.dll (the player's, which is
              byte-identical to the game's), Data/il2cpp_data/{Metadata,Resources}, build-info.json and
              radical-manifest.txt (the SHA-256 of the DLL and of its metadata, which radical.exe checks).

Then run it with the user's own game data:

    RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<T2D folder>" \
        --game-assembly work/recovered-build/x64/GameAssembly.dll \
        --il2cpp-data work/recovered-build/x64/Data/il2cpp_data --frames 600

Nothing is written outside this repo's work/. The T2D port (MIT) is only read: its Rewind build, its
signature library, its repair engine's sources (compiled here into work/recovered/bin) and its Unity
6000.0.60f1 extraction. Paths: --port (default ../t2d-no-fate-vita next to this repo, or RADICAL_T2D_PORT),
--unity (default <port>/tools/external/unity-6000.0.60f1/Editor/Data), --game (default Steam's folder).

Steam: the recovered build never calls Steam (docs/recovered.md, "Steam"). Owning the game is still required,
so the recover stage refuses to read the game unless <data>/Plugins/x86_64/steam_api64.dll passes radical.exe's
own check (`radical.exe --check-steam-api`: WinVerifyTrust, signer O=Valve Corp.) and GameAssembly.dll and
global-metadata.dat are Steam build 24040403's by SHA-256. There is no switch to skip either check.

Two quirks of this machine, handled as the port's tools/assess/sigtest/build_sigtest.py does: Bee runs each
compile through "cmd.exe /c" whose AutoRun calls doskey, so il2cpp runs in a folder holding a no-op
doskey.cmd; and NoDefaultCurrentDirectoryInExePath is dropped from its environment.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
WORK = REPO / "work"
STEAM_GAME = Path(r"C:\Program Files (x86)\Steam\steamapps\common\Terminator 2D NO FATE")
# Steamworks isn't one: the platform pass takes it out of Assembly-CSharp, and nothing else names it.
GAME_ASSEMBLIES = ["Assembly-CSharp", "InControl"]
GAME_DATA = "Terminator 2D NO FATE_Data"
# The game's code the rules are written for, by the SHA-256 of GameAssembly.dll and of global-metadata.dat (an
# IL2CPP build has no Assembly-CSharp.dll): Steam build 24040403 (depot 1718464, manifest 503866610356912072),
# Unity 6000.0.60f1. The same pair as the T2D port's tools/downgrade/doctor.py (GAME_CODE).
KNOWN_BUILDS = {
    ("2d7f522d1035eb181dc4161b20b8ce5c822805f8217f0b6826e0802907892c8c",
     "fed567b826eff1310181c843ac25b449cc8119709329f5cedc177640521022be"): "Steam build 24040403",
}
RADICAL_EXE = REPO / "build" / "radical.exe"
# The methods the compile gate may stub, by full managed name; one that isn't listed stops the build.
GATE_LIST = HERE / "gate.txt"
STAGES = ["recover", "repair", "link", "il2cpp", "package"]


def default_port():
    env = os.environ.get("RADICAL_T2D_PORT")
    if env:
        return Path(env)
    # The repo may be a worktree under <projects>/radical/.claude/worktrees/<name>, or a T3 worktree under
    # <home>/.t3/worktrees/radical/<name> with the projects in <home>/.t3/projects.
    for parent in REPO.parents:
        for cand in (parent / "t2d-no-fate-vita", parent / "projects" / "t2d-no-fate-vita"):
            if (cand / "tools/downgrade/repairs/Engine.cs").is_file():  # the port's checkout, not a worktree folder
                return cand
    return REPO.parent / "t2d-no-fate-vita"


def log(msg):
    print(msg, flush=True)


def run(cmd, cwd=None, env=None, out=None, ok=(0,)):
    """Runs cmd; exits unless its code is in ok (ok=None: returns any code)."""
    cmd = [str(c) for c in cmd]
    log(f"> {Path(cmd[0]).name} {' '.join(cmd[1:4])}{' ...' if len(cmd) > 4 else ''}" + (f"  (log {out})" if out else ""))
    t = time.time()
    if out:
        with open(out, "w", encoding="utf-8", errors="replace") as f:
            rc = subprocess.run(cmd, cwd=cwd, env=env, stdout=f, stderr=subprocess.STDOUT).returncode
    else:
        rc = subprocess.run(cmd, cwd=cwd, env=env).returncode
    if ok is not None and rc not in ok:
        sys.exit(f"exit {rc}: {cmd[0]}" + (f" (log: {out})" if out else ""))
    log(f"  {time.time() - t:.1f} s")
    return rc


def inside_work(p):
    p = Path(p).resolve()
    if WORK.resolve() not in p.parents:
        sys.exit(f"refusing to write {p}: outside {WORK}")
    return p


def fresh(p):
    p = inside_work(p)
    if p.exists():
        shutil.rmtree(p)
    p.mkdir(parents=True)
    return p


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


# --- the ownership check ----------------------------------------------------------------------------

class Refused(Exception):
    pass


# radical.exe --check-steam-api prints "<file>: <why>" and exits 0 only for Valve's DLL; the why of a pass is this.
VALVE_OK = "valid, signed by O=Valve Corp."
CHECK_TIMEOUT = 60


def valve_signed(dll):
    """(ok, why) from radical.exe's own check of one file (hosts/pc: WinVerifyTrust, signer O=Valve Corp.). It passes
    only with exit 0 and the one line radical.exe prints for a pass; anything else, a timeout or a launch error
    included, is a refusal."""
    if not RADICAL_EXE.is_file():
        return False, f"no {RADICAL_EXE} to check it with (build it: cmake -G Ninja -B build && cmake --build build)"
    try:
        r = subprocess.run([str(RADICAL_EXE), "--check-steam-api", str(dll)], capture_output=True, text=True,
                           errors="replace", timeout=CHECK_TIMEOUT)
    except subprocess.TimeoutExpired:
        return False, f"{RADICAL_EXE.name} --check-steam-api gave no answer in {CHECK_TIMEOUT} s"
    except OSError as e:
        return False, f"{RADICAL_EXE.name} --check-steam-api didn't start ({e})"
    lines = r.stdout.strip().splitlines()
    if r.returncode != 0:
        return False, lines[-1] if lines else f"exit {r.returncode}, no output"
    expected = f"{dll}: {VALVE_OK}"
    if lines != [expected]:
        return False, f"exit 0, but it printed {r.stdout.strip()!r}, not {expected!r}"
    return True, lines[0]


def game_files(game):
    """The two files the rules were written for, and the only ones Rewind is given: GameAssembly.dll and its
    global-metadata.dat."""
    game = Path(game)
    return game / "GameAssembly.dll", game / GAME_DATA / "il2cpp_data" / "Metadata" / "global-metadata.dat"


def game_build(game, files=None):
    """The known build the install's GameAssembly.dll and global-metadata.dat are, by SHA-256; raises Refused."""
    files = files or game_files(game)
    for f in files:
        if not f.is_file():
            raise Refused(f"no {f}")
    hashes = tuple(sha256(f) for f in files)
    name = KNOWN_BUILDS.get(hashes)
    if not name:
        raise Refused(f"GameAssembly.dll {hashes[0]} and global-metadata.dat {hashes[1]} are not the build the rules "
                      f"were written for ({', '.join(KNOWN_BUILDS.values())}); have Steam verify the game's files")
    return name


def check_game(game):
    """Before anything reads the game: its installed steam_api64.dll must be Valve's, and its code the known build.
    Returns (the build's name, GameAssembly.dll, global-metadata.dat): the exact files it hashed, which are the only
    ones Rewind is given. Raises Refused. Radical does no Steam emulation and needs a genuine install (AGENTS.md)."""
    game = Path(game).resolve()
    dll = game / GAME_DATA / "Plugins" / "x86_64" / "steam_api64.dll"
    if not dll.is_file():
        raise Refused(f"no {dll}")
    ok, why = valve_signed(dll)
    if not ok:
        raise Refused(f"{dll} is not Valve's ({why}); have it restored (Steam: Verify integrity of game files)")
    files = game_files(game)
    return (game_build(game, files),) + files


class Paths:
    def __init__(self, a):
        self.port = Path(a.port).resolve()
        self.unity = Path(a.unity).resolve() if a.unity else self.port / "tools/external/unity-6000.0.60f1/Editor/Data"
        self.game = Path(a.game).resolve()
        self.arch = a.arch
        self.config = a.config
        self.root = WORK / "recovered"
        self.rewind_out = self.root / "rewind"
        self.il = self.root / "il"
        self.bin = self.root / "bin"
        self.arch_dir = self.root / f"{a.arch}-{a.config.lower()}"
        self.linked = self.arch_dir / "linked"
        self.il2cpp_out = self.arch_dir / "il2cpp"
        self.package = WORK / "recovered-build" / (a.arch if a.config == "Release" else f"{a.arch}-{a.config.lower()}")
        self.bcl = self.unity / "MonoBleedingEdge/lib/mono/unityaot-win32"
        players = self.unity / "PlaybackEngines/windowsstandalonesupport/Variations"
        self.engine_managed = players / "il2cpp/Managed"
        self.variation = players / ("win64_player_nondevelopment_il2cpp" if a.arch == "x64" else "win32_player_nondevelopment_il2cpp")
        self.deploy = self.unity / "il2cpp/build/deploy"
        self.rewind_exe = self.port / "tools/external/rewind/src/Rewind.Cli/bin/Release/net10.0/rewind.exe"
        self.signatures = self.port / "tools/rewind/signatures/unity-6000.0.60f1-windows-x64.sig"
        self.repairs_src = self.port / "tools/downgrade/repairs"
        self.cecil = self.port / "tools/external/mono.cecil-0.10.0-beta6/Mono.Cecil.dll"
        self.gate = self.root / "gate-work.txt"  # what this build gates: resolved from its errors, in GATE_LIST
        self.ildump = self.bin / "RecoveredRepairs" / "ILDump.exe"
        self.csc = Path(r"C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe")


# --- the InControl mode of each stage's output ------------------------------------------------------

# Each stage from repair on writes the --incontrol mode it built with next to its output, and each later stage checks
# its input's stamp against its own --incontrol before it starts: `build.py package` alone after a build with
# --incontrol recovered would otherwise label that build "replacement" in build-info.json.
STAMP = "incontrol-mode.txt"


def stamp_file(where):
    return Path(where) / STAMP


def write_stamp(where, mode):
    stamp_file(where).write_text(mode + "\n", encoding="utf-8")


def clear_stamp(where):
    f = stamp_file(where)
    if f.is_file():
        f.unlink()


def check_stamp(where, mode, stage, made_by):
    """Exits unless the stamp in `where` says `mode`."""
    f = stamp_file(where)
    if not f.is_file():
        sys.exit(f"{stage}: {where} has no {STAMP}: run the {made_by} stage first (with --incontrol {mode})")
    got = f.read_text(encoding="utf-8").strip()
    if got != mode:
        sys.exit(f"{stage}: {where} was built with --incontrol {got}, not {mode}; run from {made_by} on with "
                 f"--incontrol {mode}, or pass --incontrol {got}")


# --- recover --------------------------------------------------------------------------------------

def rewind_command(p, binary, metadata, out):
    """Rewind on exactly these two files. Given a folder, Rewind searches it (GameInput.FromDirectory: the binary by
    ABI rank, then path length, and the shortest metadata path), so a stale copy elsewhere in the folder could be
    read instead of the checked pair. Given the binary and --metadata, it reads those two (FromLooseFiles)."""
    return [p.rewind_exe, "decompile", binary, "--metadata", metadata, "-o", out,
            "--no-source", "--signatures", p.signatures]


def rewind_read(log_path, binary, metadata):
    """Raises Refused unless Rewind's log says it read exactly the checked files (its "binary:" and "metadata:"
    lines)."""
    seen = {}
    for line in Path(log_path).read_text(encoding="utf-8", errors="replace").splitlines():
        for key in ("binary:", "metadata:"):
            if line.startswith(key) and key not in seen:
                seen[key] = line[len(key):].strip().rsplit(" (", 1)[0]
    for key, want in (("binary:", binary), ("metadata:", metadata)):
        got = seen.get(key)
        if got is None or Path(got).resolve() != Path(want).resolve():
            raise Refused(f"Rewind read {key[:-1]} {got}, not the checked {want}")


def cached_assemblies(src, game):
    """The DLLs of a --rewind-output folder, each resolved and inside it. Raises Refused if the folder is the game
    install or inside it, lacks a game assembly, or a file resolves elsewhere (a link)."""
    src = Path(src).resolve()
    game = Path(game).resolve()
    same = lambda x, y: os.path.normcase(x) == os.path.normcase(y)  # Windows paths ignore case
    if any(same(d, game) for d in (src, *src.parents)):
        raise Refused(f"{src} is inside the game install ({game}); give a Rewind output folder outside it")
    missing = [n for n in GAME_ASSEMBLIES if not (src / f"{n}.dll").is_file()]
    if missing:
        raise Refused(f"{src} lacks {', '.join(missing)}")
    files = {}
    for f in sorted(src.glob("*.dll")):
        r = f.resolve()
        if r.parent != src or not r.is_file():
            raise Refused(f"{f} resolves to {r}, outside {src}")
        files[f.stem] = r
    return src, files


def stage_recover(p, a):
    if a.rewind_output:
        try:
            src, files = cached_assemblies(a.rewind_output, p.game)
        except Refused as e:
            sys.exit(f"refusing the Rewind output: {e}")
        # Only what the pipeline needs: the game assemblies and what they reference, transitively (Cecil, in the
        # repair tools). The engine and class library stubs among them are what the repair engine resolves against.
        exe = build_repairs(p)
        listing = p.root / "rewind-closure.txt"
        run([exe, "closure", src, *GAME_ASSEMBLIES], out=listing)
        lines = [l.strip() for l in listing.read_text(encoding="utf-8").splitlines() if l.strip()]
        names = [l for l in lines if not l.startswith("missing ")]
        unknown = [n for n in names if n not in files]
        if not all(n in names for n in GAME_ASSEMBLIES) or unknown:
            sys.exit(f"{src}: can't take the assemblies the game's code needs ({', '.join(unknown) or 'none listed'}); see {listing}")
        for l in lines:
            if l.startswith("missing "):
                log(f"  note: {src} has no {l[len('missing '):]}.dll, which the game's code references")
        dst = fresh(p.rewind_out / "assemblies")
        for n in names:
            shutil.copy2(files[n], dst / f"{n}.dll")
        (p.rewind_out / "source.txt").write_text(f"copied from {src}: {' '.join(names)}\n")
        log(f"recover: copied {len(names)} of the {len(files)} assemblies in {src}")
        return
    try:
        name, binary, metadata = check_game(p.game)
        log(f"recover: {p.game} is {name}, with Valve's steam_api64.dll")
    except Refused as e:
        sys.exit(f"refusing to read the game: {e}")
    if not p.rewind_exe.is_file():
        sys.exit(f"no Rewind at {p.rewind_exe} (the T2D port's setup builds it)")
    out = fresh(p.rewind_out)
    rewind_log = p.root / "rewind.log"
    run(rewind_command(p, binary, metadata, out), out=rewind_log)
    try:
        rewind_read(rewind_log, binary, metadata)
    except Refused as e:
        shutil.rmtree(out)
        sys.exit(f"refusing Rewind's output: {e}")
    if not all((out / "assemblies" / f"{n}.dll").is_file() for n in GAME_ASSEMBLIES):
        sys.exit(f"Rewind wrote no game assemblies into {out / 'assemblies'}; see {rewind_log}")


# --- repair ---------------------------------------------------------------------------------------

def build_repairs(p):
    """The port's engine (Engine, Edit, IL, Support, Expr, KnownBits, Patterns), the port's rules, this repo's
    rules and this repo's driver, compiled as the port's build.sh does (the .NET Framework's csc, C# 5,
    Mono.Cecil 0.10.0-beta6). The port's own driver (RepairsMain.cs) is left out: ours picks the rules per
    assembly."""
    out = inside_work(p.bin / "RecoveredRepairs")
    out.mkdir(parents=True, exist_ok=True)
    shutil.copy2(p.cecil, out)
    src = [p.repairs_src / f"{n}.cs" for n in ("Engine", "Edit", "IL", "Support", "Expr", "KnownBits", "Patterns")]
    src += sorted((p.repairs_src / "rules").glob("*.cs"))
    src += sorted((HERE / "rules").glob("*.cs"))
    src += [HERE / "repairs" / n for n in ("RecoveredRepairs.cs", "StructBits.cs", "Typing.cs", "Delegates.cs", "ArrayStores.cs", "Gate.cs", "SteamRefs.cs", "Platform.cs", "Bind.cs")]
    exe = out / "RecoveredRepairs.exe"
    run([p.csc, "-nologo", "-langversion:5", "-debug:pdbonly", f"-out:{exe}", f"-r:{p.cecil}", *src],
        out=p.root / "repairs-build.log")
    # ILDump: a method's IL, for reading a gap or a divergence against the native code.
    engine = [f for f in src if f.parent == p.repairs_src]
    run([p.csc, "-nologo", "-langversion:5", f"-out:{out / 'ILDump.exe'}", f"-r:{p.cecil}", *engine,
         HERE / "repairs" / "ILDump.cs", *sorted((p.repairs_src / "rules").glob("*.cs"))], out=p.root / "ildump-build.log")
    return exe


def stage_repair(p, a):
    exe = build_repairs(p)
    src = p.rewind_out / "assemblies"
    il = fresh(p.il)
    for f in src.glob("*.dll"):
        shutil.copy2(f, il)
    report = []
    count = lambda path: [l.split("\t") for l in path.read_text(encoding="utf-8").splitlines() if l.strip()]
    for name in GAME_ASSEMBLIES:
        before = p.root / f"gaps-{name}-rewind.txt"
        after = p.root / f"gaps-{name}.txt"
        run([exe, "gaps", src / f"{name}.dll", before], out=p.root / f"gaps-{name}-rewind.log")
        if name == "InControl" and a.incontrol == "replacement":
            build_incontrol(p, il / "InControl.dll")
            b = count(before)
            line = f"InControl: Rewind {len(b)} gap methods, {sum(int(x[1]) for x in b)} markers; replaced (tools/recovered/incontrol)"
            report.append(line)
            log("  " + line)
            continue
        run([exe, "apply", name, src / f"{name}.dll", il / f"{name}.dll", p.gate], out=p.root / f"repair-{name}.log")
        run([exe, "gaps", il / f"{name}.dll", after], out=p.root / f"gaps-{name}.log")
        b, c = count(before), count(after)
        gated = [l[len("GATED "):] for l in (p.root / f"repair-{name}.log").read_text(encoding="utf-8").splitlines() if l.startswith("GATED ")]
        (p.root / f"gated-{name}.txt").write_text("".join(g + "\n" for g in gated), encoding="utf-8")
        line = (f"{name}: Rewind {len(b)} gap methods, {sum(int(x[1]) for x in b)} markers; "
                f"repaired {len(c)} gap methods, {sum(int(x[1]) for x in c)} markers; {len(gated)} methods gated")
        report.append(line)
        log("  " + line)
    (p.root / "gaps-summary.txt").write_text("\n".join(report) + "\n", encoding="utf-8")
    if a.incontrol == "replacement":
        # Assembly-CSharp's references into InControl were made against the shipped one: each must bind to the
        # replacement (name and full signature), or the link would fail or bind wrong.
        run([exe, "bind", il / "Assembly-CSharp.dll", "InControl", il], out=p.root / "bind-InControl.log")
        log("  " + (p.root / "bind-InControl.log").read_text(encoding="utf-8").splitlines()[-1])
    write_stamp(il, a.incontrol)


def build_incontrol(p, out):
    """InControl's replacement (tools/recovered/incontrol, adapted from the T2D port's compat InControl): the
    subset of InControl the game uses, over Unity's Input, as an assembly named InControl. Compiled with the .NET
    Framework's csc (C# 5) against the IL2CPP Windows player's engine modules and unityaot-win32, which UnityLinker
    links it with."""
    src = sorted((HERE / "incontrol").glob("*.cs"))
    refs = [p.bcl / "mscorlib.dll", p.bcl / "System.dll", p.bcl / "System.Core.dll", p.bcl / "Facades/netstandard.dll",
            p.engine_managed / "UnityEngine.CoreModule.dll", p.engine_managed / "UnityEngine.InputLegacyModule.dll"]
    run([p.csc, "-nologo", "-nostdlib", "-noconfig", "-target:library", "-langversion:5", "-optimize+", "-debug:pdbonly",
         "-warnaserror+", f"-out:{out}", *[f"-r:{r}" for r in refs], *src], out=p.root / "incontrol-build.log")


# --- link -----------------------------------------------------------------------------------------

def stage_link(p, a):
    check_stamp(p.il, a.incontrol, "link", "repair")
    p.arch_dir.mkdir(parents=True, exist_ok=True)
    clear_stamp(p.arch_dir)
    game = fresh(p.arch_dir / "input")
    for n in GAME_ASSEMBLIES:
        shutil.copy2(p.il / f"{n}.dll", game)
    linked = fresh(p.linked)
    search = ",".join(str(d) for d in (game, p.engine_managed, p.bcl, p.bcl / "Facades"))
    cmd = [p.deploy / "UnityLinker.exe", f"--search-directory={search}", f"--out={linked}"]
    cmd += [f"--include-unity-root-assembly={game / (n + '.dll')}" for n in GAME_ASSEMBLIES]
    cmd += ["--rule-set=Minimal", "--core-action=link", "--dotnetprofile=unityaot-win32", "--dotnetruntime=il2cpp",
            "--platform=WindowsDesktop", f"--architecture={a.arch}",
            f"--descriptor-directory={p.unity / 'il2cpp/LinkerDescriptors'}", "--strip-security", "--i18n=none"]
    run(cmd, out=p.arch_dir / "unitylinker.log")
    write_stamp(p.arch_dir, a.incontrol)  # beside linked/, which holds only what UnityLinker wrote
    log(f"  {len(list(linked.glob('*.dll')))} assemblies in {linked}")


# --- il2cpp ---------------------------------------------------------------------------------------

def stage_il2cpp(p, a):
    check_stamp(p.arch_dir, a.incontrol, "il2cpp", "link")
    out = inside_work(p.il2cpp_out)
    out.mkdir(parents=True, exist_ok=True)
    clear_stamp(out)
    for sub in ("cpp", "Data", "symbols", "build"):
        if (out / sub).exists():
            shutil.rmtree(out / sub)
    (out / "doskey.cmd").write_bytes(b"@rem No-op stand-in for doskey, which the cmd AutoRun calls (see build.py).\r\n@exit /b 0\r\n")
    env = {k: v for k, v in os.environ.items() if k.lower() != "nodefaultcurrentdirectoryinexepath"}
    configuration = {"Release": "Release", "Master": "ReleasePlus"}[a.config]
    cmd = [p.deploy / "il2cpp.exe", "--convert-to-cpp", "--compile-cpp", f"--directory={p.linked}",
           f"--generatedcppdir={out / 'cpp'}", f"--data-folder={out / 'Data'}", f"--symbols-folder={out / 'symbols'}",
           f"--outputpath={out / 'build/GameAssembly.dll'}", f"--cachedirectory={out / 'cache'}",
           "--platform=WindowsDesktop", f"--architecture={a.arch}", f"--configuration={configuration}",
           f"--baselib-directory={p.variation}", "--incremental-g-c-time-slice=3",
           "--emit-null-checks", "--enable-array-bounds-check", "--dotnetprofile=unityaot-win32"]
    for attempt in range(1, 9):
        rc = run(cmd, cwd=out, env=env, out=p.arch_dir / "il2cpp.log", ok=None)
        if rc == 0:
            write_stamp(out, a.incontrol)
            return
        # C++ the compiler rejects: resolve each error to exactly one managed method (cpp_errors.resolve), check
        # the checked-in gate list names it, gate it (Gate.cs), then repair, link and convert again. The compiler
        # stops after 100 errors in a file, so this can take a few rounds.
        sys.path.insert(0, str(HERE))
        import cpp_errors
        found = cpp_errors.scan(p.arch_dir / "il2cpp.log")
        if not found:
            sys.exit(f"il2cpp failed (exit {rc}) with no C++ error to map; see {p.arch_dir / 'il2cpp.log'}")
        cpp = p.il2cpp_out / "cpp"
        tables, methods = {}, {}
        for n in GAME_ASSEMBLIES:
            listing = p.arch_dir / f"methods-{n}.tsv"
            with open(listing, "w", encoding="utf-8") as f:
                subprocess.run([p.ildump, "--methods", p.linked / f"{n}.dll"], stdout=f, check=True)
            methods[n] = cpp_errors.read_methods(listing)
            tables[n] = cpp_errors.codegen_table(cpp / f"{n}_CodeGen.c")
        try:
            resolved = cpp_errors.resolve(found, tables, methods)
            wanted = cpp_errors.plan_gates(resolved, cpp_errors.read_gate_list(GATE_LIST))
        except cpp_errors.ResolveError as e:
            sys.exit(f"il2cpp failed (exit {rc}); its C++ errors can't be gated:\n{e}")
        known = set(cpp_errors.read_gate_list(p.gate))
        new = [k for k in wanted if k not in known]
        if not new:
            sys.exit(f"il2cpp failed (exit {rc}) in methods already gated; see {p.arch_dir / 'il2cpp.log'}")
        with open(p.gate, "a", encoding="utf-8") as f:
            f.writelines(f"{asm}\t{name}\n" for asm, name in new)
        log(f"  round {attempt}: {len(new)} more methods to gate ({p.gate}); repairing and linking again")
        stage_repair(p, a)
        stage_link(p, a)
    sys.exit("il2cpp still fails after 8 rounds of gating")


# --- package --------------------------------------------------------------------------------------

def stage_package(p, a):
    check_stamp(p.il2cpp_out, a.incontrol, "package", "il2cpp")
    built = p.il2cpp_out / "build"
    dst = fresh(p.package)
    shutil.copy2(built / "GameAssembly.dll", dst)
    for extra in ("GameAssembly.pdb", "GameAssembly.map"):
        if (built / extra).is_file():
            shutil.copy2(built / extra, dst)
    shutil.copy2(p.variation / "baselib.dll", dst)
    data = dst / "Data" / "il2cpp_data"
    shutil.copytree(p.il2cpp_out / "Data" / "Metadata", data / "Metadata")
    if (p.il2cpp_out / "Data" / "Resources").is_dir():
        shutil.copytree(p.il2cpp_out / "Data" / "Resources", data / "Resources")
    if (p.il2cpp_out / "symbols").is_dir():
        shutil.copytree(p.il2cpp_out / "symbols", dst / "symbols")
    info = {
        "arch": a.arch,
        "config": a.config,
        "GameAssembly.dll": sha256(dst / "GameAssembly.dll"),
        "global-metadata.dat": sha256(data / "Metadata" / "global-metadata.dat"),
        "incontrol": a.incontrol,
        "gaps": (p.root / "gaps-summary.txt").read_text(encoding="utf-8").splitlines() if (p.root / "gaps-summary.txt").is_file() else [],
    }
    (dst / "build-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
    # radical.exe checks this before it loads the DLL: the DLL and the metadata built with it, by SHA-256.
    (dst / "radical-manifest.txt").write_text(f"GameAssembly.dll {info['GameAssembly.dll']}\n"
                                              f"global-metadata.dat {info['global-metadata.dat']}\n", encoding="utf-8")
    log(f"package: {dst}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("stages", nargs="*", choices=STAGES + [[]], default=[])
    ap.add_argument("--arch", choices=["x64", "x86"], default="x64")
    ap.add_argument("--config", choices=["Release", "Master"], default="Release")
    ap.add_argument("--port", default=str(default_port()))
    ap.add_argument("--unity")
    ap.add_argument("--game", default=str(STEAM_GAME))
    ap.add_argument("--incontrol", choices=["replacement", "recovered"], default="replacement",
                    help="InControl: the replacement over Unity's Input (tools/recovered/incontrol, the default), or Rewind's, repaired")
    ap.add_argument("--rewind-output", help="use this Rewind output (an assemblies folder) instead of running Rewind")
    a = ap.parse_args()
    stages = a.stages or STAGES
    p = Paths(a)
    # A repair run starts the compile gate afresh: a rule may have made a gated method compile.
    if "repair" in stages and p.gate.is_file():
        p.gate.unlink()
    WORK.mkdir(exist_ok=True)
    p.root.mkdir(parents=True, exist_ok=True)
    for s in STAGES:
        if s in stages:
            log(f"== {s}")
            globals()[f"stage_{s}"](p, a)


if __name__ == "__main__":
    main()
