"""Ahead-of-time Cg -> GXP pre-compilation for PS Vita game VPKs.

Enumerates every shader variant (built-in and game Cg programs, cross-variant pair alternates, plus
GXM's two internal clear programs) from the game's serialized data using the PC host's
`--export-cg-jobs`, compiles any missing entries with real `SceShaccCg` inside Vita3K on the Vita
host (`tools/recovered/vita_emu.sh --probes --cg-jobs`), and stores validated RGXC `.gxp` entries
in `--out` for the Vita package stage to ship in the VPK (`app0:shader-cache/`).

No compiled GXP blobs are committed to the repository: they live only in build output and VPKs.
Bulk shader compilation runs on PC / Vita3K, never on a real console.

    python -I tools/recovered/precompile_shaders.py --game <dir> --schemas <dir> --out <dir>
        [--cg-programs <manifest>] [--radical-exe <exe>] [--probe-vpk <vpk>] [--instance 42]
"""

import argparse
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
_fb_spec = importlib.util.spec_from_file_location("radical_find_bash", REPO / "tools" / "find_bash.py")
_find_bash_mod = importlib.util.module_from_spec(_fb_spec)
_fb_spec.loader.exec_module(_find_bash_mod)

RCGJ_MAGIC = b"RCGJ"
RCGJ_VERSION = 1
RGXC_MAGIC = b"RGXC"
RGXC_SCHEMA = 2
RGXP_MAGIC = b"RGXP"
RGXP_VERSION = 1
FNV_BASIS = 1469598103934665603
FNV_PRIME = 1099511628211
FNV_MASK = (1 << 64) - 1

# Radical source files that determine Cg job enumeration, built-in Cg programs, defines, cache keys, and RGXP layout.
SHADER_SOURCE_FILES = (
    "runtime/gfx/gxm/shader_cache.h",
    "runtime/gfx/gxm/shader_cache.cpp",
    "runtime/gfx/gxm/shader_compiler.cpp",
    "runtime/render/builtin_cg.cpp",
    "runtime/render/program_source.h",
    "runtime/render/program_source.cpp",
    "runtime/render/shader.h",
    "runtime/render/shader.cpp",
    "hosts/common/host_common.cpp",
)


SHA256_HEX = re.compile(r"^[0-9a-f]{64}$")


def shader_sources_digest(repo=REPO):
    """SHA-256 over Radical's shader-pipeline sources; ties a pre-compiled GXP pack to the engine sources.
    Format matches CMakeLists.txt (RADICAL_SHADER_SOURCES_DIGEST): SHA-256 of `<rel>\\n<file_sha256>\\n` lines."""
    root = Path(repo)
    h = hashlib.sha256()
    for rel in SHADER_SOURCE_FILES:
        p = root / rel
        if not p.is_file():
            raise PrecompileError(f"missing Radical shader source {rel} in {root}")
        fsha = hashlib.sha256(p.read_bytes()).hexdigest()
        h.update(f"{rel}\n{fsha}\n".encode("utf-8"))
    return h.hexdigest()


def _check_radical_exe_mtime(exe, root):
    exe_mtime = exe.stat().st_mtime
    newest_rel, newest_mtime = None, 0.0
    for rel in SHADER_SOURCE_FILES:
        p = root / rel
        if not p.is_file():
            continue
        mt = p.stat().st_mtime
        if mt > newest_mtime:
            newest_rel, newest_mtime = rel, mt
    if newest_rel is not None and exe_mtime < newest_mtime:
        raise PrecompileError(
            f"{exe} is older than {newest_rel}; rebuild PC radical.exe before pre-compiling shaders"
        )


def check_radical_exe_fresh(radical_exe, repo=REPO):
    """Verifies PC radical.exe was built from Radical's current shader sources via its stamped
    `--shader-sources-digest` (falling back to source mtimes only for older binaries without the flag)."""
    exe = Path(radical_exe)
    root = Path(repo)
    want = shader_sources_digest(root)
    try:
        r = subprocess.run([str(exe), "--shader-sources-digest"], capture_output=True, text=True, timeout=15)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise PrecompileError(f"failed to query {exe} --shader-sources-digest: {e}")
    if r.returncode == 0:
        got = r.stdout.strip()
        if not SHA256_HEX.match(got):
            raise PrecompileError(f"{exe} --shader-sources-digest returned unexpected output: {got!r}")
        if got != want:
            raise PrecompileError(
                f"{exe} was built with different Radical shader sources ({got[:12]} != {want[:12]}); "
                "rebuild PC radical.exe before pre-compiling shaders"
            )
        return
    if r.returncode == 2:
        # Older radical.exe without --shader-sources-digest: fall back to source mtimes.
        _check_radical_exe_mtime(exe, root)
        return
    raise PrecompileError(
        f"{exe} --shader-sources-digest failed (exit {r.returncode}): {r.stderr.strip() or r.stdout.strip()}"
    )


