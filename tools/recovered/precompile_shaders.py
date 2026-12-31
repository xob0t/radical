"""Ahead-of-time Cg -> GXP pre-compilation for PS Vita game VPKs.

Enumerates every shader variant (built-in and game Cg programs, cross-variant pair alternates, plus
GXM's internal clear / deferred / shadow programs) from the game's serialized data using the PC
host's `--export-cg-jobs`, compiles any missing entries either natively on PC via a local `psp2cgc`
executable (fast parallel path) or with real `SceShaccCg` inside Vita3K on the Vita host
(`tools/recovered/vita_emu.sh --probes --cg-jobs`), and stores validated RGXC `.gxp` entries in
`--out` for the Vita package stage to ship in the VPK (`app0:shader-cache.bin`).

No compiled GXP blobs are committed to the repository: they live only in build output and VPKs.
Bulk shader compilation runs on PC / Vita3K, never on a real console.

    python -I tools/recovered/precompile_shaders.py --game <dir> --schemas <dir> --out <dir>
        [--cg-programs <manifest>] [--radical-exe <exe>] [--backend auto|psp2cgc|vita-shaderc|vita3k]
        [--psp2cgc <exe>] [--vita-shaderc <exe>] [--vita-shaderc-quick]
        [--jobs <n>] [--probe-vpk <vpk>] [--instance 42]
"""

import argparse
import concurrent.futures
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
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
_fb_spec = importlib.util.spec_from_file_location("radical_find_bash", REPO / "tools" / "find_bash.py")
_find_bash_mod = importlib.util.module_from_spec(_fb_spec)
_fb_spec.loader.exec_module(_find_bash_mod)

_lc_spec = importlib.util.spec_from_file_location("radical_local_config", REPO / "tools" / "local_config.py")
local_config = importlib.util.module_from_spec(_lc_spec)
_lc_spec.loader.exec_module(local_config)

_bg_spec = importlib.util.spec_from_file_location("radical_builtin_glsl", HERE / "builtin_glsl.py")
builtin_glsl = importlib.util.module_from_spec(_bg_spec)
_bg_spec.loader.exec_module(builtin_glsl)

RCGJ_MAGIC = b"RCGJ"
RCGJ_VERSION = 1
LAUNCH_FILE_LIMIT = 32 << 20  # exclusive, matches gxm::kLaunchFileLimit
RGXC_MAGIC = b"RGXC"
RGXC_SCHEMA = 2
RGXP_MAGIC = b"RGXP"
RGXP_VERSION = 1
GXP_HEADER_SIZE = 156
FNV_BASIS = 1469598103934665603
FNV_PRIME = 1099511628211
FNV_MASK = (1 << 64) - 1

