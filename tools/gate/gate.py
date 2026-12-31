"""A/B an engine change against a base on every registered game's routes, and say PASS, DIFF or FAIL for each.

    python -I tools/gate/gate.py [--candidate WORKTREE|<ref>|<path>] [--base origin/main] [--tier smoke|fast|full]
                                 [--games game,...] [--routes name,...] [--jobs 2] [--colab] [--post <pr>]
    python -I tools/gate/gate.py --replay N [--tier ...] [--games ...]   # does every route replay? (no A/B)
    python -I tools/gate/gate.py --list

Each side (base, candidate) gets its own radical.exe, built in the gate's own Radical worktree and cached by the
source trees it is built from, so an unchanged side is never rebuilt. A game whose runtime the port builds (dn2cpp)
gets its GameAssembly built from the port's commit with that side's Radical, cached by the port's tree and the
Radical trees that go into it (runtime/dn2cpp, the pipeline, the dn2cpp patch): when the change doesn't touch them,
both sides run the same GameAssembly. Every route then runs on both sides, hidden, silent, with --frames and the
game's deterministic settings (RADICAL_FIXED_DT, ...), at most --jobs radical.exe at a time, each in an empty folder.
Either side can seed a later baseline. Candidates run fresh unless another concurrent gate just ran the same key.

The two runs of a route are compared on: exit code, exception count, the game's trace lines,
the engine state hash (RADICAL_STATE_HASH=1, <work>/run/state.tsv; tools/state_diff.py), screenshots at
the route's frames byte for byte, and the boss's death frame. The report (report.md, report.json in the run folder)
gives each route PASS, DIFF (both ran, the runs differ; first differing frame) or FAIL (a run failed, left a
state record or a requested shot out: missing_evidence, or lacked an expected trace substring: missing_expected). Exit 0 only when every route passes.

Two checks run no game (docs/gate.md, "Checks without game runs"): each game's Vita code path (its registry entry's
`vita` build, up to the dn2cpp armv7 transpile) and Radical's Python tool tests, on the candidate, each cached on a
pass. --tier tooling runs only those.

Several gates may run on one PC at once: builds queue on the cache's build lock (the gate's gate-src worktrees are
shared), cache entries are published by rename and never rewritten, and a gate's child processes die with it.

Each port owns gate.json at its root. See docs/gate.md for checkout discovery and private ports.
"""

import argparse
import atexit
import concurrent.futures as cf
import contextlib
import datetime as dt
import functools
import gzip
import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(REPO / "tools"))
import local_config  # noqa: E402
from assembly_inputs import BRIDGE_INPUTS, GA_INPUTS  # noqa: E402

sys.path.insert(0, str(HERE))
# The comparison of two runs' facts and the report: pure, no files or processes (verdict.py). Imported by name so
# gate.compare, gate.report_md ... stay where callers and tests find them.
from verdict import (COLAB_COVERAGE, FRAME, GPU_BUDGET_MS, SHOT, colab_result, compare,  # noqa: E402,F401
                     gpu_cost_compare, gpu_cost_summary, missing_evidence, missing_expected, replay_result, report_md,
                     shot_frame, validate_expect)

IDLE = 0x00000040 | 0x08000000 if os.name == "nt" else 0  # IDLE_PRIORITY_CLASS | CREATE_NO_WINDOW
EXE = "radical.exe" if os.name == "nt" else "radical"
# Radical's trees a radical.exe is built from, and the ones a port's dn2cpp GameAssembly is built from.
EXE_INPUTS = ("CMakeLists.txt", "runtime", "hosts")
# The tool suites also check the engine class table, configure Vita CMake fragments, exercise the bridge build
# and package shader caches against precompile_shaders.SHADER_SOURCE_FILES.
TOOL_TEST_INPUTS = (
    "tools", "CMakeLists.txt", "runtime/assets/assets.cpp", "hosts/vita/game.cmake", "hosts/vita/vita.cmake",
    "hosts/vita/relpack.cmake", "hosts/vita/default_livearea",
    *BRIDGE_INPUTS,
    "runtime/gfx/gxm/shader_cache.h", "runtime/gfx/gxm/shader_cache.cpp", "runtime/gfx/gxm/shader_compiler.cpp",
    "runtime/render/builtin_cg.cpp", "runtime/render/program_source.h", "runtime/render/program_source.cpp",
    "runtime/render/shader.h", "runtime/render/shader.cpp", "hosts/common/host_common.cpp",
)
EXC = re.compile(r"^E .*(exception|Exception)")
STATE = re.compile(r"\bf=(\d+)\s+h=(\S+)")
DONE = re.compile(r"Frames completed: (\d+)")
# What every run gets besides the registry's settings (run_route).
RUN_ENV = {"RADICAL_WINDOW": "hidden", "RADICAL_AUDIO": "null", "RADICAL_STATE_HASH": "1"}
# The cached base results' format and meaning (RunCache). Bump it when what a run is given changes outside the key's
# fields (run_route's command line or environment), or when collect() reads a file a cached entry doesn't hold.
RUN_CACHE_VERSION = 3  # 2: facts gzipped; 3: the Vita GPU time estimate (gpu_cost)
VITA_CHECK_VERSION = 1  # bump when what the Vita check runs or reads changes outside the registry entry
TOOL_TESTS_VERSION = 2  # isolate tool tests from previous builds, including when checking older commits
EXE_CACHE_VERSION = 2  # older entries could contain a different build type than the key requested
ENGINE_FEATURES = ("physics3d", "navmesh")


def log(msg):
    print(f"[gate {time.strftime('%H:%M:%S')}] {msg}", flush=True)


def git(cwd, *args, env=None, check=True):
    r = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True, env=env)
    if check and r.returncode:
        raise SystemExit(f"git {' '.join(args)} in {cwd} failed: {r.stderr.strip()}")
    return r.stdout.strip()


def main_checkout(repo):
    return Path(git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir")).parent


# ---------------------------------------------------------------- configuration

def cache_dir(cfg):
    given = local_config.get("gate.cache", config=cfg)
    if given:
        return local_config.expand(given)
    if os.name == "nt":
        return Path(os.environ.get("LOCALAPPDATA") or Path.home() / "AppData" / "Local") / "radical" / "gate-cache"
    return Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "radical" / "gate-cache"


def worktree_root(cfg, checkout):
    """Where the gate keeps its own worktrees: gate.worktrees, else <base>/worktrees when checkouts are in
    <base>/projects, else the gate cache."""
    given = local_config.get("gate.worktrees", config=cfg)
    if given:
        return local_config.expand(given)
    if checkout.parent.name == "projects":
        return checkout.parent.parent / "worktrees"
    return cache_dir(cfg) / "worktrees"


def parse_port_refs(ap, values):
    port_refs = {}
    for value in values:
        game, sep, ref = value.partition("=")
        if not sep or not game or not ref:
            ap.error(f"invalid --port-ref {value!r}; expected GAME=REF")
        port_refs[game] = ref
    return port_refs


def port_names(cfg, checkout):
    names = {p.name.removesuffix("-radical") for p in checkout.parent.glob("*-radical")
             if (p / ".git").exists()}
    return names | set(local_config.get("gate.ports", {}, config=cfg) or {}) | set(
        local_config.get("gate.games", {}, config=cfg) or {})


def port_json(port, commit, path):
    try:
        return json.loads(subprocess.check_output(["git", "show", f"{commit}:{path}"], cwd=port))
    except (ValueError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"{port} at {commit}: invalid {path} ({exc})") from exc


def port_entry(port, commit, local):
    """Read the manifest from the exact tree used for the build, even in a dirty checkout."""
    if not git(port, "ls-tree", "--name-only", commit, "--", "gate.json"):
        return local if "routes" in local else None
    entry = port_json(port, commit, "gate.json")
    if not isinstance(entry, dict) or not isinstance(entry.get("routes"), dict) or not entry["routes"]:
        raise SystemExit(f"{port} at {commit}: gate.json needs a non-empty routes object")
    # A previously private definition can coexist with a newly published manifest. Keep the
    # install location without letting an old copy freeze the port's routes or build commands.
    if "routes" in local:
        local = {k: local[k] for k in ("port_path", "port_ref", "game_install") if k in local}
    return {**entry, **local}


def load_registry(cfg, *, games=None, port_refs=None, include_unconfigured=False):
    checkout = main_checkout(REPO)
    local = local_config.get("gate.games", {}, config=cfg) or {}
    port_refs = port_refs or {}
    reg = {}
    names = port_names(cfg, checkout)
    unknown = (set(games or []) | set(port_refs)) - names
    if unknown:
        raise SystemExit("unknown game " + ", ".join(sorted(unknown)) + "; check gate.ports or sibling checkouts")
    for game in sorted(games if games is not None else names):
        settings = local.get(game, {})
        name = settings.get("port", f"{game}-radical")
        port = port_checkout(cfg, game, {"port": name, **settings}, checkout)
        ref = port_refs.get(game) or settings.get("port_ref") or "HEAD"
        commit = git(port, "rev-parse", "--verify", "--end-of-options", f"{ref}^{{commit}}")
        entry = port_entry(port, commit, settings)
        if entry is None:
            if games is not None or game in port_refs or settings or local_config.get(f"gate.ports.{game}", config=cfg):
                raise SystemExit(f"{game}: no gate.json at {ref} in {port}")
            continue
        reg[game] = {**entry, "port": name, "port_path": str(port), "port_ref": ref, "port_commit": commit}
    return validate_registry(reg, include_unconfigured=include_unconfigured)


def validate_registry(reg, *, include_unconfigured=False):
    for game, entry in reg.items():
        entry = dict(entry)
        features = entry.get("features", [])
        if not isinstance(features, list) or any(f not in ENGINE_FEATURES for f in features):
            raise SystemExit(f"{game}: features must be a list drawn from {ENGINE_FEATURES}")
        entry["features"] = tuple(f for f in ENGINE_FEATURES if f in features)
        routes = {n: dict(r) for n, r in entry.get("routes", {}).items()}
        rt = entry.get("runtime", {})
        for path in [rt.get("schemas"), *(r.get("check") for r in routes.values())]:
            if path and (rt.get("kind") != "dn2cpp" or
                         not any(Path(path).is_relative_to(k) for k in rt.get("keep", []))):
                raise SystemExit(f"{game}: {path} must be retained by a dn2cpp build in runtime.keep")
        for rname, r in routes.items():
            tiers = r.get("tier", "").split()
            if not tiers or set(tiers) - {"smoke", "fast", "full"} or r.get("frames", 0) <= 0:
                raise SystemExit(f"{game}/{rname}: expected a valid tier and positive frame count")
            try:
                expected = validate_expect(r.get("expect"), where=f"{game}/{rname}")
            except ValueError as exc:
                raise SystemExit(str(exc)) from exc
            if expected and not entry.get("traces"):
                raise SystemExit(f"{game}/{rname}: expect requires non-empty game traces prefixes")
        reg[game] = {**entry, "routes": routes}
        if routes and not any("smoke" in r["tier"].split() for r in routes.values()):
            # Older local registries still get one representative route, without truncating their scripts.
            fast = [r for r in routes.values() if "fast" in r["tier"].split()]
            shortest = min(fast or routes.values(), key=lambda r: r["frames"])
            shortest["tier"] += " smoke"
    return {g: e for g, e in reg.items() if include_unconfigured or not install_env_missing(e)}


def install_env_missing(entry):
    gi = entry.get("game_install", {})
    return bool(gi.get("env") and not gi.get("path") and not os.environ.get(gi["env"]))


def port_checkout(cfg, game, entry, radical_main):
    given = local_config.get(f"gate.ports.{game}", config=cfg) or entry.get("port_path")
    p = local_config.expand(given) if given else radical_main.parent / entry["port"]
    if not (p / ".git").exists():
        raise SystemExit(f"{game}: no port checkout at {p}; set gate.ports.{game} in the local config "
                         f"({local_config.path()}, docs/gate.md)")
    return p


def expand_vars(value, ctx):
    return value.format(**ctx) if isinstance(value, str) else value


# ---------------------------------------------------------------- locking

def pid_alive(pid):
    if os.name != "nt":
        try:
            os.kill(int(pid), 0)
            return True
        except (OSError, ValueError):
            return False
    import ctypes
    k32 = ctypes.WinDLL("kernel32")
    k32.OpenProcess.restype = ctypes.c_void_p
    h = k32.OpenProcess(0x1000, False, int(pid))  # PROCESS_QUERY_LIMITED_INFORMATION
    if not h:
        return False
    code = ctypes.c_ulong()
    ok = k32.GetExitCodeProcess(ctypes.c_void_p(h), ctypes.byref(code))
    k32.CloseHandle(ctypes.c_void_p(h))
    return bool(ok) and code.value == 259  # STILL_ACTIVE


class FileLock:
    """An exclusive lock on a file, released when the process dies (msvcrt / fcntl). Reentrant within a process. The
    holder writes who it is and what it is doing to <lock>.owner (note()), which a waiting gate prints (at once, then
    every minute) so a queued agent knows what it waits for and for how long."""

    def __init__(self, path, what):
        self.path = Path(path)
        self.owner = self.path.with_name(self.path.name + ".owner")
        self.what = what
        self.depth = 0
        self.f = None
        self.since = None
        self.doing = ""
        self.path.parent.mkdir(parents=True, exist_ok=True)

    def holder(self):
        try:
            o = json.loads(self.owner.read_text(encoding="utf-8"))
            held = (time.time() - o["since"]) / 60
            if o.get("checkout") and pid_alive(o["pid"]):
                return f"pid {o['pid']} in {o['checkout']}, {o.get('doing') or 'building'}, held {held:.0f} min"
        except (OSError, ValueError, KeyError, TypeError):
            pass
        return "a gate.py too old to say who it is"

    def note(self, doing):
        """What the holder is doing now, for the gates waiting on it."""
        self.doing = doing
        if self.depth:
            try:
                self.owner.write_text(json.dumps({"pid": os.getpid(), "since": self.since, "checkout": REPO.name,
                                                  "doing": doing}) + "\n", encoding="utf-8")
            except OSError:
                pass

    def acquire(self, done=None, *, blocking=True):
        """Takes the lock (True), or returns False as soon as done() is true while waiting: another gate built what
        this one wanted, so it needn't queue behind the other gates' unrelated builds."""
        if self.depth:
            self.depth += 1
            return True
        self.f = open(self.path, "a+b")
        t0 = last = None
        while True:
            try:
                if os.name == "nt":
                    import msvcrt
                    self.f.seek(0)
                    msvcrt.locking(self.f.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(self.f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except OSError:
                if not blocking or (done is not None and done()):
                    self.f.close()
                    self.f = None
                    return False
                now = time.time()
                if self.what == "route" and (t0 is None or now - t0 < 5):
                    t0, last = t0 or now, 0
                    time.sleep(.1)
                    continue
                if t0 is None or now - last >= 60:
                    t0 = t0 or now
                    last = now
                    log(f"waiting for {self.path} ({self.what}): held by {self.holder()}; waited "
                        f"{(now - t0) / 60:.0f} min. It is released when that job finishes or the gate dies.")
                time.sleep(2)
        if t0 is not None and last:
            log(f"got {self.path.name} after {(time.time() - t0) / 60:.1f} min")
        self.depth = 1
        self.since = time.time()
        self.note(self.doing)
        return True

    @contextlib.contextmanager
    def unless(self, done):
        """`with lock.unless(done) as held:` holds the lock for the block, or, when done() came true while waiting,
        runs the block with held False and without the lock."""
        held = self.acquire(done)
        try:
            yield held
        finally:
            if held:
                self.release()

    def __enter__(self):
        self.acquire()
        return self

    def __exit__(self, *exc):
        self.release()

    def release(self):
        self.depth -= 1
        if self.depth:
            return
        try:
            self.owner.unlink(missing_ok=True)  # before the release: a waiter never reads a stale holder
        except OSError:
            pass
        try:
            if os.name == "nt":
                import msvcrt
                self.f.seek(0)
                msvcrt.locking(self.f.fileno(), msvcrt.LK_UNLCK, 1)
        finally:
            self.f.close()
            self.f = None


def tie_children_to_this_process():
    """On Windows, puts the gate in a job object that kills every process it started (cmake, ninja, the compilers,
    the port's build, radical.exe) when the gate exits or is killed. Without it, a gate killed mid-build (a timeout,
    Ctrl+C) releases the build lock while its ninja and compilers keep writing gate-src, and the next gate's
    `git reset` and ninja then fail on files they hold open ("Permission denied", "unable to unlink")."""
    if os.name != "nt":
        return
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateJobObjectW.restype = wintypes.HANDLE
    k32.GetCurrentProcess.restype = wintypes.HANDLE
    k32.SetInformationJobObject.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)
    k32.AssignProcessToJobObject.argtypes = (wintypes.HANDLE, wintypes.HANDLE)

    class IoCounters(ctypes.Structure):
        _fields_ = [(n, ctypes.c_ulonglong) for n in ("r", "w", "o", "rb", "wb", "ob")]

    class Basic(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_longlong), ("PerJobUserTimeLimit", ctypes.c_longlong),
                    ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD),
                    ("SchedulingClass", wintypes.DWORD)]

    class Extended(ctypes.Structure):
        _fields_ = [("Basic", Basic), ("Io", IoCounters), ("ProcessMemoryLimit", ctypes.c_size_t),
                    ("JobMemoryLimit", ctypes.c_size_t), ("PeakProcessMemoryUsed", ctypes.c_size_t),
                    ("PeakJobMemoryUsed", ctypes.c_size_t)]

    job = k32.CreateJobObjectW(None, None)
    info = Extended()
    info.Basic.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    ok = job and k32.SetInformationJobObject(job, 9, ctypes.byref(info), ctypes.sizeof(info)) \
        and k32.AssignProcessToJobObject(job, k32.GetCurrentProcess())  # 9: JobObjectExtendedLimitInformation
    if not ok:
        log(f"warning: no job object (error {ctypes.get_last_error()}); a killed gate may leave its builds running")
    tie_children_to_this_process.job = job  # the handle stays open for the gate's life; the OS closes it at exit