class PrecompileError(Exception):
    pass


def _fnv1a(data):
    h = FNV_BASIS
    for b in data:
        h ^= b
        h = (h * FNV_PRIME) & FNV_MASK
    return h


def parse_cg_jobs(blob):
    """Decodes an RCGJ v1 binary bundle into a list of job dicts."""
    if len(blob) < 12 or blob[:4] != RCGJ_MAGIC:
        raise PrecompileError("invalid RCGJ magic")
    ver, count = struct.unpack_from("<II", blob, 4)
    if ver != RCGJ_VERSION:
        raise PrecompileError(f"unsupported RCGJ version {ver}")
    pos = 12
    jobs = []

    def read_str():
        nonlocal pos
        if pos + 4 > len(blob):
            raise PrecompileError("truncated RCGJ string length")
        n = struct.unpack_from("<I", blob, pos)[0]
        pos += 4
        if pos + n > len(blob):
            raise PrecompileError("truncated RCGJ string body")
        s = blob[pos:pos + n]
        pos += n
        return s

    for _ in range(count):
        if pos + 9 > len(blob):
            raise PrecompileError("truncated RCGJ job header")
        key = struct.unpack_from("<Q", blob, pos)[0]
        stage = blob[pos + 8]
        pos += 9
        if stage not in (0, 1):
            raise PrecompileError(f"invalid RCGJ stage {stage}")
        label = read_str()
        source = read_str()
        if pos + 4 > len(blob):
            raise PrecompileError("truncated RCGJ define count")
        ndefs = struct.unpack_from("<I", blob, pos)[0]
        pos += 4
        defines = [read_str() for _ in range(ndefs)]
        jobs.append({"key": key, "stage": stage, "label": label, "source": source, "defines": defines})
    if pos != len(blob):
        raise PrecompileError("trailing bytes in RCGJ bundle")
    return jobs


def encode_cg_jobs(jobs):
    """Encodes a list of parsed RCGJ job dicts back into an RCGJ v1 binary bundle."""
    out = bytearray(RCGJ_MAGIC)
    out += struct.pack("<II", RCGJ_VERSION, len(jobs))
    for j in jobs:
        out += struct.pack("<QB", j["key"], j["stage"])
        for field in (j["label"], j["source"]):
            out += struct.pack("<I", len(field))
            out += field
        out += struct.pack("<I", len(j["defines"]))
        for d in j["defines"]:
            out += struct.pack("<I", len(d))
            out += d
    return bytes(out)


def verify_rgxc_entry(data, expected_key):
    """Validates an RGXC cache file's header, key, FNV-1a checksum, and inner GXP magic/size."""
    if len(data) < 20 or data[:4] != RGXC_MAGIC:
        return "not an RGXC cache entry"
    schema, key, id_len = struct.unpack_from("<IQI", data, 4)
    if schema != RGXC_SCHEMA:
        return f"schema {schema} != {RGXC_SCHEMA}"
    if key != expected_key:
        return f"key {key:016x} != expected {expected_key:016x}"
    if id_len > 1024 or len(data) < 20 + id_len + 12:
        return "truncated RGXC header"
    at = 20 + id_len
    gxp_size, checksum = struct.unpack_from("<IQ", data, at)
    if len(data) != at + 12 + gxp_size:
        return "truncated or padded GXP payload"
    gxp = data[at + 12:]
    if _fnv1a(gxp) != checksum:
        return "FNV-1a checksum mismatch"
    if len(gxp) < 156 or gxp[:4] != b"GXP\x00":
        return "invalid inner GXP header"
    hdr_size = struct.unpack_from("<I", gxp, 8)[0]
    if hdr_size < 156 or hdr_size > len(gxp):
        return f"inner GXP header size {hdr_size} outside {len(gxp)}"
    return None