BACKENDS = ("auto", "psp2cgc", "vita-shaderc", "vita3k")
PSP2CGC_PROFILE = {0: "sce_vp_psp2", 1: "sce_fp_psp2"}
VITA_SHADERC_STAGE = {0: "vert", 1: "frag"}
VITA_SHADERC_HANG_WARNING_RE = re.compile(r"stopped the GPU|automatic level behind a branch", re.I)
# Exact 1:1 mapping of SceShaccCgCompileOptions in runtime/gfx/gxm/shader_compiler.cpp & shader_cache.h:
#   entryFunctionName = "main"      -> -entry main
#   useFx = 1                       -> -fx
#   optimizationLevel = 3           -> -O3
#   useFastmath = 0                 -> -nofastmath
#   useFastprecision = 0            -> (default; neither -fastprecision nor -bestprecision)
#   useFastint = 0                  -> -nofastint
#   warningLevel = 1                -> -W1
#   locale = SCE_SHACCCG_ENGLISH    -> -lang en
PSP2CGC_BASE_FLAGS = (
    "-entry", "main",
    "-fx",
    "-O3",
    "-nofastmath",
    "-nofastint",
    "-W1",
    "-lang", "en",
    "-nocolor",
)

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
    """Decode independent v1 jobs or one job per compilation group in a v2 launch bundle."""
    if len(blob) < 12 or blob[:4] != RCGJ_MAGIC:
        raise PrecompileError("invalid RCGJ magic")
    ver, count = struct.unpack_from("<II", blob, 4)
    if ver not in (RCGJ_VERSION, 2):
        raise PrecompileError(f"unsupported RCGJ version {ver}")
    pos = 12
    jobs = []

    def read_u32():
        nonlocal pos
        if pos + 4 > len(blob):
            raise PrecompileError("truncated RCGJ field")
        value, = struct.unpack_from("<I", blob, pos)
        pos += 4
        return value

    def read_str(limit=1 << 20):
        nonlocal pos
        n = read_u32()
        if n > limit or pos + n > len(blob):
            raise PrecompileError("truncated RCGJ string body")
        s = blob[pos:pos + n]
        pos += n
        return s

    if count > 65536:
        raise PrecompileError("too many RCGJ jobs")
    aliases = set()
    if ver == 2:
        nsrc = read_u32()
        if nsrc > count:
            raise PrecompileError("too many RCGJ sources")
        sources = [read_str() for _ in range(nsrc)]
    for _ in range(count):
        if pos + 9 > len(blob):
            raise PrecompileError("truncated RCGJ job header")
        key = struct.unpack_from("<Q", blob, pos)[0]
        stage = blob[pos + 8]
        pos += 9
        if stage not in (0, 1):
            raise PrecompileError(f"invalid RCGJ stage {stage}")
        label = read_str()
        if ver == 2:
            index = read_u32()
            if index >= len(sources):
                raise PrecompileError("invalid RCGJ source index")
            source = sources[index]
        else:
            source = read_str()
        ndefs = read_u32()
        if ndefs > 1024:
            raise PrecompileError("too many RCGJ defines")
        defines = [read_str(4096) for _ in range(ndefs)]
        job = {"key": key, "stage": stage, "label": label, "source": source, "defines": defines}
        if ver == 2:
            n = read_u32()
            if n + count + len(aliases) > 65536 or pos + n * 8 > len(blob):
                raise PrecompileError("invalid RCGJ alias count")
            job["aliases"] = struct.unpack_from(f"<{n}Q", blob, pos)
            pos += n * 8
            before = len(aliases)
            aliases.update(job["aliases"])
            if len(aliases) != before + n:
                raise PrecompileError("duplicate RCGJ alias")
        jobs.append(job)
    if any(job["key"] in aliases for job in jobs):
        raise PrecompileError("RCGJ alias shadows a job")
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


def validate_gxp(gxp):
    """Validates a raw GXP binary matching gxm::validate_gxp() in runtime/gfx/gxm/shader_cache.cpp.
    Returns None on success or an error string describing the first failure."""
    n = len(gxp)
    if n < GXP_HEADER_SIZE:
        return "shorter than a GXP header"
    if gxp[:4] != b"GXP\x00":
        return "no GXP magic"

    def at(off):
        return struct.unpack_from("<I", gxp, off)[0]

    size = at(8)
    if size < GXP_HEADER_SIZE or size > n:
        return f"the header says {size} bytes, the blob has {n}"

    def check_table(field, count, elem, what):
        if count == 0:
            return None, 0
        start = field + at(field)
        if count > 65536 or start < GXP_HEADER_SIZE or start + count * elem > size:
            return f"{what} ({count} x {elem} bytes at {start}) outside the {size}-byte program", 0
        return None, start

    param_count = at(36)
    err, params = check_table(40, param_count, 16, "the parameter table")
    if err:
        return err
    for i in range(param_count):
        p = params + i * 16
        name_rel = struct.unpack_from("<i", gxp, p)[0]
        name = p + name_rel
        if name < GXP_HEADER_SIZE or name >= size or gxp.find(b"\x00", name, size) == -1:
            return f"parameter {i}'s name is outside the program"

    if at(44):
        err, _ = check_table(44, 1, 32, "the varyings")
        if err:
            return err
    for field, count_off, elem, what in (
        (64, 60, 8, "the primary program"),
        (72, 68, 8, "the secondary program"),
        (116, 112, 8, "the literals"),
        (124, 120, 8, "the uniform buffers"),
        (132, 128, 4, "the dependent samplers"),
        (140, 136, 4, "the texture-buffer samplers"),
        (148, 144, 8, "the parameter containers"),
    ):
        err, _ = check_table(field, at(count_off), elem, what)
        if err:
            return err
    return None