# ---------------------------------------------------------------- the cache
# Entries (radical.exe, a GameAssembly with its staged files, a dn2cpp checkout) are written under a private name and
# renamed into place when complete, so a reader sees a whole entry or none. A published entry is never deleted or
# rewritten: another gate's runs may be using it (Windows keeps a loaded DLL's folder from being deleted, and a run
# reads its staged files while it plays). An entry cached before its `staged` list grew only gets the missing items
# added, each one renamed into place.

def private_name(path):
    return path.with_name(f"{path.name}.tmp-{os.getpid()}-{threading.get_ident()}")


def publish(tmp, out):
    """Renames a finished tmp entry to `out`. When `out` already exists (an older entry, or another gate won the race),
    only the items `out` lacks are moved in, so nothing a running gate uses is touched."""
    try:
        os.rename(tmp, out)
        return
    except OSError:
        if not out.exists():
            raise

    def merge(src_dir, dst_dir):
        for src in src_dir.iterdir():
            to = dst_dir / src.name
            if not to.exists():
                os.rename(src, to)
            elif src.is_dir() and to.is_dir():
                merge(src, to)
    merge(tmp, out)
    shutil.rmtree(tmp, ignore_errors=True)


class BuildLeases:
    """The build entries (radical/<key>, ga/<game>/<key>) this gate uses, and the eviction of the least recently used
    ones past the cap (gate.build_cache.max_gb, default 20). dn2cpp/<key> checkouts are used only under the build lock;
    prune() deletes the ones unused for DN2CPP_DAYS when it gets that lock at once.

    A gate leases an entry before it looks it up: its lease file, <cache>/leases/<pid>-<id>.json, lists the entries,
    and is deleted when the gate ends (a dead gate's is ignored). Leasing marks the entry used now (the folder's
    modification time). prune() runs at gate start and evicts only entries no live gate leases: it renames one away,
    reads the leases again, and puts it back if a gate leased it meanwhile; a gate that looked it up in that moment
    finds it missing and builds it again. Windows refuses to rename a folder whose files a run has open, which keeps
    entries in use by a run safe as well. A running gate.py that has no lease file (one from before leases, which
    can't say what it uses) stops eviction until it ends."""

    DN2CPP_DAYS = 14

    def __init__(self, cache, cfg):
        self.cache = Path(cache)
        self.dir = self.cache / "leases"
        self.file = self.dir / f"{os.getpid()}-{random.getrandbits(48):012x}.json"
        self.held = set()
        bc = local_config.get("gate.build_cache", {}, config=cfg) or {}
        self.max_bytes = float(bc.get("max_gb", 20)) * 2 ** 30
        self.lock = threading.Lock()

    def lease(self, entry):
        entry = Path(entry)
        with self.lock:
            if str(entry) not in self.held:
                self.held.add(str(entry))
                self.dir.mkdir(parents=True, exist_ok=True)
                tmp = self.file.with_name(self.file.name + ".tmp")
                tmp.write_text(json.dumps({"pid": os.getpid(), "since": time.time(), "checkout": str(REPO),
                                           "entries": sorted(self.held)}) + "\n", encoding="utf-8")
                os.replace(tmp, self.file)
        self.used(entry)

    @staticmethod
    def used(entry):
        try:
            os.utime(entry)
        except OSError:
            pass

    def release(self):
        with self.lock:
            self.held.clear()
            for f in (self.file, self.file.with_name(self.file.name + ".tmp")):
                try:
                    f.unlink(missing_ok=True)
                except OSError:
                    pass

    def leased(self):
        """Every entry a live gate leases (stale lease files are deleted)."""
        out = set(self.held)
        for f in self.dir.glob("*.json") if self.dir.is_dir() else []:
            try:
                lease = json.loads(f.read_text(encoding="utf-8"))
                pid = int(lease["pid"])
                entries = lease["entries"]
            except (OSError, ValueError, KeyError, TypeError):
                continue  # being replaced, or broken: a live gate rewrites it on its next lease
            if pid != os.getpid() and not pid_alive(pid):
                f.unlink(missing_ok=True)
                continue
            out.update(os.path.normcase(e) for e in entries)
        return {os.path.normcase(e) for e in out}

    def lease_pids(self):
        pids = set()
        for f in self.dir.glob("*.json") if self.dir.is_dir() else []:
            try:
                pids.add(int(json.loads(f.read_text(encoding="utf-8"))["pid"]))
            except (OSError, ValueError, KeyError, TypeError):
                m = re.match(r"(\d+)-", f.name)  # being replaced: its name has the pid
                if m:
                    pids.add(int(m[1]))
        return pids

    @staticmethod
    def running_gates():
        """The pids of the gate.py processes running on this PC (None when they can't be listed)."""
        try:
            if os.name == "nt":
                r = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command",
                                    "Get-CimInstance Win32_Process -Filter \"Name like 'python%' or Name like 'py.exe'\""
                                    " | ForEach-Object { \"$($_.ProcessId)`t$($_.CommandLine)\" }"],
                                   capture_output=True, text=True, timeout=60, creationflags=0x08000000)
            else:
                r = subprocess.run(["ps", "-eo", "pid=,args="], capture_output=True, text=True, timeout=60)
        except (OSError, subprocess.TimeoutExpired):
            return None
        if r.returncode:
            return None
        pids = set()
        for line in r.stdout.splitlines():
            pid, _, cmd = line.strip().replace("\t", " ").partition(" ")
            if re.search(r"(^|[\\/\s])gate\.py(\s|\"|$)", cmd) and pid.isdigit() and int(pid) != os.getpid():
                pids.add(int(pid))
        return pids

    def entries(self):
        """(last use, bytes, folder) for every published build entry."""
        out = []
        groups = [self.cache / "radical"]
        groups += [g for g in (self.cache / "ga").iterdir() if g.is_dir()] if (self.cache / "ga").is_dir() else []
        for g in groups:
            for e in g.iterdir() if g.is_dir() else []:
                if ".tmp" in e.name or not e.is_dir():
                    continue
                size = 0
                for root, _, files in os.walk(e):
                    for n in files:
                        try:
                            size += os.stat(os.path.join(root, n)).st_size
                        except OSError:
                            pass
                try:
                    used = e.stat().st_mtime
                except OSError:
                    continue
                out.append((used, size, e))
        return sorted(out, key=lambda x: x[0])

    def prune(self, build_lock=None):
        """Evicts the least recently used entries no live gate leases until the rest fit under the cap, and deletes
        the private copies and trash of gates that died. Returns (bytes before, bytes after, entries evicted)."""
        if build_lock is not None and build_lock.acquire(lambda: True):  # only when no gate is building
            try:
                for ready in (self.cache / "dn2cpp").glob("*.ready"):
                    where = ready.with_suffix("")
                    try:
                        old = time.time() - max(ready.stat().st_mtime, where.stat().st_mtime) > self.DN2CPP_DAYS * 86400
                    except OSError:
                        continue
                    if old:
                        ready.unlink(missing_ok=True)
                        shutil.rmtree(where, ignore_errors=True)
            finally:
                build_lock.release()
        ents = self.entries()
        before = total = sum(s for _, s, _ in ents)
        gone = 0
        if total > self.max_bytes:
            leased = self.leased()
            gates = self.running_gates()
            unleased = None if gates is None else gates - self.lease_pids()
            if gates is None or unleased:
                log("build cache: not evicting: " + ("the running gates can't be listed" if gates is None else
                    f"gate.py {', '.join(map(str, sorted(unleased)))} runs without a lease (an older gate.py, or one "
                    f"starting), so what it uses isn't known"))
                self.sweep()
                return before, total, 0
            for used, size, e in ents:
                if total <= self.max_bytes:
                    break
                if os.path.normcase(str(e)) in leased:
                    continue
                trash = e.with_name(f"{e.name}.tmp-{os.getpid()}-gone")
                try:
                    os.rename(e, trash)  # refused while a run has its files open
                except OSError:
                    continue
                if os.path.normcase(str(e)) in self.leased():  # leased while it was being renamed: put it back
                    try:
                        os.rename(trash, e)
                        continue
                    except OSError:
                        pass  # rebuilt meanwhile by the gate that leased it
                shutil.rmtree(trash, ignore_errors=True)
                total -= size
                gone += 1
        self.sweep()
        return before, total, gone

    def sweep(self):
        """Private copies (<name>.tmp-<pid>-...) of gates that died, and older leftovers with no owner."""
        groups = [self.cache / "radical"]
        groups += [g for g in (self.cache / "ga").iterdir() if g.is_dir()] if (self.cache / "ga").is_dir() else []
        now = time.time()
        for g in groups:
            for p in g.iterdir() if g.is_dir() else []:
                if ".tmp" not in p.name:
                    continue
                m = re.search(r"\.tmp-(\d+)-", p.name)
                try:
                    dead = (m and int(m[1]) != os.getpid() and not pid_alive(m[1])) or \
                        (not m and now - p.stat().st_mtime > 86400)
                except OSError:
                    continue
                if dead:
                    shutil.rmtree(p, ignore_errors=True) if p.is_dir() else p.unlink(missing_ok=True)


