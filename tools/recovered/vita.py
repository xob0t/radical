"""Builds a game package for the PS Vita into a VPK, on the build host (the Vita host) in the open vitasdk image.

    python -I tools/recovered/vita.py --package <dir> --dn2cpp <dn2cpp checkout> --out <dir> [--jobs N] [--heap-mb N]
                                      [--opt -O2] [--host <ssh host>] [-DNAME=value ...]

The PS Vita's AOT backend is Radical's clean-room dn2cpp (runtime/dn2cpp, docs/aot-runtime.md) with upstream MIT bdwgc;
no Unity file is used. The package is the folder tools/recovered/build.py's armv7 package stage writes
(docs/vita-game.md): cpp/ (dn2cpp's C++), radical-game.txt (the host's configuration) and, when the pack names them,
cg/ (the game's Cg programs, docs/vita-shaders.md). build.py's vpk stage runs this; it can also be run on its own.

The build host is --host, else the local config's vita_host.ssh; <root> is its vita_host.root (docs/local-config.md;
RADICAL_VITA_HOST and RADICAL_VITA_ROOT override them). Without them a build refuses before it reaches ssh.

What goes to the build host, under <root>/radical (outside any repository), each only when its content changed:
- Radical's build sources (CMakeLists.txt, runtime/, hosts/vita/: tracked files and untracked ones that aren't
  ignored), to game/<title>-dn2cpp/src;
- dn2cpp's runtime/core, upstream bdwgc and bundled zlib from the pinned checkout (dn2cpp_source), read-only, to
  dn2cpp-v2-<digest>. The digest is the SHA-256 of their names and contents, so another checkout or a changed file
  gets its own copy. A copy is unpacked into a folder of its own and renamed into place in one step, so a build never
  sees half of one;
- exactly the files the package's provenance record (the package stage's) lists, each checked by SHA-256, to
  game/<title>-dn2cpp/pkg. A package folder that holds any other file is refused.
Each tree replaces the one before it whole, and each file in it that changed gets the time of the sync (retime.py), so
Ninja rebuilds what it feeds.

Two builds of one title would share those folders and the build folder, so a build holds the title's lock on the
build host (flock on <root>/radical/locks/game-<title>.lock) from the first copy to the last download, and a
second build waits for it. Each build's container has a name of its own, and a container an earlier holder of the
lock left running is removed.

It then configures Radical with vitasdk's toolchain and RADICAL_VITA_GAME (hosts/vita/game.cmake) from a fresh CMake
cache, with every setting given (the heap and the optimization flags, defaults included), so nothing an earlier build
set carries over. It builds with Ninja in the vitasdk/vitasdk image, and copies back the VPK, the link map, the section
sizes and the build log to --out. The unstripped ELF stays on the build host, at game/<title>-dn2cpp/build/radical_vita_game,
for gdb. Nothing from Sony's SDK is used.
"""

import argparse
import ctypes
import hashlib
import importlib.util
import io
import json
import os
import re
import secrets
import shlex
import signal
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

if os.name == "nt":
    from ctypes import wintypes

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
IMAGE = "vitasdk/vitasdk"
_spec = importlib.util.spec_from_file_location("radical_local_config", REPO / "tools" / "local_config.py")
local_config = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(local_config)
# The PS Vita's one AOT backend. A package record names it ("backend"); one that doesn't is a package of the retired
# libil2cpp track, which is refused.
AOT_BACKENDS = ("dn2cpp",)
# Preserve the PC cache key when the set of files staged for Vita changes.
DN2CPP_PC_PARTS = ("runtime/core", "third_party/bdwgc-upstream")
DN2CPP_PARTS = DN2CPP_PC_PARTS + ("third_party/zlib",)
# The dn2cpp a build may use: takuma-komatsu/dn2cpp at this commit with Radical's patch applied (docs/aot-runtime.md,
# "Setup"). dn2cpp_source refuses any other checkout.
DN2CPP_BASE = "8e7cffa0f23a7bfb2169747e8cae5d2129adefda"
DN2CPP_PATCH = REPO / "tools" / "dn2cpp-radical" / "dn2cpp-radical.patch"
PACKAGE_PARTS = ("cpp", "radical-game.txt")
# Optional package parts: the game's Cg programs (cg/cg-programs.txt and its files; docs/vita-shaders.md) and
# pre-compiled GXP shader cache entries (shader-cache/<key>.gxp), sent and packed into the VPK as app0:cg/ and
# app0:shader-cache/ when the package stage wrote them.
# Only what CMake configures and compiles for a Vita game VPK (CMakeLists.txt -> hosts/vita/game.cmake ->
# runtime/dn2cpp/dn2cpp_vita.cmake + runtime/*, and the relocation packer the eboot goes through,
# hosts/vita/relpack.cmake), so editing docs/, the rest of tools/, tests/ or hosts/pc/ does not invalidate the build.
SOURCE_PATHS = ("CMakeLists.txt", "runtime", "hosts/vita", "tools/vita/relpack/relpack.py")
PROVENANCE = "provenance.json"  # build.py's record of the package stage
# Versioned marker written only after verifying the unpacked remote tree's content_digest. Older bare .sha256 markers
# written before remote verification and unique temp dirs are ignored.
DIGEST_MARKER = ".sha256.v2"
VERIFY_TREE = (
    "import hashlib, os, sys\n"
    "root, want = sys.argv[1], sys.argv[2]\n"
    "files = []\n"
    "for d, _, ns in os.walk(root):\n"
    "    for n in ns:\n"
    "        p = os.path.join(d, n)\n"
    "        files.append((os.path.relpath(p, root).replace(os.sep, '/'), p))\n"
    "files.sort()\n"
    "h = hashlib.sha256()\n"
    "for name, p in files:\n"
    "    h.update(name.encode('utf-8') + b'\\0')\n"
    "    with open(p, 'rb') as fh:\n"
    "        for c in iter(lambda: fh.read(1 << 20), b''):\n"
    "            h.update(c)\n"
    "    h.update(b'\\0')\n"
    "got = h.hexdigest()\n"
    "if got != want:\n"
    "    sys.exit(f'unpacked digest {got} != {want}')\n"
)
TITLE_ID = re.compile(r"[A-Z]{4}[0-9]{5}")
# The defaults of hosts/vita/game.cmake (RADICAL_VITA_HEAP_MB), runtime/dn2cpp/dn2cpp_vita.cmake
# (RADICAL_DN2CPP_OPT), and CMakeLists.txt (RADICAL_VITA_LTO). Every build passes its values, defaults too.
DEFAULT_HEAP_MB = 0
DEFAULT_OPT = "-O2"
DEFAULT_LTO = True
DEFAULT_PHYSICS3D = False
DEFAULT_NAVMESH = False
# The GC: Boehm's incremental mode over dn2cpp's write barriers, with this time slice in ms, or 0 for collections that
# stop the world for the whole mark (RADICAL_GC_INCREMENTAL, RADICAL_GC_TIME_SLICE_MS). 3 is Unity's default; a game
# pack's vita.gc_time_slice_ms says what the game shipped with (docs/game-pack.md).
DEFAULT_GC_TIME_SLICE_MS = 3
OPT = re.compile(r"-[A-Za-z0-9_=.,+-]+( -[A-Za-z0-9_=.,+-]+)*")
CMAKE_DEF = re.compile(r"-D[A-Za-z_][A-Za-z0-9_]*(:[A-Z]+)?=[A-Za-z0-9_=.,:/+-]*")
LOCK_WAIT = 3600
LOCK_LOST_RC = 42
SSH_OPTS = (
    "-o", "BatchMode=yes",
    "-o", "ConnectTimeout=20",
    "-o", "ServerAliveInterval=15",
    "-o", "ServerAliveCountMax=3",
)
SSH_SHORT_TIMEOUT = 60
SSH_ORPHAN_TIMEOUT = 300
SSH_TRANSFER_FLOOR = 120
SSH_TRANSFER_RATE = 64 * 1024  # conservative 64 KiB/s
SSH_TRANSFER_TIMEOUT = 600
SSH_CLEANUP_TIMEOUT = 30
SSH_BUILD_REMOTE_TIMEOUT = 7200  # 2h remote limit around docker run
SSH_BUILD_TIMEOUT = SSH_BUILD_REMOTE_TIMEOUT + 120  # matching local deadline with grace
ARTIFACT_SHA_PREFIX = "RADICAL_ARTIFACT_SHA256 "
BUILD_STAGE_PREFIX = "RADICAL_BUILD_STAGE "
BUILD_TIMEOUT_PREFIX = "RADICAL_BUILD_TIMEOUT "
BUILD_LTO_PREFIX = "RADICAL_BUILD_LTO "
BUILD_STAGE_NAME = re.compile(r"[a-z0-9_-]+")
SHA256_HEX = re.compile(r"[0-9a-f]{64}")
ARTIFACTS = (
    ("build/radical_vita_game.vpk", "radical_vita_game.vpk"),
    ("build/radical_vita_game.map", "radical_vita_game.map"),
    ("build/size.txt", "size.txt"),
    ("build.log", "build.log"),
    ("cmake.log", "cmake.log"),
)


class Failed(Exception):
    pass