def encode_cache_pack(entries):
    """Packs [(key_int, rgxc_bytes), ...] sorted by key into a single RGXP v1 pack file."""
    ordered = sorted(entries, key=lambda item: item[0])
    header_size = 12 + len(ordered) * 16
    out = bytearray(RGXP_MAGIC)
    out += struct.pack("<II", RGXP_VERSION, len(ordered))
    off = header_size
    for key, blob in ordered:
        out += struct.pack("<QII", key, off, len(blob))
        off += len(blob)
    for _, blob in ordered:
        out += blob
    return bytes(out)


def parse_cache_pack_keys(blob):
    """Reads an RGXP v1 pack header + key table and returns the set of 64-bit cache keys."""
    if len(blob) < 12 or blob[:4] != RGXP_MAGIC:
        raise PrecompileError("invalid RGXP magic")
    ver, count = struct.unpack_from("<II", blob, 4)
    if ver != RGXP_VERSION:
        raise PrecompileError(f"unsupported RGXP version {ver}")
    table_end = 12 + count * 16
    if len(blob) < table_end:
        raise PrecompileError("truncated RGXP index table")
    keys = set()
    for i in range(count):
        key, off, size = struct.unpack_from("<QII", blob, 12 + i * 16)
        if off < table_end or off + size > len(blob):
            raise PrecompileError(f"RGXP entry {i} ({key:016x}) out of bounds")
        keys.add(key)
    return keys


def find_bash():
    """Finds bash on PATH or standard Git for Windows locations, avoiding Windows WSL stubs."""
    found = _find_bash_mod.find_bash()
    if found:
        return found
    raise PrecompileError("bash not found on PATH (needed to run tools/recovered/vita_emu.sh)")


def default_radical_exe():
    for cand in (REPO / "build" / "radical.exe", REPO / "build" / "radical"):
        if cand.is_file():
            return cand
    return None