def copy_item(src, to):
    """Copies a file or folder to `to` through a private name, so `to` appears complete or not at all."""
    to.parent.mkdir(parents=True, exist_ok=True)
    tmp = private_name(to)
    shutil.rmtree(tmp, ignore_errors=True)
    (shutil.copytree if src.is_dir() else shutil.copy2)(src, tmp)
    try:
        os.rename(tmp, to)
    except OSError:
        if not to.exists():
            raise
        shutil.rmtree(tmp, ignore_errors=True) if tmp.is_dir() else tmp.unlink(missing_ok=True)


def game_build_id(install):
    """A fingerprint of the installed game's build: the size and modification time of the binaries at its root and the
    files in its <name>_Data folder, Managed/ and il2cpp_data/Metadata/ (what a store update replaces). A game update
    makes it a different GameAssembly key, and the report names it, so runs of two game builds are never compared
    unknowingly."""
    install = Path(install)
    h = hashlib.sha256()
    dirs = [install] + sorted(install.glob("*_Data"))
    dirs += [d / sub for d in dirs[1:] for sub in ("Managed", "il2cpp_data/Metadata")]
    n = 0
    for d in dirs:
        if not d.is_dir():
            continue
        for f in sorted(d.iterdir()):
            # Logs and settings the game, a mod or a tool writes at the root change between runs of the same build.
            if f.is_file() and f.suffix.lower() not in (".log", ".txt", ".ini", ".cmd") \
                    and (d != install or f.suffix.lower() in (".dll", ".exe")):
                st = f.stat()
                h.update(f"{f.relative_to(install).as_posix()}|{st.st_size}|{st.st_mtime_ns}\n".encode())
                n += 1
    if not n:
        raise SystemExit(f"no game files at {install}")
    return h.hexdigest()[:16]


# ---------------------------------------------------------------- sides

def side_commit(spec, repo):
    """(commit, label) for a side: WORKTREE (this checkout as it is, uncommitted and untracked files included), a path
    to another checkout (the same), or a ref."""
    path = Path(spec) if spec not in ("WORKTREE", "HEAD") else (REPO if spec == "WORKTREE" else None)
    if path is not None and path.is_dir():
        head = git(path, "rev-parse", "HEAD")
        # A private index (two gates may snapshot one checkout at once); the checkout's own index is not touched.
        idx = Path(git(path, "rev-parse", "--path-format=absolute", "--git-dir")) / f"gate-index-{os.getpid()}"
        env = dict(os.environ, GIT_INDEX_FILE=str(idx))
        try:
            git(path, "read-tree", "HEAD", env=env)
            git(path, "add", "-A", env=env)
            tree = git(path, "write-tree", env=env)
        finally:
            idx.unlink(missing_ok=True)
        if tree == git(path, "rev-parse", "HEAD^{tree}"):
            return head, f"{head[:10]} ({path.name})"
        commit = git(path, "commit-tree", tree, "-p", head, "-m", "gate: worktree snapshot")
        return commit, f"{head[:10]}+uncommitted ({path.name})"
    commit = git(repo, "rev-parse", f"{spec}^{{commit}}")
    return commit, f"{commit[:10]} ({spec})"


def game_assembly_inputs(runtime):
    # Only ports that retain their own schemas run the generator as part of the PC build.
    return (*GA_INPUTS, "tools/typetrees/gen_schema.py") if runtime.get("schemas") else GA_INPUTS


def subtree_key(repo, commit, paths, *extra):
    # Resolve all files and directories in one Git call. An absent path has the same marker across commits.
    entries = git(repo, "ls-tree", commit, "--", *paths)
    oids = {}
    for line in entries.splitlines():
        meta, path = line.split("\t", 1)
        oids[path] = meta.split()[2]
    h = hashlib.sha256()
    for p in paths:
        oid = oids.get(p, "-")
        h.update(f"{p}={oid}\n".encode())
    for e in extra:
        h.update(f"{e}\n".encode())
    return h.hexdigest()


def dn2cpp_pin(commit):
    """The dn2cpp commit Radical pins at `commit` (tools/recovered/vita.py's DN2CPP_BASE)."""
    return re.search(r'DN2CPP_BASE = "([0-9a-f]{40})"', git(REPO, "show", f"{commit}:tools/recovered/vita.py"))[1]


def ensure_worktree(owner, where, commit):
    """A detached worktree of `owner` at `where`, checked out at `commit` (made when missing). Callers hold the build
    lock: every gate resets gate-src to its own commits, and two gates may make the same gate-<commit> view."""
    if not (where / ".git").exists():
        where.parent.mkdir(parents=True, exist_ok=True)
        log(f"making the gate's worktree {where}")
        git(owner, "worktree", "prune")  # a folder deleted by hand leaves its registration behind
        git(owner, "worktree", "add", "--detach", str(where), commit)
    elif git(where, "rev-parse", "HEAD") != commit or git(where, "status", "--porcelain", "--untracked-files=no"):
        for attempt in range(7):
            r = [subprocess.run(["git", *args], cwd=where, capture_output=True, text=True)
                 for args in (("reset", "-q", "--hard"), ("checkout", "-q", "--detach", commit))]
            if not any(x.returncode for x in r):
                break
            err = " ".join(x.stderr.strip() for x in r if x.returncode)
            if attempt == 6:
                raise SystemExit(f"can't move {where} to {commit[:10]}: {err}. A process still holds files in it: "
                                 f"a build left running by a gate killed before gates killed their children "
                                 f"(ninja, g++, dotnet), or something outside the gate. End it and retry.")
            log(f"{where}: {err.splitlines()[0] if err else 'git failed'}; retrying in 10 s (a process holds a file)")
            time.sleep(10)
    return where


def check_still_at(where, commit, what):
    """Fails when a gate worktree moved during a build: something outside the gate's locks used it."""
    head = git(where, "rev-parse", "HEAD")
    if head != commit:
        raise SystemExit(f"{where} moved from {commit[:10]} to {head[:10]} while building {what}: something other "
                         f"than a gate (which takes the build lock) used it. The gate's worktrees are its own; "
                         f"build or run from a worktree of your own (docs/gate.md, \"Several gates at once\").")


def run_logged(cmd, cwd, logfile, env=None):
    with open(logfile, "ab") as f:
        f.write(f"\n$ {' '.join(map(str, cmd))}\n".encode())
        f.flush()
        return subprocess.run([str(c) for c in cmd], cwd=cwd, stdout=f, stderr=subprocess.STDOUT, env=env,
                              creationflags=IDLE).returncode


ERROR_LINE = re.compile(r"\berror\b|\bfailed\b|Traceback|refus", re.I)


def first_error(text):
    """The line that says why a port build failed: the first error line of the tool log tools/recovered/build.py
    names when a step fails (`exit 1: ... (log: <file>)`), else the last line of the build's own output that looks
    like one, else its last line."""
    named = re.findall(r"\(log: ([^)\r\n]+)\)\s*$", text, re.M)
    if named:
        try:
            for line in Path(named[-1].strip()).read_text(encoding="utf-8", errors="replace").splitlines():
                if ERROR_LINE.search(line):
                    return line.strip()[:400]
        except OSError:
            pass
    lines = [l.strip() for l in text.splitlines() if l.strip()]
    errs = [l for l in lines if ERROR_LINE.search(l) and not l.startswith("$ ")]
    return (errs[-1] if errs else lines[-1] if lines else "no output")[:400]