def wrap_rgxc_entry(key, identity, gxp):
    """Wraps a raw GXP blob in an RGXC v2 cache entry matching gxm::wrap_entry()."""
    ident = identity.encode("utf-8") if isinstance(identity, str) else bytes(identity)
    if len(ident) > 1024:
        ident = ident[:1024]
    checksum = _fnv1a(gxp)
    out = bytearray(RGXC_MAGIC)
    out += struct.pack("<IQI", RGXC_SCHEMA, key, len(ident))
    out += ident
    out += struct.pack("<IQ", len(gxp), checksum)
    out += gxp
    return bytes(out)


def verify_rgxc_entry(data, expected_key):
    """Validates an RGXC cache file's header, key, FNV-1a checksum, and inner GXP layout."""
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
    err = validate_gxp(gxp)
    if err:
        return f"invalid inner GXP: {err}"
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


def export_jobs(radical_exe, game_dir, schemas_dir, out_dir, cg_programs=None, check_freshness=True, *, launch=False):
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
        "--frames", "1",
        "--export-launch-jobs" if launch else "--export-cg-jobs", str(out_dir),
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


def first_launch_jobs(game_dir, schemas_dir=None, cg_programs=None, radical_exe=None):
    """Export the game's complete RCGJ bundle without resolving a build-time compiler."""
    exe = Path(radical_exe) if radical_exe else default_radical_exe()
    schemas = Path(schemas_dir) if schemas_dir else default_schemas_dir()
    if not exe or not exe.is_file():
        raise PrecompileError("build the PC host first or pass --radical-exe")
    if not schemas or not schemas.is_dir():
        raise PrecompileError("type-tree schemas folder not found (pass --schemas)")
    with tempfile.TemporaryDirectory(prefix="radical-launch-jobs-") as tmp:
        path, _ = export_jobs(exe, game_dir, schemas, tmp, cg_programs=cg_programs, launch=True)
        size = path.stat().st_size
        if size >= LAUNCH_FILE_LIMIT:
            raise PrecompileError(f"first-launch shader list is {size} bytes, must be below {LAUNCH_FILE_LIMIT}")
        blob = path.read_bytes()
    jobs = parse_cg_jobs(blob)
    if not jobs:
        raise PrecompileError("empty first-launch shader list")
    if len({j["key"] for j in jobs}) != len(jobs):
        raise PrecompileError("duplicate first-launch shader key")
    return blob, len(jobs)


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


def select_missing_jobs(jobs, cache_dir, *, require_psp2cgc=False, require_identity=None):
    """Returns (present_keys, missing_jobs) after verifying every existing RGXC file in cache_dir."""
    cache_dir = Path(cache_dir)
    want_id = None
    if require_identity is not None:
        want_id = require_identity.encode("utf-8") if isinstance(require_identity, str) else bytes(require_identity)
    present, missing = [], []
    for j in jobs:
        fname = f"{j['key']:016x}.gxp"
        f = cache_dir / fname
        if f.is_file():
            data = f.read_bytes()
            if verify_rgxc_entry(data, j["key"]) is None:
                # An auto build may have mixed in Vita3K blobs. Check each
                # entry's recorded compiler, not just the last run's manifest.
                size, = struct.unpack_from("<I", data, 16)
                identity = data[20:20 + size]
                if want_id is not None and identity != want_id:
                    missing.append(j)
                    continue
                if not require_psp2cgc or re.search(rb"(?:^|[\\/])psp2cgc(?:\.exe)?(?:[:\s]|$)", identity, re.I):
                    present.append(j["key"])
                    continue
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


def _resolve_executable(value, path_env=None):
    """Resolves a path or command name to an existing executable file, or None."""
    p = Path(value)
    if p.is_file():
        return p
    found = shutil.which(str(value), path=path_env)
    return Path(found) if found else None