def remote_base(env=None):
    """<root>/radical on the build host: the local config's vita_host.root, or RADICAL_VITA_ROOT
    (docs/local-config.md). Raises Failed when neither is set."""
    try:
        return local_config.vita_root(env) + "/radical"
    except local_config.Missing as e:
        raise Failed(str(e)) from None


def build_host(host=None, env=None):
    """The build host's ssh destination: host when given, else RADICAL_VITA_HOST or the local config's vita_host.ssh.
    Raises Failed when none is set."""
    if host:
        return host
    try:
        return local_config.vita_ssh(env)
    except local_config.Missing as e:
        raise Failed(str(e)) from None


def log(msg):
    print(msg, flush=True)


def transfer_timeout(nbytes):
    """Transfer deadline in seconds: a floor plus payload size at a conservative 64 KiB/s rate."""
    return max(SSH_TRANSFER_FLOOR, int(SSH_TRANSFER_FLOOR + max(0, int(nbytes)) / SSH_TRANSFER_RATE))


_JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000
_JOB_OBJECT_EXTENDED_LIMIT_INFO = 9
_KERNEL32 = None

if os.name == "nt":
    class _JOBOBJECT_BASIC_LIMIT_INFORMATION(ctypes.Structure):
        _fields_ = [
            ("PerProcessUserTimeLimit", ctypes.c_int64),
            ("PerJobUserTimeLimit", ctypes.c_int64),
            ("LimitFlags", wintypes.DWORD),
            ("MinimumWorkingSetSize", ctypes.c_size_t),
            ("MaximumWorkingSetSize", ctypes.c_size_t),
            ("ActiveProcessLimit", wintypes.DWORD),
            ("Affinity", ctypes.c_size_t),
            ("PriorityClass", wintypes.DWORD),
            ("SchedulingClass", wintypes.DWORD),
        ]

    class _IO_COUNTERS(ctypes.Structure):
        _fields_ = [
            ("ReadOperationCount", ctypes.c_uint64),
            ("WriteOperationCount", ctypes.c_uint64),
            ("OtherOperationCount", ctypes.c_uint64),
            ("ReadTransferCount", ctypes.c_uint64),
            ("WriteTransferCount", ctypes.c_uint64),
            ("OtherTransferCount", ctypes.c_uint64),
        ]

    class _JOBOBJECT_EXTENDED_LIMIT_INFORMATION(ctypes.Structure):
        _fields_ = [
            ("BasicLimitInformation", _JOBOBJECT_BASIC_LIMIT_INFORMATION),
            ("IoInfo", _IO_COUNTERS),
            ("ProcessMemoryLimit", ctypes.c_size_t),
            ("JobMemoryLimit", ctypes.c_size_t),
            ("PeakProcessMemoryUsed", ctypes.c_size_t),
            ("PeakJobMemoryUsed", ctypes.c_size_t),
        ]


def _win_kernel32():
    global _KERNEL32
    if _KERNEL32 is None:
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.CreateJobObjectW.argtypes = [wintypes.LPVOID, wintypes.LPCWSTR]
        k32.CreateJobObjectW.restype = wintypes.HANDLE
        k32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD]
        k32.SetInformationJobObject.restype = wintypes.BOOL
        k32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
        k32.AssignProcessToJobObject.restype = wintypes.BOOL
        k32.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
        k32.TerminateJobObject.restype = wintypes.BOOL
        k32.CloseHandle.argtypes = [wintypes.HANDLE]
        k32.CloseHandle.restype = wintypes.BOOL
        _KERNEL32 = k32
    return _KERNEL32


class _WinJob:
    """Windows Job Object configured with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE so descendants of a remote call are
    killed on timeout or handle close even if the direct child already exited."""

    def __init__(self, handle):
        self._handle = handle

    @classmethod
    def create(cls):
        if os.name != "nt":
            return None
        try:
            k32 = _win_kernel32()
            h = k32.CreateJobObjectW(None, None)
            if not h:
                return None
            info = _JOBOBJECT_EXTENDED_LIMIT_INFORMATION()
            info.BasicLimitInformation.LimitFlags = _JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if not k32.SetInformationJobObject(h, _JOB_OBJECT_EXTENDED_LIMIT_INFO,
                                               ctypes.byref(info), ctypes.sizeof(info)):
                k32.CloseHandle(h)
                return None
            return cls(h)
        except Exception:
            return None

    def assign(self, proc):
        if not self._handle or proc is None:
            return False
        try:
            return bool(_win_kernel32().AssignProcessToJobObject(self._handle, int(proc._handle)))
        except Exception:
            return False

    def terminate(self, exit_code=1):
        if not self._handle:
            return False
        try:
            return bool(_win_kernel32().TerminateJobObject(self._handle, int(exit_code)))
        except Exception:
            return False

    def close(self):
        h = self._handle
        if h:
            self._handle = None
            try:
                _win_kernel32().CloseHandle(h)
            except Exception:
                pass


def _kill_tree(proc, job=None):
    """Terminates proc and all of its descendants so grandchildren (such as ssh.exe spawned by scp.exe on Windows)
    cannot outlive a timeout or keep handles open. On Windows, terminates the Job Object when available so descendants
    are killed even if proc already exited; falls back to taskkill /T /F otherwise."""
    if os.name == "nt" and job is not None:
        if job.terminate():
            return
    if proc is None:
        return
    if os.name == "nt":
        try:
            subprocess.run(
                ["taskkill", "/T", "/F", "/PID", str(proc.pid)],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                timeout=10,
            )
        except (OSError, subprocess.TimeoutExpired):
            pass
    else:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
    try:
        proc.kill()
    except OSError:
        pass


def _run_remote(cmd, desc, stdin=None, capture=True, timeout=SSH_SHORT_TIMEOUT):
    """Runs a remote helper command (ssh/scp) with temp-file output capture (never blocking on pipe closure when a
    grandchild holds a pipe open) and full process-tree termination on timeout or interruption."""
    stdin_f = None
    stdout_f = None
    stderr_f = None
    job = None
    try:
        popen_kw = {}
        if stdin is None:
            popen_kw["stdin"] = subprocess.DEVNULL
        else:
            stdin_f = tempfile.TemporaryFile()
            stdin_f.write(stdin.encode("utf-8") if isinstance(stdin, str) else stdin)
            stdin_f.flush()
            stdin_f.seek(0)
            popen_kw["stdin"] = stdin_f
        if capture == "stdout":
            stdout_f = tempfile.TemporaryFile()
            popen_kw["stdout"] = stdout_f
        elif capture:
            stdout_f = tempfile.TemporaryFile()
            stderr_f = tempfile.TemporaryFile()
            popen_kw["stdout"] = stdout_f
            popen_kw["stderr"] = stderr_f
        if os.name != "nt":
            popen_kw["start_new_session"] = True
        else:
            job = _WinJob.create()
        proc = subprocess.Popen(cmd, **popen_kw)
        if job is not None and not job.assign(proc):
            job.close()
            job = None
        try:
            proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            _kill_tree(proc, job)
            try:
                proc.wait(timeout=5)
            except (subprocess.TimeoutExpired, OSError):
                pass
            raise Failed(f"{desc}: timed out after {timeout} s")
        except BaseException:
            _kill_tree(proc, job)
            try:
                proc.wait(timeout=5)
            except (subprocess.TimeoutExpired, OSError):
                pass
            raise
        out_bytes = None
        err_bytes = None
        if stdout_f is not None:
            stdout_f.seek(0)
            out_bytes = stdout_f.read()
        if stderr_f is not None:
            stderr_f.seek(0)
            err_bytes = stderr_f.read()
        return subprocess.CompletedProcess(cmd, proc.returncode, out_bytes, err_bytes)
    finally:
        if job is not None:
            job.close()
        for fh in (stdin_f, stdout_f, stderr_f):
            if fh is not None:
                try:
                    fh.close()
                except OSError:
                    pass


def ssh_cmd(host, command, has_stdin=False):
    return ["ssh", *SSH_OPTS, *([] if has_stdin else ["-n"]), host, command]


def ssh_run(host, command, stdin=None, capture=True, timeout=SSH_SHORT_TIMEOUT):
    cmd = ssh_cmd(host, command, has_stdin=stdin is not None)
    short = f"{command[:120]}{' ...' if len(command) > 120 else ''}"
    return _run_remote(cmd, f"ssh {host}: {short}", stdin=stdin, capture=capture, timeout=timeout)


def ssh(host, command, stdin=None, capture=True, check=True, timeout=SSH_SHORT_TIMEOUT):
    r = ssh_run(host, command, stdin=stdin, capture=capture, timeout=timeout)
    if check and r.returncode != 0:
        err = (r.stderr or b"").decode("utf-8", "replace").strip()
        raise Failed(f"ssh {host}: exit {r.returncode}: {command[:120]}{' ...' if len(command) > 120 else ''}"
                     + (f"\n{err}" if err else ""))
    return (r.stdout or b"").decode("utf-8", "replace") if capture else ""


def scp(host, remote_path, dst, timeout=SSH_TRANSFER_TIMEOUT):
    cmd = ["scp", "-q", *SSH_OPTS, f"{host}:{remote_path}", str(dst)]
    return _run_remote(cmd, f"scp {host}:{remote_path}", capture=True, timeout=timeout)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def port_version(directory):
    """Describe the port checkout containing the game pack, even when run from Radical."""
    try:
        result = subprocess.run(
            ["git", "-C", str(directory), "describe", "--tags", "--match", "v[0-9]*", "--always", "--dirty"],
            capture_output=True, encoding="utf-8", errors="replace", check=False,
        )
    except OSError:
        return "dev"
    return result.stdout.strip() if result.returncode == 0 and result.stdout.strip() else "dev"