def configured_build(bdir):
    """Ninja build directories retain CMake settings across checkouts."""
    try:
        cache = (bdir / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return None
    return dict(re.findall(r"^(CMAKE_BUILD_TYPE|RADICAL_PHYSICS3D|RADICAL_NAVMESH):[^=\n]+=(.*)$", cache, re.M))


class Builder:
    """Builds and caches each side's radical.exe and GameAssemblies. Lookups take no lock; a build takes the cache's
    build lock (one build at a time on a PC: every gate builds in the same gate-src worktrees, at its own commits),
    then looks again, since the gate it waited for may have built the same entry."""

    def __init__(self, cfg, args, registry, radical_main):
        self.cfg, self.args, self.reg, self.radical_main = cfg, args, registry, radical_main
        self.cache = cache_dir(cfg)
        self.wt_root = worktree_root(cfg, radical_main)
        self.src = self.wt_root / "radical" / "gate-src"
        self.build_log = None
        self.lock = FileLock(self.cache / "build.lock", "builds in the gate's gate-src worktrees and its cache")
        self._toolchain = None
        self.exe_keys = {}  # radical.exe path -> its cache key (a base run's cache key names the binary by it)
        self.leases = BuildLeases(self.cache, cfg)

    def toolchain(self):
        """The compiler and CMake a radical.exe is built with: a toolchain update is a different binary."""
        if self._toolchain is None:
            ids = []
            for cmd in (["c++", "--version"], ["cmake", "--version"]):
                try:
                    r = subprocess.run(cmd, capture_output=True, text=True)
                    ids.append((r.stdout.splitlines() or ["?"])[0].strip())
                except OSError:
                    ids.append(f"no {cmd[0]}")
            self._toolchain = " | ".join(ids)
        return self._toolchain

    def exe(self, commit, features=()):
        settings = {"CMAKE_BUILD_TYPE": self.args.build_type}
        settings.update({f"RADICAL_{f.upper()}": "ON" if f in features else "OFF" for f in ENGINE_FEATURES})
        # The empty feature tuple preserves the existing default executable and run keys.
        key = subtree_key(REPO, commit, EXE_INPUTS, f"exe {EXE_CACHE_VERSION}", self.args.build_type,
                          self.toolchain(), *features)
        out = self.cache / "radical" / key[:16]
        self.exe_keys[str(out / EXE)] = key
        self.leases.lease(out)  # before the lookup: prune() never evicts a leased entry
        if (out / EXE).is_file():
            log(f"radical.exe {commit[:10]}: cached ({key[:12]})")
            return out / EXE
        self.lock.note(f"building radical.exe at {commit[:10]}")
        with self.lock.unless(lambda: (out / EXE).is_file()):
            if (out / EXE).is_file():
                log(f"radical.exe {commit[:10]}: built by another gate meanwhile ({key[:12]})")
                return out / EXE
            ensure_worktree(REPO, self.src, commit)
            bdir = self.src / "-".join(("build", *features))
            log(f"building radical.exe at {commit[:10]} in {bdir} (log {self.build_log})")
            if not (bdir / "build.ninja").is_file() or configured_build(bdir) != settings:
                if run_logged(["cmake", "-G", "Ninja", "-B", bdir.name, *[f"-D{k}={v}" for k, v in settings.items()]],
                              self.src, self.build_log):
                    raise SystemExit(f"cmake configure failed; see {self.build_log}")
            if run_logged(["cmake", "--build", bdir.name, "--target", "radical", "-j", str(self.args.build_jobs)],
                          self.src, self.build_log):
                raise SystemExit(f"radical.exe build at {commit[:10]} failed; see {self.build_log}")
            check_still_at(self.src, commit, "radical.exe")
            actual = configured_build(bdir)
            if actual != settings:
                raise SystemExit(f"{bdir}: expected {settings}, got {actual!r}; "
                                 "refusing to cache radical.exe")
            tmp = private_name(out)
            shutil.rmtree(tmp, ignore_errors=True)
            tmp.mkdir(parents=True)
            shutil.copy2(bdir / EXE, tmp / EXE)
            (tmp / "key.json").write_text(json.dumps({"commit": commit, "key": key, "build_type": self.args.build_type,
                                                      "features": features, "toolchain": self.toolchain()}) + "\n",
                                          encoding="utf-8")
            publish(tmp, out)
            self.leases.used(out)
        return out / EXE

    def dn2cpp(self, commit):
        """A dn2cpp checkout pinned for `commit`: the pinned base with that commit's dn2cpp-radical.patch applied, one
        per patch, in the gate cache (never another checkout's work/dn2cpp, which may be at another patch). Made under
        the build lock; a ready one is never changed."""
        patch = subprocess.run(["git", "show", f"{commit}:tools/dn2cpp-radical/dn2cpp-radical.patch"], cwd=REPO,
                               capture_output=True, check=True).stdout
        base = dn2cpp_pin(commit)
        key = hashlib.sha256(base.encode() + b"\n" + patch).hexdigest()[:16]
        where = self.cache / "dn2cpp" / key
        ready = where.with_name(key + ".ready")  # outside the checkout: the pin check reads untracked files
        if ready.is_file():
            self.leases.used(where)
            return where
        self.lock.note(f"making a dn2cpp checkout at {base[:10]}")
        with self.lock:
            if ready.is_file():
                return where
            shutil.rmtree(where, ignore_errors=True)
            src = self.radical_main / "work" / "dn2cpp"
            origin = str(src) if (src / ".git").exists() else "https://github.com/takuma-komatsu/dn2cpp"
            log(f"making a dn2cpp checkout at {base[:10]} + the patch of {commit[:10]} in {where}")
            where.parent.mkdir(parents=True, exist_ok=True)
            git(where.parent, "clone", "-q", "-c", "core.autocrlf=false", "--no-checkout", origin, str(where))
            if subprocess.run(["git", "cat-file", "-e", f"{base}^{{commit}}"], cwd=where,
                              capture_output=True).returncode != 0:
                git(where, "fetch", "-q", origin, "refs/remotes/origin/*:refs/remotes/upstream/*")
            git(where, "checkout", "-q", "--detach", base)
            pfile = where.parent / f"{key}.patch"
            pfile.write_bytes(patch)
            git(where, "apply", "--whitespace=nowarn", str(pfile))
            pfile.unlink()
            ready.write_text(commit + "\n", encoding="utf-8")
        self.leases.used(where)
        return where

    def game_assembly(self, game, entry, port, port_commit, commit, install):
        rt = entry["runtime"]
        if rt["kind"] == "prebuilt":
            ga = port / rt["game_assembly"]
            if not (ga / "GameAssembly.dll").is_file():
                raise SystemExit(f"{game}: no prebuilt {ga / 'GameAssembly.dll'}; build it in {port} (docs/gate.md)")
            return {"dir": ga, "il2cpp_data": port / rt["il2cpp_data"] if rt.get("il2cpp_data") else None,
                    "key": "prebuilt", "env": {s["env"]: str(port / s["path"]) for s in rt.get("staged", [])}}
        # `staged`: files the port's build writes beside the GameAssembly that its runs need.
        # Kept with the GameAssembly, passed as their variables.
        # `keep`: other build outputs kept with it, under <entry>/port/<the same path>: the linked assemblies the
        # Colab tool builds its own GameAssembly from, so a Colab run never reads the gate's port worktree, which
        # another gate may be rebuilding.
        # The key: Radical's trees that go into a GameAssembly (the pipeline, runtime/dn2cpp, the dn2cpp pin in
        # tools/recovered/vita.py and its patch), the port's tree, the runtime entry, and the installed game's build
        # (a store update changes the assemblies the port's build reads).
        key = subtree_key(REPO, commit, game_assembly_inputs(rt), game, git(port, "rev-parse", f"{port_commit}^{{tree}}"),
                          json.dumps({k: v for k, v in rt.items() if k not in ("staged", "keep")}, sort_keys=True),
                          f"dn2cpp {dn2cpp_pin(commit)}", f"game {game_build_id(install)}")
        out = self.cache / "ga" / game / key[:16]
        staged = rt.get("staged", []) + [{"env": None, "path": k} for k in rt.get("keep", [])]
        ga = {"dir": out, "il2cpp_data": None, "key": key[:16],
              "env": {s["env"]: str(out / "staged" / s["env"]) for s in staged if s["env"]},
              "kept": out / "port"}
        pwt = self.wt_root / entry["port"] / "gate-src"
        self.leases.lease(out)  # before the lookup: prune() never evicts a leased entry

        def complete():
            if not (out / "GameAssembly.dll").is_file():
                return False
            missing = [s for s in staged if not s.get("optional") and not self.staged_path(out, s).exists()]
            if missing and (pwt / ".git").exists() and git(pwt, "rev-parse", "HEAD") == port_commit \
                    and all((pwt / s["path"]).exists() for s in missing):
                self.stage(missing, pwt, out)  # an entry cached before `staged`/`keep` listed them
                missing = []
            return not missing

        def cached():
            return (out / "GameAssembly.dll").is_file() and all(
                s.get("optional") or self.staged_path(out, s).exists() for s in staged)

        if cached():
            log(f"{game} GameAssembly for {commit[:10]}: cached ({key[:12]})")
            return ga
        self.lock.note(f"building {game}'s GameAssembly (Radical {commit[:10]}, port {port_commit[:10]})")
        with self.lock.unless(cached) as held:
            if not held:
                log(f"{game} GameAssembly for {commit[:10]}: built by another gate meanwhile ({key[:12]})")
                return ga
            if complete():
                log(f"{game} GameAssembly for {commit[:10]}: cached ({key[:12]})")
                return ga
            ensure_worktree(REPO, self.src, commit)
            pwt = ensure_worktree(port, pwt, port_commit)
            env, cmd = self.port_command(rt, port, pwt, commit, install)
            log(f"building {game}'s GameAssembly (Radical {commit[:10]}, port {port_commit[:10]}) in {pwt} "
                f"(log {self.build_log})")
            t0 = time.time()
            if run_logged(cmd, pwt, self.build_log, env=env):
                raise SystemExit(f"{game}: GameAssembly build failed; see {self.build_log}")
            log(f"{game} GameAssembly built in {time.time() - t0:.0f} s")
            check_still_at(self.src, commit, f"{game}'s GameAssembly")
            check_still_at(pwt, port_commit, f"{game}'s GameAssembly")
            src = pwt / rt["game_assembly"]
            tmp = private_name(out)
            shutil.rmtree(tmp, ignore_errors=True)
            tmp.mkdir(parents=True)
            for f in src.iterdir():
                if f.is_file():
                    shutil.copy2(f, tmp / f.name)
            self.stage(staged, pwt, tmp)
            (tmp / "gate-key.json").write_text(json.dumps({"commit": commit, "port_commit": port_commit, "key": key,
                                                           "game_build": game_build_id(install)}) + "\n",
                                               encoding="utf-8")
            publish(tmp, out)
            self.leases.used(out)
        return ga

    def port_command(self, spec, port, pwt, commit, install):
        """(env, cmd) for a port build `spec` ({"build": [...], "build_env": {...}}) run in the port worktree `pwt`
        with the gate's Radical worktree at `commit` and the dn2cpp checkout pinned for it."""
        env = dict(os.environ, RADICAL_ROOT=str(self.src), RADICAL_DN2CPP_ROOT=str(self.dn2cpp(commit)),
                   # No build servers left behind holding files in the gate's worktrees open.
                   MSBUILDDISABLENODEREUSE="1", DOTNET_CLI_USE_MSBUILD_SERVER="0", UseSharedCompilation="false")
        env.pop("RADICAL", None)
        ctx = {"python": sys.executable, "port": str(port), "port_wt": str(pwt), "radical": str(self.src),
               "install": str(install)}
        env.update({k: expand_vars(v, ctx) for k, v in spec.get("build_env", {}).items()})
        return env, [expand_vars(c, ctx) for c in spec["build"]]

    def vita_key(self, game, entry, port, port_commit, commit, install):
        """What decides whether the game's Vita code path builds: the Radical trees that go into a GameAssembly (the
        pipeline, the dn2cpp-radical backend and patch, runtime/dn2cpp), the dn2cpp pin, the port's tree, the game's
        `vita` entry and the installed game's build."""
        return subtree_key(REPO, commit, GA_INPUTS, "vita", game, git(port, "rev-parse", f"{port_commit}^{{tree}}"),
                           json.dumps(entry["vita"], sort_keys=True), f"dn2cpp {dn2cpp_pin(commit)}",
                           f"game {game_build_id(install)}", f"check {VITA_CHECK_VERSION}")

    def vita_result(self, game, key):
        """A cached result of the Vita check for `key`, or None. Only passes are cached."""
        f = self.cache / "vita" / game / f"{key[:16]}.json"
        try:
            return {**json.loads(f.read_text(encoding="utf-8")), "cached": True}
        except (OSError, ValueError):
            return None

    def vita_check(self, game, entry, port, port_commit, commit, install, logfile):
        """Builds the game's Vita code path at Radical `commit` and the port's `port_commit`: the entry's `vita.build`,
        the port's own build through the dn2cpp armv7 transpile, in the gate's port worktree under the build lock.
        Returns {"status": "PASS"|"FAIL", "key", "seconds", "summary" or "error", "cached"}; a pass is cached by
        vita_key, so an unchanged input costs nothing."""
        key = self.vita_key(game, entry, port, port_commit, commit, install)
        hit = self.vita_result(game, key)
        if hit:
            log(f"{game} Vita check for {commit[:10]}: cached pass ({key[:12]})")
            return hit
        self.lock.note(f"building {game}'s Vita code path (Radical {commit[:10]}, port {port_commit[:10]})")
        with self.lock.unless(lambda: self.vita_result(game, key) is not None) as held:
            hit = self.vita_result(game, key)
            if hit or not held:
                log(f"{game} Vita check for {commit[:10]}: passed in another gate meanwhile ({key[:12]})")
                return hit
            ensure_worktree(REPO, self.src, commit)
            pwt = ensure_worktree(port, self.wt_root / entry["port"] / "gate-src", port_commit)
            env, cmd = self.port_command(entry["vita"], port, pwt, commit, install)
            log(f"building {game}'s Vita code path (Radical {commit[:10]}, port {port_commit[:10]}) in {pwt} "
                f"(log {logfile})")
            t0 = time.time()
            rc = run_logged(cmd, pwt, logfile, env=env)
            seconds = round(time.time() - t0)
            check_still_at(self.src, commit, f"{game}'s Vita code path")
            check_still_at(pwt, port_commit, f"{game}'s Vita code path")
            text = Path(logfile).read_text(encoding="utf-8", errors="replace")
            if rc:
                # The tool's own log is in the port worktree, which the next build overwrites: keep a copy.
                named = re.findall(r"\(log: ([^)\r\n]+)\)\s*$", text, re.M)
                if named and Path(named[-1].strip()).is_file():
                    shutil.copy2(named[-1].strip(), Path(logfile).with_suffix(".tool.log"))
                log(f"{game} Vita check for {commit[:10]}: FAIL after {seconds} s")
                return {"status": "FAIL", "key": key[:16], "seconds": seconds, "error": first_error(text),
                        "cached": False}
            sizes = re.findall(r"^\s*(\d+ C\+\+ files, \d+ MiB)", text, re.M)
            res = {"status": "PASS", "key": key[:16], "seconds": seconds, "summary": sizes[-1] if sizes else "",
                   "commit": commit, "port_commit": port_commit, "when": dt.datetime.now().isoformat(timespec="seconds")}
            out = self.cache / "vita" / game / f"{key[:16]}.json"
            out.parent.mkdir(parents=True, exist_ok=True)
            tmp = private_name(out)
            tmp.write_text(json.dumps(res) + "\n", encoding="utf-8")
            tmp.replace(out)
            log(f"{game} Vita check for {commit[:10]}: PASS in {seconds} s ({res['summary']})")
        return {**res, "cached": False}

    def tool_tests(self, commit, logdir):
        """Runs Radical's Python tool tests (every tools/**/tests folder, and tools/tests) at `commit`, in the gate's
        Radical worktree under the build lock, with the dn2cpp checkout pinned for it. A pass is cached by the tools
        and engine inputs, the dn2cpp pin and patch and the Python version. Returns {"status", "key",
        "seconds", "suites": [{"dir", "status", "ran", "seconds", "error"}], "cached"}."""
        key = subtree_key(REPO, commit, TOOL_TEST_INPUTS, "tool-tests", sys.version, f"dn2cpp {dn2cpp_pin(commit)}",
                          f"check {TOOL_TESTS_VERSION}")
        f = self.cache / "tool-tests" / f"{key[:16]}.json"

        def hit():
            try:
                return {**json.loads(f.read_text(encoding="utf-8")), "cached": True}
            except (OSError, ValueError):
                return None

        if hit():
            log(f"tool tests for {commit[:10]}: cached pass ({key[:12]})")
            return hit()
        self.lock.note(f"running the tool tests at {commit[:10]}")
        with self.lock.unless(lambda: hit() is not None) as held:
            if hit() or not held:
                return hit()
            # Older tests auto-detect build/radical.exe. Never let a previous build decide a cached test result.
            src = ensure_worktree(REPO, self.src.with_name("gate-tools"), commit)
            dirs = sorted({str(Path(p).parent.as_posix()) for p in git(REPO, "ls-tree", "-r", "--name-only", commit,
                                                                         "--", "tools").splitlines()
                           if re.fullmatch(r"tools/(.+/)?tests/test_[^/]*\.py", p)})
            env = dict(os.environ, RADICAL_DN2CPP_ROOT=str(self.dn2cpp(commit)))
            env.pop("RADICAL_DN2CPP_UNPINNED", None)
            suites, t_all = [], time.time()
            for d in dirs:
                logfile = logdir / f"tool-tests-{d.replace('/', '-')}.log"
                t0 = time.time()
                log(f"tool tests {d} at {commit[:10]} (log {logfile})")
                rc = run_logged([sys.executable, "-I", "-m", "unittest", "discover", "-s", d, "-t", d], src,
                                logfile, env=env)
                text = logfile.read_text(encoding="utf-8", errors="replace")
                ran = re.findall(r"^Ran (\d+) tests?", text, re.M)
                bad = re.findall(r"^(?:FAIL|ERROR): (\S+ \([^)]*\))", text, re.M)
                suites.append({"dir": d, "status": "PASS" if rc == 0 else "FAIL", "ran": int(ran[-1]) if ran else 0,
                               "seconds": round(time.time() - t0), "log": str(logfile),
                               "error": "" if rc == 0 else (f"{len(bad)} failed: " + ", ".join(bad[:3])
                                                            + (" ..." if len(bad) > 3 else "")
                                                            if bad else first_error(text))})
                log(f"  {d}: {suites[-1]['status']}, {suites[-1]['ran']} tests, {suites[-1]['seconds']} s")
            check_still_at(src, commit, "the tool tests")
            res = {"status": "PASS" if all(s["status"] == "PASS" for s in suites) else "FAIL", "key": key[:16],
                   "seconds": round(time.time() - t_all), "suites": suites, "commit": commit,
                   "when": dt.datetime.now().isoformat(timespec="seconds")}
            if res["status"] == "PASS":
                f.parent.mkdir(parents=True, exist_ok=True)
                tmp = private_name(f)
                tmp.write_text(json.dumps(res) + "\n", encoding="utf-8")
                tmp.replace(f)
        return {**res, "cached": False}

    @staticmethod
    def staged_path(dest, s):
        return dest / "staged" / s["env"] if s.get("env") else dest / "port" / s["path"]

    @staticmethod
    def stage(items, pwt, dest):
        for s in items:
            src, to = pwt / s["path"], Builder.staged_path(dest, s)
            if not src.exists():
                if s.get("optional"):
                    continue
                raise SystemExit(f"the port's build wrote no {src}; the routes need it ({s['env'] or 'keep'})")
            if not to.exists():
                copy_item(src, to)


# ---------------------------------------------------------------- runs

def game_install(entry, port):
    gi = entry.get("game_install", {})
    if gi.get("path"):
        return local_config.expand(gi["path"])
    if gi.get("env"):
        return Path(os.environ[gi["env"]]).resolve()
    pack = port_json(port, entry["port_commit"], gi["pack"])
    return Path(pack["game"]["install"])


def calls_allow(calls):
    m = re.search(r'RADICAL_TEST_CALLS_ALLOW="([^"]+)"', Path(calls).read_text(encoding="utf-8"))
    return m.group(1) if m else None


def gpu_cost_setup(cfg, game, entry, src, cache, snap):
    """What a game's runs get for the Vita GPU time estimate (RADICAL_GPU_COST=1, docs/gpu-cost.md), or None when its
    entry says "gpu_cost": false. `src` is the port tree the routes come from; `snap` the gate's copy of the inputs.

    - The port's Cg programs (its game pack's vita.cg_programs), copied into the run folder, so the PC knows which Vita
      program each draw runs (RADICAL_CG_PROGRAMS);
    - a shader cache of the port's Vita build (shader-cache.bin): the local config's gate.gpu_cost.shaders.<game>,
      else <cache>/gpu-cost/<game>/shader-cache.bin; without one every program weighs as a plain sprite's;
    - the entry's gpu_cost.env (per-camera target scales, ...) and gpu_cost.budget_ms.
    Returns {"env", "id", "budget", "shaders"}: id covers all of it, for the run cache's key."""
    gc = entry.get("gpu_cost", {})
    if gc is False:
        return None
    gc = gc if isinstance(gc, dict) else {}
    env = {"RADICAL_GPU_COST": "1"}
    h = hashlib.sha256()
    dest = snap / "gpu-cost"
    shutil.rmtree(dest, ignore_errors=True)
    dest.mkdir(parents=True)
    gi = entry.get("game_install", {})
    if gi.get("pack"):
        pack_file = src / gi["pack"]
        cg = json.loads(pack_file.read_text(encoding="utf-8")).get("vita", {}).get("cg_programs")
        if cg:
            manifest = pack_file.parent / cg
            shutil.copytree(manifest.parent, dest / "cg")
            env["RADICAL_CG_PROGRAMS"] = str(dest / "cg" / manifest.name)
            for f in sorted(p for p in (dest / "cg").rglob("*") if p.is_file()):
                h.update(f.relative_to(dest).as_posix().encode() + b"\0" + f.read_bytes())
    shaders = local_config.get(f"gate.gpu_cost.shaders.{game}", None, config=cfg)
    shaders = Path(local_config.expand(shaders)) if shaders else cache / "gpu-cost" / game / "shader-cache.bin"
    if shaders.is_file():
        shutil.copy2(shaders, dest / "shader-cache.bin")
        env["RADICAL_GPU_COST_SHADERS"] = str(dest / "shader-cache.bin")
        h.update(b"shaders\0" + hashlib.sha256((dest / "shader-cache.bin").read_bytes()).digest())
    for k, v in sorted((gc.get("env") or {}).items()):
        env[k] = str(v)
        h.update(f"{k}={v}\n".encode())
    budget = float(gc.get("budget_ms", GPU_BUDGET_MS))
    h.update(f"budget={budget}\n".encode())
    return {"env": env, "id": h.hexdigest()[:16], "budget": budget, "shaders": shaders if shaders.is_file() else None}


def run_base_env(prefixes):
    """The environment a run starts from: this one without any variable that steers Radical or a game (RADICAL_*,
    and each registered game's <GAME>_*). A variable left in an agent's shell would otherwise reach
    both sides of every route, so the pair would agree with itself and still differ from the baseline and from
    another agent's gate. Runs get only what the registry and the route set."""
    return {k: v for k, v in os.environ.items() if not k.upper().startswith(prefixes)}


def run_route(job):
    """Runs one route on one side into job['out'] (emptied first). Returns the run's facts."""
    out = Path(job["out"])
    shutil.rmtree(out, ignore_errors=True)
    work = out / "work"
    work.mkdir(parents=True)
    ctx = {"out": str(out), "work": str(work), "port": str(job["port"])}
    env = run_base_env(job["env_prefixes"])
    env.update(RUN_ENV)
    env.update({k: v for k, v in job["ga"].get("env", {}).items() if Path(v).exists()})
    env.update({k: expand_vars(str(v), ctx) for k, v in job["env"].items()})
    env.update(job.get("gpu_env") or {})
    r = job["route"]
    if r.get("input"):
        env["RADICAL_INPUT_SCRIPT"] = str(job["route_root"] / r["input"])
    if r.get("calls"):
        calls = job["route_root"] / r["calls"]
        env["RADICAL_TEST_CALLS"] = str(calls)
        allow = r.get("calls_allow") or calls_allow(calls)
        if allow:
            env["RADICAL_TEST_CALLS_ALLOW"] = allow
    if r.get("shots"):
        env["RADICAL_RENDER_SHOT"] = ",".join(str(s) for s in r["shots"])
    cmd = [str(job["exe"]), "--game", str(job["install"]), "--game-assembly", str(job["ga"]["dir"] / "GameAssembly.dll")]
    if job["ga"].get("il2cpp_data"):
        cmd += ["--il2cpp-data", str(job["ga"]["il2cpp_data"])]
    cmd += ["--work", str(work), "--schemas", str(job["schemas"]), "--frames", str(r["frames"])]
    if r.get("args"):
        cmd += ["--"] + [expand_vars(str(a), ctx) for a in r["args"]]
    (out / "cmd.json").write_text(json.dumps({"cmd": cmd, "env": {k: env[k] for k in env if k.startswith("RADICAL_")
                                                     or k in job["env"] or k in job["ga"].get("env", {})}}, indent=1) + "\n", encoding="utf-8")
    t0 = time.time()
    timeout = max(900, r["frames"] * 0.1)
    with open(out / "stdout.txt", "wb") as so:
        try:
            rc = subprocess.run(cmd, cwd=out, env=env, stdout=so, stderr=subprocess.STDOUT, creationflags=IDLE,
                                timeout=timeout).returncode
        except subprocess.TimeoutExpired:
            rc = "timeout"
    facts = collect(out, job)
    facts.update(rc=rc, seconds=round(time.time() - t0, 1))
    log(f"{job['game']}/{job['name']} {job['side']}: exit {rc} in {facts['seconds']} s")
    return facts


def collect(out, job):
    work = out / "work"
    logf = work / "run" / "radical.log"
    lines = logf.read_text(encoding="utf-8", errors="replace").splitlines() if logf.is_file() else []
    prefixes = job["traces"]
    traces = []
    for ln in lines:
        for p in prefixes:
            i = ln.find(p)
            if i >= 0:
                traces.append(ln[i:])
                break
    death = None
    if job.get("death_prefix"):
        for t in traces:
            if t.startswith(job["death_prefix"]) and ("dead=True" in t or "dead=true" in t):
                m = FRAME.search(t)
                if m:
                    death = int(m.group(1))
                    break
    state = []
    for cand in (work / "run" / "state.tsv", work / "state.tsv"):
        if cand.is_file():
            for ln in cand.read_text(encoding="utf-8", errors="replace").splitlines():
                m = STATE.search(ln)
                if m:
                    state.append((int(m.group(1)), m.group(2)))
            break
    shots = {}
    for d in [work / "render"] + [out / s for s in job["route"].get("shot_dirs", [])]:
        if d.is_dir():
            for png in sorted(d.rglob("*.png")):
                shots[str(png.relative_to(d)).replace("\\", "/")] = hashlib.sha256(png.read_bytes()).hexdigest()
    # How many frames the player ran, and whether the game quit (Application.Quit stops the player after that frame,
    # as Unity does): the icall report says both, near its top.
    frames_done, quit_ = None, False
    rep = work / "run" / "icall-report.txt"
    if rep.is_file():
        with open(rep, encoding="utf-8", errors="replace") as fh:
            for ln in fh:
                m = DONE.match(ln)
                if m:
                    frames_done = int(m.group(1))
                    quit_ = fh.readline().startswith("Application.Quit(")
                    break
    gpu = None
    est = work / "run" / "gpu-cost.tsv"
    if est.is_file():
        import csv
        with open(est, encoding="utf-8", errors="replace", newline="") as fh:
            gpu = gpu_cost_summary(csv.DictReader(fh, delimiter="\t"), job.get("gpu_budget", GPU_BUDGET_MS))
    return {"exceptions": sum(1 for ln in lines if EXC.search(ln)), "log_lines": len(lines), "traces": traces,
            "death": death, "state": state, "shots": shots, "frames_done": frames_done, "quit": quit_,
            "gpu_cost": gpu}


# ---------------------------------------------------------------- the base result cache
# A route must replay (docs/gate.md), so a base run whose inputs all match an earlier gate's base run would only repeat
# it. RunCache keeps the base runs' results under <cache>/runs/<game>/<key>, keyed by everything that decides a run's
# output (base_key_fields), and a later gate reads them instead of running the base side again. Entries follow the
# build cache's rules: written under a private name, renamed into place, never rewritten; readers take no lock.

def files_fingerprint(*paths):
    """Size and modification time of every file in `paths` (files or folders): a prebuilt runtime or a staged folder
    that is rebuilt in place gets a different fingerprint."""
    h = hashlib.sha256()
    for p in paths:
        if p is None:
            continue
        p = Path(p)
        items = [p] if p.is_file() else sorted(x for x in p.rglob("*") if x.is_file()) if p.is_dir() else []
        h.update(f"{p.name}:{len(items)}\n".encode())
        for f in items:
            st = f.stat()
            h.update(f"{f.relative_to(p).as_posix() if f != p else ''}|{st.st_size}|{st.st_mtime_ns}\n".encode())
    return h.hexdigest()[:16]


def content_fingerprint(folder):
    """A hash of the files in `folder` and their contents (the typetree schemas: a few MB)."""
    h = hashlib.sha256()
    folder = Path(folder)
    for f in sorted(x for x in folder.rglob("*") if x.is_file()) if folder.is_dir() else []:
        h.update(f.relative_to(folder).as_posix().encode() + b"\0" + hashlib.sha256(f.read_bytes()).digest())
    return h.hexdigest()[:16]


def machine_id():
    """The OS build and the display drivers: what moves screenshots and timings on one PC without any file the gate
    reads changing. The cache is per PC (it lives in the local cache folder), so nothing more is needed."""
    import platform
    parts = [platform.platform()]
    if os.name == "nt":
        import winreg
        try:
            cls = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                                 r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}")
        except OSError:
            cls = None
        for i in range(64) if cls else ():
            try:
                sub = winreg.EnumKey(cls, i)
            except OSError:
                break
            try:
                with winreg.OpenKey(cls, sub) as k:
                    parts.append(f"{winreg.QueryValueEx(k, 'DriverDesc')[0]} {winreg.QueryValueEx(k, 'DriverVersion')[0]}")
            except OSError:
                pass
    return hashlib.sha256("\n".join(parts).encode()).hexdigest()[:16]


