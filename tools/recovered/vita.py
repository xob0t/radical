"""Builds a game package for the PS Vita into a VPK, on the build host (green) in the open vitasdk image.

    python -I tools/recovered/vita.py --package <dir> --unity <Editor/Data> --out <dir> [--jobs N] [--heap-mb N]
                                      [--opt -O2] [--host green] [--keep-build]

The package is the folder tools/recovered/build.py's armv7 package stage writes (docs/vita-game.md): cpp/ (il2cpp.exe's
C++), il2cpp_data/ (the metadata and the class libraries' resources) and radical-game.txt (the host's configuration).
build.py's vpk stage runs this; it can also be run on its own.

What goes to the build host, under /opt/vita3k/radical (outside any repository), each only when its content changed:
- Radical's sources: git's tracked files and untracked ones that aren't ignored, without work/ (as
  tools/vita-engine/build.sh sends them), to game/<title>/src;
- Unity's libil2cpp and the parts of external/ it needs, from the local Unity extraction, read-only, to
  unity-il2cpp-<digest> (named by a digest of their listing, so another Unity build gets its own copy);
- the package, to game/<title>/pkg.
It then configures Radical with vitasdk's toolchain and RADICAL_VITA_GAME (hosts/vita/game.cmake), builds with Ninja
in the vitasdk/vitasdk image, and copies back the VPK, the link map, the section sizes and the build log to --out.
The unstripped ELF stays on the build host, at game/<title>/build/radical_vita_game, for gdb. Nothing from Sony's
SDK is used.
"""

import argparse
import hashlib
import io
import os
import shlex
import subprocess
import sys
import tarfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
REMOTE = "/opt/vita3k/radical"
IMAGE = "vitasdk/vitasdk"
UNITY_PARTS = ("libil2cpp", "external/bdwgc", "external/baselib", "external/xxHash", "external/zlib", "external/google")
PACKAGE_PARTS = ("cpp", "il2cpp_data", "radical-game.txt")


# Run on the build host: python3 -c RETIME <old tree> <new tree>. See send().
RETIME = """
import filecmp, os, sys, time
old, new = sys.argv[1], sys.argv[2]
now = time.time()
for d, _, files in os.walk(new):
    for n in files:
        f = os.path.join(d, n)
        o = os.path.join(old, os.path.relpath(f, new))
        if os.path.isfile(o) and filecmp.cmp(o, f, shallow=False):
            st = os.stat(o)
            os.utime(f, ns=(st.st_atime_ns, st.st_mtime_ns))
        else:
            os.utime(f, (now, now))
"""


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


def title_id(package):
    for line in (Path(package) / "radical-game.txt").read_text(encoding="utf-8").splitlines():
        if line.startswith("title_id "):
            return line.split(None, 1)[1].strip()
    raise Failed(f"{package}/radical-game.txt has no title_id line")


def files_of(root, parts):
    """(path, name in the archive) for every file under root/part, sorted; a part may be a file."""
    out = []
    root = Path(root)
    for part in parts:
        p = root / part
        if p.is_file():
            out.append((p, part))
        elif p.is_dir():
            for f in sorted(p.rglob("*")):
                if f.is_file():
                    out.append((f, f.relative_to(root).as_posix()))
        else:
            raise Failed(f"no {p}")
    return out


def source_files():
    r = subprocess.run(["git", "-C", str(REPO), "ls-files", "-co", "--exclude-standard", "-z"], capture_output=True)
    if r.returncode != 0:
        raise Failed("git ls-files failed in " + str(REPO))
    names = sorted(n for n in r.stdout.decode("utf-8").split("\0") if n and not n.startswith("work/"))
    return [(REPO / n, n) for n in names if (REPO / n).is_file()]


def content_digest(files):
    h = hashlib.sha1()
    for f, name in files:
        h.update(name.encode("utf-8") + b"\0")
        with open(f, "rb") as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b""):
                h.update(chunk)
        h.update(b"\0")
    return h.hexdigest()


def listing_digest(files):
    h = hashlib.sha1()
    for f, name in files:
        h.update(f"{name}\0{f.stat().st_size}\n".encode("utf-8"))
    return h.hexdigest()


def send(host, files, remote_dir, digest, read_only=False):
    """Replaces remote_dir with the files (a gzip'd tar over ssh) unless its .sha1 is digest already."""
    have = ssh(host, f"cat {shlex.quote(remote_dir)}/.sha1 2>/dev/null || true").strip()
    if have == digest:
        return False
    size = sum(f.stat().st_size for f, _ in files)
    log(f"sending {len(files)} files, {size / 2**20:.1f} MiB -> {host}:{remote_dir}")
    t = time.time()
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz", compresslevel=6) as tar:
        for f, name in files:
            tar.add(str(f), arcname=name, recursive=False)
    q = shlex.quote(remote_dir)
    lock = f"chmod -R a-w {q}" if read_only else "true"
    # tar restores each file's own time. A file that changed but is older than an object the last build made from
    # it (another branch, another checkout) would then not be rebuilt, so the new tree's times are fixed: a file
    # identical to the one it replaces keeps that one's time, any other gets the time of this sync.
    ssh(host, f"chmod -R u+w {q} 2>/dev/null; rm -rf {q}.new && mkdir -p {q}.new && tar xzf - -C {q}.new && "
              f"python3 -c {shlex.quote(RETIME)} {q} {q}.new && "
              f"echo {digest} > {q}.new/.sha1 && rm -rf {q} && mv {q}.new {q} && {lock}", stdin=buf.getvalue())
    log(f"  {buf.tell() / 2**20:.1f} MiB compressed, {time.time() - t:.0f} s")
    return True