def app_version(version):
    """Katana ZERO convention for the Vita's five-character APP_VER, including git describe builds."""
    tag = re.fullmatch(r"v([0-9])\.([0-9])(?:\.([0-9]))?(?:-[0-9]+-g[0-9a-f]+)?(?:-dirty)?", version)
    if not tag:
        return "01.00"
    major, minor, patch = tag.groups("0")
    return f"0{major}.{minor}{patch}"


def settings(heap_mb=None, opt=None, gc_time_slice_ms=None, test_controls=False, lto=None,
             physics3d=None, navmesh=None):
    """The build's effective settings, with the defaults filled in. test_controls: the host honours run.txt's TEST-ONLY
    controls (hosts/vita/game_main.cpp); off for every VPK a player gets. lto: engine-only LTO (RADICAL_VITA_LTO).
    physics3d/navmesh: opt-in 3D physics (PhysX) and NavMesh (Detour) subsystems (both off by default)."""
    if isinstance(heap_mb, bool):
        raise Failed(f"--heap-mb {heap_mb!r}: 0 (automatic) or between 16 and 400")
    heap = DEFAULT_HEAP_MB if heap_mb is None else int(heap_mb)
    if heap != 0 and not 16 <= heap <= 400:
        raise Failed(f"--heap-mb {heap}: 0 (automatic) or between 16 and 400")
    opt = DEFAULT_OPT if opt is None else opt
    if not OPT.fullmatch(opt):
        raise Failed(f"--opt {opt!r}: compiler options, each - and letters, digits or _=.,+-")
    gc = DEFAULT_GC_TIME_SLICE_MS if gc_time_slice_ms is None else gc_time_slice_ms
    if isinstance(gc, bool) or not isinstance(gc, int) or not 0 <= gc <= 100:
        raise Failed(f"--gc-time-slice-ms {gc!r}: a whole number of ms from 0 (no incremental GC) to 100")
    if not isinstance(test_controls, bool):
        raise Failed(f"test_controls {test_controls!r}: True or False")
    lto = DEFAULT_LTO if lto is None else lto
    if not isinstance(lto, bool):
        raise Failed(f"lto {lto!r}: True or False")
    physics3d = DEFAULT_PHYSICS3D if physics3d is None else physics3d
    if not isinstance(physics3d, bool):
        raise Failed(f"physics3d {physics3d!r}: True or False")
    navmesh = DEFAULT_NAVMESH if navmesh is None else navmesh
    if not isinstance(navmesh, bool):
        raise Failed(f"navmesh {navmesh!r}: True or False")
    return {"heap_mb": heap, "opt": opt, "gc_time_slice_ms": gc, "test_controls": test_controls, "lto": lto,
            "physics3d": physics3d, "navmesh": navmesh}


def gc_defs(eff):
    """The GC's CMake settings, both always given."""
    ms = eff["gc_time_slice_ms"]
    return [f"-DRADICAL_GC_INCREMENTAL={'ON' if ms else 'OFF'}", f"-DRADICAL_GC_TIME_SLICE_MS={ms or 3}"]


def gc_text(eff):
    ms = eff["gc_time_slice_ms"]
    return (f"incremental GC, {ms} ms slices" if ms else "GC stops the world") + (
        ", TEST CONTROLS ON" if eff.get("test_controls") else "")


def title_id(package):
    for line in (Path(package) / "radical-game.txt").read_text(encoding="utf-8").splitlines():
        if line.startswith("title_id "):
            tid = line.split(None, 1)[1].strip()
            if not TITLE_ID.fullmatch(tid):
                raise Failed(f"{package}/radical-game.txt: title_id {tid!r} is not four capital letters and five "
                             "digits")
            return tid
    raise Failed(f"{package}/radical-game.txt has no title_id line")


def files_of(root, parts):
    """(path, name in the archive) for every file under root/part, sorted by archive name; a part may be a file."""
    out = []
    root = Path(root)
    for part in parts:
        p = root / part
        if p.is_file():
            out.append((p, part))
        elif p.is_dir():
            for f in p.rglob("*"):
                if f.is_file():
                    out.append((f, f.relative_to(root).as_posix()))
        else:
            raise Failed(f"no {p}")
    out.sort(key=lambda x: x[1])
    return out


def package_files(package, backend=None, verified_shader_cache_sha256=None):
    """The package's files that go to the build host: exactly those its provenance record (the package stage's) lists
    under PACKAGE_PARTS, each a regular file inside the package with the recorded SHA-256. The record must name the
    dn2cpp backend (a record without one is the retired libil2cpp track's). Any other file in the package (but the
    record itself and the vpk stage's vpk/) is refused: it is not the stage's output. Returns ([(path, name)], a digest of their names and hashes)."""
    package = Path(package).resolve()
    try:
        rec = json.loads((package / PROVENANCE).read_text(encoding="utf-8"))
    except (OSError, ValueError) as e:
        raise Failed(f"{package} has no readable provenance record ({PROVENANCE}): {e}")
    if not isinstance(rec, dict) or rec.get("stage") != "package" or not isinstance(rec.get("outputs"), dict):
        raise Failed(f"{package / PROVENANCE} is not the package stage's record")
    rec_backend = rec.get("backend") or "il2cpp"
    if rec_backend not in AOT_BACKENDS:
        raise Failed(f"{package / PROVENANCE}: package was built for backend {rec_backend!r}; the PS Vita builds with "
                     "dn2cpp only (the libil2cpp track is retired): run build.py --arch armv7 from link on")
    if backend is not None and rec_backend != backend:
        raise Failed(f"{package / PROVENANCE}: package was built for backend {rec_backend!r}, not {backend!r}")
    listed = rec["outputs"]
    out, h = [], hashlib.sha256()
    for rel in sorted(listed):
        if not isinstance(rel, str) or rel.startswith("/") or "\\" in rel or ":" in rel or ".." in rel.split("/"):
            raise Failed(f"{package / PROVENANCE}: bad output name {rel!r}")
        if rel.split("/", 1)[0] == "il2cpp_data":
            raise Failed(f"{package / PROVENANCE}: dn2cpp package must not list Unity il2cpp_data ({rel!r})")
        f = package / rel
        try:
            r = f.resolve(strict=True)
        except OSError:
            raise Failed(f"{f} is gone; run the package stage again")
        if package not in r.parents or not stat.S_ISREG(os.lstat(f).st_mode):
            raise Failed(f"{f} is not a regular file inside {package}")
        if rel in ("radical-game.txt", "shader-cache.bin", "cg-jobs.bin") or rel.split("/", 1)[0] in ("cpp", "cg", "shader-cache"):
            fh_hash = hashlib.sha256()
            h.update(rel.encode("utf-8") + b"\0")
            with open(r, "rb") as fh:
                for chunk in iter(lambda: fh.read(1 << 20), b""):
                    fh_hash.update(chunk)
                    h.update(chunk)
            h.update(b"\0")
            if fh_hash.hexdigest() != listed[rel]:
                raise Failed(f"{f} is not the file the package stage wrote; run it again")
            out.append((r, rel))
        elif sha256(r) != listed[rel]:
            raise Failed(f"{f} is not the file the package stage wrote; run it again")
    names = {rel for _, rel in out}
    for part in PACKAGE_PARTS:
        if part not in names and not any(n.startswith(part + "/") for n in names):
            raise Failed(f"{package}'s record lists no {part}: give the folder build.py's armv7 package stage wrote")
    if "shader-cache.bin" in names or rec.get("shader_cache_sources") is not None:
        import precompile_shaders as precomp  # noqa: E402
        try:
            want_ss = precomp.shader_sources_digest(REPO)
        except precomp.PrecompileError as e:
            raise Failed(f"{package}: {e}")
        rec_ss = rec.get("shader_cache_sources")
        info_ss = None
        info_path = package / "build-info.json"
        if info_path.is_file():
            try:
                info_ss = (json.loads(info_path.read_text(encoding="utf-8")).get("vita") or {}).get("shader_cache_sources")
            except (OSError, ValueError) as e:
                raise Failed(f"{info_path} is unreadable: {e}")
        exact_ok = (
            verified_shader_cache_sha256 is not None
            and "shader-cache.bin" in names
            and listed.get("shader-cache.bin") == verified_shader_cache_sha256
        )
        if not exact_ok and (rec_ss != want_ss or (info_path.is_file() and info_ss != want_ss)):
            raise Failed(f"{package}: pre-compiled shader cache does not match Radical's current shader sources; "
                         "rebuild PC radical.exe and re-run package (or re-run precompile_shaders.py)")
    for d, dirs, files in os.walk(package):
        rel_d = Path(d).relative_to(package).as_posix()
        if rel_d == ".":
            dirs[:] = [n for n in dirs if n != "vpk"]
        for n in files:
            rel = n if rel_d == "." else f"{rel_d}/{n}"
            if rel != PROVENANCE and rel not in listed:
                raise Failed(f"{package / rel} is not in the package's provenance record: it isn't the package "
                             "stage's output, so it is neither sent nor built; remove it or run the package stage again")
    return out, h.hexdigest()