def runtime_key(ga):
    """The game runtime a run loads: a built GameAssembly's cache key and which staged files it has (an optional one
    added later is a different run), or for a prebuilt one, a fingerprint of its files and staged files."""
    present = sorted(k for k, v in ga.get("env", {}).items() if Path(v).exists())
    if ga["key"] != "prebuilt":
        return f"{ga['key']} staged {','.join(present)}"
    return "prebuilt " + files_fingerprint(ga["dir"], ga.get("il2cpp_data"), *(ga["env"][k] for k in present))


@functools.lru_cache(maxsize=None)
def run_code_version():
    """The gate's own part of a run's output: RUN_CACHE_VERSION plus the source of run_route and collect and the
    patterns collect reads with, so an edit to how a run is made or read misses the old entries without a bump. Read
    once, when the gate starts (main): the source comes from the file, which may be edited while a gate runs."""
    import inspect
    h = hashlib.sha256(f"v{RUN_CACHE_VERSION}\n{json.dumps(RUN_ENV, sort_keys=True)}\n".encode())
    for fn in (run_route, collect):
        h.update(inspect.getsource(fn).encode())
    for rx in (EXC, STATE, FRAME, SHOT, DONE):
        h.update(rx.pattern.encode() + b"\n")
    return h.hexdigest()[:16]