def find_psp2cgc(psp2cgc=None, env=None, config=None):
    """Locates a local psp2cgc compiler executable via --psp2cgc, RADICAL_PSP2CGC, local.json (`psp2cgc`),
    or PATH (in that order). Returns a Path or None. Raises PrecompileError if an explicit path is invalid."""
    eff_env = os.environ if env is None else env
    path_env = eff_env.get("PATH")
    if psp2cgc:
        exe = _resolve_executable(psp2cgc, path_env=path_env)
        if not exe:
            raise PrecompileError(f"--psp2cgc executable not found: {psp2cgc}")
        return exe
    env_val = eff_env.get("RADICAL_PSP2CGC")
    if env_val:
        try:
            expanded = local_config.expand(env_val, eff_env)
        except local_config.Missing as e:
            raise PrecompileError(str(e))
        exe = _resolve_executable(expanded, path_env=path_env)
        if not exe:
            raise PrecompileError(f"RADICAL_PSP2CGC executable not found: {expanded}")
        return exe
    try:
        cfg_val = local_config.get("psp2cgc", env=eff_env, config=config)
    except local_config.Missing as e:
        raise PrecompileError(str(e))
    if cfg_val:
        try:
            expanded = local_config.expand(cfg_val, eff_env)
        except local_config.Missing as e:
            raise PrecompileError(str(e))
        exe = _resolve_executable(expanded, path_env=path_env)
        if not exe:
            raise PrecompileError(f"local config psp2cgc executable not found: {expanded}")
        return exe
    found = shutil.which("psp2cgc", path=path_env)
    return Path(found) if found else None


def find_vita_shaderc(vita_shaderc=None, env=None, config=None):
    """Locates a local vita-shaderc executable via --vita-shaderc, RADICAL_VITA_SHADERC,
    local.json (`vita_shaderc`), or PATH (in that order). Returns a Path or None."""
    eff_env = os.environ if env is None else env
    path_env = eff_env.get("PATH")
    if vita_shaderc:
        exe = _resolve_executable(vita_shaderc, path_env=path_env)
        if not exe:
            raise PrecompileError(f"--vita-shaderc executable not found: {vita_shaderc}")
        return exe
    env_val = eff_env.get("RADICAL_VITA_SHADERC")
    if env_val:
        try:
            expanded = local_config.expand(env_val, eff_env)
        except local_config.Missing as e:
            raise PrecompileError(str(e))
        exe = _resolve_executable(expanded, path_env=path_env)
        if not exe:
            raise PrecompileError(f"RADICAL_VITA_SHADERC executable not found: {expanded}")
        return exe
    try:
        cfg_val = local_config.get("vita_shaderc", env=eff_env, config=config)
    except local_config.Missing as e:
        raise PrecompileError(str(e))
    if cfg_val:
        try:
            expanded = local_config.expand(cfg_val, eff_env)
        except local_config.Missing as e:
            raise PrecompileError(str(e))
        exe = _resolve_executable(expanded, path_env=path_env)
        if not exe:
            raise PrecompileError(f"local config vita_shaderc executable not found: {expanded}")
        return exe
    found = shutil.which("vita-shaderc", path=path_env)
    return Path(found) if found else None


def resolve_backend(backend="auto", psp2cgc=None, vita_shaderc=None, env=None, config=None):
    """Selects ('psp2cgc', Path), ('vita-shaderc', Path), or ('vita3k', None)."""
    if backend not in BACKENDS:
        raise PrecompileError(f"unknown backend {backend!r} (expected one of {', '.join(BACKENDS)})")
    if backend == "vita3k":
        return "vita3k", None
    if backend == "vita-shaderc":
        exe = find_vita_shaderc(vita_shaderc=vita_shaderc, env=env, config=config)
        if exe is None:
            raise PrecompileError(
                "vita-shaderc not found (pass --vita-shaderc, set RADICAL_VITA_SHADERC, "
                "set vita_shaderc in local.json, or add vita-shaderc to PATH)"
            )
        return "vita-shaderc", exe
    exe = find_psp2cgc(psp2cgc=psp2cgc, env=env, config=config)
    if exe is not None:
        return "psp2cgc", exe
    if backend == "psp2cgc":
        raise PrecompileError(
            "psp2cgc not found (pass --psp2cgc, set RADICAL_PSP2CGC, set psp2cgc in local.json, or add psp2cgc to PATH)"
        )
    return "vita3k", None