def source_files():
    r = subprocess.run(["git", "-C", str(REPO), "ls-files", "-co", "--exclude-standard", "-z", "--", *SOURCE_PATHS],
                       capture_output=True)
    if r.returncode != 0:
        raise Failed("git ls-files failed in " + str(REPO))
    names = sorted(n for n in r.stdout.decode("utf-8").split("\0") if n and not n.startswith("work/"))
    return [(REPO / n, n) for n in names if (REPO / n).is_file()]


def content_digest(files):
    """SHA-256 of each file's name and content, sorted by archive name."""
    h = hashlib.sha256()
    for f, name in sorted(files, key=lambda x: x[1]):
        h.update(name.encode("utf-8") + b"\0")
        with open(f, "rb") as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b""):
                h.update(chunk)
        h.update(b"\0")
    return h.hexdigest()


def dn2cpp_files(dn2cpp_root, parts=DN2CPP_PARTS):
    """Runtime sources for dn2cpp_vita.cmake, or the subset used for the PC digest."""
    if not dn2cpp_root:
        raise Failed("no dn2cpp checkout (--dn2cpp or work/dn2cpp)")
    root = Path(dn2cpp_root).resolve()
    if not (root / "runtime" / "core" / "dn2cpp.h").is_file():
        raise Failed(f"no dn2cpp runtime/core/dn2cpp.h in {root}")
    if not (root / "third_party" / "bdwgc-upstream" / "extra" / "gc.c").is_file():
        raise Failed(f"no upstream bdwgc (third_party/bdwgc-upstream/extra/gc.c) in {root}")
    return files_of(root, parts)


class _Git:
    """git in one checkout, with an index of its own when asked (the checkout's own index is never written)."""

    def __init__(self, root, index=None):
        self.root, self.index = str(root), index

    def __call__(self, *args, stdin=None):
        env = dict(os.environ)
        if self.index is not None:
            env["GIT_INDEX_FILE"] = self.index
        try:
            r = subprocess.run(["git", "-C", self.root, *args], input=stdin, capture_output=True, env=env, timeout=300)
        except (OSError, subprocess.TimeoutExpired) as e:
            raise Failed(f"git {args[0]} in {self.root}: {e}")
        if r.returncode != 0:
            err = r.stderr.decode("utf-8", "replace").strip()
            raise Failed(f"git {' '.join(args[:2])} in {self.root} failed (exit {r.returncode}): {err}")
        return r.stdout.decode("utf-8", "replace").strip()


def _git_tree(git, index_dir, name, fill):
    """The tree id an index of its own holds after fill(git_with_that_index)."""
    g = _Git(git.root, str(Path(index_dir) / name))
    fill(g)
    return g("write-tree")


def dn2cpp_source(dn2cpp_root, base=DN2CPP_BASE, patch=DN2CPP_PATCH, allow_unpinned=None):
    """What the dn2cpp checkout is, checked: {"base", "patch", "tree", "pinned"}. A pinned checkout is commit `base`
    with exactly `patch` applied to its working tree (tracked and untracked files that git doesn't ignore), nothing
    more and nothing less; anything else is refused, unless RADICAL_DN2CPP_UNPINNED=1 (working on the patch itself),
    which is recorded. An unpatched checkout, or one with an older patch, would otherwise build: on ARMv7 it fails to
    compile (no __int128) or builds an older runtime under a fingerprint nobody can reproduce. allow_unpinned=False
    (a probe) refuses without honouring or logging RADICAL_DN2CPP_UNPINNED."""
    unpinned = os.environ.get("RADICAL_DN2CPP_UNPINNED") == "1" if allow_unpinned is None else allow_unpinned
    if not dn2cpp_root:
        raise Failed("no dn2cpp checkout (--dn2cpp or work/dn2cpp)")
    root = Path(dn2cpp_root).resolve()
    patch = Path(patch)
    try:
        patch_bytes = patch.read_bytes()
    except OSError as e:
        raise Failed(f"can't read the dn2cpp patch {patch}: {e}")
    patch_sha = hashlib.sha256(patch_bytes).hexdigest()
    git = _Git(root)
    try:
        top = Path(git("rev-parse", "--show-toplevel")).resolve()
    except Failed:
        top = None
    if top != root:
        # Not a checkout of its own: git -C would otherwise answer for the repository around it (Radical's own).
        if unpinned:
            log(f"dn2cpp: RADICAL_DN2CPP_UNPINNED=1: building {root} as it is (not a git checkout)")
            return {"base": None, "patch": patch_sha, "tree": None, "pinned": False}
        raise Failed(f"dn2cpp {root} isn't a git checkout (clone takuma-komatsu/dn2cpp there; docs/aot-runtime.md)")
    head = git("rev-parse", "--verify", "HEAD^{commit}")
    real_index = Path(git("rev-parse", "--path-format=absolute", "--git-path", "index"))
    with tempfile.TemporaryDirectory(prefix="radical-dn2cpp-") as tmp:
        def actual_fill(g):
            # A copy of the checkout's index keeps git's stat cache, so only changed files are hashed again.
            if real_index.is_file():
                Path(g.index).write_bytes(real_index.read_bytes())
            else:
                g("read-tree", "HEAD")
            g("add", "-A", ".")

        def expected_fill(g):
            g("read-tree", base)
            g("apply", "--cached", "--whitespace=nowarn", "-", stdin=patch_bytes)

        actual = _git_tree(git, tmp, "actual", actual_fill)
        try:
            expected = _git_tree(git, tmp, "expected", expected_fill)
        except Failed as e:
            expected, why = None, str(e)
        if expected is not None and actual == expected and head.startswith(base):
            return {"base": head, "patch": patch_sha, "tree": actual, "pinned": True}
        if expected is None:
            detail = f"the patch doesn't apply to {base} ({why})"
        elif not head.startswith(base):
            detail = f"HEAD is {head[:12]}, not {base[:12]}"
        else:
            changed = git("diff", "--name-only", expected, actual).splitlines()
            shown = ", ".join(changed[:8]) + (f" and {len(changed) - 8} more" if len(changed) > 8 else "")
            detail = f"{len(changed)} file(s) differ from {base[:12]} + the patch: {shown}"
    if unpinned:
        log(f"dn2cpp: RADICAL_DN2CPP_UNPINNED=1: building {root} as it is ({detail})")
        return {"base": head, "patch": patch_sha, "tree": actual, "pinned": False}
    raise Failed(f"dn2cpp checkout {root} isn't {base[:12]} with {patch.name} applied: {detail}. Make it so: "
                 f"git -C {root} reset --hard && git -C {root} checkout {base[:12]} && git -C {root} clean -fd && "
                 f"git -C {root} apply {patch} "
                 f"(or set RADICAL_DN2CPP_UNPINNED=1 to build it as it is, recorded as unpinned)")


def dn2cpp_fingerprint(source, content):
    """The dn2cpp a Vita build used: its source (base commit, patch, pinned or not) and the content_digest of the
    runtime files sent to the build host. The vpk stage records it as toolchain.dn2cpp."""
    h = hashlib.sha256()
    for k, v in (("format", "dn2cpp-source-1"), ("base", source["base"]), ("patch", source["patch"]),
                 ("tree", source["tree"]), ("pinned", "1" if source["pinned"] else "0"), ("files", content)):
        h.update(f"{k}\0{v}\n".encode("utf-8"))
    return h.hexdigest()


def dn2cpp_digest(dn2cpp_root, parts=DN2CPP_PARTS):
    """dn2cpp_fingerprint of the checkout: dn2cpp_source (refusing a checkout that isn't the pinned base + patch) and
    the content_digest of dn2cpp_files, which names the read-only copy on the build host."""
    source = dn2cpp_source(dn2cpp_root)
    return dn2cpp_fingerprint(source, content_digest(dn2cpp_files(dn2cpp_root, parts)))


def retime_script():
    """Loads retime.py on demand (after acquiring the build lock, not at import time)."""
    return (HERE / "retime.py").read_text(encoding="utf-8")


def package_snapshot(package, backend=None, verified_shader_cache_sha256=None):
    """Reads and validates a package consistently: returns (files, content_digest, record_digest, title_id).
    Raises Failed if the provenance record or files change while being read."""
    package = Path(package).resolve()
    rec_path = package / PROVENANCE
    try:
        rec_before = sha256(rec_path)
    except OSError as e:
        raise Failed(f"{package} has no readable provenance record ({PROVENANCE}): {e}")
    files, digest = package_files(package, backend=backend,
                                  verified_shader_cache_sha256=verified_shader_cache_sha256)
    tid = title_id(package)
    try:
        rec_after = sha256(rec_path)
    except OSError as e:
        raise Failed(f"{rec_path} disappeared while reading the package: {e}")
    if rec_before != rec_after:
        raise Failed(f"{rec_path} changed while reading the package; run the vpk stage again")
    return files, digest, rec_after, tid


class _Lock:
    def __init__(self, owner_path, token, proc):
        self.owner_path = owner_path
        self.token = token
        self.proc = proc

    def check_alive(self):
        if self.proc is not None and self.proc.poll() is not None:
            raise Failed("remote lock ssh session ended unexpectedly")