def base_key_fields(exe_key, ga, game_build, schemas_id, machine, game, entry, route, route_root, gpu_cost_id=None):
    """Everything that decides a run's output, by name (an entry's meta.json keeps them, to see why two runs missed).
    gpu_cost_id: what the Vita GPU time estimate is given (gpu_cost_setup), which moves only its numbers."""
    files = {}
    for k in ("input", "calls"):
        if route.get(k):
            files[k] = hashlib.sha256((Path(route_root) / route[k]).read_bytes()).hexdigest()[:16]
    return {"gate": run_code_version(), "exe": exe_key, "runtime": runtime_key(ga), "game_build": game_build,
            "schemas": schemas_id, "machine": machine, "game": game,
            # tier, death (the expected baseline) and expect don't change what a run does; compare() reads them afresh.
            "route": json.dumps({k: v for k, v in route.items() if k not in ("tier", "death", "expect")},
                                sort_keys=True),
            "route_files": files,
            "env": json.dumps(entry.get("env", {}), sort_keys=True),
            "traces": entry.get("traces", []), "death_prefix": entry.get("death"), "gpu_cost": gpu_cost_id}


def base_key(fields):
    return hashlib.sha256(json.dumps(fields, sort_keys=True).encode()).hexdigest()


class RunCache:
    """Base runs' results: facts.json.gz (what compare() reads: exit code, exception and log line counts, trace lines,
    the death frame, the state hash, shot hashes), meta.json (the key's fields, when and by which gate), and files/:
    the run's state.tsv, its screenshots and the shot_dirs PNGs, and radical.log gzipped, so a cached base run's folder
    still works with tools/state_diff.py, an image viewer and a log diff. Only runs that exited 0 with a log are kept.

    An entry that ever disagrees with a fresh run of the same key gets <entry>.mismatch beside it (never inside: a
    published entry isn't rewritten) and is never read again. prune() deletes entries past the age limit, then the
    oldest past the size cap, each renamed away first; a reader that loses the race falls back to a fresh run."""

    def __init__(self, root, cfg):
        self.root = Path(root)
        bc = local_config.get("gate.base_cache", {}, config=cfg) or {}
        self.max_bytes = float(bc.get("max_gb", 4)) * 2 ** 30
        self.max_days = float(bc.get("max_days", 14))
        self.verify = float(bc.get("verify", 0.1))

    def entry(self, game, key):
        return self.root / game / key[:32]

    @staticmethod
    def mismatch_mark(e):
        return e.with_name(e.name + ".mismatch")

    def lookup(self, game, key):
        e = self.entry(game, key)
        if self.mismatch_mark(e).exists():
            return None
        try:
            meta = json.loads((e / "meta.json").read_text(encoding="utf-8"))
            with gzip.open(e / "facts.json.gz", "rt", encoding="utf-8") as f:
                facts = json.load(f)
        except (OSError, ValueError, EOFError):
            return None
        if meta.get("key") != key:
            return None
        facts["state"] = [tuple(x) for x in facts.get("state", [])]
        return {"entry": e, "meta": meta, "facts": facts}

    @staticmethod
    def restore(hit, out):
        """Writes a cached run's files into the run folder `out` (emptied first), as the run left them."""
        out = Path(out)
        shutil.rmtree(out, ignore_errors=True)
        out.mkdir(parents=True)
        src = hit["entry"] / "files"
        for f in sorted(src.rglob("*")) if src.is_dir() else []:
            if not f.is_file():
                continue
            to = out / f.relative_to(src)
            to.parent.mkdir(parents=True, exist_ok=True)
            if f.name in ("radical.log.gz", "gpu-cost.tsv.gz"):
                with gzip.open(f, "rb") as i, open(to.with_name(f.name[:-3]), "wb") as o:
                    shutil.copyfileobj(i, o)
            else:
                shutil.copy2(f, to)
        (out / "cached.json").write_text(json.dumps({"entry": str(hit["entry"]), **hit["meta"]}, indent=1) + "\n",
                                         encoding="utf-8")

    def publish(self, game, key, fields, out, facts, info):
        """Keeps a fresh base run (folder `out`, its facts) under `key`. False when the run failed or the key has an
        entry already (an earlier gate's, or one that won the race)."""
        if facts.get("rc") != 0 or not facts.get("log_lines"):
            return False
        e = self.entry(game, key)
        if e.exists() or self.mismatch_mark(e).exists():
            return False
        out = Path(out)
        tmp = private_name(e)
        shutil.rmtree(tmp, ignore_errors=True)
        try:
            files = tmp / "files"
            keep = [out / "work" / "run" / "state.tsv", out / "work" / "state.tsv"]
            keep += sorted((out / "work" / "render").rglob("*.png")) if (out / "work" / "render").is_dir() else []
            for d in info.get("shot_dirs", []):
                keep += sorted((out / d).rglob("*.png")) if (out / d).is_dir() else []
            for f in keep:
                if f.is_file():
                    to = files / f.relative_to(out)
                    to.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(f, to)
            for name in ("radical.log", "gpu-cost.tsv"):
                logf = out / "work" / "run" / name
                if logf.is_file():
                    to = files / "work" / "run" / (name + ".gz")
                    to.parent.mkdir(parents=True, exist_ok=True)
                    with open(logf, "rb") as i, gzip.open(to, "wb", compresslevel=6) as o:
                        shutil.copyfileobj(i, o)
            tmp.mkdir(parents=True, exist_ok=True)
            with gzip.open(tmp / "facts.json.gz", "wt", encoding="utf-8", compresslevel=6) as f:
                json.dump(facts, f)
            size = sum(f.stat().st_size for f in tmp.rglob("*") if f.is_file())
            meta = {"key": key, "fields": fields, "created": time.time(),
                    "when": time.strftime("%Y-%m-%d %H:%M"), "size": size, **info}
            (tmp / "meta.json").write_text(json.dumps(meta, indent=1) + "\n", encoding="utf-8")
            os.rename(tmp, e)
            return True
        except OSError:
            if not e.exists():
                log(f"base cache: couldn't publish {e.name} for {game}/{info.get('route')}")
            return False
        finally:
            shutil.rmtree(tmp, ignore_errors=True)

    def mark_mismatch(self, e, text):
        try:
            self.mismatch_mark(Path(e)).write_text(text + "\n", encoding="utf-8")
        except OSError:
            pass

    def entries(self):
        out = []
        for gdir in self.root.iterdir() if self.root.is_dir() else []:
            for e in gdir.iterdir() if gdir.is_dir() else []:
                if ".tmp-" in e.name or e.name.endswith(".mismatch") or not e.is_dir():
                    continue
                try:
                    meta = json.loads((e / "meta.json").read_text(encoding="utf-8"))
                    out.append((float(meta["created"]), int(meta.get("size", 0)), e))
                except (OSError, ValueError, KeyError, TypeError):
                    if time.time() - e.stat().st_mtime > 3600:  # a broken entry, not one being written
                        out.append((0.0, 0, e))
        return sorted(out, key=lambda x: x[0])

    def prune(self, now=None):
        """Deletes entries older than max_days, then the oldest until the rest fit in max_gb; and the private copies
        and mismatch marks of gates that died. Returns how many entries it deleted."""
        now = time.time() if now is None else now
        ents = self.entries()
        total = sum(s for _, s, _ in ents)
        gone = 0
        for created, size, e in ents:
            if now - created <= self.max_days * 86400 and total <= self.max_bytes:
                continue
            trash = e.with_name(f"{e.name}.tmp-{os.getpid()}-gone")
            try:
                os.rename(e, trash)  # a reader that has the entry's files open keeps it (Windows refuses the rename)
            except OSError:
                continue
            shutil.rmtree(trash, ignore_errors=True)
            mark = self.mismatch_mark(e)
            mark.unlink(missing_ok=True)
            total -= size
            gone += 1
        for gdir in self.root.iterdir() if self.root.is_dir() else []:
            for p in gdir.iterdir() if gdir.is_dir() else []:
                try:
                    old = now - p.stat().st_mtime > max(self.max_days * 86400, 86400)
                except OSError:
                    continue
                if old and (".tmp-" in p.name or (p.name.endswith(".mismatch")
                                                    and not p.with_name(p.name[:-len(".mismatch")]).exists())):
                    shutil.rmtree(p, ignore_errors=True) if p.is_dir() else p.unlink(missing_ok=True)
        return gone


@contextlib.contextmanager
def run_slot(root, count, label):
    """Process-owned locks also release slots when a gate is killed. Never hold a slot waiting for another key."""
    start = time.monotonic()
    while True:
        for i in range(count):
            slot = FileLock(root / f"slot-{i}.lock", "game run")
            slot.note(label)
            if slot.acquire(blocking=False):
                try:
                    yield
                finally:
                    slot.release()
                return
        if time.monotonic() - start > 30:
            log(f"{label}: waiting for one of {count} shared game slots")
            start = time.monotonic()
        time.sleep(0.1)


def publish_run(cache, job, facts, stamp, commit):
    if missing_evidence(facts, job["route"]):
        return False
    info = {"gate": stamp, "commit": commit, "game": job["game"], "route": job["name"],
            "side": job["side"], "shot_dirs": job["route"].get("shot_dirs", [])}
    return cache.publish(job["game"], job["cache_key"], job["cache_fields"], job["out"], facts, info)


def queued_run(job, cache, slots, started, stamp, commit, *, force=False):
    """Coalesce concurrent misses. The key lock spans lookup through publication, outside the slot pool."""
    root = cache.root.parent / "queue"
    side, key = job["side"], job.get("cache_key")
    label = f"{job['game']}/{job['name']} {side}"

    def fresh():
        with run_slot(root, slots, label):
            facts = run_route(job)
            if facts["rc"] == 0 and job["route"].get("check"):
                checker = job["ga"]["kept"] / job["route"]["check"]
                if run_logged([sys.executable, "-I", "-B", checker, "--check", job["out"] / "work"],
                              job["out"], job["out"] / "check.log"):
                    facts["rc"] = "route check failed (see check.log)"
            return facts

    if side == "candidate" and job["same_key"]:
        # Never let the base restore its own candidate, even if the candidate wins the race.
        return fresh()
    if side.startswith("run"):  # replays publish only after all agree
        if key:
            job["cached"] = cache.lookup(job["game"], key)
        return fresh()

    # Bound the number of lock files. A collision can only make unrelated jobs wait.
    lock = FileLock(root / f"route-{key[:3]}.lock", "route")
    lock.note(label)
    with lock:
        hit = cache.lookup(job["game"], key)
        if hit:
            if side == "base":
                reuse = not force and random.random() >= cache.verify
            else:
                reuse = not force and hit["meta"]["created"] >= started
            if reuse:
                try:
                    cache.restore(hit, job["out"])
                except (OSError, EOFError) as ex:
                    log(f"{label}: cached entry unreadable ({ex}), running it")
                else:
                    job["restored"] = hit["meta"]
                    log(f"{label}: cached ({hit['entry'].name[:12]})")
                    return hit["facts"]
            job["cached"] = hit
        facts = fresh()
        if not hit:
            job["published"] = publish_run(cache, job, facts, stamp, commit)
        return facts