def vita_shaderc_identity(vita_shaderc_exe, *, quick=False):
    """Returns a clean, path-free compiler identity string tying RGXC entries to the binary digest and mode."""
    h = hashlib.sha256()
    try:
        with open(vita_shaderc_exe, "rb") as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b""):
                h.update(chunk)
        tag = f"sha256={h.hexdigest()[:16]}"
    except OSError:
        tag = "unknown"
    return f"vita-shaderc {tag}{' quick' if quick else ''}"


def build_vita_shaderc_cmd(vita_shaderc_exe, stage, defines, src_path, out_path, *,
                           extra_flags=("--relaxed",), quick=False):
    """Builds a vita-shaderc CLI command line for a GLSL 450 vertex or fragment shader."""
    if stage not in VITA_SHADERC_STAGE:
        raise PrecompileError(f"invalid shader stage {stage!r}")
    cmd = [str(vita_shaderc_exe), "-S", VITA_SHADERC_STAGE[stage], *extra_flags]
    if quick and "--quick" not in cmd:
        cmd.append("--quick")
    for d in defines:
        ds = d.decode("utf-8") if isinstance(d, (bytes, bytearray)) else str(d)
        cmd.append(f"-D{ds}")
    cmd += ["-o", str(out_path), str(src_path)]
    return cmd


def compile_with_vita_shaderc(missing_jobs, out_cache_dir, vita_shaderc_exe, *,
                              jobs=None, timeout=180, quick=False, cg_to_glsl=None, repo=REPO):
    """Compiles `missing_jobs` natively in parallel via `vita-shaderc`, rejecting GPU-hang warnings."""
    if jobs is not None and jobs < 1:
        raise PrecompileError(f"--jobs must be >= 1 (got {jobs})")
    if not missing_jobs:
        return
    workers = jobs if jobs is not None else (os.cpu_count() or 1)
    workers = max(1, min(workers, len(missing_jobs)))
    out_cache_dir = Path(out_cache_dir)
    out_cache_dir.mkdir(parents=True, exist_ok=True)
    identity = vita_shaderc_identity(vita_shaderc_exe, quick=quick)
    source_map = cg_to_glsl if cg_to_glsl is not None else builtin_glsl.build_cg_to_glsl_map(repo)

    with tempfile.TemporaryDirectory(prefix="radical-vita-shaderc-") as tmp:
        tmp_path = Path(tmp)

        def compile_one(idx, job):
            key = job["key"]
            stage = job["stage"]
            label = job["label"].decode("utf-8", "replace")
            raw_src = job["source"]
            if builtin_glsl.is_glsl_source(raw_src):
                glsl_bytes = raw_src if isinstance(raw_src, (bytes, bytearray)) else raw_src.encode("utf-8")
                extra_flags = ("--relaxed",)
            else:
                sha = hashlib.sha256(raw_src).hexdigest()
                mapped = source_map.get((stage, sha))
                if mapped is None:
                    return key, label, "no GLSL 450 source for Cg shader (port to GLSL or use psp2cgc/vita3k backend)"
                glsl_bytes = mapped.source.encode("utf-8")
                extra_flags = mapped.flags
            ext = "vert" if stage == 0 else "frag"
            src_file = tmp_path / f"{idx:06d}_{key:016x}.{ext}"
            out_file = tmp_path / f"{idx:06d}_{key:016x}.gxp"
            src_file.write_bytes(glsl_bytes)
            cmd = build_vita_shaderc_cmd(
                vita_shaderc_exe, stage, job["defines"], src_file, out_file,
                extra_flags=extra_flags, quick=quick,
            )
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
            except (OSError, subprocess.TimeoutExpired) as e:
                return key, label, f"failed to run vita-shaderc: {e}"
            diag = "\n".join(part for part in (r.stderr.strip(), r.stdout.strip()) if part)
            if r.returncode != 0:
                if len(diag) > 400:
                    diag = diag[:400] + "..."
                return key, label, f"exit {r.returncode}: {diag or 'no diagnostics'}"
            if VITA_SHADERC_HANG_WARNING_RE.search(diag):
                return key, label, f"refused GPU-hang warning: {diag[:400]}"
            if not out_file.is_file():
                return key, label, "vita-shaderc produced no output file"
            gxp = out_file.read_bytes()
            err = validate_gxp(gxp)
            if err:
                return key, label, f"GXP validation failed: {err}"
            entry = wrap_rgxc_entry(key, identity, gxp)
            err = verify_rgxc_entry(entry, key)
            if err:
                return key, label, f"RGXC verification failed: {err}"
            final_path = out_cache_dir / f"{key:016x}.gxp"
            tmp_out = out_cache_dir / f"{key:016x}.gxp.{idx}.tmp"
            tmp_out.write_bytes(entry)
            os.replace(tmp_out, final_path)
            return None

        failures = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            futs = [pool.submit(compile_one, idx, job) for idx, job in enumerate(missing_jobs)]
            for fut in concurrent.futures.as_completed(futs):
                res = fut.result()
                if res is not None:
                    failures.append(res)

        if failures:
            failures.sort(key=lambda item: item[0])
            shown = "\n".join(f"  {key:016x} ({label}): {msg}" for key, label, msg in failures[:5])
            extra = f"\n  ... +{len(failures) - 5} more" if len(failures) > 5 else ""
            raise PrecompileError(
                f"vita-shaderc failed on {len(failures)}/{len(missing_jobs)} shader(s):\n{shown}{extra}"
            )