def lock_check_sh(lock, owner_path=None):
    """Shell snippet that aborts with LOCK_LOST_RC if the remote lock owner token no longer matches."""
    if lock is None:
        return ""
    path = lock.owner_path if owner_path is None else owner_path
    return (f"[ \"$(cat {shlex.quote(path)} 2>/dev/null || true)\" = "
            f"{shlex.quote(lock.token)} ] || {{ echo 'lock ownership lost' >&2; exit {LOCK_LOST_RC}; }}; ")


def verify_remote_lock(host, lock):
    """Verifies the lock ssh session is still alive and the remote owner token still matches this build."""
    if lock is None:
        return
    lock.check_alive()
    got = ssh(host, f"cat {shlex.quote(lock.owner_path)} 2>/dev/null || true").strip()
    if got != lock.token:
        raise Failed("remote lock ownership lost")


def parse_build_output(stdout, build_id):
    """Parses structured markers emitted by the remote build wrapper and container script:
    - RADICAL_ARTIFACT_SHA256 <build_id> <name> <sha256>
    - RADICAL_BUILD_STAGE <build_id> <stage>
    - RADICAL_BUILD_TIMEOUT <build_id> <124|137>
    Returns ({local_name: sha256}, visible_lines, failed_stage, timed_out)."""
    hashes = {}
    visible = []
    failed_stage = None
    timed_out = False
    allowed = {local for _, local in ARTIFACTS}
    for line in (stdout or "").splitlines():
        if line.startswith(ARTIFACT_SHA_PREFIX):
            parts = line.split()
            if len(parts) == 4 and parts[1] == build_id and parts[2] in allowed and SHA256_HEX.fullmatch(parts[3]):
                hashes[parts[2]] = parts[3]
                continue
        elif line.startswith(BUILD_STAGE_PREFIX):
            parts = line.split()
            if len(parts) == 3 and parts[1] == build_id and BUILD_STAGE_NAME.fullmatch(parts[2]):
                failed_stage = parts[2]
                continue
        elif line.startswith(BUILD_TIMEOUT_PREFIX):
            parts = line.split()
            if len(parts) == 3 and parts[1] == build_id and parts[2] in ("124", "137"):
                timed_out = True
                continue
        elif line.startswith(BUILD_LTO_PREFIX):
            parts = line.split()
            if len(parts) == 3 and parts[1] == build_id and parts[2] in ("ON", "OFF"):
                continue
        visible.append(line)
    return hashes, visible, failed_stage, timed_out


def parse_effective_lto(stdout, build_id, default=None):
    """Parses RADICAL_BUILD_LTO <build_id> <ON|OFF> emitted after CMake configure (capturing any CMake fallback)."""
    eff = default
    for line in (stdout or "").splitlines():
        if line.startswith(BUILD_LTO_PREFIX):
            parts = line.split()
            if len(parts) == 3 and parts[1] == build_id and parts[2] in ("ON", "OFF"):
                eff = (parts[2] == "ON")
    return eff


def _remote_build_wrapper(inner_cmd, name, build_id, remote_timeout=SSH_BUILD_REMOTE_TIMEOUT,
                          kill_after=30, cleanup_timeout=SSH_CLEANUP_TIMEOUT):
    """Wraps a remote docker run command with GNU timeout and emits an explicit RADICAL_BUILD_TIMEOUT marker when
    timeout's own deadline fires (both soft 124 and hard 137 after kill_after), without mistaking an early SIGKILL
    (e.g. OOM) for a deadline timeout."""
    limit = int(remote_timeout)
    return (
        f"rc=0; t0=$(date +%s); "
        f"timeout -k {int(kill_after)} {limit} {inner_cmd} || rc=$?; "
        f"elapsed=$(($(date +%s) - t0)); "
        f"if [ \"$rc\" -eq 124 ] || {{ [ \"$rc\" -eq 137 ] && [ \"$elapsed\" -ge {limit} ]; }}; then "
        f"printf '{BUILD_TIMEOUT_PREFIX}%s %s\\n' {shlex.quote(build_id)} \"$rc\"; "
        f"fi; "
        f"if [ \"$rc\" -eq 124 ] || [ \"$rc\" -eq 137 ]; then "
        f"timeout -k 10 {int(cleanup_timeout)} docker rm -f {shlex.quote(name)} >/dev/null 2>&1 || true; "
        f"fi; exit $rc"
    )


