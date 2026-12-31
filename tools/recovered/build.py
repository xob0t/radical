"""Builds a game's Mono or Rewind-recovered IL into GameAssembly.dll (Windows), GameAssembly.so (Linux),
a PS Vita VPK (armv7), or C++ sources for a static libnx build (switch-arm64).

    python -I tools/recovered/build.py --pack <game pack> [--work <dir>] [--arch x64|x86|linux-x64|armv7|switch-arm64]
                                       [--backend il2cpp|dn2cpp] [--config Release|Master]
                                       [--recovered <assembly>]... [stage ...]
    python -I tools/recovered/build.py tools [--pack <game pack> | [--engine <dir>] --cecil <dll>]
    python -I tools/recovered/build.py --api-version

The game pack (docs/game-pack.md) comes from the game's port. It names the game's assemblies, the repair rules, the
pack's own passes, the compile-gate list, replacement assemblies, the toolchain (Rewind and its signature library, the
repair engine, Mono.Cecil, Unity's extracted editor) and the builds of the game the rules were written for. A pack
that names no repair engine gets Radical's own (tools/recovered/engine).

Stages, in order (all of them but tools when none is named; vpk only for armv7):

    tools     Compiles the repair driver (RecoveredRepairs.exe, ILDump.exe) from the repair engine, the pack's rules and
              passes, and Radical's driver and shape passes. The repair stage does this itself. With no pack it needs
              only Cecil (--cecil; --engine, else Radical's engine), and the driver then has no rules and no passes.
    recover   Rewind decompiles the game's binary and metadata into <work>/recovered/rewind. Before it reads the game,
              the install must pass the build identity check (check_game: binary and metadata match a build the pack
              lists, by SHA-256). Rewind is given exactly the two files the check hashed, not the folder.
              --rewind-output <dir> takes the output of an earlier recover stage instead (its <work>/recovered/rewind,
              with the provenance record that stage wrote): the install must pass the same check and be the same build,
              and the files must be the ones recorded. Only the pack's assemblies and what they reference are copied.
    repair    The repair engine on Rewind's IL as Rewind wrote it, with no retargeting. For each pack assembly: its
              rules and the engine's family patterns, then its passes from the pack, then Radical's shape passes and
              the compile gate. An assembly with a replacement is compiled from the pack's sources instead (unless
              --recovered names it), and the assemblies the pack lists bind to it by name and full signature (Bind.cs).
              Every written assembly, repaired or replaced, is read back and must not name an assembly the pack forbids
              or P/Invoke a native module it forbids (RecoveredRepairs check). Writes <work>/recovered/il and the gap
              lists (gaps-<assembly>.txt: method, marker count).
    link      UnityLinker on the pack's assemblies as roots, against the IL2CPP Windows player's own engine modules
              and the unityaot-win32 class libraries, into <work>/recovered/<arch>-<config>/linked.
    il2cpp    il2cpp.exe converts and compiles (Bee, with the installed MSVC) for WindowsDesktop <arch>, with null and
              bounds checks on, as the editor sets them. A C++ error gates its method only if the pack's gate list
              names it.
    package   <work>/recovered-build/<arch>: GameAssembly.dll, baselib.dll (the player's), Data/il2cpp_data/
              {Metadata,Resources}, build-info.json and radical-manifest.txt (the SHA-256 of the DLL and of its
              metadata, which radical.exe checks).
    vpk       armv7 only: the package compiled with vitasdk GCC on the build host (the Vita host: --vita-host, else
              the local config, docs/local-config.md), with the dn2cpp runtime,
              upstream bdwgc on Radical's Vita platform layer (runtime/dn2cpp) and Radical's engine
              (hosts/vita/game.cmake), into <work>/recovered-build/armv7-dn2cpp/vpk/radical_vita_game.vpk
              (tools/recovered/vita.py).

--backend picks the AOT compiler: il2cpp (Unity's il2cpp.exe, the default on PC, whose GameAssembly.dll is the
reference radical.exe runs) or dn2cpp (Radical's clean-room MIT IL-to-C++17 backend with upstream bdwgc,
docs/aot-runtime.md). The armv7 target is the PS Vita, and it builds with dn2cpp only (the default there; the
libil2cpp Vita track is retired): link is the closure of the pack's assemblies (no UnityLinker), il2cpp transpiles
them with dn2cpp, and the vpk stage compiles the C++. Its package holds cpp/ and radical-game.txt, the host's
configuration from the pack's vita section (title ID, name, and where the port stages the game's data on the Vita).

The switch-arm64 target uses the same dn2cpp link and transpile stages and stops after package. The default
Release output is <work>/recovered-build/switch-arm64-dn2cpp/cpp/ plus build-info.json, radical-manifest.txt
and provenance.json beside it. Compile all cpp/*.cpp (including the registration and invoker units) as part
of the static libnx executable. The target C++ compiler supplies the 64-bit pointer size and structure layout.
When generating on Windows, the native host must supply the Windows CoreLib imports in cpp/pinvoke-symbols.txt
through its platform shim. Do not pass the corresponding Windows library names to the libnx linker.
No vita section, native compiler or remote build host is needed to generate the sources.

Each stage from recover on writes a provenance record beside its output (PROVENANCE): the pack's name and content
digest, the digest of the record before it, the replacements, the toolchain files that made it and the SHA-256 of each
output. Before a stage reads its input it checks the whole chain back to recover: every record there, its pack, its
replacements, the toolchain it shares with this stage, and that each output is still the file recorded. A stage that
starts removes its own record and those after it, and the package, so nothing built before it can be reused.

Then run it with the user's own game data:

    RADICAL_WINDOW=hidden RADICAL_AUDIO=null build/radical.exe --game "<game folder>" \\
        --game-assembly <work>/recovered-build/x64/GameAssembly.dll \\
        --il2cpp-data <work>/recovered-build/x64/Data/il2cpp_data --frames 600

Nothing is written outside --work (default: this repo's work/). The pack and its toolchain are only read.

Build identity is checked before reading the game: the recover stage refuses to read the game unless the install's
binary and metadata match a build the pack lists, by SHA-256 (a pack can list builds from any store, such as Steam or
GOG). Every file is resolved, links and junctions included, and must be a regular file inside the resolved install.
There is no switch to skip this check.

Two quirks of this machine: Bee runs each compile through "cmd.exe /c" whose AutoRun calls doskey, so il2cpp runs in a
folder holding a no-op doskey.cmd; and NoDefaultCurrentDirectoryInExePath is dropped from its environment.
"""

import argparse
import concurrent.futures
import hashlib
import importlib.util
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import time
import zipfile
from collections import namedtuple
from pathlib import Path, PureWindowsPath

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(HERE))
import pack as packs  # noqa: E402  (the game pack: docs/game-pack.md)
# The digest and provenance-record primitives (sha256, tree/file digests, output checks, Refused) live in
# provenance.py; build.py re-exports them so build.<name> keeps working for ports and tests.
from provenance import (  # noqa: E402,F401
    sha256,
    same_path,
    is_under,
    Refused,
    PROVENANCE,
    PROVENANCE_FORMAT,
    tree_digest,
    files_digest,
    file_or_none,
    outputs,
    check_outputs,
    check_recover_record,
)

API = json.loads((REPO / "tools" / "api.json").read_text(encoding="utf-8"))  # what ports check (docs/game-pack.md)
WORK = REPO / "work"  # --work replaces it
CSC = Path(r"C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe")
STAGES = ["recover", "repair", "link", "il2cpp", "package", "vpk"]
AOT_BACKENDS = ("il2cpp", "dn2cpp")  # il2cpp: Windows PC only
DN2CPP_PC_OPT_DEFAULT = "-O1"  # x64 / linux-x64 dn2cpp dev builds; --dn2cpp-opt / RADICAL_DN2CPP_OPT override it (the Vita: --vita-opt, -O2)
VITA_ARCH = "armv7"  # the PS Vita target: dn2cpp only
LINUX_ARCH = "linux-x64"  # native Linux x86-64 ELF GameAssembly.so: dn2cpp only
SWITCH_ARCH = "switch-arm64"  # C++ sources for a static libnx executable
SOURCE_ARCHES = (VITA_ARCH, SWITCH_ARCH)
# The repair engine's own sources, compiled with the driver. Its RepairsMain.cs is left out: the driver picks the rules
# per assembly.
ENGINE_FILES = ("Engine", "Edit", "IL", "Support", "Expr", "KnownBits", "Patterns")
# Radical's own copy of the engine (tools/recovered/engine/README.md): the engine when neither --engine nor the pack's
# toolchain.engine names one.
BUILTIN_ENGINE = HERE / "engine"
# Radical's driver and shape passes (tools/recovered/repairs).
DRIVER_FILES = ("RecoveredRepairs.cs", "StructBits.cs", "Typing.cs", "Delegates.cs", "ArrayStores.cs", "Gate.cs",
                "AssemblyRefs.cs", "PlatformStubs.cs", "Bind.cs", "NoRules.cs")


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


def _is_windows():
    return os.name == "nt"


def _find_csc():
    """Returns the C# compiler for repair tools and pack replacements (.NET Framework csc.exe on Windows,
    RADICAL_CSC / Mono csc / mcs on POSIX)."""
    env = os.environ.get("RADICAL_CSC")
    if env:
        return Path(env).resolve()
    if _is_windows():
        return CSC
    for name in ("csc", "mcs"):
        found = shutil.which(name)
        if found:
            return Path(found).resolve()
    return CSC


def _csc_debug_flag(csc_path):
    """Returns the debug info flag accepted by the C# compiler (csc.exe, Roslyn csc, or Mono mcs)."""
    if _is_windows():
        return "-debug:pdbonly"
    if Path(csc_path).stem.lower() == "mcs":
        return "-debug+"
    return "-debug:portable"


def _managed_cmd(exe, *args):
    """Command line to execute a .NET Framework tool (RecoveredRepairs.exe / ILDump.exe) on this OS."""
    if _is_windows():
        return [exe, *args]
    mono = os.environ.get("RADICAL_MONO") or shutil.which("mono")
    if not mono:
        sys.exit(f"running {Path(exe).name} on {sys.platform} requires Mono (install mono-runtime or set RADICAL_MONO)")
    return [mono, exe, *args]