def default_schemas_dir():
    for cand in (REPO / "work" / "typetrees",):
        if cand.is_dir():
            return cand
    # Worktrees share the main checkout's git common dir whose parent often holds work/typetrees.
    r = subprocess.run(["git", "-C", str(REPO), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                       capture_output=True, text=True)
    if r.returncode == 0 and r.stdout.strip():
        cand = Path(r.stdout.strip()).parent / "work" / "typetrees"
        if cand.is_dir():
            return cand
    return None


def export_jobs(radical_exe, game_dir, schemas_dir, out_dir, cg_programs=None, check_freshness=True):
    """Runs radical.exe --export-cg-jobs to enumerate every Vita Cg compile job for the game."""
    if check_freshness:
        check_radical_exe_fresh(radical_exe)
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    work_dir = out_dir / "_export_work"
    if work_dir.exists():
        shutil.rmtree(work_dir)
    cmd = [
        str(radical_exe),
        "--game", str(game_dir),
        "--schemas", str(schemas_dir),
        "--work", str(work_dir),
        "--export-cg-jobs", str(out_dir),
    ]
    if cg_programs:
        cmd += ["--cg-programs", str(cg_programs)]
    env = dict(os.environ)
    env["RADICAL_WINDOW"] = "hidden"
    env["RADICAL_AUDIO"] = "null"
    r = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if r.returncode != 0:
        raise PrecompileError(
            f"{radical_exe} --export-cg-jobs failed (exit {r.returncode}):\n{r.stdout}\n{r.stderr}"
        )
    bin_path = out_dir / "cg-jobs.bin"
    if not bin_path.is_file():
        raise PrecompileError(f"--export-cg-jobs wrote no {bin_path}")
    return bin_path, out_dir / "cg-jobs.tsv"


def export_job_keys(radical_exe, game_dir, schemas_dir, cg_programs=None, check_freshness=True):
    """Runs --export-cg-jobs into a temp folder and returns (jobs_sha256, jobs)."""
    with tempfile.TemporaryDirectory(prefix="radical-export-keys-") as tmp:
        bin_path, _ = export_jobs(
            radical_exe, game_dir, schemas_dir, tmp, cg_programs=cg_programs, check_freshness=check_freshness
        )
        blob = bin_path.read_bytes()
    return hashlib.sha256(blob).hexdigest(), parse_cg_jobs(blob)


def verify_keys_cover_game(have_keys, game_dir, schemas_dir=None, cg_programs=None, radical_exe=None,
                           check_freshness=True):
    """Exports the game's Vita Cg jobs on PC (no Vita device needed) and returns (jobs_sha256, jobs, missing_jobs)."""
    exe = Path(radical_exe) if radical_exe else default_radical_exe()
    if not exe or not exe.is_file():
        raise PrecompileError("radical.exe not found (build PC host first or pass --radical-exe)")
    schemas = Path(schemas_dir) if schemas_dir else default_schemas_dir()
    if not schemas or not schemas.is_dir():
        raise PrecompileError("type-tree schemas folder not found (pass --schemas)")
    jobs_sha, jobs = export_job_keys(exe, game_dir, schemas, cg_programs=cg_programs, check_freshness=check_freshness)
    have = set(have_keys)
    missing = [j for j in jobs if j["key"] not in have]
    return jobs_sha, jobs, missing


def format_missing_keys(missing, total, limit=5):
    """Formats a concise human-readable summary of missing exported shader keys."""
    sample = ", ".join(
        f"{j['key']:016x} ({j['label'].decode('utf-8', 'replace')})" for j in missing[:limit]
    )
    if len(missing) > limit:
        sample += f", +{len(missing) - limit} more"
    return f"missing {len(missing)}/{total} exported shader key(s) [{sample}]; re-run precompile_shaders.py"


def select_missing_jobs(jobs, cache_dir):
    """Returns (present_keys, missing_jobs) after verifying every existing RGXC file in cache_dir."""
    cache_dir = Path(cache_dir)
    present, missing = [], []
    for j in jobs:
        fname = f"{j['key']:016x}.gxp"
        f = cache_dir / fname
        if f.is_file() and verify_rgxc_entry(f.read_bytes(), j["key"]) is None:
            present.append(j["key"])
        else:
            missing.append(j)
    return present, missing


def ensure_probe_vpk(probe_vpk=None, rebuild=False):
    vpk = Path(probe_vpk) if probe_vpk else (REPO / "work" / "vita-engine" / "out" / "radical_vita.vpk")
    if vpk.is_file() and not rebuild:
        return vpk
    bash = find_bash()
    r = subprocess.run([bash, str(REPO / "tools" / "vita-engine" / "build.sh")], cwd=str(REPO))
    if r.returncode != 0 or not vpk.is_file():
        raise PrecompileError(f"building engine probe VPK ({vpk}) failed (exit {r.returncode})")
    return vpk


def compile_on_vita3k(missing_jobs, out_cache_dir, probe_vpk, instance=42, seconds=600):
    """Compiles `missing_jobs` on Vita3K via vita_emu.sh --probes --cg-jobs and copies verified GXPs."""
    out_cache_dir = Path(out_cache_dir)
    out_cache_dir.mkdir(parents=True, exist_ok=True)
    bash = find_bash()
    with tempfile.TemporaryDirectory(prefix="radical-precompile-") as tmp:
        tmp_path = Path(tmp)
        jobs_bin = tmp_path / "compile-jobs.bin"
        jobs_bin.write_bytes(encode_cg_jobs(missing_jobs))
        emu_out = tmp_path / "emu"
        emu_out.mkdir()
        shots = max(10, min(60, seconds // 10))
        cmd = [
            bash,
            str(REPO / "tools" / "recovered" / "vita_emu.sh"),
            "--probes",
            "--vpk", str(probe_vpk),
            "--out", str(emu_out),
            "--instance", str(instance),
            "--seconds", str(seconds),
            "--shots", str(shots),
            "--keep-cache",
            "--cg-jobs", str(jobs_bin),
        ]
        r = subprocess.run(cmd, cwd=str(REPO))
        if r.returncode != 0:
            raise PrecompileError(f"Vita3K shader pre-compilation failed (exit {r.returncode})")
        # Find the run folder vita_emu.sh fetched.
        runs = sorted(p for p in emu_out.iterdir() if p.is_dir() and (p / "log.txt").is_file())
        if not runs:
            raise PrecompileError("Vita3K shader pre-compilation returned no run output")
        run_dir = runs[-1]
        log_text = (run_dir / "log.txt").read_text(encoding="utf-8", errors="replace")
        if "RESULT PASS" not in log_text:
            tail = "\n".join(log_text.splitlines()[-30:])
            raise PrecompileError(f"Vita3K shader pre-compilation did not report RESULT PASS:\n{tail}")
        src_cache = run_dir / "shader-cache"
        if not src_cache.is_dir():
            raise PrecompileError(f"Vita3K shader pre-compilation produced no {src_cache}")
        for j in missing_jobs:
            fname = f"{j['key']:016x}.gxp"
            src = src_cache / fname
            if not src.is_file():
                raise PrecompileError(f"compiled output missing {fname} ({j['label'].decode('utf-8', 'replace')})")
            data = src.read_bytes()
            err = verify_rgxc_entry(data, j["key"])
            if err:
                raise PrecompileError(f"compiled {fname} failed verification: {err}")
            (out_cache_dir / fname).write_bytes(data)


def precompile(game_dir, schemas_dir, out_dir, cg_programs=None, radical_exe=None, probe_vpk=None,
               rebuild_probe=False, instance=42, seconds=600):
    """End-to-end AOT shader pre-compilation into `out_dir`; returns manifest dict."""
    radical_exe = Path(radical_exe) if radical_exe else default_radical_exe()
    if not radical_exe or not radical_exe.is_file():
        raise PrecompileError("radical.exe not found (build PC host first or pass --radical-exe)")
    schemas_dir = Path(schemas_dir) if schemas_dir else default_schemas_dir()
    if not schemas_dir or not schemas_dir.is_dir():
        raise PrecompileError("type-tree schemas folder not found (pass --schemas)")
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    cache_dir = out_dir / "shader-cache"
    cache_dir.mkdir(parents=True, exist_ok=True)

    bin_path, _ = export_jobs(radical_exe, game_dir, schemas_dir, out_dir, cg_programs=cg_programs)
    jobs_blob = bin_path.read_bytes()
    jobs_sha = hashlib.sha256(jobs_blob).hexdigest()
    jobs = parse_cg_jobs(jobs_blob)
    present, missing = select_missing_jobs(jobs, cache_dir)
    print(f"precompile-shaders: {len(jobs)} unique GXP jobs ({len(present)} cached, {len(missing)} to compile)",
          flush=True)

    if missing:
        vpk = ensure_probe_vpk(probe_vpk=probe_vpk, rebuild=rebuild_probe)
        compile_on_vita3k(missing, cache_dir, vpk, instance=instance, seconds=seconds)

    # Prune stale .gxp files that are no longer in this game's job list so the VPK ships only needed blobs.
    wanted = {f"{j['key']:016x}.gxp" for j in jobs}
    for f in list(cache_dir.glob("*.gxp")):
        if f.name not in wanted:
            f.unlink()

    files = {}
    total_bytes = 0
    for j in sorted(jobs, key=lambda x: x["key"]):
        fname = f"{j['key']:016x}.gxp"
        p = cache_dir / fname
        data = p.read_bytes()
        err = verify_rgxc_entry(data, j["key"])
        if err:
            raise PrecompileError(f"final check failed on {fname}: {err}")
        files[fname] = hashlib.sha256(data).hexdigest()
        total_bytes += len(data)

    shader_sources = shader_sources_digest()
    manifest = {
        "schema": RGXC_SCHEMA,
        "shader_sources": shader_sources,
        "jobs_sha256": jobs_sha,
        "count": len(files),
        "bytes": total_bytes,
        "files": files,
    }
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"precompile-shaders: {len(files)} validated GXP blobs ({total_bytes / 1048576.0:.2f} MiB) in {cache_dir}",
          flush=True)
    return manifest


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--game", required=True, help="game install directory (*_Data parent)")
    ap.add_argument("--schemas", help="type-tree schemas folder (default: work/typetrees)")
    ap.add_argument("--cg-programs", help="optional game cg-programs.txt manifest")
    ap.add_argument("--out", required=True, help="output directory (writes shader-cache/*.gxp and manifest.json)")
    ap.add_argument("--radical-exe", help="path to PC radical.exe (default: build/radical.exe)")
    ap.add_argument("--probe-vpk", help="path to RDCL00010 probe VPK (default: work/vita-engine/out/radical_vita.vpk)")
    ap.add_argument("--rebuild-probe", action="store_true", help="rebuild the RDCL00010 probe VPK before compiling")
    ap.add_argument("--instance", type=int, default=42, help="Vita3K instance on the Vita host (default 42)")
    ap.add_argument("--seconds", type=int, default=600, help="Vita3K timeout in seconds (default 600)")
    a = ap.parse_args(argv)
    try:
        precompile(a.game, a.schemas, a.out, cg_programs=a.cg_programs, radical_exe=a.radical_exe,
                   probe_vpk=a.probe_vpk, rebuild_probe=a.rebuild_probe, instance=a.instance, seconds=a.seconds)
    except PrecompileError as e:
        sys.exit(f"precompile-shaders: {e}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