def build(package, unity, out, host="green", jobs=12, heap_mb=None, opt=None, extra=()):
    """Builds the package into <out>/radical_vita_game.vpk; returns the paths fetched. Raises Failed."""
    package = Path(package).resolve()
    out = Path(out).resolve()
    for part in PACKAGE_PARTS:
        if not (package / part).exists():
            raise Failed(f"{package} has no {part}: give the folder build.py's armv7 package stage wrote")
    tid = title_id(package)
    il2cpp_dir = Path(unity) / "il2cpp"
    if not (il2cpp_dir / "libil2cpp" / "il2cpp-api.h").is_file():
        raise Failed(f"no libil2cpp in {il2cpp_dir} (--unity is the extracted editor's Editor/Data)")

    unity_files = files_of(il2cpp_dir, UNITY_PARTS)
    unity_remote = f"{REMOTE}/unity-il2cpp-{listing_digest(unity_files)[:16]}"
    if ssh(host, f"test -f {unity_remote}/.sha1 && echo yes || true").strip() != "yes":
        send(host, unity_files, unity_remote, "listing", read_only=True)
    game = f"{REMOTE}/game/{tid}"
    src_files = source_files()
    send(host, src_files, f"{game}/src", content_digest(src_files))
    pkg_files = files_of(package, PACKAGE_PARTS)
    send(host, pkg_files, f"{game}/pkg", content_digest(pkg_files))

    defs = ["-DCMAKE_BUILD_TYPE=Release", f"-DRADICAL_VITA_GAME=/w/game/{tid}/pkg",
            f"-DUNITY_IL2CPP=/w/{Path(unity_remote).name}"]
    if heap_mb:
        defs.append(f"-DRADICAL_VITA_HEAP_MB={int(heap_mb)}")
    if opt:
        defs.append(f"-DRADICAL_OPT={opt}")
    defs += list(extra)
    cmake = " ".join(shlex.quote(d) for d in defs)
    script = f"""set -e
cd /w/game/{tid}
cmake -S src -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake {cmake} > cmake.log 2>&1 || {{ tail -40 cmake.log; exit 1; }}
ninja -C build -k 0 -j{int(jobs)} > build.log 2>&1 || {{ grep -E "error|undefined reference|FAILED|multiple definition" build.log | head -120; exit 1; }}
arm-vita-eabi-size -A build/radical_vita_game > build/size.txt
echo "warnings: $(grep -c 'warning:' build.log || true)"
ls -la build/radical_vita_game.vpk build/eboot.bin
"""
    log(f"building {tid} on {host} ({IMAGE})")
    t = time.time()
    name = f"radical-game-build-{tid.lower()}"
    r = subprocess.run(["ssh", host, f"docker rm -f {name} >/dev/null 2>&1; docker run --rm --name {name} "
                                     f"-v {REMOTE}:/w {IMAGE} bash -c {shlex.quote(script)}"])
    out.mkdir(parents=True, exist_ok=True)
    fetched = []
    for remote, local in (("build/radical_vita_game.vpk", "radical_vita_game.vpk"),
                          ("build/radical_vita_game.map", "radical_vita_game.map"), ("build/size.txt", "size.txt"),
                          ("build.log", "build.log"), ("cmake.log", "cmake.log")):
        dst = out / local
        if dst.exists():
            dst.unlink()
        if subprocess.run(["scp", "-q", f"{host}:{game}/{remote}", str(dst)]).returncode == 0:
            fetched.append(dst)
    log(f"  {time.time() - t:.0f} s; fetched {', '.join(p.name for p in fetched) or 'nothing'} into {out}")
    if r.returncode != 0:
        raise Failed(f"the build on {host} failed (exit {r.returncode}); see {out / 'build.log'}")
    if not (out / "radical_vita_game.vpk").is_file():
        raise Failed(f"no VPK came back from {host}")
    return fetched


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0], allow_abbrev=False)
    ap.add_argument("--package", required=True)
    ap.add_argument("--unity", required=True, help="the extracted Unity editor's Editor/Data")
    ap.add_argument("--out", required=True)
    ap.add_argument("--host", default="green")
    ap.add_argument("--jobs", type=int, default=12)
    ap.add_argument("--heap-mb", type=int)
    ap.add_argument("--opt")
    ap.add_argument("cmake", nargs="*", help="more -D options for CMake")
    a = ap.parse_args()
    try:
        build(a.package, a.unity, a.out, a.host, a.jobs, a.heap_mb, a.opt, a.cmake)
    except Failed as e:
        sys.exit(str(e))


if __name__ == "__main__":
    main()