def build_jobs():
    """Parallel compile jobs on this machine: RADICAL_BUILD_JOBS, else half the cores (the user's PC stays
    responsive). Every local compile build.py starts takes it: the generated units, the dn2cpp runtime's CMake
    build, the dn2cpp tool's dotnet build and its transpile (DOTNET_PROCESSOR_COUNT)."""
    v = os.environ.get("RADICAL_BUILD_JOBS", "")
    if v.isdigit() and int(v) > 0:
        return int(v)
    return max(1, (os.cpu_count() or 2) // 2)


def lower_priority():
    """Runs this build, and every process it starts (they inherit it), at RADICAL_BUILD_PRIORITY: idle (the
    default), below_normal or normal. Windows only; elsewhere the caller's nice value stands."""
    if os.name != "nt":
        return
    import ctypes
    classes = {"idle": 0x40, "below_normal": 0x4000, "normal": 0x20}
    want = os.environ.get("RADICAL_BUILD_PRIORITY", "idle").lower()
    if want not in classes:
        sys.exit(f"RADICAL_BUILD_PRIORITY={want}: use idle, below_normal or normal")
    k32 = ctypes.windll.kernel32
    # HANDLE is pointer-sized: without these, the pseudo-handle -1 goes out as a 32-bit int and the call fails.
    k32.GetCurrentProcess.restype = ctypes.c_void_p
    k32.SetPriorityClass.argtypes = (ctypes.c_void_p, ctypes.c_uint32)
    if not k32.SetPriorityClass(k32.GetCurrentProcess(), classes[want]):
        log(f"  RADICAL_BUILD_PRIORITY={want}: SetPriorityClass failed; compiling at the current priority")


# --- build identity check ---------------------------------------------------------------------------

# What check_game found: the build's name, and the exact files it checked, resolved: the binary and metadata (the only
# ones Rewind is given), and the SHA-256 of each.
Checked = namedtuple("Checked", "build binary metadata hashes")


def install_root(game):
    """The install folder, resolved; raises Refused unless it is a folder."""
    try:
        root = Path(game).resolve(strict=True)
    except OSError:
        raise Refused(f"no game install at {game}")
    if not root.is_dir():
        raise Refused(f"{root} is not a folder")
    return root


def install_file(root, rel):
    """root/rel, resolved (links and junctions followed), which must be a regular file inside the resolved install
    root; raises Refused. rel is a path the pack gave, relative to the install."""
    if PureWindowsPath(rel).anchor or ".." in PureWindowsPath(rel).parts:
        raise Refused(f"{rel} is not a path inside the install")
    f = Path(root) / rel
    try:
        r = f.resolve(strict=True)
    except OSError:
        raise Refused(f"no {f}")
    if not is_under(r, root):
        raise Refused(f"{f} resolves to {r}, outside the install {root}")
    if not stat.S_ISREG(os.stat(r).st_mode):
        raise Refused(f"{r} is not a regular file")
    return r


def install_dir(root, rel):
    """root/rel, resolved (links and junctions followed), which must be a directory inside the resolved install root;
    raises Refused."""
    if PureWindowsPath(rel).anchor or ".." in PureWindowsPath(rel).parts:
        raise Refused(f"{rel} is not a path inside the install")
    d = Path(root) / rel
    try:
        r = d.resolve(strict=True)
    except OSError:
        raise Refused(f"no {d}")
    if not is_under(r, root):
        raise Refused(f"{d} resolves to {r}, outside the install {root}")
    if not stat.S_ISDIR(os.stat(r).st_mode):
        raise Refused(f"{r} is not a folder")
    return r


def game_files(game, pack):
    """The two files the rules were written for, and the only ones Rewind is given: the game's binary and its
    metadata, where the pack says they are in the install, resolved and checked to be regular files inside it."""
    if pack.is_mono:
        raise Refused("game_files() is for il2cpp packs; mono packs check game.builds[*].files")
    root = install_root(game)
    return install_file(root, pack.binary), install_file(root, pack.metadata)


def game_build(game, pack, files=None):
    """The build the install's binary and metadata are, by SHA-256, from the pack's list; raises Refused. Returns
    (name, (binary hash, metadata hash))."""
    files = files or game_files(game, pack)
    hashes = tuple(sha256(f) for f in files)
    name = pack.builds.get(hashes)
    if not name:
        raise Refused(f"{files[0].name} {hashes[0]} and {files[1].name} {hashes[1]} are not a build the pack lists "
                      f"({', '.join(pack.builds.values())})")
    return name, hashes


def _check_mono_game(game, pack):
    """Build identity check for a direct-Mono pack (game.scripting == 'mono'): verifies managed_dir and matches
    SHA-256 of every file in one of game.builds inside the resolved install."""
    root = install_root(game)
    install_dir(root, pack.managed_dir)
    resolved = {}
    hashed = {}
    missing_err = None
    for key, build_name in pack.builds.items():
        all_ok = True
        for rel, want in key:
            if rel not in hashed:
                try:
                    f = install_file(root, rel)
                except Refused as e:
                    msg = str(e)
                    # Containment or file-type violations fail immediately; a missing file might belong to another build.
                    if "outside the install" in msg or "not a regular file" in msg or "not a path inside" in msg:
                        raise
                    if missing_err is None:
                        missing_err = msg
                    all_ok = False
                    break
                resolved[rel] = f
                hashed[rel] = sha256(f)
            if hashed[rel] != want:
                all_ok = False
                break
        if all_ok:
            bin_file = resolved.get(pack.binary.as_posix()) if pack.binary else None
            if bin_file is None and pack.binary is not None:
                bin_file = install_file(root, pack.binary)
            return Checked(build_name, bin_file, None, {"files": {rel: hashed[rel] for rel, _ in key}})
    if not hashed and missing_err is not None:
        raise Refused(missing_err)
    summary = ", ".join(f"{rel} {h}" for rel, h in sorted(hashed.items()))
    if missing_err is not None and not summary:
        raise Refused(missing_err)
    raise Refused(f"{summary or missing_err} are not a build the pack lists ({', '.join(pack.builds.values())})")


def check_game(game, pack):
    """Before anything reads the game: its build identity files must match a build the pack lists, by SHA-256, as
    regular files inside the resolved install. Returns a Checked. Raises Refused."""
    if pack.is_mono:
        return _check_mono_game(game, pack)
    files = game_files(game, pack)
    name, hashes = game_build(game, pack, files)
    return Checked(name, files[0], files[1], {"binary": hashes[0], "metadata": hashes[1]})


class Paths:
    """Where everything is: the toolchain (the command line's, else the pack's), Unity's files inside it, and the
    outputs under WORK. A tool is looked up, and its ${NAME} variables read, only when a stage uses it."""

    def __init__(self, a, pack=None):
        self.a = a
        self.pack = pack
        self._tools = {}
        self.arch = a.arch
        self.config = a.config
        self.backend = getattr(a, "backend", None) or default_backend(a.arch)
        self.dn2cpp_backend = self.backend == "dn2cpp"
        self.vita = a.arch == VITA_ARCH
        self.source_package = a.arch in SOURCE_ARCHES
        self.linux = a.arch == LINUX_ARCH
        self.ga_name = "GameAssembly.so" if self.linux else "GameAssembly.dll"
        self.root = WORK / "recovered"
        self.rewind_out = self.root / "rewind"
        self.il = self.root / "il"
        self.bin = self.root / "bin"
        arch_suffix = "-dn2cpp" if self.dn2cpp_backend else ""
        self.arch_dir = self.root / f"{a.arch}-{a.config.lower()}{arch_suffix}"
        self.linked = self.arch_dir / "linked"
        self.il2cpp_out = self.arch_dir / "il2cpp"
        pkg_name = f"{a.arch}{arch_suffix}" if a.config == "Release" else f"{a.arch}-{a.config.lower()}{arch_suffix}"
        self.package = WORK / "recovered-build" / pkg_name
        self.vpk = self.package / "vpk"
        self.gate = self.root / "gate-work.txt"  # shared with recovered/il: resolved from PC errors, in the pack's list
        self.exe = self.bin / "RecoveredRepairs" / "RecoveredRepairs.exe"
        self.ildump = self.bin / "RecoveredRepairs" / "ILDump.exe"
        self.csc = _find_csc()
        self.dn2cpp_project = REPO / "tools" / "dn2cpp-radical" / "RadicalDn2Cpp.csproj"
        self.dn2cpp_cli = self.dn2cpp_project.parent / "bin" / "Release" / "net11.0" / "dn2cpp.dll"

    def _tool(self, key):
        if key not in self._tools:
            given = getattr(self.a, key, None)
            if given:
                self._tools[key] = Path(given).resolve()
            elif self.pack:
                try:
                    self._tools[key] = self.pack.tool(key)
                except packs.PackError as e:
                    sys.exit(f"bad game pack: {e}")
            else:
                self._tools[key] = None
            if self._tools[key] is None and key == "engine":
                self._tools[key] = BUILTIN_ENGINE
        return self._tools[key]

    def try_tool(self, key):
        """Like _tool(key), but returns None instead of exiting when a pack's tool names an unset ${NAME}."""
        if key in self._tools:
            return self._tools[key]
        given = getattr(self.a, key, None)
        if given:
            self._tools[key] = Path(given).resolve()
            return self._tools[key]
        if self.pack:
            try:
                self._tools[key] = self.pack.tool(key)
            except packs.PackError:
                return None
        else:
            self._tools[key] = None
        if self._tools[key] is None and key == "engine":
            self._tools[key] = BUILTIN_ENGINE
        return self._tools[key]

    engine = property(lambda self: self._tool("engine"))
    cecil = property(lambda self: self._tool("cecil"))
    unity = property(lambda self: self._tool("unity"))
    rewind = property(lambda self: self._tool("rewind"))
    signatures = property(lambda self: self._tool("signatures"))

    @property
    def game(self):
        if "game" not in self._tools:
            given = getattr(self.a, "game", None)
            if given:
                self._tools["game"] = Path(given).resolve()
            else:
                try:
                    self._tools["game"] = self.pack.install() if self.pack else None
                except packs.PackError as e:
                    sys.exit(f"bad game pack: {e}")
        return self._tools["game"]

    @property
    def dn2cpp(self):
        if "dn2cpp" not in self._tools:
            given = getattr(self.a, "dn2cpp", None) or os.environ.get("RADICAL_DN2CPP_ROOT")
            if given:
                self._tools["dn2cpp"] = Path(given).resolve()
            else:
                # The nearest checkout that is the pinned base + patch (vita.dn2cpp_source); else the nearest one, which
                # the stages that use it refuse with what to do. A T3 worktree's own work/dn2cpp is often unpatched.
                # With RADICAL_DN2CPP_UNPINNED=1 (working on the patch) it's the nearest checkout, edits and all.
                import vita
                unpinned = os.environ.get("RADICAL_DN2CPP_UNPINNED") == "1"
                found = None
                fallback = None
                for base in (REPO, *REPO.parents):
                    for cand in (base / "work" / "dn2cpp", base / "projects" / "radical" / "work" / "dn2cpp"):
                        if (cand / "runtime" / "core" / "dn2cpp.h").is_file():
                            if unpinned:
                                found = cand.resolve()
                                break
                            try:
                                if vita.dn2cpp_source(cand, allow_unpinned=False)["pinned"]:
                                    found = cand.resolve()
                                    break
                            except vita.Failed:
                                pass
                            if fallback is None:
                                fallback = cand.resolve()
                    if found:
                        break
                self._tools["dn2cpp"] = found or fallback
        return self._tools["dn2cpp"]

    @property
    def dotnet(self):
        if "dotnet" not in self._tools:
            given = getattr(self.a, "dotnet", None) or os.environ.get("RADICAL_DOTNET")
            if given:
                self._tools["dotnet"] = Path(given).resolve()
            else:
                found = None
                exe_name = "dotnet.exe" if os.name == "nt" else "dotnet"
                for base in (REPO, *REPO.parents):
                    for cand in (base / "work" / "dotnet11" / exe_name,
                                 base / "projects" / "radical" / "work" / "dotnet11" / exe_name):
                        if cand.is_file():
                            found = cand.resolve()
                            break
                    if found:
                        break
                if found is None:
                    w = shutil.which("dotnet")
                    found = Path(w).resolve() if w else None
                self._tools["dotnet"] = found
        return self._tools["dotnet"]

    # Unity's files, inside toolchain.unity. bcl: what replacements compile against (in the repair stage, which every
    # arch shares); profile and link_bcl: what the PC link and il2cpp stages use (the Vita builds with dn2cpp).
    bcl = property(lambda self: self.unity / "MonoBleedingEdge/lib/mono/unityaot-win32")
    profile = "unityaot-win32"
    link_bcl = property(lambda self: self.unity / "MonoBleedingEdge/lib/mono" / self.profile)
    platform = property(lambda self: ("WindowsDesktop", self.arch))
    engine_managed = property(lambda self: self.unity / "PlaybackEngines/windowsstandalonesupport/Variations/il2cpp/Managed")
    variation = property(lambda self: self.unity / "PlaybackEngines/windowsstandalonesupport/Variations" /
                         ("win64_player_nondevelopment_il2cpp" if self.arch == "x64" else "win32_player_nondevelopment_il2cpp"))
    deploy = property(lambda self: self.unity / "il2cpp/build/deploy")

    def need(self, *keys):
        """Exits unless each is known: a tool (from the command line or the pack's toolchain), the pack or the game."""
        missing = [k for k in keys if getattr(self, k) is None]
        if missing:
            sys.exit(f"no {', '.join(missing)}: give --pack, or " + " ".join(f"--{k} <path>" for k in missing))


# --- provenance -------------------------------------------------------------------------------------

# Each stage from recover on writes one record beside its output, and checks the chain of records before it reads its
# input. A record is JSON: format, stage, the Radical API, the pack's name and content digest (pack.content_digest),
# `after` (the SHA-256 of the record before it), the replacements, the toolchain files that made it (SHA-256 of their
# contents), the stage's options and the SHA-256 of each output, relative to the stage's folder. The digest
# primitives and the output/recover-record checks are in provenance.py; record files, writing, invalidating
# and chain checks stay here.


def replaced(p, a):
    """The pack assemblies this build takes from the pack's replacements: every one that has one, but --recovered."""
    for x in p.pack.assemblies:
        if x.replacement and x.replacement.new_assembly and x.name in a.recovered:
            sys.exit(f"--recovered {x.name}: {x.name} is a pack-added new_assembly with no shipped copy")
    return sorted(x.name for x in p.pack.assemblies if x.replacement and x.name not in a.recovered)


def record_file(p, stage):
    """Where a stage's record is, and the folder its outputs are relative to."""
    return {
        "recover": (p.rewind_out / PROVENANCE, p.rewind_out),
        "repair": (p.il / PROVENANCE, p.il),
        "link": (p.arch_dir / "link-provenance.json", p.arch_dir),  # beside linked/, which holds only UnityLinker's
        "il2cpp": (p.il2cpp_out / PROVENANCE, p.il2cpp_out),
        "package": (p.package / PROVENANCE, p.package),
        "vpk": (p.vpk / PROVENANCE, p.vpk),
    }[stage]


# Which toolchain files each stage records, and checks against the records before it.
TOOLCHAIN = {
    "recover": ("rewind", "signatures"),
    "repair": ("engine", "cecil", "driver", "csc"),
    "link": ("unitylinker", "unity_libraries", "linker_descriptors"),
    "il2cpp": ("il2cpp", "unity_libraries", "player"),
    "package": ("player",),
}
# Static targets transpile locally. Only the Vita runs the additional vpk stage.
DN2CPP_TOOLCHAIN = {
    "link": ("engine_managed",),
    "il2cpp": ("dn2cpp_transpiler", "engine_managed"),
    "package": (),
    "vpk": ("dn2cpp", "radical_sources"),
}
DN2CPP_PC_TOOLCHAIN = {
    "link": ("engine_managed",),
    "il2cpp": ("dn2cpp_transpiler", "dn2cpp_runtime", "engine_managed"),
    "package": (),
}
UNITY_STAGES = frozenset(("link", "il2cpp", "package", "vpk"))
UNITY_TOOLCHAIN_KEYS = frozenset(("unitylinker", "unity_libraries", "linker_descriptors", "il2cpp", "player",
                                  "engine_managed", "dn2cpp_transpiler", "dn2cpp_runtime", "dn2cpp"))


def default_backend(arch):
    """Use dn2cpp on static targets and Linux, il2cpp on Windows."""
    return "dn2cpp" if arch in SOURCE_ARCHES or arch == LINUX_ARCH else "il2cpp"


def stage_toolchain(p, stage):
    if stage == "recover" and p.pack and p.pack.is_mono:
        return ()
    if p.dn2cpp_backend:
        table = DN2CPP_TOOLCHAIN if p.source_package else DN2CPP_PC_TOOLCHAIN
        if stage in table:
            keys = table[stage]
            if p.pack and (p.pack.is_mono or p.dn2cpp_backend) and p.try_tool("unity") is None:
                keys = tuple(k for k in keys if k != "engine_managed")
            return keys
    return TOOLCHAIN[stage]


def _dn2cpp_target_major(project_path):
    """Reads the target framework major version (e.g. 11 from <TargetFramework>net11.0</TargetFramework>)."""
    try:
        m = re.search(r"<TargetFramework>\s*net(\d+)\.", Path(project_path).read_text(encoding="utf-8"))
        return int(m.group(1)) if m else None
    except OSError:
        return None


def dotnet_framework_dir(dotnet_exe, target_major=None):
    """Finds the Microsoft.NETCore.App shared framework directory containing System.Private.CoreLib.dll
    that `dotnet_exe` loads under `--auto-ref`."""
    if not dotnet_exe:
        raise Refused("no .NET runtime executable (--dotnet or RADICAL_DOTNET)")
    exe = Path(dotnet_exe)
    if not exe.is_file():
        raise Refused(f"no dotnet executable at {exe}")

    def version_key(ver_str):
        core_str, sep, pre_str = ver_str.partition("-")
        core_nums = tuple(int(x) for x in re.findall(r"\d+", core_str))
        is_stable = 0 if sep else 1
        pre_parts = tuple(
            (0, int(tok)) if tok.isdigit() else (1, tok)
            for tok in re.split(r"[.-]", pre_str) if tok
        ) if sep else ()
        return (core_nums, is_stable, pre_parts)

    candidates = []
    shared = exe.resolve().parent / "shared" / "Microsoft.NETCore.App"
    if shared.is_dir():
        for entry in shared.iterdir():
            if entry.is_dir() and (entry / "System.Private.CoreLib.dll").is_file():
                candidates.append((entry.name, entry))
    if not candidates:
        try:
            r = subprocess.run([str(exe), "--list-runtimes"], capture_output=True, text=True, timeout=30)
            for line in r.stdout.splitlines():
                m = re.match(r"Microsoft\.NETCore\.App\s+(\S+)\s+\[(.+)\]", line.strip())
                if m:
                    d = Path(m.group(2)) / m.group(1)
                    if (d / "System.Private.CoreLib.dll").is_file():
                        candidates.append((m.group(1), d))
        except (OSError, subprocess.TimeoutExpired):
            pass
    if not candidates:
        raise Refused(f"no Microsoft.NETCore.App runtime with System.Private.CoreLib.dll found for {exe}")
    if target_major is not None:
        matching = [c for c in candidates if re.match(rf"^{target_major}\.", c[0])]
        if matching:
            candidates = matching
    candidates.sort(key=lambda c: version_key(c[0]))
    return candidates[-1][1]


DN2CPP_BCL_EXACT = frozenset((
    "mscorlib",
    "netstandard",
    "System",
    "WindowsBase",
    "Mono.Security",
    "Mono.Posix",
    "Mono.Btls.Interface",
    "Mono.Simd",
    "Mono.WebBrowser",
))
DN2CPP_BCL_PREFIXES = ("System.", "Microsoft.")


def is_dn2cpp_bcl(asm_name):
    """Whether `asm_name` (without .dll) is a BCL/runtime assembly resolved via dn2cpp `--auto-ref`."""
    return asm_name in DN2CPP_BCL_EXACT or asm_name.startswith(DN2CPP_BCL_PREFIXES)


def check_dn2cpp_closure_missing(listing_text):
    """Validates `missing <name>` lines from `RecoveredRepairs closure` for the dn2cpp backend.
    BCL assemblies resolved via `--auto-ref` are expected; any missing Unity or game dependency fails."""
    unexpected = []
    for raw in listing_text.splitlines():
        line = raw.strip()
        if not line.startswith("missing "):
            continue
        asm = line[len("missing "):].strip()
        if is_dn2cpp_bcl(asm):
            continue
        unexpected.append(asm)
    if unexpected:
        raise Refused(f"link (dn2cpp): closure reported missing non-BCL dependencies: {', '.join(sorted(set(unexpected)))}")


def toolchain(p, keys):
    out = {}
    deploy_cache = None

    def deploy_digest():
        nonlocal deploy_cache
        if deploy_cache is None:
            deploy_cache = str(tree_digest(p.deploy))
        return deploy_cache

    for k in keys:
        if k == "rewind":
            if not Path(p.rewind).is_file():
                raise Refused(f"no {p.rewind}")
            out[k] = sha256(p.rewind)
        elif k == "signatures":
            if not Path(p.signatures).is_file():
                raise Refused(f"no {p.signatures}")
            out[k] = sha256(p.signatures)
        elif k == "engine":
            out[k] = files_digest([p.engine / f"{n}.cs" for n in ENGINE_FILES])
        elif k == "cecil":
            if not Path(p.cecil).is_file():
                raise Refused(f"no {p.cecil}")
            out[k] = sha256(p.cecil)
        elif k == "driver":
            out[k] = files_digest([HERE / "repairs" / n for n in DRIVER_FILES])
        elif k == "csc":
            if not Path(p.csc).is_file():
                raise Refused(f"no {p.csc}")
            out[k] = sha256(p.csc)
        elif k == "unitylinker":
            if not (p.deploy / "UnityLinker.exe").is_file():
                raise Refused(f"no {p.deploy / 'UnityLinker.exe'}")
            out[k] = deploy_digest()
        elif k == "linker_descriptors":
            out[k] = str(tree_digest(p.unity / "il2cpp" / "LinkerDescriptors"))
        elif k == "il2cpp":
            if not (p.deploy / "il2cpp.exe").is_file():
                raise Refused(f"no {p.deploy / 'il2cpp.exe'}")
            il2cpp_root = p.unity / "il2cpp"
            parts = [
                ("deploy", deploy_digest()),
                ("extra_types", str(file_or_none(il2cpp_root / "il2cpp_default_extra_types.txt"))),
                ("libil2cpp", str(tree_digest(il2cpp_root / "libil2cpp"))),
                ("external", str(tree_digest(il2cpp_root / "external"))),
            ]
            h = hashlib.sha256()
            for name, val in parts:
                h.update(f"{name}\0{val}\n".encode("utf-8"))
            out[k] = h.hexdigest()
        elif k == "unity_libraries":
            out[k] = ":".join(str(tree_digest(d, "*.dll")) for d in (p.link_bcl, p.engine_managed))
        elif k == "player":
            out[k] = str(tree_digest(p.variation))
        elif k == "engine_managed":
            if p.unity is None or not p.engine_managed.is_dir():
                raise Refused(f"no Unity engine modules at {p.engine_managed if p.unity else '--unity'}")
            out[k] = str(tree_digest(p.engine_managed, "UnityEngine*.dll"))
        elif k == "dn2cpp_transpiler":
            if not p.dn2cpp:
                raise Refused("no dn2cpp checkout (--dn2cpp or work/dn2cpp)")
            import vita
            try:
                dn_source = vita.dn2cpp_source(p.dn2cpp)
            except vita.Failed as e:
                raise Refused(str(e))
            fw_dir = dotnet_framework_dir(p.dotnet, target_major=_dn2cpp_target_major(p.dn2cpp_project))
            h = hashlib.sha256()
            h.update(f"dn2cpp_source\0{json.dumps(dn_source, sort_keys=True)}\n".encode("utf-8"))
            for label, folder, pat in (
                ("radical_backend_cs", p.dn2cpp_project.parent, "*.cs"),
                ("radical_backend_proj", p.dn2cpp_project.parent, "*.csproj"),
                ("dn2cpp_src_cs", p.dn2cpp / "src" / "Dn2Cpp.Transpiler", "*.cs"),
                ("dn2cpp_src_proj", p.dn2cpp / "src" / "Dn2Cpp.Transpiler", "*.csproj"),
                ("dn2cpp_runtime_cs", p.dn2cpp / "src" / "Dn2Cpp.Runtime", "*.cs"),
                ("dn2cpp_runtime_proj", p.dn2cpp / "src" / "Dn2Cpp.Runtime", "*.csproj"),
                ("dotnet_framework_dlls", fw_dir, "*.dll"),
            ):
                if not folder.is_dir():
                    raise Refused(f"dn2cpp_transpiler: missing {label} directory {folder}")
                # The SDK writes generated C# under obj/. A VPK build can reuse a package
                # in another checkout without building the transpiler there first.
                skip = ("bin", "obj") if pat in ("*.cs", "*.csproj") else ()
                digest = tree_digest(folder, pat, exclude_dirs=skip)
                h.update(f"{label}\0{digest}\n".encode("utf-8"))
            out[k] = h.hexdigest()
        elif k == "dn2cpp":
            import vita
            try:
                out[k] = vita.dn2cpp_digest(p.dn2cpp)
            except vita.Failed as e:
                raise Refused(str(e))
        elif k == "dn2cpp_runtime":
            if not p.dn2cpp:
                raise Refused("no dn2cpp checkout (--dn2cpp or work/dn2cpp)")
            import vita
            try:
                dn_dig = vita.dn2cpp_digest(p.dn2cpp, vita.DN2CPP_PC_PARTS)
            except vita.Failed as e:
                raise Refused(str(e))
            rad_dn_dir = REPO / "runtime" / "dn2cpp"
            h = hashlib.sha256()
            h.update(f"dn2cpp\0{dn_dig}\n".encode("utf-8"))
            h.update(f"pc_cxx\0{_pc_cxx_identity()}\n".encode("utf-8"))
            # The bridge includes the platform mutex from outside runtime/dn2cpp.
            core = REPO / "runtime" / "core"
            h.update(files_digest([core / "mutex.h", core / "thread_sema.h"]).encode("ascii"))
            for pat in ("*.h", "*.cpp", "*.c", "*.inc"):
                h.update(f"radical_dn2cpp_{pat}\0{tree_digest(rad_dn_dir, pat)}\n".encode("utf-8"))
            out[k] = h.hexdigest()
        elif k == "radical_sources":
            import vita
            out[k] = vita.content_digest(vita.source_files())
    return out


def write_record(p, a, stage, after, outs, toolchain_keys=None, extra=None):
    path, folder = record_file(p, stage)
    rec = {
        "format": PROVENANCE_FORMAT,
        "stage": stage,
        "radical_api": API["pipeline"],
        "pack": {"name": p.pack.name, "digest": p.pack.digest},
        "after": after,
        "replaced": replaced(p, a) if stage != "recover" else None,
        "arch": a.arch if stage in ("link", "il2cpp", "package", "vpk") else None,
        "config": a.config if stage in ("link", "il2cpp", "package", "vpk") else None,
        "toolchain": toolchain(p, stage_toolchain(p, stage) if toolchain_keys is None else toolchain_keys),
        "outputs": outputs(folder, outs),
    }
    if p.dn2cpp_backend and stage in ("link", "il2cpp", "package", "vpk"):
        rec["backend"] = "dn2cpp"
    rec.update(extra or {})
    inside_work(path).write_text(json.dumps(rec, indent=2) + "\n", encoding="utf-8")
    return sha256(path)


def invalidate(p, stage):
    """A stage that starts: its record and every later stage's go, and the package with them (for the vpk stage, only
    its own output inside the package)."""
    for s in STAGES[STAGES.index(stage):]:
        f = record_file(p, s)[0]
        if f.is_file():
            inside_work(f).unlink()
    target = p.vpk if stage == "vpk" else p.package
    if target.exists():
        shutil.rmtree(inside_work(target))


def read_record(p, stage):
    path, folder = record_file(p, stage)
    if not path.is_file():
        raise Refused(f"{folder} has no provenance record ({path.name}): run the {stage} stage first")
    try:
        rec = json.loads(path.read_text(encoding="utf-8"))
    except ValueError as e:
        raise Refused(f"{path}: {e}")
    if not isinstance(rec, dict) or rec.get("format") != PROVENANCE_FORMAT or rec.get("stage") != stage:
        raise Refused(f"{path} is not a format {PROVENANCE_FORMAT} record of the {stage} stage; run from {stage} on")
    if rec.get("radical_api") != API["pipeline"]:
        raise Refused(f"{path} was written by Radical pipeline API {rec.get('radical_api')!r}, not {API['pipeline']}; "
                      f"run from {stage} on")
    return rec, sha256(path), folder


def _verify_shader_cache_keys_if_possible(p, a, have_keys):
    """Runs PC --export-cg-jobs when radical.exe, schemas, and a game install (*_Data) are available.
    Returns (total_jobs, missing_jobs) or None when PC verification inputs are unavailable.
    Raises precompile_shaders.PrecompileError if explicit options are invalid or export/freshness fails."""
    import precompile_shaders as precomp  # noqa: E402
    explicit_exe = getattr(a, "radical_exe", None)
    rad_exe = Path(explicit_exe) if explicit_exe else precomp.default_radical_exe()
    if explicit_exe and (not rad_exe or not rad_exe.is_file()):
        raise precomp.PrecompileError(f"--radical-exe not found: {explicit_exe}")
    explicit_schemas = getattr(a, "schemas", None)
    schemas_dir = Path(explicit_schemas) if explicit_schemas else precomp.default_schemas_dir()
    if explicit_schemas and (not schemas_dir or not schemas_dir.is_dir()):
        raise precomp.PrecompileError(f"--schemas folder not found: {explicit_schemas}")
    game_dir = p.game if p.game and Path(p.game).is_dir() and any(Path(p.game).glob("*_Data")) else None
    if not rad_exe or not rad_exe.is_file() or not schemas_dir or not schemas_dir.is_dir() or not game_dir:
        return None
    _, jobs, missing = precomp.verify_keys_cover_game(
        have_keys,
        game_dir,
        schemas_dir=schemas_dir,
        cg_programs=p.pack.vita.cg_programs if p.pack and p.pack.vita else None,
        radical_exe=rad_exe,
    )
    return len(jobs), missing


def _verify_packaged_shader_cache(p, a, rec):
    """Verifies an already-packaged shader-cache.bin against current Radical shader sources.
    Returns the verified shader-cache.bin SHA-256 when accepted via exact --export-cg-jobs key check
    despite a different shader_sources digest, else None. Raises Refused if stale or missing keys."""
    outputs = rec.get("outputs") or {}
    if rec.get("shader_cache_sources") is None and "shader-cache.bin" not in outputs:
        return None
    import precompile_shaders as precomp  # noqa: E402
    try:
        want_ss = precomp.shader_sources_digest()
    except precomp.PrecompileError as e:
        raise Refused(f"package: {e}")
    if rec.get("shader_cache_sources") == want_ss:
        return None
    if "cg-jobs.bin" in outputs:
        raise Refused("package: first-launch shader list is stale. Rebuild the PC host and run package again.")
    pack_path = p.package / "shader-cache.bin"
    pack_sha = outputs.get("shader-cache.bin")
    if pack_path.is_file() and pack_sha:
        pack_bytes = pack_path.read_bytes()
        if hashlib.sha256(pack_bytes).hexdigest() == pack_sha:
            try:
                have_keys = precomp.parse_cache_pack_keys(pack_bytes)
                checked = _verify_shader_cache_keys_if_possible(p, a, have_keys)
            except precomp.PrecompileError as e:
                raise Refused(f"package: shader cache key check failed: {e}")
            if checked is not None:
                total, missing = checked
                if not missing:
                    log(f"package: exact key check verified all {total} exported shader keys in shader-cache.bin "
                        "(shader_sources digest differed)")
                    return pack_sha
                raise Refused(f"package: pre-compiled shader cache is {precomp.format_missing_keys(missing, total)}")
    raise Refused("package: pre-compiled shader cache was made with other Radical shader sources "
                  "(rebuild PC radical.exe and pass --radical-exe, or re-run precompile_shaders.py)")


def check_chain(p, a, stage, _verified_out=None):
    """Before `stage` reads its input: the records of every stage before it, back to recover, each one the one its
    successor was made after, each one's outputs unchanged, each one made with this pack's content (recover: this
    pack's name and one of its builds), these replacements, this arch and config, the gate list, replacement
    references, and the toolchain (every Unity key for Unity stages, plus repair's driver/csc and engine/cecil when
    configured). Returns the digest of the record just before it. Exits if anything doesn't fit."""
    upto = STAGES.index(stage)
    upstream = STAGES[:upto]
    want = replaced(p, a)
    after = None
    try:
        needed_keys = list(stage_toolchain(p, stage))
        if stage in UNITY_STAGES:
            for s in upstream:
                for k in stage_toolchain(p, s):
                    if k in UNITY_TOOLCHAIN_KEYS and k not in needed_keys:
                        needed_keys.append(k)
        if "repair" in upstream:
            for k in ("driver", "csc"):
                if k not in needed_keys:
                    needed_keys.append(k)
            for k in ("engine", "cecil"):
                if k not in needed_keys and p.try_tool(k) is not None:
                    needed_keys.append(k)
        mine = toolchain(p, needed_keys)
        for s in upstream:
            rec, digest, folder = read_record(p, s)
            if rec.get("after") != after:
                raise Refused(f"{s}: made after another {STAGES[STAGES.index(s) - 1]} stage's output; run from "
                              f"{STAGES[STAGES.index(s) - 1]} on")
            if s == "recover":
                check_recover_record(rec, p.pack)
                check_outputs(rec, folder, s, exact=(folder / "assemblies", "*.dll"))
            else:
                if rec.get("pack") != {"name": p.pack.name, "digest": p.pack.digest}:
                    raise Refused(f"{s}: built with another pack, or another version of it ({rec.get('pack')}); run "
                                  f"from repair on")
                if rec.get("replaced") != want:
                    raise Refused(f"{s}: built with replacements for {' '.join(rec.get('replaced') or []) or 'none'}, "
                                  f"not {' '.join(want) or 'none'}; run from repair on with the same --recovered options")
                if s in ("link", "il2cpp", "package", "vpk") and (rec.get("arch"), rec.get("config")) != (a.arch, a.config):
                    raise Refused(f"{s}: built for {rec.get('arch')} {rec.get('config')}")
                if s in ("link", "il2cpp", "package", "vpk") and (rec.get("backend") or "il2cpp") != p.backend:
                    raise Refused(f"{s}: built for backend {rec.get('backend') or 'il2cpp'!r}, not {p.backend!r}")
                if s == "repair":
                    if rec.get("gate") != file_or_none(p.gate):
                        raise Refused(f"repair: built with another gate list than {p.gate}; run from repair on")
                    if want and (p.try_tool("unity") is not None or p.pack.is_mono
                                 or (p.dn2cpp_backend and "replacement_references" in rec)):
                        built = repair_outputs(p, want)
                        cur_refs = {asm.name: replacement_reference_record(
                                        resolve_replacement_references(p, asm, want, built))
                                    for asm in p.pack.assemblies if asm.name in want}
                        if rec.get("replacement_references") != cur_refs:
                            raise Refused("repair: built with other replacement references; run from repair on")
                if s == "package" and p.vita and p.pack.vita:
                    # The game's Cg programs aren't in the pack's digest, so a package made before a .cg file changed
                    # would pass every check above: its record's fingerprint must be the pack's files' as they are now.
                    try:
                        want_cg = (packs.cg_programs_digest(p.pack.vita.cg_programs)
                                   if p.pack.vita.cg_programs else None)
                    except packs.PackError as e:
                        raise Refused(f"package: {e}")
                    if rec.get("cg_programs") != want_cg:
                        raise Refused(f"package: made with other Cg programs than {p.pack.vita.cg_programs or 'none'} "
                                      "(a file the manifest names, or the manifest, changed since); run from package on")
                    verified_sha = _verify_packaged_shader_cache(p, a, rec)
                    if verified_sha is not None and _verified_out is not None:
                        _verified_out["shader_cache_sha256"] = verified_sha
                if s == "il2cpp" and p.dn2cpp_backend:
                    want_pl = []
                    for pl in getattr(a, "preserve_list", None) or ():
                        pl_path = Path(pl).resolve()
                        if not pl_path.is_file():
                            raise Refused(f"{s}: --preserve-list file not found: {pl_path}")
                        want_pl.append({"path": pl_path.as_posix(), "sha256": sha256(pl_path)})
                    if (rec.get("preserve_list") or []) != want_pl:
                        raise Refused(f"{s}: built with different --preserve-list; run from il2cpp on")
                    if bool(rec.get("dn2cpp_trim_reflection", False)) != bool(getattr(a, "dn2cpp_trim_reflection", False)):
                        raise Refused(f"{s}: built with different --dn2cpp-trim-reflection; run from il2cpp on")
                    if bool(rec.get("dn2cpp_no_root_all", False)) != bool(getattr(a, "dn2cpp_no_root_all", False)):
                        raise Refused(f"{s}: built with different --dn2cpp-no-root-all; run from il2cpp on")
                    if rec.get("dn2cpp_float_semantics", "ieee32") != _float_semantics(a):
                        raise Refused(f"{s}: built with different --dn2cpp-float-semantics; run from il2cpp on")
                    want_ui = bool(getattr(a, "dn2cpp_keep_ui_toolkit", False)) or bool(getattr(p.pack, "keep_ui_toolkit", False))
                    if bool(rec.get("dn2cpp_keep_ui_toolkit", False)) != want_ui:
                        raise Refused(f"{s}: built with different --dn2cpp-keep-ui-toolkit / pack.keep_ui_toolkit; run from il2cpp on")
                check_outputs(rec, folder, s, exact=(p.linked, "*.dll") if s == "link" else None)
            rec_tc = rec.get("toolchain") or {}
            expected_tc = set(stage_toolchain(p, s))
            for k, v in mine.items():
                if s != "recover" and k in expected_tc:
                    if rec_tc.get(k) != v:
                        raise Refused(f"{s}: made with another {k} than this {stage} stage's; run from {s} on")
                elif k in rec_tc and rec_tc[k] != v:
                    raise Refused(f"{s}: made with another {k} than this {stage} stage's; run from {s} on")
            after = digest
    except Refused as e:
        sys.exit(f"{stage}: {e}")
    return after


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


def cached_recovery(src, game, pack):
    """An earlier recover stage's output to import (--rewind-output): the folder holding its provenance record and
    assemblies/. Raises Refused if the folder is the game install or inside it, has no record or one that doesn't fit
    this pack, or an assembly isn't the file recorded (a link out of it included). Returns (folder, record,
    {assembly name: file})."""
    src = Path(src).resolve()
    if src.name.lower() == "assemblies" and (src.parent / PROVENANCE).is_file():
        src = src.parent
    root = Path(game).resolve()
    if any(same_path(d, root) for d in (src, *src.parents)):
        raise Refused(f"{src} is inside the game install ({root}); give a Rewind output folder outside it")
    record = src / PROVENANCE
    if not record.is_file():
        raise Refused(f"{src} has no {PROVENANCE}: only the output of a recover stage that checked the install can be "
                      f"imported (its <work>/recovered/rewind)")
    try:
        rec = json.loads(record.read_text(encoding="utf-8"))
    except ValueError as e:
        raise Refused(f"{record}: {e}")
    if not isinstance(rec, dict) or rec.get("format") != PROVENANCE_FORMAT or rec.get("stage") != "recover":
        raise Refused(f"{record} is not a format {PROVENANCE_FORMAT} record of a recover stage")
    if rec.get("radical_api") != API["pipeline"]:
        raise Refused(f"{record} was written by Radical pipeline API {rec.get('radical_api')!r}, not {API['pipeline']}")
    check_recover_record(rec, pack, "--rewind-output")
    check_outputs(rec, src, "--rewind-output", exact=(src / "assemblies", "*.dll"))
    files = {}
    for rel in rec["outputs"]:
        parts = PureWindowsPath(rel).parts
        if len(parts) == 2 and parts[0] == "assemblies" and parts[1].lower().endswith(".dll"):
            files[parts[1][:-4]] = (src / rel).resolve()
    expected = [x.name for x in pack.assemblies if not (x.replacement and x.replacement.new_assembly)]
    missing = [n for n in expected if n not in files]
    if missing:
        raise Refused(f"{src} lacks {', '.join(missing)}")
    return src, rec, files


def _stage_recover_mono(p, a, checked, game):
    """Direct-Mono recover stage: skips Rewind completely and copies ONLY the SHA-256-pinned Managed/*.dll
    files from the verified install into <work>/recovered/rewind/assemblies/, re-verifying every staged copy
    against the approved build's hashes before recording provenance."""
    if a.rewind_output:
        sys.exit("--rewind-output is for il2cpp packs; mono packs read directly from game.managed_dir")
    managed_prefix = p.pack.managed_dir.as_posix().lower() + "/"
    pinned_managed = []
    for rel, want in sorted(checked.hashes["files"].items()):
        low = rel.lower()
        if low.startswith(managed_prefix) and low.endswith(".dll") and "/" not in rel[len(managed_prefix):]:
            pinned_managed.append((rel, rel[len(managed_prefix):], want))
    if not pinned_managed:
        sys.exit("refusing Mono recover: selected build pins no Managed/*.dll files")
    try:
        root = install_root(p.game)
        managed = install_dir(root, p.pack.managed_dir)
        verified_dlls = []
        for rel, fname, want in pinned_managed:
            verified_dlls.append((rel, fname, want, install_file(root, rel)))
    except Refused as e:
        sys.exit(f"refusing to read the game: {e}")
    invalidate(p, "recover")
    out = fresh(p.rewind_out)
    dst = out / "assemblies"
    dst.mkdir()
    copied = []
    for rel, fname, want, src_file in verified_dlls:
        shutil.copy2(src_file, dst / fname)
        copied.append((fname, want))
    # Re-verify every build-identity file in the install AND every staged Managed copy against its pinned SHA-256.
    try:
        for rel, want in checked.hashes["files"].items():
            cur_file = install_file(root, rel)
            if sha256(cur_file) != want:
                raise Refused(f"{cur_file} changed while Mono assemblies were copied")
        for fname, want in copied:
            staged = dst / fname
            if sha256(staged) != want:
                raise Refused(f"{staged} does not match pinned hash after copy")
    except Refused as e:
        shutil.rmtree(out)
        sys.exit(f"refusing Mono copy: {e}")
    write_record(p, a, "recover", None, [f"assemblies/{fname}" for fname, _ in copied],
                 extra={"game": game, "scripting": "mono"})
    log(f"recover: copied {len(copied)} verified Mono assemblies from {managed}")


def stage_recover(p, a):
    names = [x.name for x in p.pack.assemblies if not (x.replacement and x.replacement.new_assembly)]
    p.need("game")
    try:
        checked = check_game(p.game, p.pack)
    except Refused as e:
        sys.exit(f"refusing to read the game: {e}")
    log(f"recover: {p.game} is {checked.build}")
    game = {"build": checked.build, **checked.hashes}
    if p.pack.is_mono:
        return _stage_recover_mono(p, a, checked, game)
    if a.rewind_output:
        try:
            src, rec, files = cached_recovery(a.rewind_output, p.game, p.pack)
            if {k: rec["game"].get(k) for k in ("binary", "metadata")} != {k: game[k] for k in ("binary", "metadata")}:
                raise Refused(f"it was recovered from {rec['game'].get('build')}, not from the installed {checked.build}")
        except Refused as e:
            sys.exit(f"refusing the Rewind output: {e}")
        dst_root = p.rewind_out.resolve()
        if (same_path(src, dst_root) or is_under(src, dst_root) or is_under(dst_root, src)
                or any(is_under(f, dst_root) for f in files.values())):
            sys.exit(f"refusing the Rewind output: {src} overlaps this build's recovery folder ({dst_root}); "
                     "run from repair on, or import from another --work folder")
        # Only what the pipeline needs: the game assemblies and what they reference, transitively (Cecil, in the
        # repair tools). The engine and class library stubs among them are what the repair engine resolves against.
        exe = build_repairs(p)
        listing = p.root / "rewind-closure.txt"
        run(_managed_cmd(exe, "closure", src / "assemblies", *names), out=listing)
        lines = [l.strip() for l in listing.read_text(encoding="utf-8").splitlines() if l.strip()]
        found = [l for l in lines if not l.startswith("missing ")]
        unknown = [n for n in found if n not in files]
        if not all(n in found for n in names) or unknown:
            sys.exit(f"{src}: can't take the assemblies the game's code needs ({', '.join(unknown) or 'none listed'}); see {listing}")
        for l in lines:
            if l.startswith("missing "):
                log(f"  note: {src} has no {l[len('missing '):]}.dll, which the game's code references")
        invalidate(p, "recover")
        out = fresh(p.rewind_out)
        dst = out / "assemblies"
        dst.mkdir()
        for n in found:
            shutil.copy2(files[n], dst / f"{n}.dll")
            if sha256(dst / f"{n}.dll") != rec["outputs"][f"assemblies/{n}.dll"]:
                sys.exit(f"refusing the Rewind output: {files[n]} changed while it was copied")
        write_record(p, a, "recover", None, [f"assemblies/{n}.dll" for n in found], toolchain_keys=(),
                     extra={"game": game, "toolchain": rec.get("toolchain", {}),
                            "imported_from": {"folder": str(src), "record": sha256(src / PROVENANCE)}})
        log(f"recover: copied {len(found)} of the {len(files)} assemblies in {src}")
        return
    p.need("rewind", "signatures")
    if not p.rewind.is_file():
        sys.exit(f"no Rewind at {p.rewind} (the game pack's toolchain.rewind)")
    if not p.signatures.is_file():
        sys.exit(f"no signature library at {p.signatures} (the game pack's toolchain.signatures)")
    invalidate(p, "recover")
    out = fresh(p.rewind_out)
    rewind_log = p.root / "rewind.log"
    run(rewind_command(p, checked.binary, checked.metadata, out), out=rewind_log)
    try:
        rewind_read(rewind_log, checked.binary, checked.metadata)
        # The same files after Rewind read them as before.
        if (sha256(checked.binary), sha256(checked.metadata)) != (game["binary"], game["metadata"]):
            raise Refused(f"{checked.binary} or {checked.metadata} changed while Rewind read them")
    except Refused as e:
        shutil.rmtree(out)
        sys.exit(f"refusing Rewind's output: {e}")
    dlls = sorted(f.name for f in (out / "assemblies").glob("*.dll")) if (out / "assemblies").is_dir() else []
    if not all(f"{n}.dll" in dlls for n in names):
        sys.exit(f"Rewind wrote no game assemblies into {out / 'assemblies'}; see {rewind_log}")
    write_record(p, a, "recover", None, [f"assemblies/{d}" for d in dlls], extra={"game": game})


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
    run([p.csc, "-nologo", "-langversion:5", _csc_debug_flag(p.csc), f"-out:{p.exe}", f"-r:{p.cecil}", *src],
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


def check_written(p, exe, asm, dll, log_path):
    """The one check on every assembly the repair stage writes, repaired or replaced: RecoveredRepairs check reads the
    file back, and it must name no assembly the pack's entry forbids and P/Invoke no native module it forbids. On a
    failure the driver deletes the file and the build stops."""
    args = p.pack.driver_args(asm, forbid_only=True)
    if not args:
        return
    rc = run(_managed_cmd(exe, "check", dll, *args), out=log_path, ok=None)
    if rc != 0:
        sys.exit(f"{asm.name}: the written {Path(dll).name} names what the pack forbids; see {log_path}")


def stage_repair(p, a, reset_gate=True):
    p.need("engine", "cecil")
    swap = replaced(p, a)
    if swap:
        if not (p.pack.is_mono or p.dn2cpp_backend):
            p.need("unity")
        for asm in p.pack.assemblies:
            if asm.name in swap:
                replacement_references(p, asm, swap)  # validates; reads nothing an earlier run left in il
    after = check_chain(p, a, "repair")
    # A top-level repair run starts the compile gate afresh: a rule may have made a gated method compile.
    if reset_gate and p.gate.is_file():
        inside_work(p.gate).unlink()
    invalidate(p, "repair")
    exe = build_repairs(p)
    src = p.rewind_out / "assemblies"
    il = fresh(p.il)
    for f in src.glob("*.dll"):
        shutil.copy2(f, il)
    report = []
    count = lambda path: [l.split("\t") for l in path.read_text(encoding="utf-8").splitlines() if l.strip()]
    # Build non-replacement assemblies that a replacement references first (e.g. UnityEngine modules
    # repaired before a pack-added compat assembly compiles against them), then replacements so passes
    # on other assemblies can reference pack-added assemblies in p.il, then remaining assemblies.
    repl_refs = {
        r.lower() for a_item in p.pack.assemblies
        if a_item.name in swap and a_item.replacement
        for r in a_item.replacement.references
    }
    pre_repl = [a_item for a_item in p.pack.assemblies
                if a_item.name not in swap and f"{a_item.name}.dll".lower() in repl_refs]
    pre_repl_names = {a_item.name for a_item in pre_repl}
    ordered_assemblies = pre_repl + \
                         [a_item for a_item in p.pack.assemblies if a_item.name in swap] + \
                         [a_item for a_item in p.pack.assemblies
                          if a_item.name not in swap and a_item.name not in pre_repl_names]
    produced = {}
    for asm in ordered_assemblies:
        name = asm.name
        before = p.root / f"gaps-{name}-rewind.txt"
        after_gaps = p.root / f"gaps-{name}.txt"
        if name in swap:
            src_dll = src / f"{name}.dll"
            has_shipped = src_dll.is_file()
            if has_shipped:
                run(_managed_cmd(exe, "gaps", src_dll, before), out=p.root / f"gaps-{name}-rewind.log")
            elif not asm.replacement.new_assembly:
                sys.exit(f"{name}: missing recovered assembly {src_dll}")
            build_replacement(p, asm, il / f"{name}.dll", swap, produced)
            check_written(p, exe, asm, il / f"{name}.dll", p.root / f"check-{name}.log")
            produced[name] = il / f"{name}.dll"
            if has_shipped:
                b = count(before)
                line = f"{name}: Rewind {len(b)} gap methods, {sum(int(x[1]) for x in b)} markers; replaced (the pack's replacement)"
            else:
                line = f"{name}: added (the pack's new_assembly replacement)"
            report.append(line)
            log("  " + line)
            continue
        run(_managed_cmd(exe, "gaps", src / f"{name}.dll", before), out=p.root / f"gaps-{name}-rewind.log")
        run(_managed_cmd(exe, "apply", name, src / f"{name}.dll", il / f"{name}.dll", p.gate, *p.pack.driver_args(asm)),
            out=p.root / f"repair-{name}.log")
        produced[name] = il / f"{name}.dll"
        run(_managed_cmd(exe, "gaps", il / f"{name}.dll", after_gaps), out=p.root / f"gaps-{name}.log")
        b, c = count(before), count(after_gaps)
        gated = [l[len("GATED "):] for l in (p.root / f"repair-{name}.log").read_text(encoding="utf-8").splitlines() if l.startswith("GATED ")]
        (p.root / f"gated-{name}.txt").write_text("".join(g + "\n" for g in gated), encoding="utf-8")
        line = (f"{name}: Rewind {len(b)} gap methods, {sum(int(x[1]) for x in b)} markers; "
                f"repaired {len(c)} gap methods, {sum(int(x[1]) for x in c)} markers; {len(gated)} methods gated")
        report.append(line)
        log("  " + line)
    (p.root / "gaps-summary.txt").write_text("\n".join(report) + "\n", encoding="utf-8")
    refs = {}
    for asm in p.pack.assemblies:
        if asm.name not in swap:
            continue
        refs[asm.name] = replacement_reference_record(replacement_references(p, asm, swap, produced))
        # The references these assemblies make into the replaced one were made against the shipped one: each must
        # bind to the replacement (name and full signature), or the link would fail or bind wrong.
        for user in asm.replacement.bound_by:
            bind_log = p.root / f"bind-{asm.name}.log" if len(asm.replacement.bound_by) == 1 else p.root / f"bind-{asm.name}-{user}.log"
            run(_managed_cmd(exe, "bind", il / f"{user}.dll", asm.name, il), out=bind_log)
            log("  " + bind_log.read_text(encoding="utf-8").splitlines()[-1])
    write_record(p, a, "repair", after, [f"{n}.dll" for n in p.pack.names()],
                 extra={"gate": file_or_none(p.gate), "replacement_references": refs})


def resolve_replacement_references(p, asm, selected, produced=None):
    """The replacement's references, in order, each looked up by file name where UnityLinker looks: the class
    libraries, their facades and the player's engine modules (or the recovered Mono Managed assemblies when a Mono
    pack has no --unity). Each must resolve to a regular file in that folder. Raises Refused.

    A reference to a pack assembly that this build replaces (`selected`, as replaced() chose it) and that comes
    earlier in the pack's order is to that replacement as built, so one replacement can use the types another adds.
    The repair stage also builds referenced pack assemblies outside `selected` (including --recovered) before
    replacements compile. `produced` maps names to this run's outputs for both kinds of dependency. During
    preflight (`produced` is None), these references resolve to None without reading stale or shipped files."""
    unity = p.try_tool("unity")
    if unity is not None:
        dirs = [p.bcl, p.bcl / "Facades", p.engine_managed]
        if p.pack and (p.pack.is_mono or p.dn2cpp_backend) and (p.rewind_out / "assemblies").is_dir():
            dirs.append(p.rewind_out / "assemblies")
    elif p.pack and (p.pack.is_mono or p.dn2cpp_backend) and (p.rewind_out / "assemblies").is_dir():
        dirs = [p.rewind_out / "assemblies"]
    else:
        raise Refused(f"{asm.name}'s replacement needs --unity")
    # For IL2CPP + dn2cpp without --unity, Rewind's recovered BCL (mscorlib/System/System.Core) is
    # IL2CPP-stripped and missing compile-time attributes/indexers needed by csc -nostdlib, whereas
    # dn2cpp resolves BCL via .NET CoreLib --auto-ref. Resolve BCL compile references from csc's own
    # framework folder first when present.
    csc_bcl_dir = p.csc.parent if (
        unity is None and p.pack and not p.pack.is_mono and p.dn2cpp_backend and p.csc.parent.is_dir()
    ) else None
    chosen = {n.lower() for n in selected}
    earlier = {}
    if p.pack:
        seen_self = False
        for x in p.pack.assemblies:
            if x.name == asm.name:
                seen_self = True
                continue
            if x.name.lower() in chosen:
                if not seen_self:
                    earlier[f"{x.name}.dll".lower()] = x.name
            elif produced is None or x.name in produced:
                earlier[f"{x.name}.dll".lower()] = x.name
    out = []
    for r in asm.replacement.references:
        if not packs.REFERENCE.fullmatch(r) or not packs.safe_file_name(r):
            raise Refused(f"{asm.name}'s replacement references {r!r}, which is not a .dll file name")
        if r.lower() == f"{asm.name}.dll".lower():
            raise Refused(f"{asm.name}'s replacement references itself ({r})")
        name = earlier.get(r.lower())
        if name is not None:
            if produced is None:
                out.append(None)
                continue
            built = produced.get(name)
            if built is None or not Path(built).is_file():
                raise Refused(f"{asm.name}'s replacement references {name}, which this repair run hasn't built")
            out.append(Path(built).resolve())
            continue
        hit = None
        search_dirs = ([csc_bcl_dir] + dirs) if (csc_bcl_dir is not None and is_dn2cpp_bcl(Path(r).stem)) else dirs
        for d in search_dirs:
            f = d / r
            if f.is_file():
                res = f.resolve()
                if not same_path(res.parent, d.resolve()):
                    raise Refused(f"{asm.name}'s replacement reference {f} resolves to {res}, outside {d}")
                hit = res
                break
        if hit is None:
            raise Refused(f"{asm.name}'s replacement references {r}, which isn't in {', '.join(str(d) for d in search_dirs)}")
        out.append(hit)
    return out


def replacement_references(p, asm, selected, produced=None):
    if not (p.pack and (p.pack.is_mono or p.dn2cpp_backend)):
        p.need("unity")
    try:
        return resolve_replacement_references(p, asm, selected, produced)
    except Refused as e:
        sys.exit(str(e))


def replacement_reference_record(refs):
    """Provenance of a replacement's references: file name -> sha256 (each resolved, built or shipped)."""
    return {r.name: sha256(r) for r in refs}


def repair_outputs(p, selected):
    """The assemblies a finished repair stage built (its il folder), for checking what it recorded."""
    names = set(selected)
    if p.pack:
        names.update(a.name for a in p.pack.assemblies)
    return {n: p.il / f"{n}.dll" for n in names}


def build_replacement(p, asm, out, selected, produced):
    """A pack assembly's replacement: the pack's C# sources as an assembly of the same name, compiled with the .NET
    Framework's csc (C# 5) against the class libraries and engine modules UnityLinker links it with, and against the
    earlier replacements this repair run built (`produced`)."""
    if not (p.pack and (p.pack.is_mono or p.dn2cpp_backend)):
        p.need("unity")
    refs = replacement_references(p, asm, selected, produced)
    unsafe_flag = ["-unsafe+"] if asm.replacement.unsafe else []
    run([p.csc, "-nologo", "-nostdlib", "-noconfig", "-target:library", "-langversion:5", "-optimize+",
         _csc_debug_flag(p.csc), "-warnaserror+", *unsafe_flag, f"-out:{out}", *[f"-r:{r}" for r in refs],
         *asm.replacement.sources],
        out=p.root / f"{asm.name}-build.log")
    stable_private_impl_name(out)


def stable_private_impl_name(dll):
    """The .NET Framework compiler names a module's array-initializer class <PrivateImplementationDetails>{<a new GUID>}
    on every compile, and dn2cpp declares that class in generated.h, so each rebuild of a port's replacement
    assembly changed the header every generated unit includes and recompiled all of them. The GUID in the
    metadata string heap is replaced in place by a fixed one of the same length (the name stays unique: one such
    class per module)."""
    data = Path(dll).read_bytes()
    fixed = re.sub(rb"(<PrivateImplementationDetails>\{)[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-"
                   rb"[0-9A-Fa-f]{12}(\})", rb"\g<1>00000000-0000-0000-0000-000000000000\g<2>", data)
    if fixed != data:
        Path(dll).write_bytes(fixed)


# --- link -----------------------------------------------------------------------------------------

def stage_link(p, a):
    if not p.dn2cpp_backend:
        p.need("unity")
    after = check_chain(p, a, "link")
    invalidate(p, "link")
    p.arch_dir.mkdir(parents=True, exist_ok=True)
    names = p.pack.names()
    if p.dn2cpp_backend:
        # dn2cpp performs its own whole-program reachability tree-shaking and resolves BCL against .NET CoreLib
        # via --auto-ref: no UnityLinker.exe is used. Compute the exact transitive closure of non-BCL assemblies
        # referenced by the repaired pack assemblies (via RecoveredRepairs closure) so unused engine modules
        # aren't pulled into the package or icall thunk table.
        exe = p.exe if p.exe.is_file() else build_repairs(p)
        pool = fresh(p.arch_dir / "input")
        seen = set()
        for n in names:
            shutil.copy2(p.il / f"{n}.dll", pool / f"{n}.dll")
            seen.add(f"{n}.dll".lower())
        if p.pack.is_mono or p.try_tool("unity") is None:
            for mod in sorted((p.rewind_out / "assemblies").glob("*.dll")):
                if is_dn2cpp_bcl(mod.stem):
                    continue
                if mod.name.lower() not in seen:
                    shutil.copy2(mod, pool / mod.name)
                    seen.add(mod.name.lower())
        if p.try_tool("unity") is not None and p.engine_managed.is_dir():
            for mod in sorted(p.engine_managed.glob("UnityEngine*.dll")):
                if mod.name.lower() not in seen:
                    shutil.copy2(mod, pool / mod.name)
                    seen.add(mod.name.lower())
        listing = p.arch_dir / "dn2cpp-closure.txt"
        run(_managed_cmd(exe, "closure", pool, *names), out=listing)
        listing_text = listing.read_text(encoding="utf-8")
        try:
            check_dn2cpp_closure_missing(listing_text)
        except Refused as e:
            sys.exit(f"{e}; see {listing}")
        found = [l.strip() for l in listing_text.splitlines()
                 if l.strip() and not l.startswith("missing ")]
        if not all(n in found for n in names):
            sys.exit(f"link (dn2cpp): closure missed pack assemblies; see {listing}")
        linked = fresh(p.linked)
        for asm_name in sorted(set(found)):
            src_dll = pool / f"{asm_name}.dll"
            if src_dll.is_file():
                shutil.copy2(src_dll, linked / src_dll.name)
        for n in names:
            if sha256(linked / f"{n}.dll") != sha256(p.il / f"{n}.dll"):
                sys.exit(f"link: {p.il / (n + '.dll')} changed while it was copied")
        dlls = sorted(f.name for f in linked.glob("*.dll"))
        write_record(p, a, "link", after, [f"linked/{d}" for d in dlls])
        log(f"  {len(dlls)} assemblies in {linked} (dn2cpp: closure, no UnityLinker)")
        return
    game = fresh(p.arch_dir / "input")
    for n in names:
        shutil.copy2(p.il / f"{n}.dll", game)
    linked = fresh(p.linked)
    search = ",".join(str(d) for d in (game, p.engine_managed, p.link_bcl, p.link_bcl / "Facades"))
    cmd = [p.deploy / "UnityLinker.exe", f"--search-directory={search}", f"--out={linked}"]
    cmd += [f"--include-unity-root-assembly={game / (n + '.dll')}" for n in names]
    platform, arch = p.platform
    cmd += ["--rule-set=Minimal", "--core-action=link", f"--dotnetprofile={p.profile}", "--dotnetruntime=il2cpp",
            f"--platform={platform}", f"--architecture={arch}",
            f"--descriptor-directory={p.unity / 'il2cpp/LinkerDescriptors'}", "--strip-security", "--i18n=none"]
    run(cmd, out=p.arch_dir / "unitylinker.log")
    # The inputs must still be the files the repair stage wrote.
    for n in names:
        if sha256(game / f"{n}.dll") != sha256(p.il / f"{n}.dll"):
            sys.exit(f"link: {game / (n + '.dll')} changed while UnityLinker read it")
    dlls = sorted(f.name for f in linked.glob("*.dll"))
    write_record(p, a, "link", after, [f"linked/{d}" for d in dlls])
    log(f"  {len(dlls)} assemblies in {linked}")


# --- il2cpp ---------------------------------------------------------------------------------------

IL2CPP_OUTPUTS = ("build/GameAssembly.dll", "Data/Metadata/global-metadata.dat")
DN2CPP_PC_OUTPUTS = ("build/GameAssembly.dll",)
DN2CPP_LINUX_OUTPUTS = ("build/GameAssembly.so",)


def dn2cpp_pc_outputs(p):
    return DN2CPP_LINUX_OUTPUTS if p.linux else DN2CPP_PC_OUTPUTS


def _data_scan_fingerprint(data_dir):
    """Cheap fingerprint over scanner sources + the data folder's loose serialized files, data.unity3d,
    and StreamingAssets bundles (path, size, mtime_ns)."""
    import unityfs
    h = hashlib.sha256()
    h.update(b"data-scan-v1\n")
    for src in (HERE / "unityfs.py", HERE / "engine_classes.py", HERE / "persistent_calls.py"):
        h.update(f"src:{src.name}:{sha256(src)}\n".encode("utf-8"))
    data_dir = Path(data_dir)
    entries = []
    if data_dir.is_dir():
        for child in sorted(data_dir.iterdir(), key=lambda x: x.name.lower()):
            if child.is_file() and (unityfs.is_serialized_name(child.name) or child.name.lower() == "data.unity3d"):
                entries.append(child)
        entries.extend(unityfs.streaming_bundles(data_dir))
    for path in entries:
        try:
            st = path.stat()
            rel = path.relative_to(data_dir).as_posix().lower()
            h.update(f"f:{rel}:{st.st_size}:{st.st_mtime_ns}\n".encode("utf-8"))
        except OSError:
            pass
    return h.hexdigest()


def _load_data_scan_cache(p):
    cache_path = p.arch_dir / "data-scan-cache.json"
    if not cache_path.is_file():
        return {}
    try:
        data = json.loads(cache_path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _save_data_scan_cache(p, cache):
    try:
        p.arch_dir.mkdir(parents=True, exist_ok=True)
        (p.arch_dir / "data-scan-cache.json").write_text(
            json.dumps(cache, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    except OSError:
        pass


def persistent_calls_list(p):
    """The targets of the game's UnityEvent persistent calls (persistent_calls.py), written to
    <arch>/persistent-calls.tsv for RadicalDn2Cpp's --persistent-calls: {"path", "sha256", "targets"}. None when the
    pack names no data folder or the install isn't there."""
    import persistent_calls
    game = p.game
    if not game or p.pack is None or p.pack.data is None:
        log("  persistent calls: no game data folder; none kept by name")
        return None
    data = Path(game) / p.pack.data
    if not data.is_dir():
        log(f"  persistent calls: no {data}; none kept by name")
        return None
    out = p.arch_dir / "persistent-calls.tsv"
    fp = _data_scan_fingerprint(data)
    cache = _load_data_scan_cache(p)
    hit = cache.get("persistent_calls")
    if (isinstance(hit, dict) and hit.get("fingerprint") == fp and out.is_file()
            and sha256(out) == hit.get("sha256") and isinstance(hit.get("targets"), int)):
        log(f"  persistent calls: reusing cached {out.name} ({hit['targets']} methods)")
        return {"path": out.as_posix(), "sha256": hit["sha256"], "targets": hit["targets"]}
    targets, unresolved = persistent_calls.scan(data)
    p.arch_dir.mkdir(parents=True, exist_ok=True)
    persistent_calls.write_tsv(targets, out)
    for name, at, method, why in unresolved:
        log(f"  persistent calls: {name} at {at}: {method} not kept ({why})")
    log(f"  persistent calls: {len(targets)} methods on their targets' types, from "
        f"{sum(e['count'] for e in targets.values())} calls in {data.name}")
    digest = sha256(out)
    cache["persistent_calls"] = {"fingerprint": fp, "sha256": digest, "targets": len(targets)}
    _save_data_scan_cache(p, cache)
    return {"path": out.as_posix(), "sha256": digest, "targets": len(targets)}


def engine_classes_list(p):
    """The engine classes of the native objects in the game's data (engine_classes.py), written to
    <arch>/engine-classes.txt for RadicalDn2Cpp's --engine-classes: {"path", "sha256", "classes"}. None when the pack
    names no data folder or the install isn't there."""
    import engine_classes
    game = p.game
    if not game or p.pack is None or p.pack.data is None:
        log("  engine classes: no game data folder; only the IL's")
        return None
    data = Path(game) / p.pack.data
    if not data.is_dir():
        log(f"  engine classes: no {data}; only the IL's")
        return None
    out = p.arch_dir / "engine-classes.txt"
    fp = _data_scan_fingerprint(data)
    cache = _load_data_scan_cache(p)
    hit = cache.get("engine_classes")
    if (isinstance(hit, dict) and hit.get("fingerprint") == fp and out.is_file()
            and sha256(out) == hit.get("sha256") and isinstance(hit.get("classes"), int)):
        log(f"  engine classes: reusing cached {out.name} ({hit['classes']} classes)")
        return {"path": out.as_posix(), "sha256": hit["sha256"], "classes": hit["classes"]}
    names, unreadable = engine_classes.scan(data)
    for name, why in unreadable:
        log(f"  engine classes: {name} unreadable ({why})")
    p.arch_dir.mkdir(parents=True, exist_ok=True)
    engine_classes.write_list(names, out)
    log(f"  engine classes: {len(names)} in {data.name}'s class tables")
    digest = sha256(out)
    cache["engine_classes"] = {"fingerprint": fp, "sha256": digest, "classes": len(names)}
    _save_data_scan_cache(p, cache)
    return {"path": out.as_posix(), "sha256": digest, "classes": len(names)}


def _explicit_keep_ui_toolkit(p, a):
    return bool(getattr(a, "dn2cpp_keep_ui_toolkit", False)) or bool(getattr(p.pack, "keep_ui_toolkit", False))


def _data_ui_toolkit_hit(p):
    """First UIElements MonoScript (type_name, assembly) in the game's serialized data, or None."""
    game = p.game
    if not game or p.pack is None or p.pack.data is None:
        return None
    data = Path(game) / p.pack.data
    if not data.is_dir():
        return None
    fp = _data_scan_fingerprint(data)
    cache = _load_data_scan_cache(p)
    hit = cache.get("ui_toolkit")
    if isinstance(hit, dict) and hit.get("fingerprint") == fp and "result" in hit:
        val = hit["result"]
        return tuple(val) if isinstance(val, list) and len(val) == 2 else None
    import persistent_calls
    res = persistent_calls.uses_ui_toolkit(data)
    cache["ui_toolkit"] = {"fingerprint": fp, "result": list(res) if res is not None else None}
    _save_data_scan_cache(p, cache)
    return res


def _float_semantics(a):
    return getattr(a, "dn2cpp_float_semantics", None) or "ieee32"


def _generate_cpp(p, cmd, env, fw_dir, preserve_entries):
    """Reuse only the last verified PC translation in this work directory."""
    import objcache

    out = inside_work(p.il2cpp_out)
    cpp = out / "cpp"
    stamp = out / "cpp.sha256"
    # Source packages have their own exact output records. Development overrides can request
    # dumps or side effects even when the generated C++ would be identical.
    reuse = (not p.source_package and p.dn2cpp_source.get("pinned") and
             not any(k.startswith("DN2CPP_") for k in env))

    def inputs():
        lists = [*preserve_entries, p.persistent_calls, p.engine_classes]
        # The command includes all roots, references and options. Auto-ref also sees the CLI's
        # default assemblies and .NET framework. Hash the freshly built generator itself.
        return objcache.key("cpp-v1", *cmd, tree_digest(p.linked), tree_digest(p.dn2cpp_cli.parent),
                            tree_digest(fw_dir, "*.dll"), files_digest(e["path"] for e in lists if e),
                            *sorted((k, v) for k, v in env.items() if k.startswith("RADICAL_DN2CPP_")))

    key = inputs() if reuse else None
    if key and stamp.is_file() and cpp.resolve() == cpp and (cpp / "generated.cpp").is_file():
        # GCC looks here before generated.h. Only pch() can validate and install this build's PCH.
        (cpp / "generated.h.gch").unlink(missing_ok=True)
        if stamp.read_bytes() == objcache.key(key, tree_digest(cpp)).encode():
            log("  dn2cpp: reusing verified generated C++")
            return
    stamp.unlink(missing_ok=True)
    if cpp.exists():
        shutil.rmtree(cpp)
    cpp.mkdir()
    run(cmd, cwd=out, env=env, out=p.arch_dir / "dn2cpp.log")
    if key and (cpp / "generated.cpp").is_file() and inputs() == key:
        stamp.write_bytes(objcache.key(key, tree_digest(cpp)).encode())


def _dn2cpp_root_assembly(pack):
    """Selects the primary input (AppModule) assembly name for dn2cpp.

    Under --trim-reflection, dn2cpp keeps full member reflection metadata for
    AppModule; picking a compat shim or replacement assembly ahead of the game's
    main assembly would strip reflection from the game's own non-Object types.
    Prefer Assembly-CSharp (case-insensitive, preserving pack casing), then the
    first non-replacement assembly, then the first non-new_assembly, else the
    first assembly in the pack.
    """
    for asm in pack.assemblies:
        if asm.name.lower() == "assembly-csharp":
            return asm.name
    for asm in pack.assemblies:
        if asm.replacement is None:
            return asm.name
    for asm in pack.assemblies:
        if not asm.replacement.new_assembly:
            return asm.name
    return pack.names()[0]


def dn2cpp_transpile(p, a):
    """Transpiles linked assemblies to C++17 via Radical's clean-room MIT dn2cpp backend
    (tools/dn2cpp-radical) into <il2cpp_out>/cpp. Zero Unity il2cpp.exe and zero global-metadata.dat."""
    if not p.dn2cpp:
        sys.exit("il2cpp (dn2cpp): no dn2cpp checkout (set --dn2cpp or RADICAL_DN2CPP_ROOT, or clone to work/dn2cpp)")
    if not p.dotnet:
        sys.exit("il2cpp (dn2cpp): no .NET 11 dotnet executable (set --dotnet or RADICAL_DOTNET)")
    import vita
    try:
        p.dn2cpp_source = vita.dn2cpp_source(p.dn2cpp)  # the pinned base + patch, or RADICAL_DN2CPP_UNPINNED=1
    except vita.Failed as e:
        sys.exit(f"il2cpp (dn2cpp): {e}")
    out = inside_work(p.il2cpp_out)
    out.mkdir(parents=True, exist_ok=True)
    clean_env = {k: v for k, v in os.environ.items()
                 if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
    # No MSBuild node or Roslyn compiler server left running after the build, outside the job cap and priority.
    run([p.dotnet, "build", p.dn2cpp_project, "-c", "Release", f"-p:Dn2CppRoot={p.dn2cpp}", f"-m:{build_jobs()}",
         "-nodeReuse:false", "-p:UseSharedCompilation=false"],
        env=clean_env, out=p.arch_dir / "dn2cpp-build.log")
    if not p.dn2cpp_cli.is_file():
        sys.exit(f"dn2cpp build produced no {p.dn2cpp_cli}; see {p.arch_dir / 'dn2cpp-build.log'}")
    pack_names = p.pack.names()
    root_name = _dn2cpp_root_assembly(p.pack) + ".dll"
    root_dll = p.linked / root_name
    if not root_dll.is_file():
        sys.exit(f"dn2cpp: missing root assembly {root_dll}")
    refs = sorted(f for f in p.linked.glob("*.dll") if f.name.lower() != root_name.lower())
    fw_dir = dotnet_framework_dir(p.dotnet, target_major=_dn2cpp_target_major(p.dn2cpp_project))
    cmd = [p.dotnet, "--fx-version", fw_dir.name, p.dn2cpp_cli, root_dll, "-o", out / "cpp", "--auto-ref", "--no-ildiet"]
    if getattr(a, "dn2cpp_trim_reflection", False):
        cmd += ["--trim-reflection"]
    if getattr(a, "dn2cpp_no_root_all", False):
        cmd += ["--no-root-all"]
    if _float_semantics(a) != "ieee32":
        cmd += ["--float-semantics", _float_semantics(a)]
    keep_ui = _explicit_keep_ui_toolkit(p, a)
    p.dn2cpp_ui_toolkit_from_data = None
    if not keep_ui:
        hit = _data_ui_toolkit_hit(p)
        if hit is not None:
            keep_ui = True
            p.dn2cpp_ui_toolkit_from_data = f"{hit[0]} ({hit[1]})"
            log(f"  ui toolkit: kept because game data references MonoScript {p.dn2cpp_ui_toolkit_from_data}")
    if keep_ui:
        cmd += ["--keep-ui-toolkit"]
    for ref in refs:
        cmd += ["-r", ref]
    for name in pack_names:
        cmd += ["--root-assembly", name]
    preserve_entries = []
    for pl in getattr(a, "preserve_list", None) or ():
        pl_path = Path(pl).resolve()
        if not pl_path.is_file():
            sys.exit(f"dn2cpp: --preserve-list file not found: {pl_path}")
        cmd += ["--preserve-list", pl_path]
        preserve_entries.append({"path": pl_path.as_posix(), "sha256": sha256(pl_path)})
    # A UnityEvent finds its persistent calls' methods by reflection: no IL names them, so they are kept by name.
    p.persistent_calls = persistent_calls_list(p)
    if p.persistent_calls:
        cmd += ["--persistent-calls", p.persistent_calls["path"]]
    # Radical gives each native object of the data its class ID's managed class, which the IL needn't name.
    p.engine_classes = engine_classes_list(p)
    if p.engine_classes:
        cmd += ["--engine-classes", p.engine_classes["path"]]
    _generate_cpp(p, cmd, clean_env, fw_dir, preserve_entries)
    for entry in preserve_entries:
        pl_path = Path(entry["path"])
        if not pl_path.is_file() or sha256(pl_path) != entry["sha256"]:
            sys.exit(f"dn2cpp: --preserve-list {pl_path} changed while dn2cpp read it")
    cpp = sorted(f.relative_to(out).as_posix() for f in (out / "cpp").rglob("*") if f.is_file())
    if "cpp/generated.cpp" not in cpp:
        sys.exit(f"dn2cpp wrote no cpp/generated.cpp; see {p.arch_dir / 'dn2cpp.log'}")
    log(f"  {len(cpp)} C++ files, {sum((out / f).stat().st_size for f in cpp) / 2**20:.0f} MiB (dn2cpp)")
    return cpp, preserve_entries


def _compiler_version_line(exe):
    try:
        r = subprocess.run([exe, "--version"], capture_output=True, text=True, timeout=15)
        out = r.stdout or r.stderr
        return out.splitlines()[0].strip() if out else ""
    except OSError:
        return ""


def _compiler_target_machine(exe):
    try:
        r = subprocess.run([exe, "-dumpmachine"], capture_output=True, text=True, timeout=15)
    except OSError:
        return ""
    if r.returncode != 0:
        return ""
    out = (r.stdout or r.stderr).strip()
    return out.splitlines()[0].strip() if out else ""


def _is_linux_x64_target(machine):
    parts = machine.strip().lower().split("-")
    return (
        len(parts) >= 2
        and parts[0] in ("x86_64", "amd64")
        and "linux" in parts[1:]
        and "gnux32" not in parts[1:]
        and "x32" not in parts[1:]
    )


def _verify_linux_x64_compilers(cc_exe, cxx_exe):
    for label, exe in (("CC", cc_exe), ("CXX", cxx_exe)):
        machine = _compiler_target_machine(exe)
        if not _is_linux_x64_target(machine):
            got = machine or "<failed to run -dumpmachine>"
            sys.exit(
                f"il2cpp (dn2cpp {LINUX_ARCH}): {label} ({exe}) targets '{got}', "
                f"expected a Linux x86_64 toolchain (x86_64-*-linux*)"
            )


def _pc_cxx_compiler():
    """Returns (cc, cxx, identity) for the PC C/C++ toolchain, honoring explicit CC and CXX if set."""
    cxx_raw = os.environ.get("CXX") or "g++"
    cc_raw = os.environ.get("CC") or "gcc"
    cxx = shutil.which(cxx_raw) or cxx_raw
    cc = shutil.which(cc_raw) or cc_raw
    cc_ver = _compiler_version_line(cc)
    cxx_ver = _compiler_version_line(cxx)
    return cc, cxx, f"{cc}|{cc_ver};{cxx}|{cxx_ver}"


def _pc_cxx_identity():
    return _pc_cxx_compiler()[2]


def dn2cpp_convert_sources(p, a, after):
    """Transpile linked assemblies to C++17 for a separate native build."""
    cpp, preserve_entries = dn2cpp_transpile(p, a)
    check_chain(p, a, "il2cpp")
    extra = {}
    if preserve_entries:
        extra["preserve_list"] = preserve_entries
    if getattr(p, "persistent_calls", None):
        extra["persistent_calls"] = p.persistent_calls
    if getattr(p, "engine_classes", None):
        extra["engine_classes"] = p.engine_classes
    if getattr(a, "dn2cpp_trim_reflection", False):
        extra["dn2cpp_trim_reflection"] = True
    if getattr(a, "dn2cpp_no_root_all", False):
        extra["dn2cpp_no_root_all"] = True
    if _float_semantics(a) != "ieee32":
        extra["dn2cpp_float_semantics"] = _float_semantics(a)
    if _explicit_keep_ui_toolkit(p, a):
        extra["dn2cpp_keep_ui_toolkit"] = True
    if getattr(p, "dn2cpp_ui_toolkit_from_data", None):
        extra["dn2cpp_ui_toolkit_from_data"] = p.dn2cpp_ui_toolkit_from_data
    if getattr(p, "dn2cpp_source", None):
        extra["dn2cpp_source"] = p.dn2cpp_source  # readable: {"pinned": false} marks a RADICAL_DN2CPP_UNPINNED build
    write_record(p, a, "il2cpp", after, cpp, extra=extra or None)


def dn2cpp_build_pc(p, a, after):
    """x64 / linux-x64 + dn2cpp: transpiles linked assemblies to C++17 and compiles + links them with GCC +
    upstream MIT bdwgc into <il2cpp_out>/build/GameAssembly.<dll|so>."""
    if p.linux:
        if sys.platform != "linux":
            sys.exit(f"il2cpp (dn2cpp {LINUX_ARCH}): building a native Linux GameAssembly.so requires a Linux host "
                     f"(current host: {sys.platform})")
        cc_exe, cxx_exe, cxx_id = _pc_cxx_compiler()
        _verify_linux_x64_compilers(cc_exe, cxx_exe)
    cpp, preserve_entries = dn2cpp_transpile(p, a)
    out = inside_work(p.il2cpp_out)
    cpp_dir = out / "cpp"
    # Kept across builds: compile_one below reuses an object whose source, headers and flags match its stamp.
    obj_dir = out / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    build_dir = fresh(out / "build")

    # Build (or rebuild when dn2cpp checkout or compiler changes) static dn2cpp_runtime + upstream bdwgc
    # libraries under <work>/recovered/dn2cpp-rt-<x64|linux-x64>.
    import vita
    try:
        dn_dig = vita.dn2cpp_digest(p.dn2cpp, vita.DN2CPP_PC_PARTS)
    except vita.Failed as e:
        sys.exit(f"il2cpp (dn2cpp): {e}")
    rt_build = inside_work(p.root / ("dn2cpp-rt-linux-x64" if p.linux else "dn2cpp-rt-x64"))
    stamp_path = rt_build / ".radical-rt-stamp.json"
    if not p.linux:
        cc_exe, cxx_exe, cxx_id = _pc_cxx_compiler()
    # bdwgc is built from Radical's translation unit around it (the patch's DN2CPP_GC_SOURCE): upstream's single-file
    # build with dn2cpp's configuration, plus the missed-barrier check (RADICAL_GC_VERIFY_BARRIERS).
    gc_source = REPO / "runtime" / "dn2cpp" / "dn2cpp_gc_pc.c"
    want_stamp = {
        "arch": p.arch,
        "dn2cpp_root": str(p.dn2cpp.resolve()),
        "dn2cpp_digest": dn_dig,
        "cc": cc_exe,
        "cxx": cxx_id,
        "gc_source": str(gc_source),
        "zlib": True,
        "pic": p.linux,
    }
    clean_env = {k: v for k, v in os.environ.items()
                 if k.lower() not in ("http_proxy", "https_proxy", "all_proxy", "cc", "cxx")}
    have_stamp = None
    if stamp_path.is_file():
        try:
            have_stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
        except ValueError:
            have_stamp = None
    need_configure = (
        have_stamp != want_stamp
        or not (rt_build / "CMakeCache.txt").is_file()
        or not (rt_build / "libdn2cpp_runtime.a").is_file()
        or not (rt_build / "libdn2cpp_gc.a").is_file()
        or not (rt_build / "libdn2cpp_zlib.a").is_file()
    )
    if need_configure:
        fresh(rt_build)
        cmake_cmd = [
            "cmake", "-G", "Ninja",
            "-S", p.dn2cpp / "runtime",
            "-B", rt_build,
            f"-DCMAKE_C_COMPILER={cc_exe}",
            f"-DCMAKE_CXX_COMPILER={cxx_exe}",
            "-DDN2CPP_GC_BACKEND=upstream",
            f"-DDN2CPP_GC_SOURCE={gc_source.as_posix()}",
            "-DDN2CPP_USE_CURL=OFF",
            "-DDN2CPP_USE_ZLIB=ON",
            "-DDN2CPP_USE_BROTLI=OFF",
            "-DDN2CPP_USE_ZSTD=OFF",
            "-DDN2CPP_USE_HIGHWAY=OFF",
            "-DDN2CPP_PCH=OFF",
            "-DDN2CPP_MAX_STACK_FRAME=",
        ]
        if p.linux:
            cmake_cmd.append("-DCMAKE_POSITION_INDEPENDENT_CODE=ON")
        run(cmake_cmd, env=clean_env, out=p.arch_dir / "dn2cpp-rt-config.log")
    run(["cmake", "--build", rt_build, "--parallel", str(build_jobs()), "--target", "dn2cpp_runtime", "dn2cpp_gc", "dn2cpp_zlib"],
        env=clean_env, out=p.arch_dir / "dn2cpp-rt-build.log")
    if need_configure:
        stamp_path.write_text(json.dumps(want_stamp, indent=2) + "\n", encoding="utf-8")

    inc_flags = [
        f"-I{REPO / 'runtime' / 'dn2cpp'}",
        f"-I{p.dn2cpp / 'runtime' / 'core'}",
        f"-I{p.dn2cpp / 'third_party' / 'bdwgc-upstream' / 'include'}",
        f"-I{cpp_dir}",
    ]
    opt = (a.dn2cpp_opt or os.environ.get("RADICAL_DN2CPP_OPT") or DN2CPP_PC_OPT_DEFAULT).split()
    common_flags = [
        "-std=gnu++17", *opt, "-fexceptions", "-Wno-invalid-offsetof",
        "-fno-strict-overflow", "-fwrapv", "-ffp-contract=off", "-fno-strict-aliasing",
        "-DDN2CPP_USE_BOEHM_GC", "-DGC_NOT_DLL", "-DGC_THREADS",
        "-DRADICAL_DN2CPP_BUILD_DLL", "-DRADICAL_DN2CPP_WRAP_PINVOKE",
        "-pipe",
    ]
    if p.linux:
        common_flags += ["-fPIC", "-DRADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG"]
    else:
        # generated.cpp can exceed COFF's 32k-section limit ("file too big").
        common_flags.append("-Wa,-mbig-obj")
    gen_srcs = sorted(cpp_dir.glob("generated*.cpp"))
    srcs = [
        REPO / "runtime" / "dn2cpp" / "dn2cpp_radical.cpp",
        REPO / "runtime" / "dn2cpp" / "dn2cpp_nrbf.cpp",
        *([REPO / "runtime" / "dn2cpp" / "dn2cpp_openssl_aes.cpp"] if p.linux else []),
        *gen_srcs,
    ]
    objs = [obj_dir / (src.stem + ".o") for src in srcs]

    # Object reuse. dn2cpp's output is deterministic, so a rebuild after a small change rewrites few of the
    # hundreds of units, and other checkouts building the same game produce the same units. A unit's object is
    # reused when the compiler, the flags (not the include paths, which differ between worktrees), the target, the
    # unit's own contents, and the contents of every file its compile read are unchanged. Those files are the
    # compiler's own list, its -MMD depfile, plus the PCH's depfile for a unit compiled with the PCH (GCC leaves
    # what a PCH covers out of the unit's list): -include files and headers on any include path count alike. The
    # record sits beside the object (<obj>.deps.json); the machine's shared cache (objcache.py) keeps the same
    # record with paths by root, so another worktree takes the object when its files hash the same.
    import objcache
    import threading
    target_triple = "x86_64-linux-gnu" if p.linux else "x86_64-w64-mingw32"
    flags_key = objcache.key(cxx_id, target_triple, *common_flags)
    try:
        cfg = vita.local_config.load()  # docs/local-config.md; vita.py loads it
    except Exception:  # an unreadable local config only turns the shared cache off
        cfg = {"obj_cache": "off"}
    cache = objcache.from_settings(config=cfg)
    deps = objcache.Deps([("gen", cpp_dir), ("dn2cpp", p.dn2cpp), ("radical", REPO)], sha256)
    compile_cwd = Path.cwd()

    def read_deps_record(path, base):
        """A record's dependencies if it is for `base` and every file still hashes the same, else None."""
        try:
            rec = json.loads(Path(path).read_text(encoding="utf-8"))
            if rec.get("base") == base and all(deps.current(label) == sha for label, sha in rec["deps"]):
                return rec["deps"]
        except (OSError, ValueError, KeyError, TypeError):
            pass
        return None

    def write_deps_record(path, base, files):
        Path(path).write_text(json.dumps({"base": base, "deps": files}), encoding="utf-8")

    # GCC's precompiled header for generated.h, which every generated unit includes first (it holds every type
    # of the game: tens of MiB, parsed again by each unit otherwise). RADICAL_DN2CPP_PCH=0 turns it off.
    # Built on first use: a build whose units all come from the caches never needs it. Reused on the same terms
    # as an object: the flags, and the files its depfile lists.
    gen_h = cpp_dir / "generated.h"
    use_pch = gen_h.is_file() and os.environ.get("RADICAL_DN2CPP_PCH", "1") != "0"
    pch_lock = threading.Lock()
    pch_flags = None
    pch_deps = []

    def pch():
        nonlocal pch_flags
        with pch_lock:
            if pch_flags is not None:
                return pch_flags
            if not use_pch:
                pch_flags = []
                return pch_flags
            pch_dir = obj_dir / "pch"
            pch_dir.mkdir(exist_ok=True)
            gch = pch_dir / "generated.h.gch"
            rec = pch_dir / "generated.h.gch.deps.json"
            base = objcache.key(flags_key, "pch", gen_h.name)
            files = read_deps_record(rec, base) if gch.is_file() else None
            if files is None:
                rec.unlink(missing_ok=True)
                depfile = pch_dir / "generated.h.gch.d"
                run([cxx_exe, *common_flags, *inc_flags, "-MMD", "-MF", depfile, "-x", "c++-header", gen_h, "-o", gch],
                    out=p.arch_dir / "dn2cpp-cc-pch.log")
                files = deps.from_depfile(depfile, compile_cwd)
                write_deps_record(rec, base, files)
            pch_deps[:] = files
            # GCC takes a .gch beside the header it would include: `#include "generated.h"` is found in the
            # unit's own folder first, so the PCH goes there too (a hard link when the volume allows).
            beside = cpp_dir / "generated.h.gch"
            beside.unlink(missing_ok=True)
            try:
                os.link(gch, beside)
            except OSError:
                shutil.copyfile(gch, beside)
            pch_flags = ["-Winvalid-pch"]
            return pch_flags

    times = []

    def compile_one(src, obj):
        t0 = time.time()
        rec = Path(str(obj) + ".deps.json")
        base = objcache.key(flags_key, src.name, deps.sha(src))
        if Path(obj).is_file() and read_deps_record(rec, base) is not None:
            times.append((src.name, 0.0, "kept"))
            return
        rec.unlink(missing_ok=True)
        hit = cache.lookup(base, deps.current) if cache else None
        if hit and cache.fetch(hit[0], obj):
            files = hit[1]
            times.append((src.name, time.time() - t0, "shared"))
        else:
            # The runtime's own sources include no generated.h: the PCH flags only matter for generated units.
            flags = pch() if src.parent == cpp_dir else []
            depfile = Path(str(obj) + ".d")
            run([cxx_exe, *common_flags, *flags, *inc_flags, "-MMD", "-MF", depfile, "-c", src, "-o", obj],
                out=p.arch_dir / f"dn2cpp-cc-{src.stem}.log")
            times.append((src.name, time.time() - t0, "compiled"))
            files = deps.from_depfile(depfile, compile_cwd, skip=src)
            if flags:
                known = {label for label, _ in files}
                files += [d for d in pch_deps if d[0] not in known]
            if cache:
                cache.record(base, files, obj)
        write_deps_record(rec, base, files)

    jobs = build_jobs()
    log(f"  {len(srcs)} units, {jobs} jobs, {' '.join(opt)}, PCH {'on' if use_pch else 'off'}, "
        f"shared object cache {cache.root if cache else 'off'}")
    t_all = time.time()
    pool = concurrent.futures.ThreadPoolExecutor(max_workers=jobs)
    try:
        # The biggest units first, so the last minutes aren't one long unit on one core.
        order = sorted(zip(srcs, objs), key=lambda so: -so[0].stat().st_size)
        futures = [pool.submit(compile_one, s, o) for s, o in order]
        # Completion order, so the first failure stops the queue at once.
        for f in concurrent.futures.as_completed(futures):
            f.result()
    finally:
        pool.shutdown(cancel_futures=True)
    with open(p.arch_dir / "dn2cpp-cc-times.tsv", "w", encoding="utf-8") as f:
        f.write("unit\tseconds\thow\n")
        for name, secs, how in sorted(times, key=lambda t: -t[1]):
            f.write(f"{name}\t{secs:.1f}\t{how}\n")
    counts = {h: sum(1 for t in times if t[2] == h) for h in ("compiled", "shared", "kept")}
    log(f"  units: {counts['compiled']} compiled, {counts['shared']} from the shared cache, {counts['kept']} kept; "
        f"{time.time() - t_all:.1f} s (per unit: {p.arch_dir / 'dn2cpp-cc-times.tsv'})")
    if cache:
        freed = cache.prune()
        if freed:
            log(f"  shared object cache: pruned {freed / 2**20:.0f} MiB")

    ga_out = build_dir / p.ga_name
    # Hundreds of object paths overflow Windows' 32 KiB command line; gcc reads
    # them from a response file instead (forward slashes: `\` escapes there).
    objs_rsp = p.arch_dir / "dn2cpp-link-objs.rsp"
    objs_rsp.write_text("".join(f'"{Path(o).as_posix()}"\n' for o in objs), encoding="utf-8")
    # We link outside CMake. Keep the runtime's CompressionNative_* implementation before
    # its static zlib dependency so the linker pulls in compression only when referenced.
    runtime_libs = [rt_build / name for name in ("libdn2cpp_runtime.a", "libdn2cpp_gc.a", "libdn2cpp_zlib.a")]
    if p.linux:
        link_cmd = [
            cxx_exe, "-shared", "-Wl,-z,defs",
            "-Wl,--wrap=_Z27dn2cpp_pinvoke_set_resolverPKcP12Dn2CppObjectPFlS2_P12Dn2CppStringS0_iiE",
            "-Wl,--wrap=_Z22dn2cpp_pinvoke_resolvePKcS0_S0_ii",
            "-Wl,--wrap=_Z31dn2cpp_native_library_load_namePKciii",
            "-Wl,--wrap=_Z34dn2cpp_native_library_load_by_nameP12Dn2CppStringiii",
            "-Wl,--wrap=SystemNative_GetCryptographicallySecureRandomBytes",
            "-o", ga_out,
            f"@{objs_rsp}",
            *runtime_libs,
            "-lpthread", "-ldl", "-lm",
        ]
    else:
        link_cmd = [
            cxx_exe, "-shared", "-static-libgcc", "-static-libstdc++",
            "-Wl,--wrap=_Z27dn2cpp_pinvoke_set_resolverPKcP12Dn2CppObjectPFxS2_P12Dn2CppStringS0_iiE",
            "-Wl,--wrap=_Z22dn2cpp_pinvoke_resolvePKcS0_S0_ii",
            "-Wl,--wrap=_Z31dn2cpp_native_library_load_namePKciii",
            "-Wl,--wrap=_Z34dn2cpp_native_library_load_by_nameP12Dn2CppStringiii",
            "-o", ga_out,
            f"@{objs_rsp}",
            *runtime_libs,
            "-Wl,-Bstatic", "-lpthread", "-Wl,-Bdynamic",
            "-lbcrypt", "-lws2_32", "-liphlpapi", "-lsecur32", "-lsynchronization",
            "-ladvapi32", "-luser32", "-lshell32", "-lole32", "-lntdll",
        ]
    run(link_cmd, out=p.arch_dir / "dn2cpp-link.log")
    check_chain(p, a, "il2cpp")
    extra = {}
    if preserve_entries:
        extra["preserve_list"] = preserve_entries
    if getattr(p, "persistent_calls", None):
        extra["persistent_calls"] = p.persistent_calls
    if getattr(p, "engine_classes", None):
        extra["engine_classes"] = p.engine_classes
    if getattr(a, "dn2cpp_trim_reflection", False):
        extra["dn2cpp_trim_reflection"] = True
    if getattr(a, "dn2cpp_no_root_all", False):
        extra["dn2cpp_no_root_all"] = True
    if _float_semantics(a) != "ieee32":
        extra["dn2cpp_float_semantics"] = _float_semantics(a)
    if _explicit_keep_ui_toolkit(p, a):
        extra["dn2cpp_keep_ui_toolkit"] = True
    if getattr(p, "dn2cpp_ui_toolkit_from_data", None):
        extra["dn2cpp_ui_toolkit_from_data"] = p.dn2cpp_ui_toolkit_from_data
    if getattr(p, "dn2cpp_source", None):
        extra["dn2cpp_source"] = p.dn2cpp_source  # readable: {"pinned": false} marks a RADICAL_DN2CPP_UNPINNED build
    write_record(p, a, "il2cpp", after, dn2cpp_pc_outputs(p), extra=extra or None)
    log(f"  built {ga_out} ({ga_out.stat().st_size / 2**20:.1f} MiB, dn2cpp {p.arch})")


def stage_il2cpp(p, a):
    if p.dn2cpp_backend:
        after = check_chain(p, a, "il2cpp")
        invalidate(p, "il2cpp")
        if p.source_package:
            return dn2cpp_convert_sources(p, a, after)
        return dn2cpp_build_pc(p, a, after)
    p.need("unity")
    after = check_chain(p, a, "il2cpp")
    invalidate(p, "il2cpp")
    out = inside_work(p.il2cpp_out)
    out.mkdir(parents=True, exist_ok=True)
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
            # linked/ must still be what the link stage wrote, now that il2cpp has read it.
            check_chain(p, a, "il2cpp")
            write_record(p, a, "il2cpp", after, IL2CPP_OUTPUTS)
            return
        # C++ the compiler rejects: resolve each error to exactly one managed method (cpp_errors.resolve), check
        # the pack's gate list names it, gate it (Gate.cs), then repair, link and convert again. The compiler
        # stops after 100 errors in a file, so this can take a few rounds.
        import cpp_errors
        found = cpp_errors.scan(p.arch_dir / "il2cpp.log")
        if not found:
            sys.exit(f"il2cpp failed (exit {rc}) with no C++ error to map; see {p.arch_dir / 'il2cpp.log'}")
        cpp = p.il2cpp_out / "cpp"
        if not p.ildump.is_file():
            sys.exit(f"il2cpp failed (exit {rc}); no {p.ildump} to map C++ errors (run the tools or repair stage); "
                     f"see {p.arch_dir / 'il2cpp.log'}")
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
        p.gate.parent.mkdir(parents=True, exist_ok=True)
        with open(p.gate, "a", encoding="utf-8") as f:
            f.writelines(f"{asm}\t{name}\n" for asm, name in new)
        log(f"  round {attempt}: {len(new)} more methods to gate ({p.gate}); repairing and linking again")
        stage_repair(p, a, reset_gate=False)
        stage_link(p, a)
        after = check_chain(p, a, "il2cpp")
    sys.exit("il2cpp still fails after 8 rounds of gating")


# --- package --------------------------------------------------------------------------------------

def vita_config(p, has_shader_cache=False, data_stage_sha256=None, texture_subst_sha256=None, texture_pack_sha256=None):
    """radical-game.txt: the Vita host's configuration (hosts/vita/game_main.cpp), from the pack's vita section."""
    v = p.pack.vita
    stage_sha = data_stage_sha256 or v.data_stage_sha256
    subst_sha = texture_subst_sha256 or v.texture_subst_sha256
    pack_sha = texture_pack_sha256 or v.texture_pack_sha256
    return (f"# The game host's configuration (Radical's hosts/vita/game_main.cpp), from the {p.pack.name} pack.\n"
            f"title_id {v.title_id}\ntitle {v.title}\n"
            + (f"short_title {v.short_title}\n" if v.short_title else "")
            + f"data {v.data}\nplatform {v.platform}\n"
            + (f"data_stage_sha256 {stage_sha}\n" if stage_sha else "")
            + (f"texture_pack {v.texture_pack}\n" if v.texture_pack else "")
            + (f"texture_pack_sha256 {pack_sha}\n" if pack_sha else "")
            + (f"texture_subst_sha256 {subst_sha}\n" if subst_sha else "")
            + (f"cg_programs app0:cg/{packs.CG_MANIFEST}\n" if v.cg_programs else "")
            + ("shader_cache app0:shader-cache.bin\n" if has_shader_cache else "")
            + "".join(f"{line}\n" for line in packs.vita_env_lines(v.env)))


def stage_package_sources(p, a, after):
    """Package the transpiler's verified sources, adding host assets only for Vita."""
    if p.vita and not p.pack.vita:
        sys.exit("package: the pack has no vita section (title_id, title, data), which the armv7 target needs "
                 "(docs/game-pack.md)")
    prev_shader_count = 0
    prev_info = p.package / "build-info.json"
    if p.vita and prev_info.is_file():
        try:
            prev_shader_count = int((json.loads(prev_info.read_text(encoding="utf-8")).get("vita") or {})
                                    .get("shader_cache_count") or 0)
        except (OSError, ValueError, TypeError):
            prev_shader_count = 0
    il2cpp_rec = json.loads(record_file(p, "il2cpp")[0].read_text(encoding="utf-8"))
    dst = fresh(p.package)
    # Exactly the files the il2cpp stage (dn2cpp's transpile) recorded, each checked after the copy: a file that
    # appeared in its folder afterwards (cpp/extra.cpp) is not the stage's output, so it is neither packaged nor compiled.
    copied = {}
    for rel, want in sorted(il2cpp_rec["outputs"].items()):
        if not rel.startswith("cpp/"):
            continue
        (dst / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(p.il2cpp_out / rel, dst / rel)
        if sha256(dst / rel) != want:
            shutil.rmtree(dst)
            sys.exit(f"package: {rel} changed while it was copied")
        copied[rel] = want
    if "cpp/generated.cpp" not in copied:
        shutil.rmtree(dst)
        sys.exit("package: the dn2cpp record lists no cpp/generated.cpp")
    cpp_digest = hashlib.sha256("".join(f"{k}\0{v}\n" for k, v in sorted(copied.items())).encode("utf-8")).hexdigest()
    recover = json.loads(record_file(p, "recover")[0].read_text(encoding="utf-8"))
    info = {
        "pack": p.pack.name,
        "pack_digest": p.pack.digest,
        "game_build": recover["game"]["build"],
        "arch": a.arch,
        "config": a.config,
        "backend": "dn2cpp",
        "cpp": cpp_digest,
        "replaced": replaced(p, a),
        "provenance": {s: sha256(record_file(p, s)[0]) for s in STAGES[:STAGES.index("package")]},
        "gaps": (p.root / "gaps-summary.txt").read_text(encoding="utf-8").splitlines()
        if (p.root / "gaps-summary.txt").is_file() else [],
    }
    extra_rec = None
    if p.vita:
        info["vita"], extra_rec = _package_vita_assets(p, a, dst, copied, prev_shader_count)
    manifest_text = f"cpp {cpp_digest}\nbackend dn2cpp\n"
    (dst / "build-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
    (dst / "radical-manifest.txt").write_text(manifest_text, encoding="utf-8")
    write_record(p, a, "package", after, sorted(copied) + ["build-info.json", "radical-manifest.txt"],
                 extra=extra_rec)
    log(f"package: {dst}")


def _package_vita_assets(p, a, dst, copied, prev_shader_count):
    # The game's Cg programs (docs/vita-shaders.md): the manifest as cg/cg-programs.txt and the files it names beside
    # it, which the VPK carries as app0:cg/. Read once each: what is recorded is what was written, and the record's
    # fingerprint of them (packs.cg_digest) is what the vpk stage and the web exporter hold the pack's files to.
    cg_entries = []
    if p.pack.vita.cg_programs:
        try:
            cg_files = packs.cg_program_files(p.pack.vita.cg_programs)
        except packs.PackError as e:
            shutil.rmtree(dst)
            sys.exit(f"package: {e}")
        for name, src in [(packs.CG_MANIFEST, p.pack.vita.cg_programs)] + cg_files:
            local = f"cg/{name}"
            data = Path(src).read_bytes()
            (dst / local).parent.mkdir(parents=True, exist_ok=True)
            (dst / local).write_bytes(data)
            copied[local] = hashlib.sha256(data).hexdigest()
            cg_entries.append((name, data))
    # Optional AOT pre-compiled GXP shader cache (docs/vita-engine.md): either pre-compiled via
    # --precompile-shaders (using local psp2cgc when available, else Vita3K) or supplied directly via
    # --vita-shader-cache <dir>, packed into app0:shader-cache.bin.
    shader_cache_src = None
    ran_precompile = False
    if getattr(a, "vita_shader_cache", None):
        shader_cache_src = Path(a.vita_shader_cache).resolve()
        if (shader_cache_src / "shader-cache").is_dir():
            shader_cache_src = shader_cache_src / "shader-cache"
        if not shader_cache_src.is_dir():
            shutil.rmtree(dst)
            sys.exit(f"package: --vita-shader-cache folder does not exist: {shader_cache_src}")
    elif getattr(a, "precompile_shaders", False):
        import precompile_shaders as precomp  # noqa: E402
        p.need("game")
        cache_work = p.root / "armv7-shader-cache"
        try:
            compiled = precomp.precompile(
                p.game,
                getattr(a, "schemas", None),
                cache_work,
                cg_programs=p.pack.vita.cg_programs,
                radical_exe=getattr(a, "radical_exe", None),
                backend=getattr(a, "precompile_backend", "auto"),
                psp2cgc=getattr(a, "psp2cgc", None),
                vita_shaderc=getattr(a, "vita_shaderc", None),
                vita_shaderc_quick=getattr(a, "vita_shaderc_quick", False),
                jobs=getattr(a, "precompile_jobs", None),
            )
        except precomp.PrecompileError as e:
            shutil.rmtree(dst)
            sys.exit(f"package: --precompile-shaders failed: {e}")
        shader_cache_src = cache_work / "shader-cache"
        ran_precompile = True
    shader_cache_count = 0
    launch_count = 0
    shader_cache_sources = None
    if shader_cache_src is not None:
        import precompile_shaders as precomp  # noqa: E402
        try:
            want_shader_sources = precomp.shader_sources_digest()
        except precomp.PrecompileError as e:
            shutil.rmtree(dst)
            sys.exit(f"package: {e}")
        gxp_files = sorted(shader_cache_src.glob("*.gxp"))
        if not gxp_files:
            shutil.rmtree(dst)
            sys.exit(f"package: shader cache folder {shader_cache_src} contains no .gxp files")
        pack_entries = []
        for src in gxp_files:
            stem = src.stem
            if len(stem) != 16:
                shutil.rmtree(dst)
                sys.exit(f"package: unexpected shader cache filename {src.name}")
            try:
                expected_key = int(stem, 16)
            except ValueError:
                shutil.rmtree(dst)
                sys.exit(f"package: non-hex shader cache filename {src.name}")
            data = src.read_bytes()
            err = precomp.verify_rgxc_entry(data, expected_key)
            if err:
                shutil.rmtree(dst)
                sys.exit(f"package: shader cache entry {src.name} invalid: {err}")
            pack_entries.append((expected_key, data))
            shader_cache_count += 1
        if not ran_precompile:
            meta = None
            for meta_cand in (shader_cache_src / "manifest.json", shader_cache_src.parent / "manifest.json"):
                if meta_cand.is_file():
                    try:
                        meta = json.loads(meta_cand.read_text(encoding="utf-8"))
                    except (OSError, ValueError) as e:
                        shutil.rmtree(dst)
                        sys.exit(f"package: unreadable shader cache manifest {meta_cand}: {e}")
                    break
            have_keys = {k for k, _ in pack_entries}
            try:
                checked = _verify_shader_cache_keys_if_possible(p, a, have_keys)
            except precomp.PrecompileError as e:
                shutil.rmtree(dst)
                sys.exit(f"package: shader cache verification failed: {e}")
            if checked is not None:
                total_jobs, missing_jobs = checked
                if missing_jobs:
                    shutil.rmtree(dst)
                    sys.exit(f"package: pre-compiled shader cache in {shader_cache_src} is "
                             f"{precomp.format_missing_keys(missing_jobs, total_jobs)}")
                log(f"package: verified all {total_jobs} exported shader keys are present in {shader_cache_src}")
            else:
                recorded_ss = meta.get("shader_sources") if isinstance(meta, dict) else None
                if not recorded_ss:
                    shutil.rmtree(dst)
                    sys.exit(f"package: shader cache in {shader_cache_src} has no shader_sources digest in "
                             "manifest.json; re-run precompile_shaders.py")
                if recorded_ss != want_shader_sources:
                    shutil.rmtree(dst)
                    sys.exit(f"package: pre-compiled shader cache in {shader_cache_src} was built with different "
                             "Radical shader sources; rebuild PC radical.exe and pass --radical-exe, or re-run "
                             "precompile_shaders.py")
        pack_bytes = precomp.encode_cache_pack(pack_entries)
        if ran_precompile:
            packed_keys = precomp.parse_cache_pack_keys(pack_bytes)
            if {f"{key:016x}.gxp" for key in packed_keys} != set(compiled["files"]):
                shutil.rmtree(dst)
                sys.exit("package: shader-cache.bin does not match the exported shader jobs")
        (dst / "shader-cache.bin").write_bytes(pack_bytes)
        copied["shader-cache.bin"] = hashlib.sha256(pack_bytes).hexdigest()
        shader_cache_sources = want_shader_sources
        log(f"package: packed {shader_cache_count} pre-compiled GXP blobs into shader-cache.bin "
            f"({len(pack_bytes) / 1048576.0:.2f} MiB)")
    elif getattr(a, "first_launch_shaders", False):
        import precompile_shaders as precomp
        p.need("game")
        try:
            blob, launch_count = precomp.first_launch_jobs(
                p.game, getattr(a, "schemas", None), p.pack.vita.cg_programs, getattr(a, "radical_exe", None))
            shader_cache_sources = precomp.shader_sources_digest()
        except precomp.PrecompileError as e:
            shutil.rmtree(dst)
            sys.exit(f"package: --first-launch-shaders failed: {e}")
        (dst / "cg-jobs.bin").write_bytes(blob)
        copied["cg-jobs.bin"] = hashlib.sha256(blob).hexdigest()
        log(f"package: {launch_count} shaders for first launch in cg-jobs.bin")
    elif prev_shader_count > 0:
        log(f"package: WARNING: previous package included {prev_shader_count} pre-compiled GXP shaders, "
            "but neither --precompile-shaders nor --vita-shader-cache was passed; runtime will compile shaders on the Vita")
    def _opt_cli_sha256(flag_name, attr_name):
        raw = getattr(a, attr_name, None)
        if not raw:
            return None
        val = raw.strip().lower()
        if not packs.HEX64.fullmatch(val):
            shutil.rmtree(dst)
            sys.exit(f"package: {flag_name} {raw!r} is not 64 hex digits")
        return val
    stage_sha = _opt_cli_sha256("--vita-data-stage-sha256", "vita_data_stage_sha256")
    subst_sha = _opt_cli_sha256("--vita-texture-subst-sha256", "vita_texture_subst_sha256")
    pack_sha = _opt_cli_sha256("--vita-texture-pack-sha256", "vita_texture_pack_sha256")
    with open(dst / "radical-game.txt", "w", encoding="utf-8", newline="\n") as f:
        f.write(vita_config(
            p,
            has_shader_cache=shader_cache_count > 0,
            data_stage_sha256=stage_sha,
            texture_subst_sha256=subst_sha,
            texture_pack_sha256=pack_sha,
        ))
    copied["radical-game.txt"] = sha256(dst / "radical-game.txt")
    vita_info = {"title_id": p.pack.vita.title_id, "title": p.pack.vita.title, "data": p.pack.vita.data,
                 "platform": p.pack.vita.platform, "texture_pack": p.pack.vita.texture_pack}
    if p.pack.vita.cg_programs:
        vita_info["cg_programs"] = sorted(k[len("cg/"):] for k in copied if k.startswith("cg/"))
    if shader_cache_count:
        vita_info["shader_cache_count"] = shader_cache_count
    if launch_count:
        vita_info["shader_job_count"] = launch_count
    if shader_cache_sources is not None:
        vita_info["shader_cache_sources"] = shader_cache_sources
    if p.pack.vita.short_title:
        vita_info["short_title"] = p.pack.vita.short_title
    if p.pack.vita.env:
        vita_info["env"] = dict(sorted(p.pack.vita.env.items()))
    extra_rec = {"cg_programs": packs.cg_digest(cg_entries) if cg_entries else None}
    if shader_cache_sources is not None:
        extra_rec["shader_cache_sources"] = shader_cache_sources
    return vita_info, extra_rec


def stage_package_pc_dn2cpp(p, a, after):
    """x64 / linux-x64 + dn2cpp package: GameAssembly.<dll|so>, build-info.json and backend-aware
    radical-manifest.txt (no baselib.dll and no global-metadata.dat required)."""
    swap = replaced(p, a)
    ga_name = p.ga_name
    il2cpp_rec = json.loads(record_file(p, "il2cpp")[0].read_text(encoding="utf-8"))
    want_ga = il2cpp_rec["outputs"].get(f"build/{ga_name}")
    if not want_ga:
        sys.exit(f"package: the dn2cpp il2cpp record lists no build/{ga_name}")
    built = p.il2cpp_out / "build"
    dst = fresh(p.package)
    shutil.copy2(built / ga_name, dst)
    if sha256(dst / ga_name) != want_ga:
        shutil.rmtree(dst)
        sys.exit(f"package: {ga_name} changed while it was copied")
    chain = {s: sha256(record_file(p, s)[0]) for s in STAGES[:STAGES.index("package")]}
    recover = json.loads(record_file(p, "recover")[0].read_text(encoding="utf-8"))
    info = {
        "pack": p.pack.name,
        "pack_digest": p.pack.digest,
        "game_build": recover["game"]["build"],
        "arch": a.arch,
        "config": a.config,
        "backend": "dn2cpp",
        ga_name: want_ga,
        "replaced": swap,
        "provenance": chain,
        "gaps": (p.root / "gaps-summary.txt").read_text(encoding="utf-8").splitlines()
        if (p.root / "gaps-summary.txt").is_file() else [],
    }
    (dst / "build-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
    (dst / "radical-manifest.txt").write_text(
        f"backend dn2cpp\n{ga_name} {want_ga}\n", encoding="utf-8"
    )
    write_record(p, a, "package", after, [ga_name, "build-info.json", "radical-manifest.txt"])
    log(f"package: {dst}")


def stage_package(p, a):
    if not p.dn2cpp_backend:
        p.need("unity")
    after = check_chain(p, a, "package")
    if p.source_package:
        return stage_package_sources(p, a, after)
    if p.dn2cpp_backend:
        return stage_package_pc_dn2cpp(p, a, after)
    swap = replaced(p, a)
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
    il2cpp_rec = json.loads(record_file(p, "il2cpp")[0].read_text(encoding="utf-8"))
    for rel, want in (("GameAssembly.dll", il2cpp_rec["outputs"]["build/GameAssembly.dll"]),
                      ("Data/il2cpp_data/Metadata/global-metadata.dat", il2cpp_rec["outputs"]["Data/Metadata/global-metadata.dat"])):
        if sha256(dst / rel) != want:
            shutil.rmtree(dst)
            sys.exit(f"package: {rel} changed while it was copied")
    # The records of the stages before this one (not this one's, which is written last, nor the vpk stage's).
    chain = {s: sha256(record_file(p, s)[0]) for s in STAGES[:STAGES.index("package")]}
    recover = json.loads(record_file(p, "recover")[0].read_text(encoding="utf-8"))
    info = {
        "pack": p.pack.name,
        "pack_digest": p.pack.digest,
        "game_build": recover["game"]["build"],
        "arch": a.arch,
        "config": a.config,
        "GameAssembly.dll": sha256(dst / "GameAssembly.dll"),
        "global-metadata.dat": sha256(data / "Metadata" / "global-metadata.dat"),
        "replaced": swap,
        "provenance": chain,
        "gaps": (p.root / "gaps-summary.txt").read_text(encoding="utf-8").splitlines() if (p.root / "gaps-summary.txt").is_file() else [],
    }
    (dst / "build-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")
    # radical.exe checks this before it loads the DLL: the DLL and the metadata built with it, by SHA-256.
    (dst / "radical-manifest.txt").write_text(f"GameAssembly.dll {info['GameAssembly.dll']}\n"
                                              f"global-metadata.dat {info['global-metadata.dat']}\n", encoding="utf-8")
    write_record(p, a, "package", after, ["GameAssembly.dll", "Data/il2cpp_data/Metadata/global-metadata.dat",
                                          "baselib.dll", "build-info.json", "radical-manifest.txt"])
    log(f"package: {dst}")


# --- vpk ------------------------------------------------------------------------------------------

def _load_livearea_module():
    alias = "_radical_web_builder_livearea"
    mod = sys.modules.get(alias)
    if mod is not None:
        return mod
    path = REPO / "tools" / "web-builder" / "livearea.py"
    spec = importlib.util.spec_from_file_location(alias, path)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[alias] = mod
    spec.loader.exec_module(mod)
    return mod


def _load_trp_module():
    alias = "_radical_web_builder_trp"
    mod = sys.modules.get(alias)
    if mod is not None:
        return mod
    spec = importlib.util.spec_from_file_location(alias, REPO / "tools" / "web-builder" / "trp.py")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[alias] = mod
    spec.loader.exec_module(mod)
    return mod


def parse_vita_trophy_arg(value):
    """Parses `--vita-trophy <comm_id>=<trp_path>` and validates both comm_id and TRP contents up front."""
    if not isinstance(value, str) or "=" not in value:
        raise Refused(f"--vita-trophy {value!r}: expected <comm_id>=<trp_path>")
    comm_id, raw_path = value.split("=", 1)
    comm_id = comm_id.strip()
    raw_path = raw_path.strip()
    if not comm_id or not raw_path:
        raise Refused(f"--vita-trophy {value!r}: expected <comm_id>=<trp_path>")
    trp_mod = _load_trp_module()
    trp_path = Path(raw_path).resolve()
    try:
        trp_mod.validate_np_comm_id(comm_id)
        trp_bytes = trp_mod._read_regular_file(trp_path, "--vita-trophy")
        trp_mod.verify_trp_comm_id(trp_bytes, comm_id)
    except trp_mod.TrpError as e:
        raise Refused(f"--vita-trophy: {e}") from None
    return comm_id, trp_path, hashlib.sha256(trp_bytes).hexdigest()


def _effective_trophy_comm_id(package_dir: Path, title_id: str) -> str:
    """Returns the trophy NP comm ID the Vita host will load from `radical-game.txt` (default `<title_id>_00`).

    Matches hosts/vita/game_main.cpp's `read_config` semantics: splits on the first space/tab, trims `" \\t\\r\\n"`,
    and lets the last `trophy_comm_id` line win (an empty value resets to the default `<title_id>_00`).
    """
    cfg = Path(package_dir) / "radical-game.txt"
    comm_id = ""
    if cfg.is_file():
        for raw in cfg.read_text(encoding="utf-8").splitlines():
            line = raw.strip(" \t\r\n")
            if not line or line.startswith("#"):
                continue
            m = re.search(r"[ \t]", line)
            if m is None:
                key, val = line, ""
            else:
                key = line[:m.start()]
                val = line[m.start():].strip(" \t\r\n")
            if key == "trophy_comm_id":
                comm_id = val
    return comm_id if comm_id else f"{title_id}_00"


def stage_vpk(p, a):
    if not p.vita:
        sys.exit(f"vpk: only for --arch {VITA_ARCH} (the PS Vita)")
    if not p.pack.vita:
        sys.exit("vpk: the pack has no vita section (title_id, title, data), which the armv7 target needs "
                 "(docs/game-pack.md)")
    verified_pre = {}
    check_chain(p, a, "vpk", _verified_out=verified_pre)
    verified_sc_kw = (
        {"verified_shader_cache_sha256": verified_pre["shader_cache_sha256"]}
        if "shader_cache_sha256" in verified_pre else {}
    )
    import vita
    # The GC mode: the option, else the pack's (what the game shipped with), else vita.py's default. dn2cpp barriers
    # every reference store, so Boehm runs incremental with that time slice; 0 builds the GC that stops the world.
    gc = a.vita_gc_time_slice_ms if a.vita_gc_time_slice_ms is not None else p.pack.vita.gc_time_slice_ms
    vita_livearea = getattr(a, "vita_livearea", None)
    livearea_mod = _load_livearea_module() if vita_livearea else None
    trophy_spec = None
    vita_trophy = getattr(a, "vita_trophy", None)
    if vita_trophy is not None:
        try:
            trophy_spec = parse_vita_trophy_arg(vita_trophy)
        except Refused as e:
            sys.exit(f"vpk: {e}")
    # Settings and inputs are checked before the build runs, and vita.build stages downloads before replacing
    # files in p.vpk: a bad value, an invalid package, a lost lock, or a VPK checksum mismatch leaves the last
    # VPK and its record intact.
    fail_out = p.arch_dir / "vpk-failed"
    vita_lto = not bool(getattr(a, "vita_no_lto", False))
    vita_physics3d = bool(getattr(a, "vita_physics3d", False) or getattr(p.pack.vita, "physics3d", False))
    vita_navmesh = bool(getattr(a, "vita_navmesh", False) or getattr(p.pack.vita, "navmesh", False))
    try:
        vita.settings(a.vita_heap_mb, a.vita_opt, gc, bool(getattr(a, "vita_test_controls", False)),
                      lto=vita_lto, physics3d=vita_physics3d, navmesh=vita_navmesh)
        pre_tid = vita.title_id(p.package)
        vita.package_files(p.package, backend=p.backend, **verified_sc_kw)
        if trophy_spec is not None:
            want_comm = _effective_trophy_comm_id(p.package, pre_tid)
            if trophy_spec[0] != want_comm:
                raise vita.Failed(
                    f"--vita-trophy comm_id {trophy_spec[0]!r} does not match the package's effective host "
                    f"trophy_comm_id {want_comm!r}"
                )
        vita.dn2cpp_files(p.dn2cpp)
        vita.validate_fail_dir(fail_out, p.vpk, p.package)
    except vita.Failed as e:
        sys.exit(f"vpk: {e}")
    if vita_livearea:
        try:
            livearea_mod.validate_livearea(livearea_mod.collect_livearea_dir(Path(vita_livearea)))
        except (ValueError, OSError) as e:
            sys.exit(f"vpk: --vita-livearea: {e}")
    inside_work(fail_out)
    try:
        vita_host = vita.build_host(a.vita_host)  # --vita-host, else the local config (docs/local-config.md)
        app_ver = vita.app_version(vita.port_version(p.pack.dir))
        used = vita.build(p.package, p.dn2cpp, inside_work(p.vpk),
                          host=vita_host, app_ver=app_ver, jobs=a.vita_jobs, heap_mb=a.vita_heap_mb, opt=a.vita_opt,
                          gc_time_slice_ms=gc, fail_out=fail_out, backend=p.backend,
                          test_controls=bool(getattr(a, "vita_test_controls", False)),
                          lto=vita_lto,
                          physics3d=vita_physics3d,
                          navmesh=vita_navmesh,
                          **verified_sc_kw)
    except vita.Failed as e:
        sys.exit(f"vpk: {e}")
    # The record names what was built: the package, Radical sources and runtime files the build host actually had.
    # Re-check the chain and package after the build so a package replaced during the lock wait is recorded under its
    # own provenance (if valid and unchanged since upload), and any edit after upload makes the stage refuse.
    verified_post = {}
    try:
        after = check_chain(p, a, "vpk", _verified_out=verified_post)
    except SystemExit:
        if p.vpk.exists():
            shutil.rmtree(inside_work(p.vpk))
        raise
    verified_post_kw = (
        {"verified_shader_cache_sha256": verified_post["shader_cache_sha256"]}
        if "shader_cache_sha256" in verified_post else {}
    )
    try:
        _, cur_pkg = vita.package_files(p.package, backend=p.backend, **verified_post_kw)
        cur_tid = vita.title_id(p.package)
    except vita.Failed as e:
        if p.vpk.exists():
            shutil.rmtree(inside_work(p.vpk))
        sys.exit(f"vpk: package became invalid during the build ({e}); run the vpk stage again")
    mine = toolchain(p, stage_toolchain(p, "vpk"))
    for k in ("radical_sources", "dn2cpp"):
        if used[k] != mine[k]:
            if p.vpk.exists():
                shutil.rmtree(inside_work(p.vpk))
            sys.exit(f"vpk: {k} changed during the build; run the vpk stage again")
    if used.get("package") != cur_pkg or used.get("package_record") != after or used.get("title_id") != cur_tid:
        if p.vpk.exists():
            shutil.rmtree(inside_work(p.vpk))
        sys.exit("vpk: package changed during the build; run the vpk stage again")
    if cur_tid != p.pack.vita.title_id:
        if p.vpk.exists():
            shutil.rmtree(inside_work(p.vpk))
        sys.exit(f"vpk: package title_id {cur_tid!r} does not match pack {p.pack.vita.title_id!r}")
    vita_build = {"host": vita_host, "app_ver": app_ver, "heap_mb": used["heap_mb"], "opt": used["opt"],
                  "gc_time_slice_ms": used["gc_time_slice_ms"], "test_controls": bool(used.get("test_controls")),
                  "lto": bool(used.get("lto", vita_lto)),
                  "physics3d": bool(used.get("physics3d", vita_physics3d)),
                  "navmesh": bool(used.get("navmesh", vita_navmesh)),
                  "package": used["package"], "title_id": used["title_id"],
                  "dn2cpp_source": used["dn2cpp_source"]}
    if vita_livearea:
        try:
            vita_build["livearea"] = livearea_mod.pack_vpk_livearea(
                p.vpk / "radical_vita_game.vpk", Path(vita_livearea)
            )
        except (ValueError, OSError, zipfile.BadZipFile) as e:
            if p.vpk.exists():
                shutil.rmtree(inside_work(p.vpk))
            sys.exit(f"vpk: --vita-livearea: {e}")
    if trophy_spec is not None:
        comm_id, trp_path, expected_trp_sha = trophy_spec
        want_comm = _effective_trophy_comm_id(p.package, cur_tid)
        if comm_id != want_comm:
            if p.vpk.exists():
                shutil.rmtree(inside_work(p.vpk))
            sys.exit(f"vpk: --vita-trophy comm_id {comm_id!r} does not match effective host trophy_comm_id {want_comm!r}")
        trp_mod = _load_trp_module()
        try:
            cur_trp_bytes = trp_mod._read_regular_file(trp_path, "--vita-trophy")
            if hashlib.sha256(cur_trp_bytes).hexdigest() != expected_trp_sha:
                raise trp_mod.TrpError(f"{trp_path} changed during the build")
            trp_mod.pack_vpk_trophy(p.vpk / "radical_vita_game.vpk", comm_id, trp_path)
        except trp_mod.TrpError as e:
            if p.vpk.exists():
                shutil.rmtree(inside_work(p.vpk))
            sys.exit(f"vpk: --vita-trophy injection failed: {e}")
        vita_build["trophy"] = {"comm_id": comm_id, "trp_sha256": expected_trp_sha}
    write_record(p, a, "vpk", after, ["radical_vita_game.vpk"], extra={"vita_build": vita_build})
    log(f"vpk: {p.vpk / 'radical_vita_game.vpk'}")


def parser(*, add_help=True):
    # allow_abbrev=False: no option can be given by a prefix of its name (--pa for --pack), so a port's wrapper that
    # fixes --pack and --work knows every spelling of them.
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False, add_help=add_help)
    ap.add_argument("stages", nargs="*", choices=["tools"] + STAGES + [[]], default=[])
    ap.add_argument("--api-version", action="store_true", help="print the pipeline and run-harness API versions")
    ap.add_argument("--pack", help="the game pack: a folder holding game-pack.json, or the file (docs/game-pack.md)")
    ap.add_argument("--work", help="where everything is written (default: this repo's work/)")
    ap.add_argument("--arch", choices=["x64", "x86", LINUX_ARCH, *SOURCE_ARCHES], default="x64",
                    help=f"{LINUX_ARCH} is native Linux x86-64 ELF (docs/linux.md), {VITA_ARCH} is the PS Vita "
                         f"(docs/vita-game.md), {SWITCH_ARCH} emits cpp/ for static libnx builds")
    ap.add_argument("--config", choices=["Release", "Master"], default="Release")
    ap.add_argument("--backend", choices=AOT_BACKENDS, default=None,
                    help="AOT backend: il2cpp (Unity's il2cpp.exe; Windows PC only, the default there) or dn2cpp "
                         f"(clean-room MIT IL-to-C++17 + bdwgc, optional on x64 and required on "
                         f"{LINUX_ARCH}, {VITA_ARCH} and {SWITCH_ARCH})")
    ap.add_argument("--dn2cpp", help="dn2cpp checkout root for --backend dn2cpp (default: work/dn2cpp)")
    ap.add_argument("--dotnet", help=".NET 11 dotnet executable for --backend dn2cpp (default: work/dotnet11/dotnet)")
    ap.add_argument("--preserve-list", action="append", default=[], metavar="FILE",
                    help="dn2cpp: optional file listing reflection-targeted types/methods to root (repeatable)")
    ap.add_argument("--dn2cpp-trim-reflection", action="store_true",
                    help="dn2cpp: pass --trim-reflection to strip reflection tables on unreflected types")
    ap.add_argument("--dn2cpp-no-root-all", action="store_true",
                    help="dn2cpp: pass --no-root-all so only Unity lifecycle/serializable/preserve-list roots are kept")
    ap.add_argument("--dn2cpp-keep-ui-toolkit", action="store_true",
                    help="dn2cpp: pass --keep-ui-toolkit to keep UnityEngine.UIElements interop even when no assembly or data MonoScript references it")
    ap.add_argument("--dn2cpp-float-semantics", choices=["ieee32", "mono"], default="ieee32",
                    help="dn2cpp: float32 arithmetic of the game's assemblies. mono evaluates it as Unity's Mono "
                         "player does (double intermediates, rounded when stored), for PC parity runs against a game "
                         f"that shipped on Mono; refused for --arch {VITA_ARCH} unless "
                         "RADICAL_VITA_MONO_FLOATS_MEASURE=1 (cost measurements only, never shipped)")
    ap.add_argument("--dn2cpp-opt", default=None,
                    help="x64 / linux-x64 dn2cpp: optimization flags for the generated code (default: "
                         f"RADICAL_DN2CPP_OPT, else {DN2CPP_PC_OPT_DEFAULT}); the PS Vita's are --vita-opt")
    ap.add_argument("--game", help="the game install (default: the pack's game.install)")
    ap.add_argument("--recovered", action="append", default=[], metavar="ASSEMBLY",
                    help="build Rewind's repaired IL of this pack assembly instead of the pack's replacement (repeatable)")
    ap.add_argument("--rewind-output", help="import an earlier recover stage's output (its <work>/recovered/rewind) "
                                            "instead of running Rewind")
    for k in packs.TOOLS:
        ap.add_argument(f"--{k}", help=f"instead of the pack's toolchain.{k}")
    ap.add_argument("--vita-host", help="vpk: the build host (an ssh name) with Docker and vitasdk/vitasdk; default: "
                    "the local config's vita_host.ssh (docs/local-config.md)")
    ap.add_argument("--vita-jobs", type=int, default=12, help="vpk: parallel compiles on the build host")
    ap.add_argument("--vita-heap-mb", type=int,
                    help="vpk: optional soft C heap ceiling for speculative work in MiB "
                         "(0 = automatic, reserve-driven; default 0)")
    ap.add_argument("--vita-opt", help="vpk: optimization flags for the dn2cpp runtime and the generated code (default -O2)")
    ap.add_argument("--vita-gc-time-slice-ms", type=int,
                    help="vpk: the incremental GC's time slice in ms, 0 for a GC that stops the world for each mark "
                         "(default: the pack's vita.gc_time_slice_ms, else 3)")
    ap.add_argument("--vita-test-controls", action="store_true",
                    help="vpk: a test build, whose host honours run.txt's TEST-ONLY controls (the call harness, CDRAM "
                         "ballast and cap; docs/vita-game.md). Never for a VPK a player gets")
    ap.add_argument("--vita-no-lto", action="store_true",
                    help="vpk: disable engine-only LTO (-DRADICAL_VITA_LTO=OFF)")
    ap.add_argument("--vita-physics3d", action="store_true",
                    help="vpk: enable 3D physics / PhysX (-DRADICAL_PHYSICS3D=ON; also enabled by vita.physics3d in the pack)")
    ap.add_argument("--vita-navmesh", action="store_true",
                    help="vpk: enable NavMesh / Detour (-DRADICAL_NAVMESH=ON; also enabled by vita.navmesh in the pack)")
    ap.add_argument("--vita-livearea",
                    help="vpk: local LiveArea directory (flat or structured sce_sys/) to validate and inject into the VPK")
    ap.add_argument("--vita-trophy", metavar="COMM_ID=TRP_PATH",
                    help="vpk: inject a verified TROPHY.TRP locally at sce_sys/trophy/<COMM_ID>/TROPHY.TRP")
    shaders = ap.add_mutually_exclusive_group()
    shaders.add_argument("--first-launch-shaders", action="store_true",
                         help="package (armv7): export cg-jobs.bin for resumable compilation on the Vita at startup")
    shaders.add_argument("--precompile-shaders", action="store_true",
                         help="package (armv7): pre-compile all Vita Cg shaders ahead of time (local psp2cgc if available, else Vita3K) and pack into app0:shader-cache.bin")
    ap.add_argument("--precompile-backend", choices=("auto", "psp2cgc", "vita-shaderc", "vita3k"), default="auto",
                    help="package (armv7 --precompile-shaders): compiler backend (default: auto)")
    ap.add_argument("--psp2cgc", metavar="EXE",
                    help="package (armv7 --precompile-shaders): path to local psp2cgc executable")
    ap.add_argument("--vita-shaderc", metavar="EXE",
                    help="package (armv7 --precompile-shaders): path to local vita-shaderc executable")
    ap.add_argument("--vita-shaderc-quick", action="store_true",
                    help="package (armv7 --precompile-shaders --precompile-backend vita-shaderc): pass --quick for faster builds")
    ap.add_argument("--precompile-jobs", type=int, default=None, metavar="N",
                    help="package (armv7 --precompile-shaders): parallel psp2cgc / vita-shaderc jobs (default: CPU count)")
    shaders.add_argument("--vita-shader-cache", metavar="DIR",
                         help="package (armv7): pack pre-compiled RGXC *.gxp blobs from DIR (or DIR/shader-cache) into app0:shader-cache.bin")
    ap.add_argument("--vita-data-stage-sha256", metavar="HEX",
                    help="package (armv7): pin expected .radical-stage SHA-256 in app0:radical-game.txt")
    ap.add_argument("--vita-texture-subst-sha256", metavar="HEX",
                    help="package (armv7): pin expected texture substitution manifest SHA-256 in app0:radical-game.txt")
    ap.add_argument("--vita-texture-pack-sha256", metavar="HEX",
                    help="package (armv7): pin expected texture pack manifest SHA-256 in app0:radical-game.txt")
    ap.add_argument("--schemas", help="package (armv7 --precompile-shaders): type-tree schemas directory")
    ap.add_argument("--radical-exe", help="package (armv7 --precompile-shaders): path to PC radical.exe")
    return ap


def _selected_stages(a):
    stages = a.stages or [s for s in STAGES if s != "vpk" or a.arch == VITA_ARCH]
    if "tools" in stages and len(stages) > 1:
        sys.exit("the tools stage runs alone")
    if "vpk" in stages and a.arch != VITA_ARCH:
        sys.exit(f"the vpk stage is for --arch {VITA_ARCH}")
    return stages


ForwardedStages = namedtuple("ForwardedStages", "stages options")


class _ForwardedArg(str):
    # Mark individual occurrences, even when a stage and an option value are the same interned string.
    is_stage = False


def forwarded_stages(argv):
    """Classify a port's build arguments after it checks reserved options and removes its own switches.

    Include the target --arch if the wrapper sets it. stages includes build defaults, or is empty for
    help/version. options retains the original option spellings and order for wrappers that split a build.
    """
    ap = parser(add_help=False)
    ap.add_argument("-h", "--help", action="store_true")
    args = list(map(_ForwardedArg, argv))
    a = ap.parse_args(args)
    for stage in a.stages:
        stage.is_stage = True
    options = [str(arg) for arg in args if not arg.is_stage and arg != "--"]
    stages = [] if a.help or a.api_version else list(map(str, _selected_stages(a)))
    return ForwardedStages(stages, options)


def main(argv=None):
    global WORK
    a = parser().parse_args(argv)
    if a.api_version:
        print(json.dumps({k: API[k] for k in ("pipeline", "run_harness", "vita_target")}))
        return
    if a.work:
        WORK = Path(a.work).resolve()
    stages = _selected_stages(a)
    if a.vita_livearea and a.arch != VITA_ARCH:
        sys.exit(f"--vita-livearea is for --arch {VITA_ARCH}")
    if a.vita_trophy and a.arch != VITA_ARCH:
        sys.exit(f"--vita-trophy is for --arch {VITA_ARCH}")
    if a.arch == VITA_ARCH and a.config != "Release":
        sys.exit(f"--arch {VITA_ARCH} builds Release only")
    a.backend = a.backend or default_backend(a.arch)
    if a.arch == VITA_ARCH and a.backend != "dn2cpp":
        sys.exit(f"--arch {VITA_ARCH} builds with --backend dn2cpp only: the libil2cpp PS Vita track is retired")
    if a.arch in (LINUX_ARCH, SWITCH_ARCH) and a.backend != "dn2cpp":
        sys.exit(f"--arch {a.arch} builds with --backend dn2cpp only")
    if a.dn2cpp_float_semantics != "ieee32" and a.backend != "dn2cpp":
        sys.exit("--dn2cpp-float-semantics is for --backend dn2cpp")
    if (a.dn2cpp_float_semantics != "ieee32" and a.arch == VITA_ARCH
            and os.environ.get("RADICAL_VITA_MONO_FLOATS_MEASURE") != "1"):
        sys.exit(f"--dn2cpp-float-semantics {a.dn2cpp_float_semantics} is for PC parity runs, not --arch {VITA_ARCH} "
                 "builds (RADICAL_VITA_MONO_FLOATS_MEASURE=1 allows one for a cost measurement)")
    if a.backend == "dn2cpp" and a.arch not in ("x64", LINUX_ARCH, *SOURCE_ARCHES):
        sys.exit(f"--backend dn2cpp in build.py is currently supported for --arch x64, --arch {LINUX_ARCH}, "
                 f"--arch {VITA_ARCH}, and --arch {SWITCH_ARCH}")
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
    if a.rewind_output and "recover" not in stages:
        sys.exit("--rewind-output is for the recover stage")
    lower_priority()
    # The cap holds for .NET too, whatever an inherited DOTNET_PROCESSOR_COUNT says.
    os.environ["DOTNET_PROCESSOR_COUNT"] = str(build_jobs())
    p = Paths(a, pack)
    WORK.mkdir(parents=True, exist_ok=True)
    p.root.mkdir(parents=True, exist_ok=True)
    if pack:
        log(f"pack: {pack.name} ({pack.manifest}, content sha256 {pack.digest[:16]}); Radical pipeline API {API['pipeline']}")
    for s in ["tools"] + STAGES:
        if s in stages:
            log(f"== {s}")
            globals()[f"stage_{s}"](p, a)


if __name__ == "__main__":
    main()
