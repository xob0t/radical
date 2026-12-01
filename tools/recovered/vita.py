"""Builds a game package for the PS Vita into a VPK, on the build host (green) in the open vitasdk image.

    python -I tools/recovered/vita.py --package <dir> --unity <Editor/Data> --out <dir> [--jobs N] [--heap-mb N]
                                      [--opt -O2] [--gc-time-slice-ms 3] [--host green] [-DNAME=value ...]

The package is the folder tools/recovered/build.py's armv7 package stage writes (docs/vita-game.md): cpp/ (il2cpp.exe's
C++), il2cpp_data/ (the metadata and the class libraries' resources) and radical-game.txt (the host's configuration).
build.py's vpk stage runs this; it can also be run on its own.

What goes to the build host, under /opt/vita3k/radical (outside any repository), each only when its content changed:
- Radical's build sources (CMakeLists.txt, runtime/, hosts/vita/, il2cpp-vita/: tracked files and untracked ones that
  aren't ignored), to game/<title>/src;
- Unity's libil2cpp and the parts of external/ it needs, from the local Unity extraction, read-only, to
  unity-il2cpp-<digest>. The digest is the SHA-256 of their names and contents, the value the vpk stage's provenance
  records, so another Unity build or a changed file gets its own copy. A copy is unpacked into a folder of its own and
  renamed into place in one step, so a build never sees half of one;
- exactly the files the package's provenance record (the package stage's) lists, each checked by SHA-256, to
  game/<title>/pkg. A package folder that holds any other file is refused.
Each tree replaces the one before it whole, and each file in it that changed gets the time of the sync (retime.py), so
Ninja rebuilds what it feeds.

Two builds of one title would share those folders and the build folder, so a build holds the title's lock on the
build host (flock on /opt/vita3k/radical/locks/game-<title>.lock) from the first copy to the last download, and a
second build waits for it. Each build's container has a name of its own, and a container an earlier holder of the
lock left running is removed.

It then configures Radical with vitasdk's toolchain and RADICAL_VITA_GAME (hosts/vita/game.cmake) from a fresh CMake
cache, with every setting given (the heap, the optimization flags and the GC mode, defaults included), so nothing an
earlier build set carries over. It builds with Ninja in the vitasdk/vitasdk image, and copies back the VPK, the link map, the section
sizes and the build log to --out. The unstripped ELF stays on the build host, at game/<title>/build/radical_vita_game,
for gdb. Nothing from Sony's SDK is used.
"""

import argparse
import base64
import hashlib
import io
import json
import os
import queue
import re
import secrets
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
from contextlib import contextmanager
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
REMOTE = "/opt/vita3k/radical"
IMAGE = "vitasdk/vitasdk"
UNITY_PARTS = ("libil2cpp", "external/bdwgc", "external/baselib", "external/xxHash", "external/zlib", "external/google")
PACKAGE_PARTS = ("cpp", "il2cpp_data", "radical-game.txt")
# Only what CMake configures and compiles for a Vita game VPK (CMakeLists.txt -> hosts/vita/game.cmake ->
# il2cpp-vita/il2cpp.cmake + runtime/*), so editing docs/, tools/, tests/ or hosts/pc/ does not invalidate the build.
SOURCE_PATHS = ("CMakeLists.txt", "runtime", "hosts/vita", "il2cpp-vita")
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
# The defaults of hosts/vita/game.cmake (RADICAL_VITA_HEAP_MB) and il2cpp-vita/il2cpp.cmake (RADICAL_OPT). Every build
# passes its values, defaults too.
DEFAULT_HEAP_MB = 192
DEFAULT_OPT = "-O2"
# The GC: Boehm's incremental mode with IL2CPP's write barriers and this time slice in ms, or 0 for collections that
# stop the world for the whole mark (RADICAL_GC_INCREMENTAL, RADICAL_GC_TIME_SLICE_MS). 3 is Unity's default and what
# the PC target builds with; a game pack's vita.gc_time_slice_ms says what the game shipped with (docs/game-pack.md).
DEFAULT_GC_TIME_SLICE_MS = 3
OPT = re.compile(r"-[A-Za-z0-9_=.,+-]+( -[A-Za-z0-9_=.,+-]+)*")
CMAKE_DEF = re.compile(r"-D[A-Za-z_][A-Za-z0-9_]*(:[A-Z]+)?=[A-Za-z0-9_=.,:/+-]*")
LOCK_WAIT = 3600
LOCK_LOST_RC = 42
LOCK_BUSY_RC = 75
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


def log(msg):
    print(msg, flush=True)


def transfer_timeout(nbytes):
    """Transfer deadline in seconds: a floor plus payload size at a conservative 64 KiB/s rate."""
    return max(SSH_TRANSFER_FLOOR, int(SSH_TRANSFER_FLOOR + max(0, int(nbytes)) / SSH_TRANSFER_RATE))


def _kill_tree(proc):
    """Terminates proc and all of its descendants so grandchildren (such as ssh.exe spawned by scp.exe on Windows)
    cannot outlive a timeout or keep handles open."""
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
        proc = subprocess.Popen(cmd, **popen_kw)
        try:
            proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            _kill_tree(proc)
            try:
                proc.wait(timeout=5)
            except (subprocess.TimeoutExpired, OSError):
                pass
            raise Failed(f"{desc}: timed out after {timeout} s")
        except BaseException:
            _kill_tree(proc)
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