def psp2cgc_identity(psp2cgc_exe):
    """Queries `psp2cgc -v` for a clean, path-free compiler identity string for RGXC entries."""
    try:
        r = subprocess.run([str(psp2cgc_exe), "-v"], capture_output=True, text=True, timeout=15)
        for text in (r.stdout, r.stderr):
            for line in (text or "").splitlines():
                line = line.strip()
                if line:
                    return line.encode("utf-8")[:256].decode("utf-8", "ignore")
    except (OSError, subprocess.TimeoutExpired):
        pass
    return "psp2cgc"


def build_psp2cgc_cmd(psp2cgc_exe, stage, defines, src_path, out_path):
    """Builds the psp2cgc command line matching SceShaccCgCompileOptions in shader_compiler.cpp."""
    if stage not in PSP2CGC_PROFILE:
        raise PrecompileError(f"invalid shader stage {stage!r}")
    cmd = [
        str(psp2cgc_exe),
        "-profile", PSP2CGC_PROFILE[stage],
        *PSP2CGC_BASE_FLAGS,
    ]
    for d in defines:
        ds = d.decode("utf-8") if isinstance(d, (bytes, bytearray)) else str(d)
        cmd.append(f"-D{ds}")
    cmd += ["-o", str(out_path), str(src_path)]
    return cmd