@contextmanager
def remote_lock(host, name, wait=LOCK_WAIT):
    """Holds flock on <root>/radical/locks/<name>.lock on the build host while the block runs. A remote process holds it
    while this ssh session's input stays open, so the lock goes when this process ends, however it ends. Writes a
    unique owner token atomically to <name>.owner under the lock (and removes it on exit while still holding the
    lock) so stale uploads, builds, or downloads from a dropped session cannot act on or return another build's state."""
    base = remote_base()
    path = f"{base}/locks/{name}.lock"
    owner_path = f"{base}/locks/{name}.owner"
    token = secrets.token_hex(12)
    helper = (
        'tok="$1"; own="$2"; tmp="$own.tmp.$$"; '
        'cleanup() { rm -f "$tmp"; [ "$(cat "$own" 2>/dev/null || true)" = "$tok" ] && rm -f "$own"; true; }; '
        'trap cleanup EXIT; '
        'trap \'cleanup; trap - EXIT; exit 1\' HUP INT TERM; '
        'printf "%s\\n" "$tok" > "$tmp" && mv -f "$tmp" "$own" && echo LOCKED && cat >/dev/null'
    )
    command = (f"mkdir -p {shlex.quote(base)}/locks && exec flock -w {int(wait)} {shlex.quote(path)} "
               f"sh -c {shlex.quote(helper)} _ {shlex.quote(token)} {shlex.quote(owner_path)}")
    log(f"taking {host}:{path}")
    t = time.time()
    proc = subprocess.Popen(ssh_cmd(host, command, has_stdin=True),
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    if proc.stdout.readline().strip() != b"LOCKED":
        proc.kill()
        proc.wait()
        raise Failed(f"{host}:{path} stayed held for {int(wait)} s (another build of this title)")
    if time.time() - t > 5:
        log(f"  waited {time.time() - t:.0f} s for it")
    try:
        yield _Lock(owner_path, token, proc)
    finally:
        try:
            proc.stdin.close()
        except OSError:
            pass
        try:
            proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            proc.kill()


def tar_and_digest(files):
    """Reads each file once into a gzip'd tar, returning (tar bytes, content_digest of those exact bytes, raw size)."""
    buf = io.BytesIO()
    h = hashlib.sha256()
    total = 0
    with tarfile.open(fileobj=buf, mode="w:gz", compresslevel=6) as tar:
        for f, name in sorted(files, key=lambda x: x[1]):
            with open(f, "rb") as fh:
                st = os.fstat(fh.fileno())
                raw = fh.read()
            h.update(name.encode("utf-8") + b"\0")
            h.update(raw)
            h.update(b"\0")
            total += len(raw)
            info = tarfile.TarInfo(name=name)
            info.size = len(raw)
            info.mode = stat.S_IMODE(st.st_mode)
            info.mtime = int(st.st_mtime)
            tar.addfile(info, io.BytesIO(raw))
    return buf.getvalue(), h.hexdigest(), total


def send(host, files, remote_dir, digest=None, require_digest=False, lock=None):
    """Replaces remote_dir with the files (a gzip'd tar over ssh) unless its DIGEST_MARKER already matches.
    Unpacks into a per-upload unique temp dir, verifies the unpacked tree's digest on the remote host, writes the
    digest marker only after verification, and atomically swaps it into place (checking the lock owner token when
    `lock` is given). Returns (uploaded, digest)."""
    q = shlex.quote(remote_dir)
    mq = shlex.quote(DIGEST_MARKER)
    if lock is not None:
        lock.check_alive()
    lock_check = lock_check_sh(lock)
    have = ssh(host, f"set -e; {lock_check}cat {q}/{mq} 2>/dev/null || true").strip()
    if digest is None:
        digest = content_digest(files)
    if have == digest:
        if lock is not None:
            lock.check_alive()
        return False, digest
    t = time.time()
    data, actual_digest, size = tar_and_digest(files)
    if require_digest and actual_digest != digest:
        raise Failed(f"{remote_dir}: files changed while reading them; run the package stage again")
    if have == actual_digest:
        verify_remote_lock(host, lock)
        return False, actual_digest
    if lock is not None:
        lock.check_alive()
    nonce = secrets.token_hex(6)
    tmp_q = shlex.quote(f"{remote_dir}.tmp-{nonce}")
    old_q = shlex.quote(f"{remote_dir}.old-{nonce}")
    log(f"sending {len(files)} files, {size / 2**20:.1f} MiB -> {host}:{remote_dir}")
    cmd = (f"set -e; trap 'rm -rf {tmp_q} {old_q}' EXIT; "
           f"mkdir -p {tmp_q}; tar xzf - -C {tmp_q}; "
           f"python3 -c {shlex.quote(VERIFY_TREE)} {tmp_q} {actual_digest}; "
           f"python3 -c {shlex.quote(retime_script())} {q} {tmp_q}; "
           f"printf '%s\\n' {actual_digest} > {tmp_q}/{mq}; "
           f"{lock_check}"
           f"if [ -e {q} ]; then mv -T {q} {old_q}; fi; "
           f"mv -T {tmp_q} {q}; rm -rf {old_q}")
    ssh(host, cmd, stdin=data, timeout=transfer_timeout(max(len(data), size)))
    if lock is not None:
        lock.check_alive()
    log(f"  {len(data) / 2**20:.1f} MiB compressed, {time.time() - t:.0f} s")
    return True, actual_digest


def _publish_readonly(host, files, prefix, base=None, digest=None):
    """Shared read-only toolchain tree on the build host (dn2cpp-v2-*): unpacked into a unique
    temp folder, verified on the remote host before stamping DIGEST_MARKER, made read-only, and swapped atomically."""
    if base is None:
        base = remote_base()
    if digest is None:
        digest = content_digest(files)
    mq = shlex.quote(DIGEST_MARKER)
    remote_dir = f"{base}/{prefix}-{digest[:16]}"
    q = shlex.quote(remote_dir)
    if ssh(host, f"cat {q}/{mq} 2>/dev/null || true").strip() == digest:
        return False, digest, remote_dir
    data, actual_digest, size = tar_and_digest(files)
    remote_dir = f"{base}/{prefix}-{actual_digest[:16]}"
    q = shlex.quote(remote_dir)
    if ssh(host, f"cat {q}/{mq} 2>/dev/null || true").strip() == actual_digest:
        return False, actual_digest, remote_dir
    tmp = shlex.quote(f"{remote_dir}.tmp-{secrets.token_hex(6)}")
    log(f"publishing {len(files)} files, {size / 2**20:.1f} MiB -> {host}:{remote_dir}")
    cmd = (f"set -e; trap 'chmod -R u+w {tmp} 2>/dev/null || true; rm -rf {tmp}' EXIT; "
           f"mkdir -p {tmp}; tar xzf - -C {tmp}; "
           f"python3 -c {shlex.quote(VERIFY_TREE)} {tmp} {actual_digest}; "
           f"printf '%s\\n' {actual_digest} > {tmp}/{mq}; "
           f"chmod -R a-w {tmp}; "
           f"mv -T {tmp} {q} 2>/dev/null || {{ chmod -R u+w {tmp}; rm -rf {tmp}; }}")
    ssh(host, cmd, stdin=data, timeout=transfer_timeout(max(len(data), size)))
    have = ssh(host, f"cat {q}/{mq} 2>/dev/null || true").strip()
    if have != actual_digest:
        raise Failed(f"{host}:{remote_dir} holds another copy ({DIGEST_MARKER} {have or 'missing'}); remove it")
    return True, actual_digest, remote_dir


def publish_dn2cpp(host, files, base=None, digest=None):
    """dn2cpp, upstream bdwgc and zlib sources, shared by every title and never changed once there."""
    return _publish_readonly(host, files, "dn2cpp-v2", base=base, digest=digest)


def _is_link_or_junction(path):
    """True if path is a symlink or (on Windows) a junction / reparse point."""
    p = os.fspath(Path(path))
    if os.path.islink(p):
        return True
    if os.name == "nt":
        if hasattr(os.path, "isjunction") and os.path.isjunction(p):
            return True
        try:
            st = os.lstat(p)
        except OSError:
            return False
        return bool(getattr(st, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400))
    return False


def _same_path(x, y):
    return os.path.normcase(str(x)) == os.path.normcase(str(y))


def _paths_overlap(a, b):
    """True if resolved paths a and b are the same or either contains the other."""
    a = Path(a).resolve()
    b = Path(b).resolve()
    if _same_path(a, b):
        return True
    return any(_same_path(p, b) for p in a.parents) or any(_same_path(p, a) for p in b.parents)


def validate_fail_dir(fail_dir, out, package):
    """Refuses a failure-log path that is a symlink/junction, is not a directory, or whose resolved path equals or
    overlaps (contains or is contained by) the resolved output or package directory. Returns the resolved path."""
    raw = Path(fail_dir)
    if _is_link_or_junction(raw):
        raise Failed(f"refusing failure-log path {raw}: it is a symlink or junction")
    resolved_fail = raw.resolve()
    resolved_out = Path(out).resolve()
    resolved_pkg = Path(package).resolve()
    if _paths_overlap(resolved_fail, resolved_out):
        raise Failed(f"refusing failure-log path {raw} ({resolved_fail}): overlaps output directory {resolved_out}")
    if _paths_overlap(resolved_fail, resolved_pkg):
        raise Failed(f"refusing failure-log path {raw} ({resolved_fail}): overlaps package directory {resolved_pkg}")
    try:
        st = os.lstat(raw)
    except FileNotFoundError:
        return resolved_fail
    if not stat.S_ISDIR(st.st_mode):
        raise Failed(f"refusing failure-log path {raw}: not a directory")
    return resolved_fail


def _remove_staging_dir(tmp_dir):
    """Removes an attempt's own staging subdirectory without following symlinks or junctions."""
    if tmp_dir is None:
        return
    p = Path(tmp_dir)
    if _is_link_or_junction(p):
        return
    try:
        entries = list(p.iterdir())
    except OSError:
        return
    for child in entries:
        if _is_link_or_junction(child):
            continue
        try:
            st = os.lstat(child)
        except OSError:
            continue
        if stat.S_ISREG(st.st_mode):
            try:
                child.unlink()
            except OSError:
                pass
    try:
        p.rmdir()
    except OSError:
        pass


def _clear_fail_logs(raw_fail_dir, out, package):
    """Validates raw_fail_dir and removes only the known .log artifacts without following links. Removes the
    directory itself only if it is empty and not a link/junction."""
    fail_dir = validate_fail_dir(raw_fail_dir, out, package)
    if not Path(raw_fail_dir).exists():
        return
    for _, local in ARTIFACTS:
        if not local.endswith(".log"):
            continue
        p = fail_dir / local
        if _is_link_or_junction(p):
            raise Failed(f"refusing to remove failure log {p}: it is a symlink or junction")
        try:
            st = os.lstat(p)
        except FileNotFoundError:
            continue
        if stat.S_ISREG(st.st_mode):
            p.unlink()
        else:
            raise Failed(f"refusing to remove failure log {p}: not a regular file")
    if not _is_link_or_junction(raw_fail_dir):
        try:
            Path(raw_fail_dir).rmdir()
        except OSError:
            pass


def build(package, dn2cpp, out, host=None, jobs=12, heap_mb=None, opt=None, extra=(), gc_time_slice_ms=None,
          fail_out=None, backend="dn2cpp", test_controls=False, verified_shader_cache_sha256=None, lto=None,
          physics3d=None, navmesh=None, app_ver="01.00"):
    """Builds the package into <out>/radical_vita_game.vpk with the dn2cpp checkout `dn2cpp`. Returns what it was built
    from: radical_sources, dn2cpp and dn2cpp_source (dn2cpp_fingerprint and what it was made of), backend, package
    (content digest), package_record (provenance.json SHA-256), title_id, heap_mb, opt, lto, physics3d, navmesh and
    gc_time_slice_ms. host is the build host's ssh destination (build_host: the local config's when None). Raises Failed."""
    if backend not in AOT_BACKENDS:
        raise Failed(f"unsupported AOT backend {backend!r}: the PS Vita builds with dn2cpp only")
    host = build_host(host)
    base = remote_base()
    package = Path(package).resolve()
    out = Path(out).resolve()
    if fail_out is not None:
        raw_fail_dir = Path(fail_out)
    elif out.parent == package:
        raw_fail_dir = package.parent / f"{out.name}-failed"
    else:
        raw_fail_dir = out.parent / f"{out.name}-failed"
    eff = settings(heap_mb, opt, gc_time_slice_ms, test_controls, lto=lto, physics3d=physics3d, navmesh=navmesh)
    if not re.fullmatch(r"[0-9]{2}\.[0-9]{2}", app_ver):
        raise Failed(f"invalid Vita APP_VER {app_ver!r}")
    for d in extra:
        if re.match(r"-DRADICAL_VITA_APP_VER[:=]", d):
            raise Failed("APP_VER comes from the port release tag")
        if not CMAKE_DEF.fullmatch(d):
            raise Failed(f"CMake option {d!r}: -DNAME=value only")
        if re.match(r"-DRADICAL_GC_(INCREMENTAL|TIME_SLICE_MS)[:=]", d):
            raise Failed(f"CMake option {d!r}: the GC mode is --gc-time-slice-ms (the pack's vita.gc_time_slice_ms)")
        if re.match(r"-DRADICAL_VITA_TEST_CONTROLS[:=]", d):
            raise Failed(f"CMake option {d!r}: test controls are the build's test_controls setting (--test-controls)")
        if re.match(r"-DRADICAL_VITA_LTO[:=]", d):
            raise Failed(f"CMake option {d!r}: LTO is the build's lto setting (--no-lto)")
        if re.match(r"-DRADICAL_PHYSICS3D[:=]", d):
            raise Failed(f"CMake option {d!r}: 3D physics is the build's physics3d setting (--physics3d / vita.physics3d)")
        if re.match(r"-DRADICAL_NAVMESH[:=]", d):
            raise Failed(f"CMake option {d!r}: NavMesh is the build's navmesh setting (--navmesh / vita.navmesh)")
    # Fast-fail local validation before waiting for the remote lock; re-read inside the lock so edits or a replaced
    # package during the wait are caught and built under the right title and provenance. Failure-log cleanup runs
    # only after taking remote_lock so a waiting attempt cannot erase an in-flight attempt's logs.
    title_id(package)
    package_files(package, backend=backend, verified_shader_cache_sha256=verified_shader_cache_sha256)
    dn2cpp_source(dn2cpp)
    dn2cpp_files(dn2cpp)
    fail_dir = validate_fail_dir(raw_fail_dir, out, package)
    suffix = "-dn2cpp"  # the build host's folders and locks of the dn2cpp builds, as before the libil2cpp track retired
    for _ in range(4):
        tid = title_id(package)
        slot = f"{tid}{suffix}"
        game = f"{base}/game/{slot}"
        label = f"radical.game-build={slot}"
        name = f"radical-game-build-{slot.lower()}-{secrets.token_hex(4)}"
        with remote_lock(host, f"game-{slot}") as lock:
            pkg_files, pkg_digest, pkg_rec_digest, cur_tid = package_snapshot(
                package, backend=backend, verified_shader_cache_sha256=verified_shader_cache_sha256
            )
            if cur_tid != tid:
                log(f"package title_id changed during lock wait ({tid} -> {cur_tid}); taking {cur_tid}'s lock")
                continue
            if lock is not None:
                lock.check_alive()
            _clear_fail_logs(raw_fail_dir, out, package)
            lock_check = lock_check_sh(lock)
            # Remove any container still running for an earlier holder of the lock (whose ssh was cut) and any
            # leftover per-build staging dirs before replacing src/ or pkg/, checking lock ownership before each
            # action. Avoid piping docker ps into xargs, which would mask docker ps failures.
            ssh(host, f"set -e; {lock_check}"
                      f"ids=$(docker ps -aq --filter label={shlex.quote(label)}); "
                      f"if [ -n \"$ids\" ]; then {lock_check}docker rm -f $ids >/dev/null; fi; "
                      f"{lock_check}rm -rf {shlex.quote(game)}/out-*",
                timeout=SSH_ORPHAN_TIMEOUT)
            # Checked again in the lock: the tree sent is the pinned dn2cpp, and the record names its source.
            dn_source = dn2cpp_source(dn2cpp)
            dn_list = dn2cpp_files(dn2cpp)
            _, d_content, dn_remote = publish_dn2cpp(host, dn_list)
            d_digest = dn2cpp_fingerprint(dn_source, d_content)
            if lock is not None:
                lock.check_alive()
            src_files = source_files()
            _, src_digest = send(host, src_files, f"{game}/src", lock=lock)
            send(host, pkg_files, f"{game}/pkg", pkg_digest, require_digest=True, lock=lock)

            build_id = lock.token if lock is not None else secrets.token_hex(12)
            stage_rel = f"out-{build_id}"
            stage_remote = f"{game}/{stage_rel}"
            container_owner = None
            if lock is not None:
                if lock.owner_path.startswith(base + "/"):
                    container_owner = "/w/" + lock.owner_path[len(base) + 1:]
                else:
                    container_owner = lock.owner_path
            c_lock_check = lock_check_sh(lock, container_owner)
            mq = shlex.quote(DIGEST_MARKER)
            c_inputs_check = (
                f"[ \"$(cat src/{mq} 2>/dev/null || true)\" = {shlex.quote(src_digest)} ] "
                f"|| {{ echo 'remote src changed' >&2; exit {LOCK_LOST_RC}; }}; "
                f"[ \"$(cat pkg/{mq} 2>/dev/null || true)\" = {shlex.quote(pkg_digest)} ] "
                f"|| {{ echo 'remote pkg changed' >&2; exit {LOCK_LOST_RC}; }}; "
            )

            defs = ["-DCMAKE_BUILD_TYPE=Release", f"-DRADICAL_VITA_GAME=/w/game/{slot}/pkg",
                    "-DRADICAL_AOT_BACKEND=dn2cpp", f"-DDN2CPP_ROOT=/w/{Path(dn_remote).name}",
                    f"-DRADICAL_VITA_HEAP_MB={eff['heap_mb']}", f"-DRADICAL_DN2CPP_OPT={eff['opt']}",
                    # Always given, so a build folder's cache can't carry one build's setting into the next.
                    f"-DRADICAL_VITA_APP_VER={app_ver}",
                    f"-DRADICAL_VITA_LTO={'ON' if eff['lto'] else 'OFF'}",
                    f"-DRADICAL_VITA_TEST_CONTROLS={'ON' if eff['test_controls'] else 'OFF'}",
                    f"-DRADICAL_PHYSICS3D={'ON' if eff['physics3d'] else 'OFF'}",
                    f"-DRADICAL_NAVMESH={'ON' if eff['navmesh'] else 'OFF'}"] + gc_defs(eff) + list(extra)
            cmake = " ".join(shlex.quote(d) for d in defs)
            stage_q = shlex.quote(f"/w/game/{slot}/{stage_rel}")
            bid_q = shlex.quote(build_id)
            pairs = " ".join(f"{shlex.quote(rmt)}:{shlex.quote(loc)}" for rmt, loc in ARTIFACTS)
            locals_sh = " ".join(shlex.quote(loc) for _, loc in ARTIFACTS)
            # A fresh CMake cache every time, so only the options given here count; Ninja still rebuilds only what
            # changed (a changed command line counts). Lock ownership and input markers are checked before clearing
            # or compiling, before and after copying artifacts into this build's unique staging dir, and each
            # staged artifact's SHA-256 is emitted on stdout so the download proves provenance to this build.
            script = f"""set -e
bid={bid_q}
stage=setup
trap 'rc=$?; if [ "$rc" -ne 0 ] && [ "$rc" -ne {LOCK_LOST_RC} ]; then printf "{BUILD_STAGE_PREFIX}%s %s\\n" "$bid" "$stage"; fi' EXIT
cd /w/game/{slot}
{c_lock_check}{c_inputs_check}
out_dir={stage_q}
rm -rf "$out_dir"
mkdir -p "$out_dir"
rm -f build/CMakeCache.txt build/radical_vita_game.vpk build/eboot.bin build/radical_vita_game build/size.txt \\
  build/radical_vita_game.map build.log cmake.log
stage=cmake
cmake -S src -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake {cmake} > cmake.log 2>&1 || {{
  {c_lock_check}cp -f cmake.log "$out_dir/cmake.log" 2>/dev/null || true
  if [ -f "$out_dir/cmake.log" ]; then
    printf '{ARTIFACT_SHA_PREFIX}%s cmake.log %s\\n' "$bid" "$(sha256sum "$out_dir/cmake.log" | awk '{{print $1}}')"
  fi
  tail -40 cmake.log
  exit 1
}}
eff_lto=$(sed -n 's/^RADICAL_VITA_LTO:BOOL=//p' build/CMakeCache.txt | head -n 1)
if [ "$eff_lto" = "ON" ] || [ "$eff_lto" = "OFF" ]; then
  printf '{BUILD_LTO_PREFIX}%s %s\\n' "$bid" "$eff_lto"
fi
{c_lock_check}{c_inputs_check}
stage=ninja
ninja -C build -k 0 -j{int(jobs)} > build.log 2>&1 || {{
  {c_lock_check}cp -f cmake.log "$out_dir/cmake.log" 2>/dev/null || true
  cp -f build.log "$out_dir/build.log" 2>/dev/null || true
  for f in build.log cmake.log; do
    if [ -f "$out_dir/$f" ]; then
      printf '{ARTIFACT_SHA_PREFIX}%s %s %s\\n' "$bid" "$f" "$(sha256sum "$out_dir/$f" | awk '{{print $1}}')"
    fi
  done
  grep -E "error|undefined reference|FAILED|multiple definition" build.log | head -120
  exit 1
}}
stage=package
arm-vita-eabi-size -A build/radical_vita_game > build/size.txt
{c_lock_check}{c_inputs_check}
for pair in {pairs}; do
  src_f=${{pair%%:*}}
  dst_f=${{pair#*:}}
  if [ -f "$src_f" ]; then
    cp -f "$src_f" "$out_dir/$dst_f"
  fi
done
[ -f "$out_dir/radical_vita_game.vpk" ]
{c_lock_check}{c_inputs_check}
for dst_f in {locals_sh}; do
  if [ -f "$out_dir/$dst_f" ]; then
    printf '{ARTIFACT_SHA_PREFIX}%s %s %s\\n' "$bid" "$dst_f" "$(sha256sum "$out_dir/$dst_f" | awk '{{print $1}}')"
  fi
done
echo "warnings: $(grep -c 'warning:' build.log || true)"
ls -la "$out_dir/radical_vita_game.vpk" build/eboot.bin
"""
            if lock is not None:
                lock.check_alive()
            subsys = "".join([", physics3d" if eff["physics3d"] else "", ", navmesh" if eff["navmesh"] else ""])
            heap_desc = f"{eff['heap_mb']} MiB" if eff["heap_mb"] > 0 else "auto"
            log(f"building {tid} on {host} ({IMAGE}; soft heap budget {heap_desc}, {eff['opt']}, "
                f"{'LTO' if eff['lto'] else 'no LTO'}, {gc_text(eff)}{subsys})")
            t = time.time()
            r = None
            tmp_out = None
            dest_dir = None
            dest_existed = False
            fetched = []
            dl_errors = []
            failed_stage = None
            timed_out = False
            try:
                docker_inner = (
                    f"docker run --rm --name {shlex.quote(name)} --label {shlex.quote(label)} "
                    f"-v {shlex.quote(base)}:/w {IMAGE} bash -c {shlex.quote(script)}"
                )
                docker_cmd = _remote_build_wrapper(docker_inner, name, build_id)
                r = ssh_run(host, docker_cmd, capture="stdout", timeout=SSH_BUILD_TIMEOUT)
                raw_out = getattr(r, "stdout", b"") or b""
                if isinstance(raw_out, bytes):
                    raw_out = raw_out.decode("utf-8", "replace")
                expected_hashes, visible_lines, failed_stage, parsed_timed_out = parse_build_output(raw_out, build_id)
                effective_lto = parse_effective_lto(raw_out, build_id, default=eff["lto"])
                if visible_lines:
                    log("\n".join(visible_lines))
                if effective_lto != eff["lto"]:
                    log(f"note: CMake effective RADICAL_VITA_LTO={'ON' if effective_lto else 'OFF'} "
                        f"(requested {'ON' if eff['lto'] else 'OFF'})")
                if lock is not None:
                    lock.check_alive()
                if r.returncode == LOCK_LOST_RC:
                    raise Failed(f"remote lock ownership lost during build on {host}")
                verify_remote_lock(host, lock)

                if r.returncode == 0:
                    if "radical_vita_game.vpk" not in expected_hashes:
                        raise Failed(f"the build on {host} reported no VPK checksum")
                    want_files = [local for _, local in ARTIFACTS if local in expected_hashes]
                else:
                    timed_out = parsed_timed_out or (r.returncode == 124)
                    if failed_stage is None:
                        if "build.log" in expected_hashes:
                            failed_stage = "ninja"
                        elif "cmake.log" in expected_hashes:
                            failed_stage = "cmake"
                    want_files = [local for _, local in ARTIFACTS if local.endswith(".log") and local in expected_hashes]

                if want_files:
                    try:
                        size_map = {}
                        try:
                            sz_cmd = (
                                f"for f in {' '.join(shlex.quote(local) for local in want_files)}; do "
                                f"p={shlex.quote(stage_remote)}/\"$f\"; "
                                f"[ -f \"$p\" ] && printf '%s %s\\n' \"$f\" \"$(wc -c < \"$p\" | tr -d '[:space:]')\"; "
                                f"done"
                            )
                            sz_out = ssh(host, sz_cmd, check=False, timeout=SSH_SHORT_TIMEOUT)
                            for line in sz_out.splitlines():
                                parts = line.split()
                                if len(parts) == 2 and parts[1].isdigit():
                                    size_map[parts[0]] = int(parts[1])
                        except Failed:
                            pass
                        if r.returncode == 0:
                            dest_dir = out
                        else:
                            fail_dir = validate_fail_dir(raw_fail_dir, out, package)
                            dest_dir = fail_dir
                        dest_existed = dest_dir.exists()
                        dest_dir.mkdir(parents=True, exist_ok=True)
                        tmp_out = dest_dir / f".fetch-{secrets.token_hex(6)}"
                        tmp_out.mkdir()
                        for local in want_files:
                            dst = tmp_out / local
                            dl_timeout = transfer_timeout(size_map[local]) if local in size_map else SSH_TRANSFER_TIMEOUT
                            try:
                                scp_r = scp(host, f"{stage_remote}/{local}", dst, timeout=dl_timeout)
                            except Failed as e:
                                if r.returncode == 0:
                                    raise
                                dl_errors.append(f"{local}: {e}")
                                continue
                            if scp_r.returncode != 0 or not dst.is_file():
                                err = (getattr(scp_r, "stderr", None) or b"").decode("utf-8", "replace").strip()
                                detail = f"exit {scp_r.returncode}" if scp_r.returncode != 0 else "file not written"
                                if err:
                                    detail += f": {err}"
                                msg = f"failed to download {local} from {host}:{stage_remote} ({detail})"
                                if r.returncode == 0:
                                    raise Failed(msg)
                                dl_errors.append(msg)
                                continue
                            got_sha = sha256(dst)
                            if got_sha != expected_hashes[local]:
                                msg = (f"downloaded {local} SHA-256 {got_sha} does not match this build's "
                                       f"{expected_hashes[local]}")
                                if r.returncode == 0:
                                    raise Failed(msg)
                                dl_errors.append(msg)
                                continue
                            fetched.append(local)
                        if r.returncode == 0 or fetched:
                            verify_remote_lock(host, lock)
                            if r.returncode != 0:
                                validate_fail_dir(raw_fail_dir, out, package)
                                for local in fetched:
                                    if _is_link_or_junction(dest_dir / local):
                                        raise Failed(f"refusing to overwrite failure log {dest_dir / local}: "
                                                     f"it is a symlink or junction")
                            for local in fetched:
                                os.replace(tmp_out / local, dest_dir / local)
                        if r.returncode == 0:
                            for _, local in ARTIFACTS:
                                if local not in fetched and (out / local).exists():
                                    (out / local).unlink()
                    except Failed as e:
                        if r.returncode == 0:
                            raise
                        dl_errors.append(str(e))
                        fetched.clear()
            finally:
                _remove_staging_dir(tmp_out)
                if dest_dir is not None and not dest_existed and not _is_link_or_junction(dest_dir) and dest_dir.is_dir():
                    try:
                        dest_dir.rmdir()
                    except OSError:
                        pass
                if r is None or r.returncode != 0:
                    try:
                        ssh_run(host, f"timeout -k 5 20 docker rm -f {shlex.quote(name)} >/dev/null 2>&1 || true",
                                timeout=SSH_CLEANUP_TIMEOUT)
                    except Exception:
                        pass
                try:
                    ssh_run(host, f"rm -rf {shlex.quote(stage_remote)} >/dev/null 2>&1 || true",
                            timeout=SSH_CLEANUP_TIMEOUT)
                except Exception:
                    pass
        if r.returncode != 0:
            log(f"  {time.time() - t:.0f} s; fetched {', '.join(fetched) or 'nothing'} into {fail_dir}")
            stage_note = f" at {failed_stage}" if failed_stage else ""
            if timed_out:
                prefix = f"build exceeded the 2 h limit on {host}{stage_note} (exit {r.returncode})"
            else:
                prefix = f"the build on {host} failed{stage_note} (exit {r.returncode})"
            parts = [prefix]
            if "build.log" in fetched and (fail_dir / "build.log").is_file():
                parts.append(f"see {fail_dir / 'build.log'}")
            elif fetched and (fail_dir / fetched[0]).is_file():
                parts.append(f"see {fail_dir / fetched[0]}")
            elif not dl_errors:
                parts.append("no build log was produced")
            if dl_errors:
                parts.append(f"failed to fetch failure logs: {'; '.join(dl_errors)}")
            raise Failed("; ".join(parts))
        log(f"  {time.time() - t:.0f} s; fetched {', '.join(fetched) or 'nothing'} into {out}")
        if not (out / "radical_vita_game.vpk").is_file():
            raise Failed(f"no VPK came back from {host}")
        return {"radical_sources": src_digest, "backend": backend, "package": pkg_digest,
                "package_record": pkg_rec_digest, "title_id": tid, **eff, "lto": effective_lto,
                "dn2cpp": d_digest, "dn2cpp_source": {**dn_source, "files": d_content}}
    raise Failed("package title_id kept changing while waiting for the lock")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--package", required=True)
    ap.add_argument("--backend", choices=AOT_BACKENDS, default="dn2cpp", help="AOT runtime backend (dn2cpp, the only one)")
    ap.add_argument("--dn2cpp", required=True, help="dn2cpp checkout root (the pinned base + Radical's patch)")
    ap.add_argument("--out", required=True)
    ap.add_argument("--host", help="the build host (an ssh destination); default: the local config's vita_host.ssh")
    ap.add_argument("--jobs", type=int, default=12)
    ap.add_argument("--heap-mb", type=int,
                    help="optional soft C heap ceiling for speculative work in MiB (0 = automatic, reserve-driven; default 0)")
    ap.add_argument("--opt")
    ap.add_argument("--gc-time-slice-ms", type=int, help="incremental GC time slice; 0: the GC stops the world (default 3)")
    ap.add_argument("--test-controls", action="store_true",
                    help="a test build: the host honours run.txt's TEST-ONLY controls (never for a player's VPK)")
    ap.add_argument("--no-lto", action="store_false", dest="lto", default=True,
                    help="disable engine-only LTO (-DRADICAL_VITA_LTO=OFF)")
    ap.add_argument("--physics3d", action="store_true", default=False,
                    help="enable 3D physics / PhysX (-DRADICAL_PHYSICS3D=ON)")
    ap.add_argument("--navmesh", action="store_true", default=False,
                    help="enable NavMesh / Detour (-DRADICAL_NAVMESH=ON)")
    ap.add_argument("cmake", nargs="*", help="more -DNAME=value options for CMake")
    a = ap.parse_args()
    try:
        build(a.package, a.dn2cpp, a.out, a.host, a.jobs, a.heap_mb, a.opt, a.cmake, a.gc_time_slice_ms,
              backend=a.backend, test_controls=a.test_controls, lto=a.lto,
              physics3d=a.physics3d, navmesh=a.navmesh, app_ver=app_version(port_version(a.package)))
    except Failed as e:
        sys.exit(str(e))


if __name__ == "__main__":
    main()