@contextmanager
def local_lock(path, wait=LOCK_WAIT):
    """Holds an exclusive OS-enforced lock on `path` while the block runs. The OS releases the lock automatically if
    this process crashes or is killed. Never deletes the lock file."""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(path), os.O_RDWR | os.O_CREAT, 0o600)
    acquired = False
    t0 = time.monotonic()
    deadline = t0 + max(0.0, float(wait))
    logged_wait = False
    try:
        while True:
            try:
                if os.name == "nt":
                    import msvcrt
                    os.lseek(fd, 0, os.SEEK_SET)
                    msvcrt.locking(fd, msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                acquired = True
                break
            except OSError:
                now = time.monotonic()
                if now >= deadline:
                    raise Failed(f"local lock {path} stayed held for {wait} s (another vpk build using this work directory)")
                if not logged_wait and now - t0 >= 1.0:
                    log(f"waiting for local lock {path}")
                    logged_wait = True
                time.sleep(min(0.05, max(0.0, deadline - now)))
        yield path
    finally:
        if acquired:
            try:
                if os.name == "nt":
                    import msvcrt
                    os.lseek(fd, 0, os.SEEK_SET)
                    msvcrt.locking(fd, msvcrt.LK_UNLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(fd, fcntl.LOCK_UN)
            except OSError:
                pass
        try:
            os.close(fd)
        except OSError:
            pass


def recover_vpk_dir(target, search_dirs=None):
    """Recovers from an earlier crashed vpk swap under the local lock: if `target` is missing and a `.{name}.old-*`
    backup exists, restores the best backup to `target`; deletes any stale `.{name}.old-*` and `.{name}.stage-*`
    directories across `search_dirs`."""
    target = Path(target)
    if search_dirs is None:
        dirs = [target.parent]
    else:
        dirs = []
        seen = set()
        for d in search_dirs:
            dp = Path(d)
            key = os.path.normcase(str(dp.resolve())) if dp.exists() else os.path.normcase(str(dp))
            if key not in seen:
                seen.add(key)
                dirs.append(dp)
    old_prefix = f".{target.name}.old-"
    stage_prefix = f".{target.name}.stage-"
    old_dirs = []
    stage_dirs = []
    for d in dirs:
        if not d.is_dir():
            continue
        for entry in d.iterdir():
            if entry.name.startswith(old_prefix):
                old_dirs.append(entry)
            elif entry.name.startswith(stage_prefix):
                stage_dirs.append(entry)
    if not target.exists() and old_dirs:
        def _rank(p):
            has_vpk = (p / "radical_vita_game.vpk").is_file()
            has_prov = (p / PROVENANCE).is_file()
            try:
                mtime = p.stat().st_mtime
            except OSError:
                mtime = 0.0
            return (1 if (has_vpk and has_prov) else (0.5 if has_vpk else 0), mtime)
        old_dirs.sort(key=_rank, reverse=True)
        best = old_dirs[0]
        target.parent.mkdir(parents=True, exist_ok=True)
        try:
            os.replace(best, target)
        except OSError as e:
            raise Failed(f"failed to restore previous {target} from {best}: {e}; "
                         f"move {best} back to {target} manually before retrying") from e
        log(f"vpk: recovered previous {target} from {best}")
        old_dirs = old_dirs[1:]
    for od in old_dirs:
        try:
            if od.is_dir() and not od.is_symlink():
                shutil.rmtree(od)
            elif od.exists() or od.is_symlink():
                od.unlink()
        except OSError as e:
            raise Failed(f"failed to remove stale backup {od}: {e}") from e
    for sd in stage_dirs:
        try:
            if sd.is_dir() and not sd.is_symlink():
                shutil.rmtree(sd)
            elif sd.exists() or sd.is_symlink():
                sd.unlink()
        except OSError as e:
            raise Failed(f"failed to remove stale staging directory {sd}: {e}") from e


def swap_dir(staging, target, backup_parent=None):
    """Replaces a pipeline-owned target directory with `staging` as one unit. If target exists, moves it aside to a
    backup under `backup_parent` (default: target.parent) first and restores it if moving staging into place fails.
    Never swallows a rollback failure: reports both errors and the backup path for recovery."""
    staging = Path(staging)
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    bparent = target.parent if backup_parent is None else Path(backup_parent)
    bparent.mkdir(parents=True, exist_ok=True)
    backup = None
    if target.exists():
        backup = bparent / f".{target.name}.old-{secrets.token_hex(6)}"
        os.replace(target, backup)
    try:
        os.replace(staging, target)
    except BaseException as swap_err:
        if backup is not None and backup.exists() and not target.exists():
            try:
                os.replace(backup, target)
            except OSError as rb_err:
                raise Failed(
                    f"failed to replace {target} with {staging} ({swap_err}), AND rollback of the previous build "
                    f"from {backup} failed ({rb_err}); your previous build is still at {backup} — re-run the vpk "
                    f"stage to recover it automatically or move {backup} back to {target}"
                ) from swap_err
        raise
    if backup is not None and backup.exists():
        shutil.rmtree(backup, ignore_errors=True)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def settings(heap_mb=None, opt=None, gc_time_slice_ms=None):
    """The build's effective settings, with the defaults filled in."""
    heap = DEFAULT_HEAP_MB if heap_mb is None else int(heap_mb)
    if not 16 <= heap <= 400:
        raise Failed(f"--heap-mb {heap}: between 16 and 400")
    opt = DEFAULT_OPT if opt is None else opt
    if not OPT.fullmatch(opt):
        raise Failed(f"--opt {opt!r}: compiler options, each - and letters, digits or _=.,+-")
    gc = DEFAULT_GC_TIME_SLICE_MS if gc_time_slice_ms is None else gc_time_slice_ms
    if isinstance(gc, bool) or not isinstance(gc, int) or not 0 <= gc <= 100:
        raise Failed(f"--gc-time-slice-ms {gc!r}: a whole number of ms from 0 (no incremental GC) to 100")
    return {"heap_mb": heap, "opt": opt, "gc_time_slice_ms": gc}


def gc_defs(eff):
    """The GC's CMake settings, both always given."""
    ms = eff["gc_time_slice_ms"]
    return [f"-DRADICAL_GC_INCREMENTAL={'ON' if ms else 'OFF'}", f"-DRADICAL_GC_TIME_SLICE_MS={ms or 3}"]


def gc_text(eff):
    ms = eff["gc_time_slice_ms"]
    return f"incremental GC, {ms} ms slices" if ms else "GC stops the world"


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


def package_files(package, ignore=()):
    """The package's files that go to the build host: exactly those its provenance record (the package stage's) lists
    under PACKAGE_PARTS, each a regular file inside the package with the recorded SHA-256. Any other file in the
    package (but the record itself, the vpk stage's vpk/, and any explicit top-level staging dir in `ignore`) is
    refused: it is not the stage's output. Returns ([(path, name)], a digest of their names and hashes)."""
    package = Path(package).resolve()
    ignore_names = {"vpk"}
    for ig in ignore:
        ig_p = Path(ig).resolve()
        if ig_p.parent == package:
            ignore_names.add(ig_p.name)
    try:
        rec = json.loads((package / PROVENANCE).read_text(encoding="utf-8"))
    except (OSError, ValueError) as e:
        raise Failed(f"{package} has no readable provenance record ({PROVENANCE}): {e}")
    if not isinstance(rec, dict) or rec.get("stage") != "package" or not isinstance(rec.get("outputs"), dict):
        raise Failed(f"{package / PROVENANCE} is not the package stage's record")
    listed = rec["outputs"]
    out, h = [], hashlib.sha256()
    for rel in sorted(listed):
        if not isinstance(rel, str) or rel.startswith("/") or "\\" in rel or ":" in rel or ".." in rel.split("/"):
            raise Failed(f"{package / PROVENANCE}: bad output name {rel!r}")
        f = package / rel
        try:
            r = f.resolve(strict=True)
        except OSError:
            raise Failed(f"{f} is gone; run the package stage again")
        if package not in r.parents or not stat.S_ISREG(os.lstat(f).st_mode):
            raise Failed(f"{f} is not a regular file inside {package}")
        if rel == "radical-game.txt" or rel.split("/", 1)[0] in ("cpp", "il2cpp_data"):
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
    for d, dirs, files in os.walk(package):
        rel_d = Path(d).relative_to(package).as_posix()
        if rel_d == ".":
            dirs[:] = [n for n in dirs if n not in ignore_names]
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


def unity_files(unity):
    """Unity's libil2cpp and the parts of external/ the build needs, from the extracted editor's Editor/Data."""
    il2cpp_dir = Path(unity) / "il2cpp"
    if not (il2cpp_dir / "libil2cpp" / "il2cpp-api.h").is_file():
        raise Failed(f"no libil2cpp in {il2cpp_dir} (--unity is the extracted editor's Editor/Data)")
    return files_of(il2cpp_dir, UNITY_PARTS)


def unity_digest(unity):
    """content_digest of unity_files: it names the copy on the build host, and the vpk stage records it."""
    return content_digest(unity_files(unity))


def retime_script():
    """Loads retime.py on demand (after acquiring the build lock, not at import time)."""
    return (HERE / "retime.py").read_text(encoding="utf-8")


def package_snapshot(package):
    """Reads and validates a package consistently: returns (files, content_digest, record_digest, title_id).
    Raises Failed if the provenance record or files change while being read."""
    package = Path(package).resolve()
    rec_path = package / PROVENANCE
    try:
        rec_before = sha256(rec_path)
    except OSError as e:
        raise Failed(f"{package} has no readable provenance record ({PROVENANCE}): {e}")
    files, digest = package_files(package)
    tid = title_id(package)
    try:
        rec_after = sha256(rec_path)
    except OSError as e:
        raise Failed(f"{rec_path} disappeared while reading the package: {e}")
    if rec_before != rec_after:
        raise Failed(f"{rec_path} changed while reading the package; run the vpk stage again")
    return files, digest, rec_after, tid


class _Lock:
    """Handle for a remote flock session (optionally backed by a synchronous command channel running inside flock)."""

    def __init__(self, owner_path, token, proc, lock_path=None, held_path=None, host="green", _reader_q=None):
        self.owner_path = owner_path
        if lock_path is not None:
            self.lock_path = lock_path
        elif owner_path.endswith(".owner"):
            self.lock_path = owner_path[:-len(".owner")] + ".lock"
        else:
            self.lock_path = None
        if held_path is not None:
            self.held_path = held_path
        elif owner_path.endswith(".owner"):
            self.held_path = owner_path[:-len(".owner")] + ".held"
        elif self.lock_path and self.lock_path.endswith(".lock"):
            self.held_path = self.lock_path[:-len(".lock")] + ".held"
        else:
            self.held_path = None
        self.token = token
        self.proc = proc
        self.host = host
        self._reader_q = _reader_q
        self._seq = 0
        self._closed = False

    @property
    def has_channel(self):
        return (not self._closed and self._reader_q is not None and self.proc is not None
                and self.proc.stdin is not None)

    def check_alive(self):
        if self._closed or (self.proc is not None and self.proc.poll() is not None):
            self._closed = True
            raise Failed("remote lock ssh session ended unexpectedly")

    def _read_line(self, deadline, desc, timeout):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            self._closed = True
            _kill_tree(self.proc)
            raise Failed(f"{desc}: timed out after {timeout} s")
        try:
            line = self._reader_q.get(timeout=remaining)
        except queue.Empty:
            self._closed = True
            _kill_tree(self.proc)
            raise Failed(f"{desc}: timed out after {timeout} s")
        if line is None:
            self._closed = True
            raise Failed("remote lock ssh session ended unexpectedly")
        return line

    def run(self, command, capture=True, timeout=SSH_SHORT_TIMEOUT):
        """Runs a shell command synchronously inside the remote flock-holding process through the lock ssh channel."""
        self.check_alive()
        if not self.has_channel:
            raise Failed("remote lock session has no active command channel")
        self._seq += 1
        seq = self._seq
        mode = "stdout" if capture == "stdout" else "all"
        b64 = base64.b64encode(command.encode("utf-8")).decode("ascii")
        short = f"{command[:120]}{' ...' if len(command) > 120 else ''}"
        desc = f"ssh {self.host} (lock): {short}"
        try:
            self.proc.stdin.write(f"RUN {seq} {mode} {b64}\n".encode("ascii"))
            self.proc.stdin.flush()
        except OSError:
            self._closed = True
            raise Failed("remote lock ssh session ended unexpectedly")
        done_prefix = f"__RADICAL_DONE_{self.token}__ {seq} ".encode("ascii")
        err_prefix = f"__RADICAL_ERR_{self.token}__ {seq} ".encode("ascii")
        deadline = time.monotonic() + (timeout if timeout is not None else 10**9)
        out_chunks = []
        err_bytes = b"" if mode == "all" else None
        while True:
            line = self._read_line(deadline, desc, timeout)
            if mode == "all" and line.startswith(err_prefix):
                raw_b64 = line[len(err_prefix):].strip()
                err_bytes = base64.b64decode(raw_b64) if raw_b64 else b""
                continue
            if line.startswith(done_prefix):
                try:
                    rc = int(line[len(done_prefix):].strip())
                except ValueError:
                    self._closed = True
                    raise Failed(f"{desc}: malformed lock channel status")
                break
            out_chunks.append(line)
        out_bytes = b"".join(out_chunks)
        # Strip the single framing newline printed immediately before the sentinel.
        if out_bytes.endswith(b"\r\n"):
            out_bytes = out_bytes[:-2]
        elif out_bytes.endswith(b"\n"):
            out_bytes = out_bytes[:-1]
        return subprocess.CompletedProcess(["lock-channel", command], rc, out_bytes, err_bytes)

    def ssh(self, command, capture=True, check=True, timeout=SSH_SHORT_TIMEOUT):
        r = self.run(command, capture=capture, timeout=timeout)
        if check and r.returncode != 0:
            if r.returncode == LOCK_LOST_RC:
                raise Failed("remote lock ownership lost")
            err = (r.stderr or b"").decode("utf-8", "replace").strip()
            raise Failed(f"ssh {self.host}: exit {r.returncode}: {command[:120]}{' ...' if len(command) > 120 else ''}"
                         + (f"\n{err}" if err else ""))
        return (r.stdout or b"").decode("utf-8", "replace") if capture else ""

    def verify(self, timeout=SSH_SHORT_TIMEOUT):
        """Verifies through the lock command channel that this exact flock-holding process is alive and owns .owner."""
        self.check_alive()
        if not self.has_channel:
            raise Failed("remote lock session has no active command channel")
        self._seq += 1
        seq = self._seq
        try:
            self.proc.stdin.write(f"PING {seq}\n".encode("ascii"))
            self.proc.stdin.flush()
        except OSError:
            self._closed = True
            raise Failed("remote lock ssh session ended unexpectedly")
        done_prefix = f"__RADICAL_DONE_{self.token}__ {seq} ".encode("ascii")
        deadline = time.monotonic() + timeout
        while True:
            line = self._read_line(deadline, f"ssh {self.host} (lock ping)", timeout)
            if line.startswith(done_prefix):
                try:
                    rc = int(line[len(done_prefix):].strip())
                except ValueError:
                    self._closed = True
                    raise Failed("remote lock ownership lost")
                if rc != 0:
                    raise Failed("remote lock ownership lost")
                return

    def close(self):
        if self.proc is None:
            self._closed = True
            return
        if not self._closed and self.proc.stdin is not None:
            try:
                self.proc.stdin.write(b"QUIT\n")
                self.proc.stdin.flush()
            except OSError:
                pass
        self._closed = True
        if self.proc.stdin is not None:
            try:
                self.proc.stdin.close()
            except OSError:
                pass
        try:
            self.proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            _kill_tree(self.proc)
            try:
                self.proc.wait(timeout=5)
            except (subprocess.TimeoutExpired, OSError):
                pass


def lock_check_sh(lock, owner_path=None, lock_path=None, held_path=None):
    """Linearizable shell check (owner -> held flock -> owner) that aborts with LOCK_LOST_RC if this lock is no
    longer held. Because remote_lock writes .owner BEFORE acquiring .held (while holding outer .lock), a stale
    .owner token can never pass once the previous holder releases .held."""
    if lock is None:
        return ""
    path = lock.owner_path if owner_path is None else owner_path
    hpath = held_path if held_path is not None else (lock.held_path or (lock.lock_path if lock_path is None else lock_path))
    oq = shlex.quote(path)
    tq = shlex.quote(lock.token)
    owner_eq = f'[ "$(cat {oq} 2>/dev/null || true)" = {tq} ]'
    if hpath:
        hq = shlex.quote(hpath)
        held_check = (f"( rc=0; [ -f {hq} ] && flock -E {LOCK_BUSY_RC} -n {hq} true || rc=$?; "
                      f"[ \"$rc\" -eq {LOCK_BUSY_RC} ] )")
        return f"{owner_eq} && {held_check} && {owner_eq} || {{ echo 'lock ownership lost' >&2; exit {LOCK_LOST_RC}; }}; "
    return f"{owner_eq} || {{ echo 'lock ownership lost' >&2; exit {LOCK_LOST_RC}; }}; "


def verify_remote_lock(host, lock):
    """Verifies lock ownership: through the flock-holding command channel when active, or via ssh probe for
    channel-less test doubles."""
    if lock is None:
        return
    lock.check_alive()
    if lock.has_channel:
        lock.verify()
        return
    got = ssh(host, f"set -e; {lock_check_sh(lock)}cat {shlex.quote(lock.owner_path)} 2>/dev/null || true").strip()
    if got != lock.token:
        raise Failed("remote lock ownership lost")


def _lock_run(host, lock, command, capture=True, timeout=SSH_SHORT_TIMEOUT):
    if lock is not None:
        lock.check_alive()
        if lock.has_channel:
            return lock.run(command, capture=capture, timeout=timeout)
        return ssh_run(host, f"set -e; {lock_check_sh(lock)}{command}", capture=capture, timeout=timeout)
    return ssh_run(host, command, capture=capture, timeout=timeout)


def _lock_ssh(host, lock, command, capture=True, check=True, timeout=SSH_SHORT_TIMEOUT):
    if lock is not None:
        lock.check_alive()
        if lock.has_channel:
            return lock.ssh(command, capture=capture, check=check, timeout=timeout)
        return ssh(host, f"set -e; {lock_check_sh(lock)}{command}", capture=capture, check=check, timeout=timeout)
    return ssh(host, command, capture=capture, check=check, timeout=timeout)


def parse_artifact_hashes(stdout, build_id):
    """Parses RADICAL_ARTIFACT_SHA256 <build_id> <name> <sha256> lines from the container build's stdout.
    Returns ({local_name: sha256}, visible_lines)."""
    hashes = {}
    visible = []
    allowed = {local for _, local in ARTIFACTS}
    for line in (stdout or "").splitlines():
        if line.startswith(ARTIFACT_SHA_PREFIX):
            parts = line.split()
            if len(parts) == 4 and parts[1] == build_id and parts[2] in allowed and SHA256_HEX.fullmatch(parts[3]):
                hashes[parts[2]] = parts[3]
                continue
        visible.append(line)
    return hashes, visible


def _remote_lock_command(lock_path, owner_path, held_path, token, wait):
    """Builds the remote shell command for remote_lock:
    1. Acquires outer flock on <lock_path> (serializing all builders).
    2. While <held_path> is STILL UNLOCKED, atomically writes <token> to <owner_path>, so no probe can ever see
       <held_path> locked while <owner_path> still holds an earlier builder's stale token.
    3. Acquires inner flock on <held_path> and runs a synchronous command loop (PING / RUN / QUIT) so every
       mutation of shared remote state runs strictly inside the process holding the flock."""
    loop = (
        'tok="$1"; own="$2"; cmdf=""; errf=""; '
        'cleanup() { '
        '[ -n "$cmdf" ] && rm -f "$cmdf"; '
        '[ -n "$errf" ] && rm -f "$errf"; '
        '[ "$(cat "$own" 2>/dev/null || true)" = "$tok" ] && rm -f "$own"; '
        'true; }; '
        'trap cleanup EXIT; '
        'trap \'cleanup; trap - EXIT; exit 1\' HUP INT TERM; '
        'printf "LOCKED %s\\n" "$tok"; '
        'while IFS= read -r hdr; do '
        'case "$hdr" in '
        'QUIT) break ;; '
        'PING\\ *) '
        'seq=${hdr#PING }; '
        'cur=$(cat "$own" 2>/dev/null || true); '
        'if [ "$cur" = "$tok" ]; then '
        'printf "__RADICAL_DONE_%s__ %s 0\\n" "$tok" "$seq"; '
        'else '
        f'printf "__RADICAL_DONE_%s__ %s {LOCK_LOST_RC}\\n" "$tok" "$seq"; '
        'fi ;; '
        'RUN\\ *) '
        'rest=${hdr#RUN }; '
        'seq=${rest%% *}; rest=${rest#* }; '
        'mode=${rest%% *}; b64=${rest#* }; '
        'cmdf=$(mktemp); errf=$(mktemp); '
        'printf "%s" "$b64" | base64 -d > "$cmdf"; '
        'rc=0; '
        'if [ "$mode" = "stdout" ]; then '
        'sh "$cmdf" </dev/null || rc=$?; '
        'rm -f "$cmdf" "$errf"; cmdf=""; errf=""; '
        'printf "\\n__RADICAL_DONE_%s__ %s %d\\n" "$tok" "$seq" "$rc"; '
        'else '
        'sh "$cmdf" </dev/null 2>"$errf" || rc=$?; '
        'eb64=$(base64 < "$errf" | tr -d "\\r\\n"); '
        'rm -f "$cmdf" "$errf"; cmdf=""; errf=""; '
        'printf "\\n__RADICAL_ERR_%s__ %s %s\\n" "$tok" "$seq" "$eb64"; '
        'printf "__RADICAL_DONE_%s__ %s %d\\n" "$tok" "$seq" "$rc"; '
        'fi ;; '
        'esac; '
        'done'
    )
    outer = (
        'tok="$1"; own="$2"; held="$3"; tmp="$own.tmp.$$"; '
        'printf "%s\\n" "$tok" > "$tmp" && mv -f "$tmp" "$own" || { rm -f "$tmp"; exit 1; }; '
        f'exec flock -w 30 "$held" sh -c {shlex.quote(loop)} _ "$tok" "$own"'
    )
    lock_dir = shlex.quote(str(Path(lock_path).parent.as_posix()))
    return (f"mkdir -p {lock_dir} && exec flock -w {int(wait)} {shlex.quote(lock_path)} "
            f"sh -c {shlex.quote(outer)} _ {shlex.quote(token)} {shlex.quote(owner_path)} {shlex.quote(held_path)}")


@contextmanager
def remote_lock(host, name, wait=LOCK_WAIT):
    """Holds flock on <REMOTE>/locks/<name>.lock (and <name>.held, acquired only after atomically updating
    <name>.owner) on the build host while the block runs, and exposes a synchronous command channel inside the
    flock-holding process so every mutation of shared remote state runs strictly while this process holds the lock."""
    path = f"{REMOTE}/locks/{name}.lock"
    owner_path = f"{REMOTE}/locks/{name}.owner"
    held_path = f"{REMOTE}/locks/{name}.held"
    token = secrets.token_hex(12)
    command = _remote_lock_command(path, owner_path, held_path, token, wait)
    log(f"taking {host}:{path}")
    t = time.time()
    popen_kw = {"stdin": subprocess.PIPE, "stdout": subprocess.PIPE}
    if os.name != "nt":
        popen_kw["start_new_session"] = True
    proc = subprocess.Popen(ssh_cmd(host, command, has_stdin=True), **popen_kw)
    q = queue.Queue()

    def _reader():
        try:
            while True:
                line = proc.stdout.readline()
                if not line:
                    break
                q.put(line)
        except (OSError, ValueError):
            pass
        finally:
            q.put(None)

    threading.Thread(target=_reader, daemon=True).start()
    want_banner = f"LOCKED {token}".encode("ascii")
    try:
        first = q.get(timeout=max(10.0, float(wait) + 60.0))
    except queue.Empty:
        first = None
    if first is None or first.strip() != want_banner:
        _kill_tree(proc)
        try:
            proc.wait(timeout=5)
        except (subprocess.TimeoutExpired, OSError):
            pass
        raise Failed(f"{host}:{path} stayed held for {int(wait)} s (another build of this title)")
    if time.time() - t > 5:
        log(f"  waited {time.time() - t:.0f} s for it")
    lock = _Lock(owner_path, token, proc, lock_path=path, held_path=held_path, host=host, _reader_q=q)
    try:
        yield lock
    finally:
        lock.close()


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


def tar_of(files):
    return tar_and_digest(files)[0]


def send(host, files, remote_dir, digest=None, require_digest=False, lock=None):
    """Replaces remote_dir with the files (a gzip'd tar over ssh) unless its DIGEST_MARKER already matches.
    Streams and verifies the archive into a per-upload unique temp directory (never touching remote_dir), then
    performs retime + atomic swap strictly through the lock's flock-holding command channel so a stalled or
    timed-out upload can never move another build's inputs aside. Returns (uploaded, digest)."""
    q = shlex.quote(remote_dir)
    mq = shlex.quote(DIGEST_MARKER)
    have = _lock_ssh(host, lock, f"cat {q}/{mq} 2>/dev/null || true", timeout=SSH_SHORT_TIMEOUT).strip()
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
    tmp_dir = f"{remote_dir}.tmp-{nonce}"
    old_dir = f"{remote_dir}.old-{nonce}"
    tmp_q = shlex.quote(tmp_dir)
    old_q = shlex.quote(old_dir)
    log(f"sending {len(files)} files, {size / 2**20:.1f} MiB -> {host}:{remote_dir}")
    # Phase 1: upload and verify into an isolated unique temp directory only (never mutates remote_dir).
    upload_cmd = (
        f"set -e; ok=0; trap '[ \"$ok\" = 1 ] || rm -rf {tmp_q}' EXIT; "
        f"mkdir -p {tmp_q}; tar xzf - -C {tmp_q}; "
        f"python3 -c {shlex.quote(VERIFY_TREE)} {tmp_q} {actual_digest}; "
        f"printf '%s\\n' {actual_digest} > {tmp_q}/{mq}; "
        f"ok=1"
    )
    upload_timeout = transfer_timeout(max(len(data), size))
    ssh(host, upload_cmd, stdin=data, timeout=upload_timeout)
    # Phase 2: retime and swap into remote_dir strictly while holding the flock (via the lock command channel).
    publish_cmd = (
        f"set -e; trap 'rm -rf {tmp_q} {old_q}' EXIT; "
        f"[ \"$(cat {tmp_q}/{mq} 2>/dev/null || true)\" = {shlex.quote(actual_digest)} ]; "
        f"python3 -c {shlex.quote(retime_script())} {q} {tmp_q}; "
        f"if [ -e {q} ]; then mv -T {q} {old_q}; fi; "
        f"if ! mv -T {tmp_q} {q}; then "
        f"if [ -e {old_q} ] && [ ! -e {q} ]; then mv -T {old_q} {q} || true; fi; exit 1; "
        f"fi; "
        f"rm -rf {old_q}"
    )
    try:
        _lock_ssh(host, lock, publish_cmd, timeout=max(SSH_SHORT_TIMEOUT, 120))
    except BaseException:
        # Best-effort cleanup of our own unique temp dir only (never touches remote_dir).
        try:
            ssh_run(host, f"rm -rf {tmp_q} >/dev/null 2>&1 || true", timeout=SSH_CLEANUP_TIMEOUT)
        except Exception:
            pass
        raise
    if lock is not None:
        lock.check_alive()
    log(f"  {len(data) / 2**20:.1f} MiB compressed, {time.time() - t:.0f} s")
    return True, actual_digest


def publish_unity(host, files, remote_base=REMOTE, digest=None):
    """Unity's files, shared by every title's build and never changed once there: unpacked into a per-upload unique
    folder, verified on the remote host before stamping DIGEST_MARKER, made read-only and renamed into place in one
    step. Older unverified unity-il2cpp-<hash> folders and bare .sha256 markers are ignored. Returns (published,
    digest, remote_dir)."""
    if digest is None:
        digest = content_digest(files)
    mq = shlex.quote(DIGEST_MARKER)
    remote_dir = f"{remote_base}/unity-il2cpp-v2-{digest[:16]}"
    q = shlex.quote(remote_dir)
    if ssh(host, f"cat {q}/{mq} 2>/dev/null || true").strip() == digest:
        return False, digest, remote_dir
    data, actual_digest, size = tar_and_digest(files)
    remote_dir = f"{remote_base}/unity-il2cpp-v2-{actual_digest[:16]}"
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


def _clear_fail_logs(fail_dir, owned_dir):
    """Clears stale failure logs at the start of an attempt. When `owned_dir` is True (pipeline's vpk-failed/),
    removes the whole directory; for a standalone caller's default <out>-failed, removes only known log artifacts."""
    if owned_dir:
        if fail_dir.exists():
            shutil.rmtree(fail_dir)
    elif fail_dir.is_dir():
        for _, local in ARTIFACTS:
            if local.endswith(".log") and (fail_dir / local).is_file():
                (fail_dir / local).unlink()


def build(package, unity, out, host="green", jobs=12, heap_mb=None, opt=None, extra=(), gc_time_slice_ms=None,
          fail_out=None):
    """Builds the package into <out>/radical_vita_game.vpk. Stages downloaded artifacts into a temp directory and
    replaces only the known artifact files in <out> (leaving any unrelated files untouched; build.py's stage_vpk
    stages into its own fresh dir and atomically swaps p.vpk). Failed builds write their logs to <fail_out>
    (default: sibling <out>-failed, or outside <package> when <out> sits directly inside <package>) without
    modifying <out>. Returns what it was built from: radical_sources, libil2cpp, package (content digest),
    package_record (provenance.json SHA-256), title_id, heap_mb, opt and gc_time_slice_ms. Raises Failed."""
    package = Path(package).resolve()
    out = Path(out).resolve()
    if fail_out is not None:
        fail_dir = Path(fail_out).resolve()
    elif out.parent == package:
        fail_dir = package.parent / f"{out.name}-failed"
    else:
        fail_dir = out.parent / f"{out.name}-failed"
    eff = settings(heap_mb, opt, gc_time_slice_ms)
    for d in extra:
        if not CMAKE_DEF.fullmatch(d):
            raise Failed(f"CMake option {d!r}: -DNAME=value only")
        if re.match(r"-DRADICAL_GC_(INCREMENTAL|TIME_SLICE_MS)[:=]", d):
            raise Failed(f"CMake option {d!r}: the GC mode is --gc-time-slice-ms (the pack's vita.gc_time_slice_ms)")
    # Fast-fail local validation before waiting for the remote lock; re-read inside the lock so edits or a replaced
    # package during the wait are caught and built under the right title and provenance.
    title_id(package)
    package_files(package)
    unity_files(unity)
    _clear_fail_logs(fail_dir, owned_dir=fail_out is not None)
    for _ in range(4):
        tid = title_id(package)
        game = f"{REMOTE}/game/{tid}"
        label = f"radical.game-build={tid}"
        name = f"radical-game-build-{tid.lower()}-{secrets.token_hex(4)}"
        with remote_lock(host, f"game-{tid}") as lock:
            pkg_files, pkg_digest, pkg_rec_digest, cur_tid = package_snapshot(package)
            if cur_tid != tid:
                log(f"package title_id changed during lock wait ({tid} -> {cur_tid}); taking {cur_tid}'s lock")
                continue
            if lock is not None:
                lock.check_alive()
            lock_check = lock_check_sh(lock)
            # Remove any container still running for an earlier holder of the lock (whose ssh was cut) and any
            # leftover per-build staging dirs whose owner isn't live before replacing src/ or pkg/. Runs through the
            # flock-holding lock channel with a generous timeout, keeping per-entry owner checks on out-*.
            game_q = shlex.quote(game)
            if lock is not None:
                own_q = shlex.quote(lock.owner_path)
                tok_q = shlex.quote(lock.token)
                out_sweep = (
                    f"for d in {game_q}/out-*; do "
                    f"[ -e \"$d\" ] || continue; "
                    f"base=$(basename \"$d\"); "
                    f"if [ \"$base\" = \"out-\"{tok_q} ]; then continue; fi; "
                    f"{lock_check}"
                    f"cur=$(cat {own_q} 2>/dev/null || true); "
                    f"if [ \"$base\" = \"out-$cur\" ]; then continue; fi; "
                    f"rm -rf -- \"$d\"; "
                    f"done; "
                    f"for d in {game_q}/src.old-* {game_q}/pkg.old-*; do "
                    f"[ -e \"$d\" ] || continue; "
                    f"rm -rf -- \"$d\"; "
                    f"done"
                )
            else:
                out_sweep = (
                    f"for d in {game_q}/out-* {game_q}/src.old-* {game_q}/pkg.old-*; do "
                    f"[ -e \"$d\" ] || continue; "
                    f"rm -rf -- \"$d\"; "
                    f"done"
                )
            _lock_ssh(
                host, lock,
                f"set -e; {lock_check}"
                f"ids=$(docker ps -aq --filter label={shlex.quote(label)}); "
                f"if [ -n \"$ids\" ]; then {lock_check}docker rm -f $ids >/dev/null; fi; "
                f"{out_sweep}",
                timeout=SSH_ORPHAN_TIMEOUT,
            )
            unity_list = unity_files(unity)
            _, u_digest, unity_remote = publish_unity(host, unity_list)
            if lock is not None:
                lock.check_alive()
            src_files = source_files()
            _, src_digest = send(host, src_files, f"{game}/src", lock=lock)
            send(host, pkg_files, f"{game}/pkg", pkg_digest, require_digest=True, lock=lock)

            build_id = lock.token if lock is not None else secrets.token_hex(12)
            stage_rel = f"out-{build_id}"
            stage_remote = f"{game}/{stage_rel}"
            container_owner = None
            container_held = None
            if lock is not None:
                if lock.owner_path.startswith(REMOTE + "/"):
                    container_owner = "/w/" + lock.owner_path[len(REMOTE) + 1:]
                else:
                    container_owner = lock.owner_path
                h_src = lock.held_path or lock.lock_path
                if h_src and h_src.startswith(REMOTE + "/"):
                    container_held = "/w/" + h_src[len(REMOTE) + 1:]
                else:
                    container_held = h_src
            c_lock_check = lock_check_sh(lock, container_owner, held_path=container_held)
            mq = shlex.quote(DIGEST_MARKER)
            c_inputs_check = (
                f"[ \"$(cat src/{mq} 2>/dev/null || true)\" = {shlex.quote(src_digest)} ] "
                f"|| {{ echo 'remote src changed' >&2; exit {LOCK_LOST_RC}; }}; "
                f"[ \"$(cat pkg/{mq} 2>/dev/null || true)\" = {shlex.quote(pkg_digest)} ] "
                f"|| {{ echo 'remote pkg changed' >&2; exit {LOCK_LOST_RC}; }}; "
            )

            defs = ["-DCMAKE_BUILD_TYPE=Release", f"-DRADICAL_VITA_GAME=/w/game/{tid}/pkg",
                    f"-DUNITY_IL2CPP=/w/{Path(unity_remote).name}", f"-DRADICAL_VITA_HEAP_MB={eff['heap_mb']}",
                    f"-DRADICAL_OPT={eff['opt']}"] + gc_defs(eff) + list(extra)
            cmake = " ".join(shlex.quote(d) for d in defs)
            stage_q = shlex.quote(f"/w/game/{tid}/{stage_rel}")
            bid_q = shlex.quote(build_id)
            pairs = " ".join(f"{shlex.quote(rmt)}:{shlex.quote(loc)}" for rmt, loc in ARTIFACTS)
            locals_sh = " ".join(shlex.quote(loc) for _, loc in ARTIFACTS)
            # A fresh CMake cache every time, so only the options given here count; Ninja still rebuilds only what
            # changed (a changed command line counts). Lock ownership and input markers are checked before clearing
            # or compiling, before and after copying artifacts into this build's unique staging dir, and each
            # staged artifact's SHA-256 is emitted on stdout so the download proves provenance to this build.
            script = f"""set -e
cd /w/game/{tid}
{c_lock_check}{c_inputs_check}
out_dir={stage_q}
rm -rf "$out_dir"
mkdir -p "$out_dir"
rm -f build/CMakeCache.txt build/radical_vita_game.vpk build/eboot.bin build/radical_vita_game build/size.txt \\
  build/radical_vita_game.map build.log cmake.log
cmake -S src -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake {cmake} > cmake.log 2>&1 || {{
  {c_lock_check}cp -f cmake.log "$out_dir/cmake.log" 2>/dev/null || true
  if [ -f "$out_dir/cmake.log" ]; then
    printf '{ARTIFACT_SHA_PREFIX}%s cmake.log %s\\n' {bid_q} "$(sha256sum "$out_dir/cmake.log" | awk '{{print $1}}')"
  fi
  tail -40 cmake.log
  exit 1
}}
{c_lock_check}{c_inputs_check}
ninja -C build -k 0 -j{int(jobs)} > build.log 2>&1 || {{
  {c_lock_check}cp -f cmake.log "$out_dir/cmake.log" 2>/dev/null || true
  cp -f build.log "$out_dir/build.log" 2>/dev/null || true
  for f in build.log cmake.log; do
    if [ -f "$out_dir/$f" ]; then
      printf '{ARTIFACT_SHA_PREFIX}%s %s %s\\n' {bid_q} "$f" "$(sha256sum "$out_dir/$f" | awk '{{print $1}}')"
    fi
  done
  grep -E "error|undefined reference|FAILED|multiple definition" build.log | head -120
  exit 1
}}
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
    printf '{ARTIFACT_SHA_PREFIX}%s %s %s\\n' {bid_q} "$dst_f" "$(sha256sum "$out_dir/$dst_f" | awk '{{print $1}}')"
  fi
done
echo "warnings: $(grep -c 'warning:' build.log || true)"
ls -la "$out_dir/radical_vita_game.vpk" build/eboot.bin
"""
            if lock is not None:
                lock.check_alive()
            log(f"building {tid} on {host} ({IMAGE}; heap {eff['heap_mb']} MiB, {eff['opt']}, {gc_text(eff)})")
            t = time.time()
            r = None
            tmp_out = None
            fetched = []
            try:
                docker_cmd = (
                    f"rc=0; "
                    f"timeout -k 30 {int(SSH_BUILD_REMOTE_TIMEOUT)} "
                    f"docker run --rm --name {shlex.quote(name)} --label {shlex.quote(label)} "
                    f"-v {REMOTE}:/w {IMAGE} bash -c {shlex.quote(script)} || rc=$?; "
                    f"if [ \"$rc\" -eq 124 ] || [ \"$rc\" -eq 137 ]; then "
                    f"docker rm -f {shlex.quote(name)} >/dev/null 2>&1 || true; "
                    f"fi; exit $rc"
                )
                r = _lock_run(host, lock, docker_cmd, capture="stdout", timeout=SSH_BUILD_TIMEOUT)
                raw_out = getattr(r, "stdout", b"") or b""
                if isinstance(raw_out, bytes):
                    raw_out = raw_out.decode("utf-8", "replace")
                expected_hashes, visible_lines = parse_artifact_hashes(raw_out, build_id)
                if visible_lines:
                    log("\n".join(visible_lines))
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
                    want_files = [local for _, local in ARTIFACTS if local.endswith(".log") and local in expected_hashes]

                if want_files:
                    size_map = {}
                    try:
                        sz_cmd = (
                            f"for f in {' '.join(shlex.quote(local) for local in want_files)}; do "
                            f"p={shlex.quote(stage_remote)}/\"$f\"; "
                            f"[ -f \"$p\" ] && printf '%s %s\\n' \"$f\" \"$(wc -c < \"$p\" | tr -d '[:space:]')\"; "
                            f"done"
                        )
                        sz_out = _lock_ssh(host, lock, sz_cmd, check=False, timeout=SSH_SHORT_TIMEOUT)
                        for line in sz_out.splitlines():
                            parts = line.split()
                            if len(parts) == 2 and parts[1].isdigit():
                                size_map[parts[0]] = int(parts[1])
                    except Failed:
                        pass
                    dest_dir = out if r.returncode == 0 else fail_dir
                    dest_dir.parent.mkdir(parents=True, exist_ok=True)
                    tmp_out = dest_dir.parent / f".{dest_dir.name}.tmp-{secrets.token_hex(6)}"
                    tmp_out.mkdir()
                    for local in want_files:
                        dst = tmp_out / local
                        dl_timeout = transfer_timeout(size_map[local]) if local in size_map else SSH_TRANSFER_TIMEOUT
                        scp_r = scp(host, f"{stage_remote}/{local}", dst, timeout=dl_timeout)
                        if scp_r.returncode != 0 or not dst.is_file():
                            if r.returncode == 0:
                                raise Failed(f"failed to download {local} from {host}:{stage_remote}")
                            continue
                        got_sha = sha256(dst)
                        if got_sha != expected_hashes[local]:
                            raise Failed(f"downloaded {local} SHA-256 {got_sha} does not match this build's "
                                         f"{expected_hashes[local]}")
                        fetched.append(local)
                    verify_remote_lock(host, lock)
                    if r.returncode == 0:
                        if not (tmp_out / "radical_vita_game.vpk").is_file():
                            raise Failed(f"no VPK came back from {host}")
                        # Replace only the known artifact files in out so standalone callers' unrelated files stay intact.
                        out.mkdir(parents=True, exist_ok=True)
                        for local in fetched:
                            os.replace(tmp_out / local, out / local)
                        for _, local in ARTIFACTS:
                            if local not in fetched and (out / local).exists():
                                (out / local).unlink()
                    elif fetched:
                        fail_dir.mkdir(parents=True, exist_ok=True)
                        for local in fetched:
                            os.replace(tmp_out / local, fail_dir / local)
            finally:
                if tmp_out is not None and tmp_out.exists():
                    shutil.rmtree(tmp_out, ignore_errors=True)
                if r is None or r.returncode != 0:
                    try:
                        if lock is not None and lock.has_channel:
                            lock.run(f"docker rm -f {shlex.quote(name)} >/dev/null 2>&1 || true",
                                     timeout=SSH_CLEANUP_TIMEOUT)
                        else:
                            ssh_run(host, f"docker rm -f {shlex.quote(name)} >/dev/null 2>&1 || true",
                                    timeout=SSH_CLEANUP_TIMEOUT)
                    except Exception:
                        pass
                try:
                    if lock is not None and lock.has_channel:
                        lock.run(f"rm -rf {shlex.quote(stage_remote)} >/dev/null 2>&1 || true",
                                 timeout=SSH_CLEANUP_TIMEOUT)
                    elif lock is None:
                        ssh_run(host, f"rm -rf {shlex.quote(stage_remote)} >/dev/null 2>&1 || true",
                                timeout=SSH_CLEANUP_TIMEOUT)
                except Exception:
                    pass
        if r.returncode != 0:
            log(f"  {time.time() - t:.0f} s; fetched {', '.join(fetched) or 'nothing'} into {fail_dir}")
            prefix = (f"the build on {host} timed out after {SSH_BUILD_REMOTE_TIMEOUT} s"
                      if r.returncode == 124 else f"the build on {host} failed (exit {r.returncode})")
            if "build.log" in fetched and (fail_dir / "build.log").is_file():
                raise Failed(f"{prefix}; see {fail_dir / 'build.log'}")
            if fetched and (fail_dir / fetched[0]).is_file():
                raise Failed(f"{prefix}; see {fail_dir / fetched[0]}")
            raise Failed(f"{prefix}; no build log was produced")
        log(f"  {time.time() - t:.0f} s; fetched {', '.join(fetched) or 'nothing'} into {out}")
        if not (out / "radical_vita_game.vpk").is_file():
            raise Failed(f"no VPK came back from {host}")
        return {"radical_sources": src_digest, "libil2cpp": u_digest, "package": pkg_digest,
                "package_record": pkg_rec_digest, "title_id": tid, **eff}
    raise Failed("package title_id kept changing while waiting for the lock")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--package", required=True)
    ap.add_argument("--unity", required=True, help="the extracted Unity editor's Editor/Data")
    ap.add_argument("--out", required=True)
    ap.add_argument("--host", default="green")
    ap.add_argument("--jobs", type=int, default=12)
    ap.add_argument("--heap-mb", type=int)
    ap.add_argument("--opt")
    ap.add_argument("--gc-time-slice-ms", type=int, help="incremental GC time slice; 0: the GC stops the world (default 3)")
    ap.add_argument("cmake", nargs="*", help="more -DNAME=value options for CMake")
    a = ap.parse_args()
    try:
        build(a.package, a.unity, a.out, a.host, a.jobs, a.heap_mb, a.opt, a.cmake, a.gc_time_slice_ms)
    except Failed as e:
        sys.exit(str(e))


if __name__ == "__main__":
    main()