# ---------------------------------------------------------------- colab

def colab_tool():
    """The Colab tool: colab_build.py in the local config folder. It isn't part of this repo (docs/gate.md, "Colab")."""
    return Path(os.environ.get("LOCALAPPDATA", "")) / "radical" / "colab_build.py"


def colab_tool_identity(tool=None):
    """Which Colab tool a --colab gate ran, for its report: the file's SHA-256 and size. Exits, saying what is missing,
    when there is no tool: its rows would all FAIL with nothing to say why."""
    tool = Path(tool) if tool else colab_tool()
    try:
        data = tool.read_bytes()
    except OSError as ex:
        raise SystemExit(f"--colab: no Colab tool ({tool.name} in the local config folder: {ex.strerror or ex}). It "
                         "isn't in this repo; see docs/gate.md, \"Colab\", for what it must do. Run without --colab to "
                         "gate every game here.")
    return {"name": tool.name, "sha256": hashlib.sha256(data).hexdigest(), "bytes": len(data)}


def colab_route(job):
    """One route A/B'd on Colab (colab_build.py run --ab), as the local rows."""
    tool = colab_tool()
    out = Path(job["out"])
    shutil.rmtree(out, ignore_errors=True)
    r = job["route"]
    cmd = [sys.executable, "-I", str(tool), "run", str(job["port_wt"]), "--radical", str(job["radical"]),
           "--ab", "--base-ref", job["base_ref"], "--pr-ref", job["cand_ref"], "--no-dxvk",
           "--frames", str(r["frames"]), "--fixed-dt", job["env"].get("RADICAL_FIXED_DT", "1"), "--out", str(out)]
    if r.get("input"):
        cmd += ["--route", str(job["port_wt"] / r["input"])]
    if r.get("calls"):
        cmd += ["--calls", str(job["port_wt"] / r["calls"])]
    for k, v in job["env"].items():
        if k not in ("RADICAL_FIXED_DT", "RADICAL_SYSTEM_LANGUAGE"):
            cmd += ["--env", f"{k}={v}"]
    cmd += ["--env", "RADICAL_STATE_HASH=1"]
    for k, v in job.get("staged", {}).items():  # the port's staged build outputs
        cmd += ["--upload-env", f"{k}={v}"]
    for p in job["traces"]:
        cmd += ["--trace-prefix", p]
    if job.get("linked"):
        cmd += ["--linked", str(job["linked"])]
    env = {k: v for k, v in os.environ.items() if k.lower() not in ("http_proxy", "https_proxy", "all_proxy")}
    env["PYTHONIOENCODING"] = "utf-8"  # its log goes to a file; a console code page can't print what it logs
    out.mkdir(parents=True, exist_ok=True)
    with open(out.parent / f"{out.name}-colab.log", "wb") as so:
        rc = subprocess.run(cmd, env=env, stdout=so, stderr=subprocess.STDOUT).returncode
    rep_p = out / "ab-report.json"
    if not rep_p.is_file():
        return {"status": "FAIL", "first": None, "notes": [f"colab exit {rc}, no ab-report.json"], "death": (None, None),
                "expect_death": r.get("death"), "coverage": COLAB_COVERAGE}
    return colab_result(json.loads(rep_p.read_text(encoding="utf-8")), r)


