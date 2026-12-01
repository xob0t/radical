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
import hashlib
import io
import json
import os
import re
import secrets
import shlex
import stat
import subprocess
import sys
import tarfile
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


class Failed(Exception):
    pass


def log(msg):
    print(msg, flush=True)


def ssh(host, command, stdin=None, capture=True, check=True):
    r = subprocess.run(["ssh", host, command], input=stdin, capture_output=capture)
    if check and r.returncode != 0:
        err = (r.stderr or b"").decode("utf-8", "replace").strip()
        raise Failed(f"ssh {host}: exit {r.returncode}: {command[:120]}{' ...' if len(command) > 120 else ''}"
                     + (f"\n{err}" if err else ""))
    return (r.stdout or b"").decode("utf-8", "replace") if capture else ""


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


def package_files(package):
    """The package's files that go to the build host: exactly those its provenance record (the package stage's) lists
    under PACKAGE_PARTS, each a regular file inside the package with the recorded SHA-256. Any other file in the
    package (but the record itself and the vpk stage's vpk/) is refused: it is not the stage's output. Returns
    ([(path, name)], a digest of their names and hashes)."""
    package = Path(package).resolve()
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
    def __init__(self, owner_path, token, proc):
        self.owner_path = owner_path
        self.token = token
        self.proc = proc

    def check_alive(self):
        if self.proc is not None and self.proc.poll() is not None:
            raise Failed("remote lock ssh session ended unexpectedly")