def compile_with_psp2cgc(missing_jobs, out_cache_dir, psp2cgc_exe, jobs=None, timeout=120):
    """Compiles `missing_jobs` natively in parallel via `psp2cgc`, validates every GXP, and writes RGXC v2 entries."""
    if jobs is not None and jobs < 1:
        raise PrecompileError(f"--jobs must be >= 1 (got {jobs})")
    if not missing_jobs:
        return
    workers = jobs if jobs is not None else (os.cpu_count() or 1)
    workers = max(1, min(workers, len(missing_jobs)))
    out_cache_dir = Path(out_cache_dir)
    out_cache_dir.mkdir(parents=True, exist_ok=True)
    identity = psp2cgc_identity(psp2cgc_exe)

    with tempfile.TemporaryDirectory(prefix="radical-psp2cgc-") as tmp:
        tmp_path = Path(tmp)

        def compile_one(idx, job):
            key = job["key"]
            label = job["label"].decode("utf-8", "replace")
            src_file = tmp_path / f"{idx:06d}_{key:016x}.cg"
            out_file = tmp_path / f"{idx:06d}_{key:016x}.gxp"
            src_file.write_bytes(job["source"])
            cmd = build_psp2cgc_cmd(psp2cgc_exe, job["stage"], job["defines"], src_file, out_file)
            try:
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
            except (OSError, subprocess.TimeoutExpired) as e:
                return key, label, f"failed to run psp2cgc: {e}"
            if r.returncode != 0:
                diag = (r.stderr or r.stdout or "").strip()
                if len(diag) > 400:
                    diag = diag[:400] + "..."
                return key, label, f"exit {r.returncode}: {diag or 'no diagnostics'}"
            if not out_file.is_file():
                return key, label, "psp2cgc produced no output file"
            gxp = out_file.read_bytes()
            err = validate_gxp(gxp)
            if err:
                return key, label, f"GXP validation failed: {err}"
            entry = wrap_rgxc_entry(key, identity, gxp)
            err = verify_rgxc_entry(entry, key)
            if err:
                return key, label, f"RGXC verification failed: {err}"
            final_path = out_cache_dir / f"{key:016x}.gxp"
            tmp_out = out_cache_dir / f"{key:016x}.gxp.{idx}.tmp"
            tmp_out.write_bytes(entry)
            os.replace(tmp_out, final_path)
            return None

        failures = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
            futs = [pool.submit(compile_one, idx, job) for idx, job in enumerate(missing_jobs)]
            for fut in concurrent.futures.as_completed(futs):
                res = fut.result()
                if res is not None:
                    failures.append(res)

        if failures:
            failures.sort(key=lambda item: item[0])
            shown = "\n".join(f"  {key:016x} ({label}): {msg}" for key, label, msg in failures[:5])
            extra = f"\n  ... +{len(failures) - 5} more" if len(failures) > 5 else ""
            raise PrecompileError(f"psp2cgc failed on {len(failures)}/{len(missing_jobs)} shader(s):\n{shown}{extra}")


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
               rebuild_probe=False, instance=42, seconds=600, backend="auto", psp2cgc=None,
               vita_shaderc=None, vita_shaderc_quick=False, jobs=None):
    """End-to-end AOT shader pre-compilation into `out_dir`; returns manifest dict."""
    if jobs is not None and jobs < 1:
        raise PrecompileError(f"--jobs must be >= 1 (got {jobs})")
    chosen_backend, compiler_exe = resolve_backend(
        backend=backend, psp2cgc=psp2cgc, vita_shaderc=vita_shaderc
    )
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

    t0 = time.monotonic()
    bin_path, _ = export_jobs(radical_exe, game_dir, schemas_dir, out_dir, cg_programs=cg_programs)
    jobs_blob = bin_path.read_bytes()
    jobs_sha = hashlib.sha256(jobs_blob).hexdigest()
    parsed_jobs = parse_cg_jobs(jobs_blob)
    req_identity = (
        vita_shaderc_identity(compiler_exe, quick=vita_shaderc_quick)
        if chosen_backend == "vita-shaderc" else None
    )
    present, missing = select_missing_jobs(
        parsed_jobs, cache_dir,
        require_psp2cgc=backend == "psp2cgc",
        require_identity=req_identity,
    )
    print(f"precompile-shaders: {len(parsed_jobs)} unique GXP jobs ({len(present)} cached, {len(missing)} to compile)",
          flush=True)

    if missing:
        t_compile = time.monotonic()
        if chosen_backend == "psp2cgc":
            workers = jobs if jobs is not None else (os.cpu_count() or 1)
            print(f"precompile-shaders: compiling {len(missing)} shader(s) with psp2cgc ({workers} jobs)", flush=True)
            compile_with_psp2cgc(missing, cache_dir, compiler_exe, jobs=jobs)
        elif chosen_backend == "vita-shaderc":
            workers = jobs if jobs is not None else (os.cpu_count() or 1)
            mode = " quick" if vita_shaderc_quick else ""
            print(f"precompile-shaders: compiling {len(missing)} shader(s) with vita-shaderc{mode} ({workers} jobs)",
                  flush=True)
            compile_with_vita_shaderc(missing, cache_dir, compiler_exe, jobs=jobs, quick=vita_shaderc_quick)
        else:
            print(f"precompile-shaders: compiling {len(missing)} shader(s) with vita3k (instance {instance})", flush=True)
            vpk = ensure_probe_vpk(probe_vpk=probe_vpk, rebuild=rebuild_probe)
            compile_on_vita3k(missing, cache_dir, vpk, instance=instance, seconds=seconds)
        print(f"precompile-shaders: compiled {len(missing)} shader(s) in {time.monotonic() - t_compile:.2f}s", flush=True)

    # Prune stale .gxp files that are no longer in this game's job list so the VPK ships only needed blobs.
    wanted = {f"{j['key']:016x}.gxp" for j in parsed_jobs}
    for f in list(cache_dir.glob("*.gxp")):
        if f.name not in wanted:
            f.unlink()

    files = {}
    total_bytes = 0
    for j in sorted(parsed_jobs, key=lambda x: x["key"]):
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
        "backend": chosen_backend,
        "shader_sources": shader_sources,
        "jobs_sha256": jobs_sha,
        "count": len(files),
        "bytes": total_bytes,
        "files": files,
    }
    if chosen_backend == "vita-shaderc":
        manifest["builtin_glsl_sha256"] = hashlib.sha256((HERE / "builtin_glsl.py").read_bytes()).hexdigest()
        manifest["vita_shaderc_quick"] = bool(vita_shaderc_quick)
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"precompile-shaders: {len(files)} validated GXP blobs ({total_bytes / 1048576.0:.2f} MiB) in {cache_dir} "
          f"({time.monotonic() - t0:.2f}s total)", flush=True)
    return manifest


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--game", required=True, help="game install directory (*_Data parent)")
    ap.add_argument("--schemas", help="type-tree schemas folder (default: work/typetrees)")
    ap.add_argument("--cg-programs", help="optional game cg-programs.txt manifest")
    ap.add_argument("--out", required=True, help="output directory (writes shader-cache/*.gxp and manifest.json)")
    ap.add_argument("--radical-exe", help="path to PC radical.exe (default: build/radical.exe)")
    ap.add_argument("--backend", choices=BACKENDS, default="auto",
                    help="compiler backend: auto (psp2cgc if available, else vita3k), psp2cgc, vita-shaderc, or vita3k (default: auto)")
    ap.add_argument("--psp2cgc", help="path to local psp2cgc executable (overrides RADICAL_PSP2CGC, local.json, PATH)")
    ap.add_argument("--vita-shaderc", help="path to local vita-shaderc executable (overrides RADICAL_VITA_SHADERC, local.json, PATH)")
    ap.add_argument("--vita-shaderc-quick", action="store_true",
                    help="pass --quick to vita-shaderc for faster compiles")
    ap.add_argument("--jobs", "-j", type=int, default=None,
                    help="parallel psp2cgc / vita-shaderc compile jobs (default: CPU count)")
    ap.add_argument("--probe-vpk", help="path to RDCL00010 probe VPK (default: work/vita-engine/out/radical_vita.vpk)")
    ap.add_argument("--rebuild-probe", action="store_true", help="rebuild the RDCL00010 probe VPK before compiling")
    ap.add_argument("--instance", type=int, default=42, help="Vita3K instance on the Vita host (default 42)")
    ap.add_argument("--seconds", type=int, default=600, help="Vita3K timeout in seconds (default 600)")
    a = ap.parse_args(argv)
    try:
        precompile(a.game, a.schemas, a.out, cg_programs=a.cg_programs, radical_exe=a.radical_exe,
                   probe_vpk=a.probe_vpk, rebuild_probe=a.rebuild_probe, instance=a.instance, seconds=a.seconds,
                   backend=a.backend, psp2cgc=a.psp2cgc, vita_shaderc=a.vita_shaderc,
                   vita_shaderc_quick=a.vita_shaderc_quick, jobs=a.jobs)
    except PrecompileError as e:
        sys.exit(f"precompile-shaders: {e}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