def compare_cache_entry(cached_facts, fresh_facts, route):
    """Compare a fresh run against its cached observation for determinism only (strip `expect` so two identically
    failing runs are not misreported as a cache determinism mismatch)."""
    return compare(cached_facts, fresh_facts, {k: v for k, v in route.items() if k != "expect"})


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--candidate", default="WORKTREE", help="WORKTREE (this checkout, uncommitted included), a ref, "
                    "or a path to another Radical checkout")
    ap.add_argument("--base", default="origin/main", help="a ref (default origin/main)")
    ap.add_argument("--tier", choices=("tooling", "smoke", "fast", "full"), default="fast",
                    help="tooling: no game runs, only the tool tests and the Vita check (docs/gate.md, Tiers)")
    ap.add_argument("--vita", choices=("auto", "on", "off"), default="auto",
                    help="build each game's Vita code path on the candidate (its registry entry's `vita`): auto = "
                    "in the full tier, and in the others when the change touches what goes into a GameAssembly")
    ap.add_argument("--tool-tests", choices=("auto", "on", "off"), default="auto",
                    help="run the Python tool tests on the candidate: auto = in the tooling and full tiers")
    ap.add_argument("--games", help="comma-separated (default: every registered game)")
    select = ap.add_mutually_exclusive_group()
    select.add_argument("--routes", help="only these comma-separated route names")
    select.add_argument("--also-routes", help="add comma-separated routes to the tier")
    ap.add_argument("--jobs", type=int, default=2, help="radical.exe runs at a time (default 2)")
    ap.add_argument("--build-jobs", type=int, default=8)
    ap.add_argument("--build-type", default="RelWithDebInfo")
    ap.add_argument("--port-ref", action="append", default=[], metavar="GAME=REF",
                    help="the port commit to build and run a game from (default: the port checkout's HEAD)")
    ap.add_argument("--schemas", type=Path, help="typetree schemas (default: <Radical main checkout>/work/typetrees)")
    ap.add_argument("--out", type=Path, help="run folder (default: work/gate/<stamp>)")
    ap.add_argument("--colab", action="store_true", help="A/B the games that support it on Colab "
                    "(colab_build.py run --ab); the rest run here")
    ap.add_argument("--post", metavar="PR", help="comment the report on this PR (gh pr comment)")
    ap.add_argument("--replay", type=int, metavar="N", help="no A/B: run each route N times on the base side and "
                    "compare every run with the first (a route must replay; docs/gate.md)")
    ap.add_argument("--no-base-cache", action="store_true", help="run the base side fresh even when an earlier "
                    "gate's identical base run is cached (it is still checked against the cache and published)")
    ap.add_argument("--verify-base-cache", action="store_true", help="run every cached base route fresh too and "
                    "check it against its cached result (by default 1 cached route in 10 is checked)")
    ap.add_argument("--list", action="store_true", help="print the registered games and routes and exit")
    a = ap.parse_args(argv)
    t_start = time.time()
    run_code_version()
    for stream in (sys.stdout, sys.stderr):  # the table has arrows; a Windows console may be cp1251/cp1252
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    cfg = local_config.load()
    port_refs = parse_port_refs(ap, a.port_ref)
    selected = a.games.split(",") if a.games else None
    reg = load_registry(cfg, games=selected, port_refs=port_refs, include_unconfigured=a.list or bool(selected))
    if not a.list:
        tie_children_to_this_process()
    if a.list:
        for g, e in reg.items():
            for rn, r in e.get("routes", {}).items():
                print(f"{g:<10} {rn:<18} {r.get('tier', ''):<10} {r['frames']:>6} frames"
                      + (f"  death {r['death']}" if r.get("death") else "")
                      + ("  " + ",".join(e["features"]) if e["features"] else "")
                      + (f"  set {e['game_install']['env']}" if install_env_missing(e) else ""))
        return 0
    games = selected or list(reg)
    for g in games:
        if install_env_missing(reg[g]):
            raise SystemExit(f"{g}: set {reg[g]['game_install']['env']} to the game directory")
    want_routes = set((a.routes or a.also_routes or "").split(",")) - {""}

    radical_main = main_checkout(REPO)
    schemas = a.schemas or radical_main / "work" / "typetrees"
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out = (a.out or REPO / "work" / "gate" / stamp).resolve()
    if not a.out:  # two gates started in one checkout in the same second get folders of their own
        for i in range(2, 100):
            try:
                out.mkdir(parents=True)
                break
            except FileExistsError:
                out = out.with_name(f"{stamp}-{i}")
    out.mkdir(parents=True, exist_ok=True)
    schemas = schemas.resolve()
    b = Builder(cfg, a, reg, radical_main)
    b.build_log = out / "build.log"
    atexit.register(b.leases.release)
    size_before, size_after, evicted = b.leases.prune(b.lock)
    log(f"build cache {b.cache}: {size_before / 2 ** 30:.1f} GiB"
        + (f", {evicted} least recently used entries evicted: {size_after / 2 ** 30:.1f} GiB" if evicted else "")
        + f" (cap {b.leases.max_bytes / 2 ** 30:.0f} GiB, gate.build_cache.max_gb)")

    base_commit, base_label = side_commit(a.base, REPO)
    if a.replay:
        if a.replay < 2 or a.colab:
            raise SystemExit("--replay needs N >= 2 and runs here only (no --colab)")
        cand_commit, cand_label = base_commit, f"{a.replay} replays of the base"
    else:
        cand_commit, cand_label = side_commit(a.candidate, REPO)
    log(f"base {base_label}, candidate {cand_label}, tier {a.tier}, games {', '.join(games)}; out {out}")

    # Routes and ports.
    plan, ports = [], {}
    for g in games:
        e = reg[g]
        port = Path(e["port_path"])
        pref, pcommit = e["port_ref"], e["port_commit"]
        ports[g] = (e, port, pcommit)
        routes = {n: r for n, r in e.get("routes", {}).items()
                  if a.tier != "tooling" and (n in want_routes or (not a.routes and a.tier in r.get("tier", "").split()))}
        if routes:
            plan.append((g, e, port, pcommit, routes, pref))
    unknown = want_routes - {n for _, _, _, _, routes, _ in plan for n in routes}
    if unknown:
        raise SystemExit("unknown routes: " + ", ".join(sorted(unknown)))
    if not plan and a.tier != "tooling":
        raise SystemExit("no routes selected")

    # Checks that run no game: each game's Vita code path, and the tool tests. Before the routes, so a broken build
    # says so in minutes. Both run on the candidate only; a failure is checked on the base too, to say whether the
    # change brought it.
    checks = []
    ga_changed = subtree_key(REPO, base_commit, GA_INPUTS, dn2cpp_pin(base_commit)) != \
        subtree_key(REPO, cand_commit, GA_INPUTS, dn2cpp_pin(cand_commit))
    want_vita = a.vita == "on" or (a.vita == "auto" and not a.replay and not a.routes
                                   and (a.tier == "full" or ga_changed))
    if a.vita == "auto" and not want_vita:
        log("Vita check: skipped (" + ("--replay" if a.replay else "--routes" if a.routes else
                                       "no GameAssembly input changed; it runs in the full tier") + ")")
    for g in games if want_vita else []:
        e, port, pc = ports[g]
        if not e.get("vita"):
            log(f"{g}: no `vita` entry in the registry; its Vita code path isn't checked")
            continue
        install = game_install(e, port)
        res = b.vita_check(g, e, port, pc, cand_commit, install, out / f"vita-{g}-candidate.log")
        if res["status"] != "PASS":
            base_res = b.vita_check(g, e, port, pc, base_commit, install, out / f"vita-{g}-base.log")
            res["base"] = base_res["status"]
        checks.append({"check": "vita", "game": g, **res})
    if a.tool_tests == "on" or (a.tool_tests == "auto" and a.tier in ("tooling", "full")
                                     and not a.replay and not a.routes):
        res = b.tool_tests(cand_commit, out)
        if res["status"] != "PASS":
            (out / "base-tool-tests").mkdir(exist_ok=True)
            res["base"] = b.tool_tests(base_commit, out / "base-tool-tests")["status"]
        checks.append({"check": "tool tests", "game": "", **res})

    colab_games = {g for g, e, *_ in plan if a.colab and e.get("colab")}
    colab_id = colab_tool_identity() if colab_games else None  # before any build: no tool, no Colab rows
    if colab_id:
        log(f"Colab tool {colab_id['name']} sha256 {colab_id['sha256'][:16]} ({colab_id['bytes']} bytes)")

    def port_view(e, port, pc):
        """A worktree of the port at `pc` that nothing resets or rebuilds (made once, under the build lock)."""
        view = b.wt_root / e["port"] / f"gate-{pc[:12]}"
        if not (view / ".git").exists():
            b.lock.note(f"making {view.name} of {e['port']}")
            with b.lock:
                if not (view / ".git").exists():
                    ensure_worktree(port, view, pc)
        return view

    # A route's files (input, calls) come from the port checkout as it is (uncommitted edits included), or, when a
    # port ref is given, from a worktree of the port at that commit: the checkout's own files may not have them yet.
    # They are copied into the run folder before anything runs, so both sides replay the same files even when the
    # checkout changes (a pull, another agent's edit) during the gate.
    route_roots, installs, route_ids, gpu_costs = {}, {}, {}, {}
    for g, e, port, pc, routes, pref in plan:
        src = port if pref == "HEAD" else port_view(e, port, pc)
        snap = out / "inputs" / g
        for r in routes.values():
            for k in ("input", "calls"):
                if r.get(k):
                    to = snap / r[k]
                    to.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(src / r[k], to)
        route_roots[g] = snap
        installs[g] = game_install(e, port)
        gpu_costs[g] = gpu_cost_setup(cfg, g, e, src, b.cache, snap)
        if gpu_costs[g]:
            sh = gpu_costs[g]["shaders"]
            log(f"{g}: Vita GPU time estimate on, " + (f"shader weights from {sh}" if sh else
                "no Vita shader cache (gate.gpu_cost.shaders): every program weighs as a plain sprite's"))
        h = hashlib.sha256()
        for f in sorted(p for p in snap.rglob("*") if p.is_file()):
            h.update(f.relative_to(snap).as_posix().encode() + b"\0" + f.read_bytes())
        route_ids[g] = h.hexdigest()[:12]
        if pref == "HEAD":
            dirty = git(port, "status", "--porcelain", "--", *sorted({r[k] for r in routes.values()
                                                                         for k in ("input", "calls") if r.get(k)}))
            if dirty:
                log(f"{g}: the port checkout's route files differ from its HEAD; the gate runs them as they are:\n"
                    + dirty)
    plan = [p[:5] for p in plan]
    sides = {"base": base_commit, "candidate": cand_commit}
    built = {}
    local_games = [p for p in plan if p[0] not in colab_games]
    variants = sorted({e["features"] for _, e, *_ in local_games})
    for side, commit in sides.items():
        if not local_games:
            break
        exes = {features: b.exe(commit, features) for features in variants}
        gas = {g: b.game_assembly(g, e, port, pc, commit, installs[g]) for g, e, port, pc, _ in local_games}
        built[side] = (exes, gas)
    colab_info = {}
    for g, e, port, pc, _ in plan:
        if g not in colab_games:
            continue
        # The Colab tool builds its own GameAssembly from the linked assemblies kept with the base side's cached
        # one (built here once), and reads the pack and routes from a worktree of the port at that commit that
        # nothing rebuilds: the gate's gate-src worktree may be reset or rebuilt by another gate meanwhile.
        ga = b.game_assembly(g, e, port, pc, base_commit, installs[g])
        rt = e.get("runtime", {})
        linked = ga["kept"] / rt["colab_linked"] if rt.get("colab_linked") else None
        if linked is not None and not linked.is_dir():
            raise SystemExit(f"{g}: no {linked}; the port's build didn't write {rt['colab_linked']}")
        colab_info[g] = {"port_wt": port_view(e, port, pc), "linked": linked,
                         "staged": {k: v for k, v in ga["env"].items() if Path(v).exists()}}
    runtime = ", ".join(f"{g} GA {built['base'][1][g]['key']}" + (
        "" if built['base'][1][g]['key'] == built['candidate'][1][g]['key'] else f"→{built['candidate'][1][g]['key']}")
        for g, *_ in plan if g not in colab_games) or ("colab" if plan else "no game runs")
    if local_games:
        runtime += "; engine features " + ", ".join(f"{g} {'+'.join(e['features']) or 'default'}"
                                                     for g, e, *_ in local_games)
    if plan:
        runtime += "; game build " + ", ".join(f"{g} {game_build_id(installs[g])}" for g, *_ in plan)
        runtime += "; route files " + ", ".join(f"{g} {route_ids[g]} (port {pc[:10]})" for g, _, _, pc, _ in plan)

    # Each side uses its own build identity. Replays always execute independently.
    rcache = RunCache(b.cache / "runs", cfg)
    if not a.no_base_cache and not a.replay:
        rcache.verify = 1.0 if a.verify_base_cache else rcache.verify
    machine, schema_ids = machine_id(), {}
    game_builds = {g: game_build_id(installs[g]) for g, *_ in plan}
    slots = int(local_config.get("gate.run_slots", 2, config=cfg))
    if slots < 1:
        raise SystemExit("gate.run_slots must be positive")

    env_prefixes = tuple(sorted({"RADICAL_"} | {g.upper() + "_" for g in reg}))
    dropped = sorted(k for k in os.environ if k.upper().startswith(env_prefixes))
    if dropped:
        log(f"runs don't inherit {', '.join(dropped)} from this shell (only the registry's settings reach a run)")
    jobs, colab_jobs = [], []
    for g, e, port, pc, routes in plan:
        for rn, r in routes.items():
            if g in colab_games:
                colab_jobs.append({"game": g, "name": rn, "route": r, "env": e.get("env", {}),
                                   "traces": e.get("traces", []), **colab_info[g],
                                   "radical": REPO if a.candidate == "WORKTREE" else (
                                       Path(a.candidate) if Path(a.candidate).is_dir() else REPO),
                                   "base_ref": base_commit,
                                   "cand_ref": "WORKTREE" if (a.candidate == "WORKTREE" or Path(a.candidate).is_dir())
                                   else cand_commit,
                                   "out": out / g / rn / "colab"})
                continue
            install = installs[g]
            for side in ([f"run{i + 1}" for i in range(a.replay)] if a.replay else sides):
                exes, gas = built["base" if a.replay else side]
                exe = exes[e["features"]]
                kept_schemas = e["runtime"].get("schemas")
                schema_dir = gas[g]["kept"] / kept_schemas if kept_schemas and not a.schemas else schemas
                if schema_dir not in schema_ids:
                    schema_ids[schema_dir] = content_fingerprint(schema_dir)
                jobs.append({"game": g, "name": rn, "side": side, "route": r, "exe": exe, "ga": gas[g],
                             "install": install, "port": port, "route_root": route_roots[g], "schemas": schema_dir,
                             "env": e.get("env", {}),
                             "traces": e.get("traces", []), "death_prefix": e.get("death"),
                             "env_prefixes": env_prefixes,
                             "gpu_env": (gpu_costs[g] or {}).get("env"),
                             "gpu_budget": (gpu_costs[g] or {}).get("budget", GPU_BUDGET_MS),
                             "out": out / g / rn / side})
                if side in ("base", "candidate", "run1"):
                    exe_key = b.exe_keys[str(exe)]
                    jobs[-1]["cache_fields"] = base_key_fields(
                        exe_key, gas[g], game_builds[g], schema_ids[schema_dir], machine,
                        g, e, r, route_roots[g], (gpu_costs[g] or {}).get("id"))
                    jobs[-1]["cache_key"] = base_key(jobs[-1]["cache_fields"])
                    if side == "candidate":
                        # Identical keys still need two independent samples.
                        jobs[-1]["same_key"] = jobs[-1]["cache_key"] == jobs[-2]["cache_key"]
    facts = {}
    results = {}
    cache_notes, shared_notes, mismatches = {}, {}, []
    cache_stats = {"cached": 0, "fresh": 0, "checked": 0, "published": 0, "seeded": 0, "shared": 0}

    def checked_against_cache(j, res):
        """A fresh run must match any earlier observation of its key."""
        hit = j["cached"]
        if j["side"] != "candidate":
            cache_stats["checked"] += 1
        if res.get("rc") != 0 or missing_evidence(res, j["route"]):  # its row FAILs; the entry may still be right
            return
        # Check whether the fresh run reproduces the cached run (determinism), not whether it meets expect.
        c = compare_cache_entry(hit["facts"], res, j["route"])
        key = (j["game"], j["name"])
        if c["status"] == "PASS":
            if j["side"] != "candidate":
                cache_notes[key] = f"base: fresh, matches its cached run ({hit['meta'].get('when')})"
            return
        what = "; ".join(n for n in c["notes"] if not n.startswith("base death")) or "differs"
        text = (f"BASE CACHE MISMATCH: {j['game']}/{j['name']}: a fresh {j['side']} run differs from the cached one of the "
                f"same key ({hit['meta'].get('when')}, gate {hit['meta'].get('gate')}): {what}"
                + f". The route doesn't replay (a determinism bug); the fresh run is used and the entry is retired "
                  f"({hit['entry']}).")
        log("!" * 20 + " " + text)
        rcache.mark_mismatch(hit["entry"], text)
        mismatches.append(text)
        cache_notes[key] = "**base cache mismatch** (see above)"

    def execute(j):
        return queued_run(j, rcache, slots, t_start, out.name,
                          cand_commit if j["side"] == "candidate" else base_commit,
                          force=a.no_base_cache or a.verify_base_cache or bool(a.replay))

    # Longest routes first, so the two sides of a route run side by side and the tail is short.
    jobs.sort(key=lambda j: (-j["route"]["frames"], j["game"], j["name"], j["side"]))
    with cf.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        futs = {pool.submit(execute, j): j for j in jobs}
        cfuts = {pool.submit(colab_route, j): j for j in colab_jobs} if colab_jobs else {}
        for fut in cf.as_completed(list(futs) + list(cfuts)):
            j = futs.get(fut) or cfuts[fut]
            try:
                res = fut.result()
            except Exception as ex:  # a crash in the gate itself is a FAIL for that route
                res = {"rc": f"gate error: {ex}", "exceptions": 0, "log_lines": 0, "traces": [], "death": None,
                       "state": [], "shots": {}} if fut in futs else {
                    "status": "FAIL", "first": None, "notes": [f"gate error: {ex}"], "death": (None, None),
                    "coverage": COLAB_COVERAGE}
            if fut in futs:
                facts[(j["game"], j["name"], j["side"])] = res
                if j["side"] in ("base", "candidate"):
                    if j.get("restored"):
                        m = j["restored"]
                        cache_stats["cached" if j["side"] == "base" else "shared"] += 1
                        note = f"{j['side']}: cached ({m.get('when')}, gate {m.get('gate')})"
                        if j["side"] == "base":
                            cache_notes[(j["game"], j["name"])] = note
                        else:
                            shared_notes[(j["game"], j["name"])] = note
                    elif j["side"] == "base":
                        cache_stats["fresh"] += 1
                    if j.get("published"):
                        cache_stats["published" if j["side"] == "base" else "seeded"] += 1
                    if j.get("cached"):
                        checked_against_cache(j, res)
            else:
                results[(j["game"], j["name"])] = res

    rows = []
    for g, e, port, pc, routes in plan:
        for rn, r in routes.items():
            if (g, rn) not in results and a.replay:
                results[(g, rn)] = replay_result(facts, g, rn, r, a.replay)
                # A route that replays keeps its first run as a cached base; a cached one is checked against it.
                j1 = next((j for j in jobs if (j["game"], j["name"], j["side"]) == (g, rn, "run1")), None)
                cache_stats["fresh"] += 1 if j1 else 0
                if j1 and j1.get("cached"):
                    checked_against_cache(j1, facts[(g, rn, "run1")])
                elif j1 and results[(g, rn)]["status"] == "PASS":
                    cache_stats["published"] += int(publish_run(rcache, j1, facts[(g, rn, "run1")], out.name, base_commit))
            elif (g, rn) not in results:
                results[(g, rn)] = compare(facts[(g, rn, "base")], facts[(g, rn, "candidate")], r)
            res = results[(g, rn)]
            first = facts.get((g, rn, "run1" if a.replay else "base")) or {}
            last = facts.get((g, rn, "run1" if a.replay else "candidate")) or {}
            if last.get("gpu_cost"):
                base_gc = None if a.replay else first.get("gpu_cost")
                res = {**res, "gpu_cost": {"base": base_gc, "cand": last["gpu_cost"],
                                           "warnings": gpu_cost_compare(base_gc, last["gpu_cost"])}}
            notes = [d[(g, rn)] for d in (cache_notes, shared_notes) if (g, rn) in d]
            res = {**res, "notes": res["notes"] + notes}
            rows.append({"game": g, "route": rn, "frames": r["frames"], **res})
    elapsed = f"{(time.time() - t_start) / 60:.1f} min"
    pruned = rcache.prune()
    meta = {"base": base_label, "candidate": cand_label, "tier": a.tier, "runtime": runtime, "elapsed": elapsed,
            "checks": checks,
            "replay": a.replay, "mismatches": mismatches, "colab_tool": colab_id,
            "candidate_cache": f"{cache_stats['seeded']} published, {cache_stats['shared']} shared",
            "base_cache": (f"{cache_stats['cached']} cached, {cache_stats['fresh']} run"
                           + (f" ({cache_stats['checked']} checked against the cache)" if cache_stats["checked"] else "")
                           + f", {cache_stats['published']} published" + (f", {pruned} pruned" if pruned else ""))}
    if not jobs:  # no game ran: no run cache to report on
        meta["candidate_cache"] = meta["base_cache"] = None
    md = report_md(rows, meta)
    (out / "report.md").write_text(md, encoding="utf-8")
    (out / "report.json").write_text(json.dumps({"meta": meta, "rows": rows}, indent=1, default=str) + "\n",
                                     encoding="utf-8")
    print(md)
    log(f"report: {out / 'report.md'}")
    if a.post:
        r = subprocess.run(["gh", "pr", "comment", a.post, "--body-file", str(out / "report.md")], cwd=REPO)
        if r.returncode:
            log("gh pr comment failed")
    return 0 if all(r["status"] == "PASS" for r in rows + checks) and not mismatches else 1


if __name__ == "__main__":
    sys.exit(main())