@contextmanager
def remote_lock(host, name, wait=LOCK_WAIT):
    """Holds flock on <REMOTE>/locks/<name>.lock on the build host while the block runs. A remote process holds it
    while this ssh session's input stays open, so the lock goes when this process ends, however it ends. Writes a
    unique owner token to <name>.owner under the lock so stale uploads from a dropped session cannot swap into place."""
    path = f"{REMOTE}/locks/{name}.lock"
    owner_path = f"{REMOTE}/locks/{name}.owner"
    token = secrets.token_hex(12)
    command = (f"mkdir -p {REMOTE}/locks && exec flock -w {int(wait)} {shlex.quote(path)} "
               f"sh -c 'printf \"%s\\n\" \"$1\" > \"$2\" && echo LOCKED; exec cat >/dev/null' _ "
               f"{shlex.quote(token)} {shlex.quote(owner_path)}")
    log(f"taking {host}:{path}")
    t = time.time()
    proc = subprocess.Popen(["ssh", host, command], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    if proc.stdout.readline().strip() != b"LOCKED":
        proc.kill()
        proc.wait()
        raise Failed(f"{host}:{path} stayed held for {int(wait)} s (another build of this title)")
    if time.time() - t > 5:
        log(f"  waited {time.time() - t:.0f} s for it")
    try:
        yield _Lock(owner_path, token, proc)
    finally:
        proc.stdin.close()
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


def tar_of(files):
    return tar_and_digest(files)[0]


def send(host, files, remote_dir, digest=None, require_digest=False, lock=None):
    """Replaces remote_dir with the files (a gzip'd tar over ssh) unless its DIGEST_MARKER already matches.
    Unpacks into a per-upload unique temp dir, verifies the unpacked tree's digest on the remote host, writes the
    digest marker only after verification, and atomically swaps it into place (checking the lock owner token when
    `lock` is given). Returns (uploaded, digest)."""
    q = shlex.quote(remote_dir)
    mq = shlex.quote(DIGEST_MARKER)
    have = ssh(host, f"cat {q}/{mq} 2>/dev/null || true").strip()
    if digest is None:
        digest = content_digest(files)
    if have == digest:
        return False, digest
    t = time.time()
    data, actual_digest, size = tar_and_digest(files)
    if require_digest and actual_digest != digest:
        raise Failed(f"{remote_dir}: files changed while reading them; run the package stage again")
    if have == actual_digest:
        return False, actual_digest
    if lock is not None:
        lock.check_alive()
    nonce = secrets.token_hex(6)
    tmp_q = shlex.quote(f"{remote_dir}.tmp-{nonce}")
    old_q = shlex.quote(f"{remote_dir}.old-{nonce}")
    lock_check = ""
    if lock is not None:
        lock_check = (f"[ \"$(cat {shlex.quote(lock.owner_path)} 2>/dev/null || true)\" = "
                      f"{shlex.quote(lock.token)} ] || {{ echo 'lock ownership lost' >&2; exit 1; }}; ")
    log(f"sending {len(files)} files, {size / 2**20:.1f} MiB -> {host}:{remote_dir}")
    cmd = (f"set -e; trap 'rm -rf {tmp_q} {old_q}' EXIT; "
           f"mkdir -p {tmp_q}; tar xzf - -C {tmp_q}; "
           f"python3 -c {shlex.quote(VERIFY_TREE)} {tmp_q} {actual_digest}; "
           f"python3 -c {shlex.quote(retime_script())} {q} {tmp_q}; "
           f"printf '%s\\n' {actual_digest} > {tmp_q}/{mq}; "
           f"{lock_check}"
           f"if [ -e {q} ]; then mv -T {q} {old_q}; fi; "
           f"mv -T {tmp_q} {q}; rm -rf {old_q}")
    ssh(host, cmd, stdin=data)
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
    ssh(host, cmd, stdin=data)
    have = ssh(host, f"cat {q}/{mq} 2>/dev/null || true").strip()
    if have != actual_digest:
        raise Failed(f"{host}:{remote_dir} holds another copy ({DIGEST_MARKER} {have or 'missing'}); remove it")
    return True, actual_digest, remote_dir


def build(package, unity, out, host="green", jobs=12, heap_mb=None, opt=None, extra=(), gc_time_slice_ms=None):
    """Builds the package into <out>/radical_vita_game.vpk. Returns what it was built from: radical_sources,
    libil2cpp, package (content digest), package_record (provenance.json SHA-256), title_id, heap_mb, opt and
    gc_time_slice_ms. Raises Failed."""
    package = Path(package).resolve()
    out = Path(out).resolve()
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
            # Remove any container still running for an earlier holder of the lock (whose ssh was cut) before replacing
            # src/ or pkg/, so it cannot read or write them during the sync. Avoid piping docker ps into xargs, which
            # would mask docker ps failures.
            ssh(host, f"set -e; ids=$(docker ps -aq --filter label={shlex.quote(label)}); "
                      f"if [ -n \"$ids\" ]; then docker rm -f $ids >/dev/null; fi")
            unity_list = unity_files(unity)
            _, u_digest, unity_remote = publish_unity(host, unity_list)
            src_files = source_files()
            _, src_digest = send(host, src_files, f"{game}/src", lock=lock)
            send(host, pkg_files, f"{game}/pkg", pkg_digest, require_digest=True, lock=lock)

            defs = ["-DCMAKE_BUILD_TYPE=Release", f"-DRADICAL_VITA_GAME=/w/game/{tid}/pkg",
                    f"-DUNITY_IL2CPP=/w/{Path(unity_remote).name}", f"-DRADICAL_VITA_HEAP_MB={eff['heap_mb']}",
                    f"-DRADICAL_OPT={eff['opt']}"] + gc_defs(eff) + list(extra)
            cmake = " ".join(shlex.quote(d) for d in defs)
            # A fresh CMake cache every time, so only the options given here count; Ninja still rebuilds only what
            # changed (a changed command line counts). The artifacts go first, so a failed build can't hand back the
            # last one's.
            script = f"""set -e
cd /w/game/{tid}
rm -f build/CMakeCache.txt build/radical_vita_game.vpk build/eboot.bin build/radical_vita_game build/size.txt \\
  build/radical_vita_game.map build.log cmake.log
cmake -S src -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake {cmake} > cmake.log 2>&1 || {{ tail -40 cmake.log; exit 1; }}
ninja -C build -k 0 -j{int(jobs)} > build.log 2>&1 || {{ grep -E "error|undefined reference|FAILED|multiple definition" build.log | head -120; exit 1; }}
arm-vita-eabi-size -A build/radical_vita_game > build/size.txt
echo "warnings: $(grep -c 'warning:' build.log || true)"
ls -la build/radical_vita_game.vpk build/eboot.bin
"""
            log(f"building {tid} on {host} ({IMAGE}; heap {eff['heap_mb']} MiB, {eff['opt']}, {gc_text(eff)})")
            t = time.time()
            r = None
            try:
                r = subprocess.run(["ssh", host, f"docker run --rm --name {shlex.quote(name)} --label {shlex.quote(label)} "
                                                 f"-v {REMOTE}:/w {IMAGE} bash -c {shlex.quote(script)}"])
            finally:
                if r is None or r.returncode != 0:
                    try:
                        subprocess.run(["ssh", host, f"docker rm -f {shlex.quote(name)} >/dev/null 2>&1 || true"],
                                       capture_output=True, timeout=30)
                    except Exception:
                        pass
            if lock is not None:
                lock.check_alive()
            out.mkdir(parents=True, exist_ok=True)
            fetched = []
            for remote, local in (("build/radical_vita_game.vpk", "radical_vita_game.vpk"),
                                  ("build/radical_vita_game.map", "radical_vita_game.map"), ("build/size.txt", "size.txt"),
                                  ("build.log", "build.log"), ("cmake.log", "cmake.log")):
                dst = out / local
                if dst.exists():
                    dst.unlink()
                if r.returncode == 0 or local.endswith(".log"):
                    if subprocess.run(["scp", "-q", f"{host}:{game}/{remote}", str(dst)]).returncode == 0:
                        fetched.append(dst)
        log(f"  {time.time() - t:.0f} s; fetched {', '.join(p.name for p in fetched) or 'nothing'} into {out}")
        if r.returncode != 0:
            raise Failed(f"the build on {host} failed (exit {r.returncode}); see {out / 'build.log'}")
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
