"""Builds a game's code from Rewind-recovered IL into a GameAssembly.dll that radical.exe can run on PC.

    python -I tools/recovered/build.py --pack <game pack> [--work <dir>] [--arch x64|x86] [--config Release|Master]
                                       [--recovered <assembly>]... [stage ...]
    python -I tools/recovered/build.py tools [--pack <game pack> | --engine <dir> --cecil <dll>]

The game pack (docs/game-pack.md) comes from the game's port. It names the game's assemblies, the repair rules, the
pack's own passes, the compile-gate list, replacement assemblies, the toolchain (Rewind and its signature library, the
repair engine, Mono.Cecil, Unity's extracted editor) and the builds of the game the rules were written for.

Stages, in order (all of them but tools when none is named):

    tools     Compiles the repair driver (RecoveredRepairs.exe, ILDump.exe) from the repair engine, the pack's rules and
              passes, and Radical's driver and shape passes. The repair stage does this itself. With no pack it needs
              only the engine and Cecil (--engine, --cecil), and the driver then has no rules and no passes.
    recover   Rewind decompiles the game's binary and metadata into <work>/recovered/rewind. Before it reads the game,
              the install must pass the ownership check (check_game: Valve's steam_api64.dll, a build the pack lists).
              Rewind is given exactly the two files the check hashed, not the folder. --rewind-output <dir> takes an
              existing output instead (not a folder in the game install), copying only the pack's assemblies and what
              they reference, transitively; then the game isn't read.
    repair    The repair engine on Rewind's IL as Rewind wrote it, with no retargeting. For each pack assembly: its
              rules and the engine's family patterns, then its passes from the pack, then Radical's shape passes and
              the compile gate. The IL written must not name an assembly the pack forbids. An assembly with a
              replacement is compiled from the pack's sources instead (unless --recovered names it), and the
              assemblies the pack lists bind to it by name and full signature (Bind.cs). Writes <work>/recovered/il
              and the gap lists (gaps-<assembly>.txt: method, marker count).
    link      UnityLinker on the pack's assemblies as roots, against the IL2CPP Windows player's own engine modules
              and the unityaot-win32 class libraries, into <work>/recovered/<arch>-<config>/linked.
    il2cpp    il2cpp.exe converts and compiles (Bee, with the installed MSVC) for WindowsDesktop <arch>, with null and
              bounds checks on, as the editor sets them. A C++ error gates its method only if the pack's gate list
              names it.
    package   <work>/recovered-build/<arch>: GameAssembly.dll, baselib.dll (the player's), Data/il2cpp_data/
              {Metadata,Resources}, build-info.json and radical-manifest.txt (the SHA-256 of the DLL and of its
              metadata, which radical.exe checks).

Then run it with the user's own game data:

    RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<game folder>" \\
        --game-assembly <work>/recovered-build/x64/GameAssembly.dll \\
        --il2cpp-data <work>/recovered-build/x64/Data/il2cpp_data --frames 600

Nothing is written outside --work (default: this repo's work/). The pack and its toolchain are only read.

Owning the game is required. The recover stage refuses to read the game unless the install's steam_api64.dll (where the
pack says it is) passes radical.exe's own check (`radical.exe --check-steam-api`: WinVerifyTrust, signer O=Valve
Corp.), and the binary and metadata are a build the pack lists, by SHA-256. There is no switch to skip either check.

Two quirks of this machine: Bee runs each compile through "cmd.exe /c" whose AutoRun calls doskey, so il2cpp runs in a
folder holding a no-op doskey.cmd; and NoDefaultCurrentDirectoryInExePath is dropped from its environment.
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
sys.path.insert(0, str(HERE))
import pack as packs  # noqa: E402  (the game pack: docs/game-pack.md)

WORK = REPO / "work"  # --work replaces it
RADICAL_EXE = REPO / "build" / "radical.exe"
CSC = Path(r"C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe")
STAGES = ["recover", "repair", "link", "il2cpp", "package"]
# The repair engine's own sources, compiled with the driver. Its RepairsMain.cs is left out: the driver picks the rules
# per assembly.
ENGINE_FILES = ("Engine", "Edit", "IL", "Support", "Expr", "KnownBits", "Patterns")
# Radical's driver and shape passes (tools/recovered/repairs).
DRIVER_FILES = ("RecoveredRepairs.cs", "StructBits.cs", "Typing.cs", "Delegates.cs", "ArrayStores.cs", "Gate.cs",
                "AssemblyRefs.cs", "Bind.cs", "NoRules.cs")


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


def game_files(game, pack):
    """The two files the rules were written for, and the only ones Rewind is given: the game's binary and its
    metadata, where the pack says they are."""
    game = Path(game)
    return game / pack.binary, game / pack.metadata


def game_build(game, pack, files=None):
    """The build the install's binary and metadata are, by SHA-256, from the pack's list; raises Refused."""
    files = files or game_files(game, pack)
    for f in files:
        if not f.is_file():
            raise Refused(f"no {f}")
    hashes = tuple(sha256(f) for f in files)
    name = pack.builds.get(hashes)
    if not name:
        raise Refused(f"{files[0].name} {hashes[0]} and {files[1].name} {hashes[1]} are not a build the rules were "
                      f"written for ({', '.join(pack.builds.values())}); have Steam verify the game's files")
    return name


def check_game(game, pack):
    """Before anything reads the game: its installed steam_api64.dll must be Valve's, and its code a build the pack
    lists. Returns (the build's name, binary, metadata): the exact files it hashed, which are the only ones Rewind is
    given. Raises Refused. Radical does no Steam emulation and needs a genuine install (AGENTS.md)."""
    game = Path(game).resolve()
    dll = game / pack.steam_api
    if not dll.is_file():
        raise Refused(f"no {dll}")
    ok, why = valve_signed(dll)
    if not ok:
        raise Refused(f"{dll} is not Valve's ({why}); have it restored (Steam: Verify integrity of game files)")
    files = game_files(game, pack)
    return (game_build(game, pack, files),) + files


class Paths:
    """Where everything is: the toolchain (the command line's, else the pack's), Unity's files inside it, and the
    outputs under WORK."""

    def __init__(self, a, pack=None):
        tc = pack.toolchain if pack else {}

        def tool(key):
            given = getattr(a, key, None)
            return Path(given).resolve() if given else tc.get(key)

        self.pack = pack
        self.engine = tool("engine")
        self.cecil = tool("cecil")
        self.unity = tool("unity")
        self.rewind = tool("rewind")
        self.signatures = tool("signatures")
        game = getattr(a, "game", None) or (pack.install if pack else None)
        self.game = Path(game).resolve() if game else None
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
        if self.unity:
            self.bcl = self.unity / "MonoBleedingEdge/lib/mono/unityaot-win32"
            players = self.unity / "PlaybackEngines/windowsstandalonesupport/Variations"
            self.engine_managed = players / "il2cpp/Managed"
            self.variation = players / ("win64_player_nondevelopment_il2cpp" if a.arch == "x64" else "win32_player_nondevelopment_il2cpp")
            self.deploy = self.unity / "il2cpp/build/deploy"
        self.gate = self.root / "gate-work.txt"  # what this build gates: resolved from its errors, in the pack's list
        self.exe = self.bin / "RecoveredRepairs" / "RecoveredRepairs.exe"
        self.ildump = self.bin / "RecoveredRepairs" / "ILDump.exe"
        self.csc = CSC

    def need(self, *keys):
        """Exits unless each is known: a tool (from the command line or the pack's toolchain), the pack or the game."""
        missing = [k for k in keys if getattr(self, k) is None]
        if missing:
            sys.exit(f"no {', '.join(missing)}: give --pack, or " + " ".join(f"--{k} <path>" for k in missing))


# --- which assemblies each stage's output replaced -------------------------------------------------

# Each stage from repair on writes which pack assemblies it built from the pack's replacements (the others are Rewind's,
# repaired) next to its output, and each later stage checks its input's stamp against its own before it starts:
# `build.py package` alone after a build with --recovered would otherwise label that build wrongly in build-info.json.
STAMP = "replaced.txt"


def replaced_mode(names):
    return " ".join(sorted(names)) or "none"


def stamp_file(where):
    return Path(where) / STAMP


def write_stamp(where, mode):
    stamp_file(where).write_text(mode + "\n", encoding="utf-8")


def clear_stamp(where):
    f = stamp_file(where)
    if f.is_file():
        f.unlink()


def check_stamp(where, mode, stage, made_by):
    """Exits unless the stamp in `where` says `mode` (replaced_mode)."""
    f = stamp_file(where)
    if not f.is_file():
        sys.exit(f"{stage}: {where} has no {STAMP}: run the {made_by} stage first")
    got = f.read_text(encoding="utf-8").strip()
    if got != mode:
        sys.exit(f"{stage}: {where} was built with replacements for {got}, not {mode}; run from {made_by} on with the "
                 f"same --recovered options")


def replaced(p, a):
    """The pack assemblies this build takes from the pack's replacements: every one that has one, but --recovered."""
    return [x.name for x in p.pack.assemblies if x.replacement and x.name not in a.recovered]


# --- recover --------------------------------------------------------------------------------------

def rewind_command(p, binary, metadata, out):
    """Rewind on exactly these two files. Given a folder, Rewind searches it (GameInput.FromDirectory: the binary by
    ABI rank, then path length, and the shortest metadata path), so a stale copy elsewhere in the folder could be
    read instead of the checked pair. Given the binary and --metadata, it reads those two (FromLooseFiles)."""
    return [p.rewind, "decompile", binary, "--metadata", metadata, "-o", out,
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


def cached_assemblies(src, game, names):
    """The DLLs of a --rewind-output folder, each resolved and inside it. Raises Refused if the folder is the game
    install or inside it, lacks one of the named assemblies, or a file resolves elsewhere (a link)."""
    src = Path(src).resolve()
    game = Path(game).resolve()
    same = lambda x, y: os.path.normcase(x) == os.path.normcase(y)  # Windows paths ignore case
    if any(same(d, game) for d in (src, *src.parents)):
        raise Refused(f"{src} is inside the game install ({game}); give a Rewind output folder outside it")
    missing = [n for n in names if not (src / f"{n}.dll").is_file()]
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
    names = p.pack.names()
    if a.rewind_output:
        p.need("game")
        try:
            src, files = cached_assemblies(a.rewind_output, p.game, names)
        except Refused as e:
            sys.exit(f"refusing the Rewind output: {e}")
        # Only what the pipeline needs: the game assemblies and what they reference, transitively (Cecil, in the
        # repair tools). The engine and class library stubs among them are what the repair engine resolves against.
        exe = build_repairs(p)
        listing = p.root / "rewind-closure.txt"
        run([exe, "closure", src, *names], out=listing)
        lines = [l.strip() for l in listing.read_text(encoding="utf-8").splitlines() if l.strip()]
        found = [l for l in lines if not l.startswith("missing ")]
        unknown = [n for n in found if n not in files]
        if not all(n in found for n in names) or unknown:
            sys.exit(f"{src}: can't take the assemblies the game's code needs ({', '.join(unknown) or 'none listed'}); see {listing}")
        for l in lines:
            if l.startswith("missing "):
                log(f"  note: {src} has no {l[len('missing '):]}.dll, which the game's code references")
        dst = fresh(p.rewind_out / "assemblies")
        for n in found:
            shutil.copy2(files[n], dst / f"{n}.dll")
        (p.rewind_out / "source.txt").write_text(f"copied from {src}: {' '.join(found)}\n")
        log(f"recover: copied {len(found)} of the {len(files)} assemblies in {src}")
        return
    p.need("game")
    try:
        name, binary, metadata = check_game(p.game, p.pack)
        log(f"recover: {p.game} is {name}, with Valve's steam_api64.dll")
    except Refused as e:
        sys.exit(f"refusing to read the game: {e}")
    p.need("rewind", "signatures")
    if not p.rewind.is_file():
        sys.exit(f"no Rewind at {p.rewind} (the game pack's toolchain.rewind)")
    out = fresh(p.rewind_out)
    rewind_log = p.root / "rewind.log"
    run(rewind_command(p, binary, metadata, out), out=rewind_log)
    try:
        rewind_read(rewind_log, binary, metadata)
    except Refused as e:
        shutil.rmtree(out)
        sys.exit(f"refusing Rewind's output: {e}")
    if not all((out / "assemblies" / f"{n}.dll").is_file() for n in names):
        sys.exit(f"Rewind wrote no game assemblies into {out / 'assemblies'}; see {rewind_log}")


# --- repair ---------------------------------------------------------------------------------------

def build_repairs(p):
    """The repair engine's files, the pack's rules, Radical's driver and shape passes and the pack's passes, compiled
    with the .NET Framework's csc (C# 5) against Mono.Cecil 0.10.0-beta6, as the engine's own build does."""
    p.need("engine", "cecil")
    out = inside_work(p.bin / "RecoveredRepairs")
    out.mkdir(parents=True, exist_ok=True)
    shutil.copy2(p.cecil, out)
    engine = [p.engine / f"{n}.cs" for n in ENGINE_FILES]
    rules = list(p.pack.rules) if p.pack else []
    passes = list(p.pack.pass_sources) if p.pack else []
    src = engine + rules + [HERE / "repairs" / n for n in DRIVER_FILES] + passes
    run([p.csc, "-nologo", "-langversion:5", "-debug:pdbonly", f"-out:{p.exe}", f"-r:{p.cecil}", *src],
        out=p.root / "repairs-build.log")
    # ILDump: a method's IL, for reading a gap or a divergence against the native code.
    run([p.csc, "-nologo", "-langversion:5", f"-out:{p.ildump}", f"-r:{p.cecil}", *engine,
         HERE / "repairs" / "ILDump.cs", HERE / "repairs" / "NoRules.cs", *rules], out=p.root / "ildump-build.log")
    # What it was built from, for tests that build a driver of their own with a synthetic pass (build_driver).
    (out / "toolchain.json").write_text(json.dumps({"engine": str(p.engine), "cecil": str(p.cecil),
                                                    "pack": p.pack.name if p.pack else None}, indent=2) + "\n",
                                        encoding="utf-8")
    return p.exe


def build_driver(engine, cecil, out_dir, extra_sources, log_path):
    """A driver with no pack rules and the given extra sources (a test's synthetic passes), into out_dir; returns the
    exe. For tests: the build itself uses build_repairs."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(cecil, out_dir)
    exe = out_dir / "RecoveredRepairs.exe"
    src = [Path(engine) / f"{n}.cs" for n in ENGINE_FILES] + [HERE / "repairs" / n for n in DRIVER_FILES] + list(extra_sources)
    run([CSC, "-nologo", "-langversion:5", f"-out:{exe}", f"-r:{cecil}", *src], out=log_path)
    return exe


def stage_tools(p, a):
    p.root.mkdir(parents=True, exist_ok=True)
    build_repairs(p)
    log(f"tools: {p.exe}" + ("" if p.pack else " (no pack: no rules, no passes)"))


def stage_repair(p, a):
    exe = build_repairs(p)
    src = p.rewind_out / "assemblies"
    il = fresh(p.il)
    for f in src.glob("*.dll"):
        shutil.copy2(f, il)
    report = []
    count = lambda path: [l.split("\t") for l in path.read_text(encoding="utf-8").splitlines() if l.strip()]
    swap = replaced(p, a)
    for asm in p.pack.assemblies:
        name = asm.name
        before = p.root / f"gaps-{name}-rewind.txt"
        after = p.root / f"gaps-{name}.txt"
        run([exe, "gaps", src / f"{name}.dll", before], out=p.root / f"gaps-{name}-rewind.log")
        if name in swap:
            build_replacement(p, asm, il / f"{name}.dll")
            b = count(before)
            line = f"{name}: Rewind {len(b)} gap methods, {sum(int(x[1]) for x in b)} markers; replaced (the pack's replacement)"
            report.append(line)
            log("  " + line)
            continue
        run([exe, "apply", name, src / f"{name}.dll", il / f"{name}.dll", p.gate, *p.pack.driver_args(asm)],
            out=p.root / f"repair-{name}.log")
        run([exe, "gaps", il / f"{name}.dll", after], out=p.root / f"gaps-{name}.log")
        b, c = count(before), count(after)
        gated = [l[len("GATED "):] for l in (p.root / f"repair-{name}.log").read_text(encoding="utf-8").splitlines() if l.startswith("GATED ")]
        (p.root / f"gated-{name}.txt").write_text("".join(g + "\n" for g in gated), encoding="utf-8")
        line = (f"{name}: Rewind {len(b)} gap methods, {sum(int(x[1]) for x in b)} markers; "
                f"repaired {len(c)} gap methods, {sum(int(x[1]) for x in c)} markers; {len(gated)} methods gated")
        report.append(line)
        log("  " + line)
    (p.root / "gaps-summary.txt").write_text("\n".join(report) + "\n", encoding="utf-8")
    for asm in p.pack.assemblies:
        if asm.name not in swap:
            continue
        # The references these assemblies make into the replaced one were made against the shipped one: each must
        # bind to the replacement (name and full signature), or the link would fail or bind wrong.
        for user in asm.replacement.bound_by:
            bind_log = p.root / f"bind-{asm.name}.log" if len(asm.replacement.bound_by) == 1 else p.root / f"bind-{asm.name}-{user}.log"
            run([exe, "bind", il / f"{user}.dll", asm.name, il], out=bind_log)
            log("  " + bind_log.read_text(encoding="utf-8").splitlines()[-1])
    write_stamp(il, replaced_mode(swap))


def replacement_references(p, asm):
    """The replacement's references, each looked up by file name where UnityLinker looks: the class libraries, their
    facades and the player's engine modules."""
    dirs = (p.bcl, p.bcl / "Facades", p.engine_managed)
    out = []
    for r in asm.replacement.references:
        hit = next((d / r for d in dirs if (d / r).is_file()), None)
        if hit is None:
            sys.exit(f"{asm.name}'s replacement references {r}, which isn't in {', '.join(str(d) for d in dirs)}")
        out.append(hit)
    return out


def build_replacement(p, asm, out):
    """A pack assembly's replacement: the pack's C# sources as an assembly of the same name, compiled with the .NET
    Framework's csc (C# 5) against the class libraries and engine modules UnityLinker links it with."""
    p.need("unity")
    refs = replacement_references(p, asm)
    run([p.csc, "-nologo", "-nostdlib", "-noconfig", "-target:library", "-langversion:5", "-optimize+", "-debug:pdbonly",
         "-warnaserror+", f"-out:{out}", *[f"-r:{r}" for r in refs], *asm.replacement.sources],
        out=p.root / f"{asm.name}-build.log")


# --- link -----------------------------------------------------------------------------------------

def stage_link(p, a):
    p.need("unity")
    mode = replaced_mode(replaced(p, a))
    check_stamp(p.il, mode, "link", "repair")
    p.arch_dir.mkdir(parents=True, exist_ok=True)
    clear_stamp(p.arch_dir)
    names = p.pack.names()
    game = fresh(p.arch_dir / "input")
    for n in names:
        shutil.copy2(p.il / f"{n}.dll", game)
    linked = fresh(p.linked)
    search = ",".join(str(d) for d in (game, p.engine_managed, p.bcl, p.bcl / "Facades"))
    cmd = [p.deploy / "UnityLinker.exe", f"--search-directory={search}", f"--out={linked}"]
    cmd += [f"--include-unity-root-assembly={game / (n + '.dll')}" for n in names]
    cmd += ["--rule-set=Minimal", "--core-action=link", "--dotnetprofile=unityaot-win32", "--dotnetruntime=il2cpp",
            "--platform=WindowsDesktop", f"--architecture={a.arch}",
            f"--descriptor-directory={p.unity / 'il2cpp/LinkerDescriptors'}", "--strip-security", "--i18n=none"]
    run(cmd, out=p.arch_dir / "unitylinker.log")
    write_stamp(p.arch_dir, mode)  # beside linked/, which holds only what UnityLinker wrote
    log(f"  {len(list(linked.glob('*.dll')))} assemblies in {linked}")


# --- il2cpp ---------------------------------------------------------------------------------------

def stage_il2cpp(p, a):
    p.need("unity")
    mode = replaced_mode(replaced(p, a))
    check_stamp(p.arch_dir, mode, "il2cpp", "link")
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
            write_stamp(out, mode)
            return
        # C++ the compiler rejects: resolve each error to exactly one managed method (cpp_errors.resolve), check
        # the pack's gate list names it, gate it (Gate.cs), then repair, link and convert again. The compiler
        # stops after 100 errors in a file, so this can take a few rounds.
        import cpp_errors
        found = cpp_errors.scan(p.arch_dir / "il2cpp.log")
        if not found:
            sys.exit(f"il2cpp failed (exit {rc}) with no C++ error to map; see {p.arch_dir / 'il2cpp.log'}")
        cpp = p.il2cpp_out / "cpp"
        tables, methods = {}, {}
        for n in p.pack.names():
            listing = p.arch_dir / f"methods-{n}.tsv"
            with open(listing, "w", encoding="utf-8") as f:
                subprocess.run([p.ildump, "--methods", p.linked / f"{n}.dll"], stdout=f, check=True)
            methods[n] = cpp_errors.read_methods(listing)
            tables[n] = cpp_errors.codegen_table(cpp / f"{n}_CodeGen.c")
        try:
            resolved = cpp_errors.resolve(found, tables, methods)
            allowed = cpp_errors.read_gate_list(p.pack.gate) if p.pack.gate else set()
            wanted = cpp_errors.plan_gates(resolved, allowed)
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
    p.need("unity")
    swap = replaced(p, a)
    check_stamp(p.il2cpp_out, replaced_mode(swap), "package", "il2cpp")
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
        "pack": p.pack.name,
        "arch": a.arch,
        "config": a.config,
        "GameAssembly.dll": sha256(dst / "GameAssembly.dll"),
        "global-metadata.dat": sha256(data / "Metadata" / "global-metadata.dat"),
        "replaced": sorted(swap),
        "gaps": (p.root / "gaps-summary.txt").read_text(encoding="utf-8").splitlines() if (p.root / "gaps-summary.txt").is_file() else [],
    }
    (dst / "build-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
    # radical.exe checks this before it loads the DLL: the DLL and the metadata built with it, by SHA-256.
    (dst / "radical-manifest.txt").write_text(f"GameAssembly.dll {info['GameAssembly.dll']}\n"
                                              f"global-metadata.dat {info['global-metadata.dat']}\n", encoding="utf-8")
    log(f"package: {dst}")


def main():
    global WORK
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("stages", nargs="*", choices=["tools"] + STAGES + [[]], default=[])
    ap.add_argument("--pack", help="the game pack: a folder holding game-pack.json, or the file (docs/game-pack.md)")
    ap.add_argument("--work", help="where everything is written (default: this repo's work/)")
    ap.add_argument("--arch", choices=["x64", "x86"], default="x64")
    ap.add_argument("--config", choices=["Release", "Master"], default="Release")
    ap.add_argument("--game", help="the game install (default: the pack's game.install)")
    ap.add_argument("--recovered", action="append", default=[], metavar="ASSEMBLY",
                    help="build Rewind's repaired IL of this pack assembly instead of the pack's replacement (repeatable)")
    ap.add_argument("--rewind-output", help="use this Rewind output (an assemblies folder) instead of running Rewind")
    for k in packs.TOOLS:
        ap.add_argument(f"--{k}", help=f"instead of the pack's toolchain.{k}")
    a = ap.parse_args()
    if a.work:
        WORK = Path(a.work).resolve()
    stages = a.stages or STAGES
    if "tools" in stages and len(stages) > 1:
        sys.exit("the tools stage runs alone")
    pack = None
    if a.pack:
        try:
            pack = packs.load(a.pack)
        except packs.PackError as e:
            sys.exit(f"bad game pack: {e}")
    elif stages != ["tools"]:
        sys.exit("every stage but tools needs a game pack (--pack; docs/game-pack.md)")
    if pack:
        for name in a.recovered:
            asm = pack.assembly(name)
            if not asm or not asm.replacement:
                sys.exit(f"--recovered {name}: the pack has no replacement for it")
    p = Paths(a, pack)
    # A repair run starts the compile gate afresh: a rule may have made a gated method compile.
    if "repair" in stages and p.gate.is_file():
        p.gate.unlink()
    WORK.mkdir(parents=True, exist_ok=True)
    p.root.mkdir(parents=True, exist_ok=True)
    if pack:
        log(f"pack: {pack.name} ({pack.manifest})")
    for s in ["tools"] + STAGES:
        if s in stages:
            log(f"== {s}")
            globals()[f"stage_{s}"](p, a)


if __name__ == "__main__":
    main()
