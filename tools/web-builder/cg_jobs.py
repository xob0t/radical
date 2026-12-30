"""Clean-room, Pyodide-safe client-side generator for Radical's `cg-jobs.bin` (RCGJ v1) shader compile-job bundle.

Mirrors Radical's PC `--export-cg-jobs` (`hosts/common/host_common.cpp`, `runtime/render/shader.cpp`,
`runtime/render/program_source.cpp`, `runtime/gfx/gxm/shader_cache.cpp`) so a browser VPK builder can generate
`cg-jobs.bin` locally from:
  1. The player's serialized Unity shaders (ClassID 48, Unity 2020/2021+/Unity 6 `m_ParsedForm` + LZ4 platform blob,
     or pre-parsed `ShaderSpec` objects),
  2. The port's `cg/cg-programs.txt` manifest and `.cg` source files, and
  3. Radical's plain open-source `builtin-cg.json` manifest (exported from C++ sources by `export_builtin_cg.py`).

Uses only the Python standard library for job generation and RCGJ encoding/decoding, `lz4.block` when available
(with a pure-Python LZ4 block decompressor fallback), and imports `UnityPy` lazily only when scanning serialized
files on disk (`collect_shaders_from_data_dir` / `generate_cg_jobs_from_data_dir`).
"""

import collections
from dataclasses import dataclass, field
import gc
import json
from pathlib import Path
import re
import stat
import struct
from functools import lru_cache

STAGE_VERTEX = 0
STAGE_FRAGMENT = 1

RCGJ_MAGIC = b"RCGJ"
RCGJ_VERSION = 1
MAX_JOBS = 65536
MAX_JOB_STRING = 1 << 20
MAX_JOB_DEFINES = 1024

DEFAULT_CACHE_SCHEMA = 2
DEFAULT_COMPILE_OPTIONS = "entry=main fx=1 O3 fastmath=0 fastprecision=0 fastint=0 W1 locale=en"
FNV_BASIS = 1469598103934665603
FNV_PRIME = 1099511628211
FNV_MASK = (1 << 64) - 1

MANIFEST_HEADER = "radical-cg-programs 1"
MAX_MANIFEST_BYTES = 1 << 20
MAX_SOURCE_BYTES = 256 << 10
MAX_PROGRAMS = 4096

BUILTIN_CG_FORMAT = 1

_BLEND_FACTORS = frozenset((
    "Zero", "One", "DstColor", "SrcColor", "OneMinusDstColor", "SrcAlpha",
    "OneMinusSrcColor", "DstAlpha", "OneMinusDstAlpha", "SrcAlphaSaturate", "OneMinusSrcAlpha",
))
_BLEND_OPS = frozenset(("Add", "Subtract", "ReverseSubtract", "Min", "Max"))
_LIGHT_KEYWORDS = ("DIRECTIONAL", "POINT", "SPOT", "POINT_COOKIE", "DIRECTIONAL_COOKIE")
_WORD_RE = re.compile(r"^[A-Za-z0-9_]+$")
_PART_RE = re.compile(r"^[A-Za-z0-9_.-]+$")
_IDENT_BYTE_TABLE = bytes(
    b if (65 <= b <= 90 or 97 <= b <= 122 or 48 <= b <= 57 or b == 95) else 95
    for b in range(256)
)

_SKIP_DATA_SUFFIXES = frozenset((
    ".ress", ".resource", ".txt", ".json", ".info", ".config", ".dll",
    ".bin", ".bak", ".log", ".required", ".manifest", ".png", ".jpg", ".xml",
))


class CgJobsError(Exception):
    pass


@dataclass
class CgProgram:
    shader: str
    pass_index: int = 0
    keywords: list[str] = field(default_factory=list)
    allowed_keywords: list[str] = field(default_factory=list)
    vertex: str = ""
    fragment: str = ""
    game: bool = False
    allows_lit_sprite_batch: bool = False
    has_spot_cookie_variant: bool = False
    cross_stage_light_defines: bool = False
    sprite_spot_scissor: bool = False
    match_pass_alpha_mode: bool = False
    zero_alpha_sprite_cull: bool = False


@dataclass
class CgCompileJob:
    key: int
    stage: int
    label: str
    source: str
    defines: list[str] = field(default_factory=list)


@dataclass
class InternalJobSpec:
    stage: int
    label: str
    source: str
    defines: list[str] = field(default_factory=list)


@dataclass
class BuiltinCgCatalog:
    cache_schema: int
    compile_options: str
    clear_jobs: list[InternalJobSpec]
    sprite_grid_jobs: list[InternalJobSpec]
    legacy_prepass_jobs: list[InternalJobSpec]
    programs: list[CgProgram]


@dataclass
class VariantSpec:
    """One compiled stage variant of a ShaderPass."""
    keywords: list[str] = field(default_factory=list)
    constants: list[str] = field(default_factory=list)
    # Optional set of all reflected constant parameter names across BOTH bound and unbound CBs (mirrors
    # `inject_cg_prepass_final_light_params` in `shader.cpp:686-701`). When None, falls back to `constants`.
    all_param_names: set[str] | None = None
    # Optional CB slot bitmask (slots 0..31) already occupied by this variant's bound CBs, used only when
    # `pass_is_prepass_final` synthesizes a free CB slot for `_WorldSpaceLightPos0`/`_LightColor0`.
    used_cb_slots: int = 0
    # Deferred raw extraction fields (populated by `parse_shader_object` when skipping unported variants lazily).
    _raw_deferred: object = field(default=None, repr=False, compare=False)
    _materialize_failed: bool = field(default=False, repr=False, compare=False)


@dataclass
class PassSpec:
    pass_index: int
    pass_type: int = 0
    tags: dict[str, str] = field(default_factory=dict)
    pass_straight_alpha: bool = False
    vs_variants: list[VariantSpec] = field(default_factory=list)
    ps_variants: list[VariantSpec] = field(default_factory=list)


@dataclass
class ShaderSpec:
    name: str
    subshaders: list[list[PassSpec]] = field(default_factory=list)


# ---- FNV-1a cache key and RCGJ binary format -------------------------------------------------------------------

def _fnv1a(h: int, data: bytes) -> int:
    for b in data:
        h ^= b
        h = (h * FNV_PRIME) & FNV_MASK
    return h


@lru_cache(maxsize=256)
def _source_hash(stage, source, cache_schema, compile_options):
    # Thousands of variants can share a long source prefix.
    h = FNV_BASIS
    h = _fnv1a(h, struct.pack("<I", cache_schema))
    h = _fnv1a(h, compile_options.encode("utf-8") + b"\x00")
    profile = b"sce_vp_psp2\x00" if stage == STAGE_VERTEX else b"sce_fp_psp2\x00"
    h = _fnv1a(h, profile)
    src_bytes = source.encode("utf-8")
    h = _fnv1a(h, struct.pack("<I", len(src_bytes)))
    h = _fnv1a(h, src_bytes)
    return h


def cache_key(
    stage: int,
    source: str,
    defines: list[str] | tuple[str, ...],
    *,
    cache_schema: int = DEFAULT_CACHE_SCHEMA,
    compile_options: str = DEFAULT_COMPILE_OPTIONS,
) -> int:
    """Computes Radical's 64-bit GXM shader cache key (`gxm::cache_key` in `shader_cache.cpp`)."""
    if stage not in (STAGE_VERTEX, STAGE_FRAGMENT):
        raise CgJobsError(f"invalid shader stage {stage!r}")
    h = _source_hash(stage, source, cache_schema, compile_options)
    for d in defines:
        h = _fnv1a(h, d.encode("utf-8") + b"\x00")
    return h


def encode_cg_jobs(jobs: list[CgCompileJob]) -> bytes:
    """Encodes a list of `CgCompileJob`s into Radical's binary RCGJ v1 bundle (`gxm::encode_cg_jobs`)."""
    if len(jobs) > MAX_JOBS:
        raise CgJobsError(f"too many compile jobs ({len(jobs)} > {MAX_JOBS})")
    out = bytearray(RCGJ_MAGIC)
    out += struct.pack("<II", RCGJ_VERSION, len(jobs))
    for j in jobs:
        if j.stage not in (STAGE_VERTEX, STAGE_FRAGMENT):
            raise CgJobsError(f"invalid shader stage {j.stage!r}")
        if len(j.defines) > MAX_JOB_DEFINES:
            raise CgJobsError(f"too many defines ({len(j.defines)} > {MAX_JOB_DEFINES})")
        out += struct.pack("<QB", j.key & FNV_MASK, j.stage)
        for text in (j.label, j.source):
            raw = text.encode("utf-8")
            if len(raw) > MAX_JOB_STRING:
                raise CgJobsError(f"job string exceeds {MAX_JOB_STRING} bytes")
            out += struct.pack("<I", len(raw))
            out += raw
        out += struct.pack("<I", len(j.defines))
        for d in j.defines:
            raw = d.encode("utf-8")
            if len(raw) > 4096:
                raise CgJobsError("define string exceeds 4096 bytes")
            out += struct.pack("<I", len(raw))
            out += raw
    return bytes(out)


@lru_cache(maxsize=256)
def _launch_identifiers(source):
    # Match launch_defines in shader_cache.cpp. If preprocessing can create
    # identifiers we cannot see here, keep each job independent.
    joined = re.sub(r"\\\r?\n", "", source)
    if any(t in joined for t in ("\\", "##", "%:", "??", "include", "import")):
        return None
    return frozenset(re.findall("[A-Za-z0-9_]+", joined))


def encode_launch_jobs(jobs: list[CgCompileJob]) -> bytes:
    """RCGJ v2, for runtimes that support source tables and cache aliases."""
    if not jobs or len(jobs) > MAX_JOBS or len({j.key for j in jobs}) != len(jobs):
        raise CgJobsError("empty, duplicate or oversized launch job list")
    groups = {}
    sources = {}
    for j in sorted(jobs, key=lambda job: job.key):
        if j.stage not in (STAGE_VERTEX, STAGE_FRAGMENT) or len(j.defines) > MAX_JOB_DEFINES:
            raise CgJobsError("invalid launch job")
        sources.setdefault(j.source, len(sources))
        words = _launch_identifiers(j.source)
        key = j.key
        if words is not None and all(re.fullmatch("[A-Za-z_][A-Za-z0-9_]*", d) for d in j.defines):
            key = (j.stage, j.source, tuple(d for d in j.defines if d in words))
        groups.setdefault(key, []).append(j)

    out = bytearray(struct.pack("<4sIII", RCGJ_MAGIC, 2, len(groups), len(sources)))

    def string(text, limit=MAX_JOB_STRING):
        raw = text.encode("utf-8")
        if len(raw) > limit:
            raise CgJobsError("launch job string too long")
        out.extend(struct.pack("<I", len(raw)))
        out.extend(raw)

    for source in sources:
        string(source)
    for group in groups.values():
        j = group[0]
        out += struct.pack("<QB", j.key, j.stage)
        string(j.label)
        out += struct.pack("<II", sources[j.source], len(j.defines))
        for define in j.defines:
            string(define, 4096)
        out += struct.pack("<I", len(group) - 1)
        for alias in group[1:]:
            out += struct.pack("<Q", alias.key)
    if len(out) >= 32 << 20:
        raise CgJobsError("first-launch shader list must be below 32 MiB")
    return bytes(out)


def decode_cg_jobs(data: bytes) -> list[CgCompileJob]:
    """Decodes an RCGJ v1 binary bundle (`gxm::decode_cg_jobs`)."""
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise CgJobsError("RCGJ input must be bytes")
    buf = bytes(data)
    n = len(buf)
    if n < 12 or buf[:4] != RCGJ_MAGIC:
        raise CgJobsError("bad RCGJ magic")
    ver, count = struct.unpack_from("<II", buf, 4)
    if ver != RCGJ_VERSION:
        raise CgJobsError(f"unsupported RCGJ version {ver}")
    if count > MAX_JOBS:
        raise CgJobsError("too many compile jobs")
    pos = 12

    def read_str(limit: int, what: str) -> str:
        nonlocal pos
        if pos + 4 > n:
            raise CgJobsError(f"truncated {what}")
        slen = struct.unpack_from("<I", buf, pos)[0]
        pos += 4
        if slen > limit or pos + slen > n:
            raise CgJobsError(f"bad {what}")
        s = buf[pos:pos + slen].decode("utf-8")
        pos += slen
        return s

    out: list[CgCompileJob] = []
    for _ in range(count):
        if pos + 9 > n:
            raise CgJobsError("truncated job header")
        key = struct.unpack_from("<Q", buf, pos)[0]
        st = buf[pos + 8]
        pos += 9
        if st not in (STAGE_VERTEX, STAGE_FRAGMENT):
            raise CgJobsError(f"bad shader stage {st}")
        label = read_str(MAX_JOB_STRING, "job label")
        source = read_str(MAX_JOB_STRING, "job source")
        if pos + 4 > n:
            raise CgJobsError("truncated defines count")
        ndefs = struct.unpack_from("<I", buf, pos)[0]
        pos += 4
        if ndefs > MAX_JOB_DEFINES:
            raise CgJobsError("too many defines")
        defines = [read_str(4096, "define string") for _ in range(ndefs)]
        out.append(CgCompileJob(key=key, stage=st, label=label, source=source, defines=defines))
    if pos != n:
        raise CgJobsError("trailing bytes in RCGJ bundle")
    return out


def format_cg_jobs_tsv(jobs: list[CgCompileJob]) -> str:
    """Formats jobs as `cg-jobs.tsv` matching PC `--export-cg-jobs`."""
    lines = ["key\tstage\tlabel\tdefines"]
    for j in jobs:
        st = "vs" if j.stage == STAGE_VERTEX else "fs"
        lines.append(f"{j.key:016x}\t{st}\t{j.label}\t{' '.join(j.defines)}")
    return "\n".join(lines) + "\n"


# ---- Built-in Cg manifest loading ------------------------------------------------------------------------------

def load_builtin_cg(source) -> BuiltinCgCatalog:
    """Loads `builtin-cg.json` from a Path, JSON string/bytes, or already-parsed dict."""
    if isinstance(source, BuiltinCgCatalog):
        return source
    if isinstance(source, Path):
        doc = json.loads(source.read_text(encoding="utf-8"))
    elif isinstance(source, (bytes, bytearray)):
        doc = json.loads(source.decode("utf-8"))
    elif isinstance(source, str):
        stripped = source.lstrip()
        if stripped.startswith("{"):
            doc = json.loads(source)
        else:
            doc = json.loads(Path(source).read_text(encoding="utf-8"))
    elif isinstance(source, dict):
        doc = source
    else:
        raise CgJobsError(f"unsupported builtin Cg source: {type(source).__name__}")

    if not isinstance(doc, dict) or doc.get("format") != BUILTIN_CG_FORMAT:
        raise CgJobsError(f"unsupported builtin-cg.json format: {doc.get('format')!r}")

    cache_schema = int(doc["cache_schema"])
    compile_options = str(doc["compile_options"])

    def _parse_internal(key: str) -> list[InternalJobSpec]:
        items = (doc.get("internal_jobs") or {}).get(key)
        if not isinstance(items, list):
            raise CgJobsError(f"builtin-cg.json missing internal_jobs.{key}")
        out = []
        for it in items:
            out.append(InternalJobSpec(
                stage=int(it["stage"]),
                label=str(it["label"]),
                source=str(it["source"]),
                defines=[str(d) for d in it.get("defines", ())],
            ))
        return out

    progs = []
    for p in doc.get("programs") or ():
        progs.append(CgProgram(
            shader=str(p["shader"]),
            pass_index=int(p.get("pass", 0)),
            keywords=[str(k) for k in p.get("keywords", ())],
            allowed_keywords=[str(k) for k in p.get("allowed_keywords", ())],
            vertex=str(p["vertex"]),
            fragment=str(p["fragment"]),
            game=False,
            allows_lit_sprite_batch=bool(p.get("allows_lit_sprite_batch", False)),
            has_spot_cookie_variant=bool(p.get("has_spot_cookie_variant", False)),
            cross_stage_light_defines=bool(p.get("cross_stage_light_defines", False)),
            sprite_spot_scissor=bool(p.get("sprite_spot_scissor", False)),
            match_pass_alpha_mode=bool(p.get("match_pass_alpha_mode", False)),
            zero_alpha_sprite_cull=bool(p.get("zero_alpha_sprite_cull", False)),
        ))

    return BuiltinCgCatalog(
        cache_schema=cache_schema,
        compile_options=compile_options,
        clear_jobs=_parse_internal("clear"),
        sprite_grid_jobs=_parse_internal("sprite_grid"),
        legacy_prepass_jobs=_parse_internal("legacy_prepass"),
        programs=progs,
    )


# ---- Game cg-programs.txt manifest parser ----------------------------------------------------------------------

def _normalize_crlf(text: str) -> str:
    return text.replace("\r\n", "\n")


def _is_plain_name(name: str) -> bool:
    if not name or len(name) > 200:
        return False
    for part in name.split("/"):
        if not part or part in (".", "..") or not _PART_RE.fullmatch(part):
            return False
    return True


def _validate_blend_field(field_text: str) -> None:
    seen = set()
    for item in field_text.split(" "):
        if "=" not in item:
            raise CgJobsError(f"bad blend item {item!r} (blend=, blend_alpha=, op= or op_alpha=)")
        k, v = item.split("=", 1)
        if k not in ("blend", "blend_alpha", "op", "op_alpha"):
            raise CgJobsError(f"bad blend item {item!r} (blend=, blend_alpha=, op= or op_alpha=)")
        if k in seen:
            raise CgJobsError(f"{k} given twice")
        seen.add(k)
        if k in ("blend", "blend_alpha"):
            if ":" not in v:
                raise CgJobsError(f"bad {k} {v!r}")
            src, dst = v.split(":", 1)
            if src not in _BLEND_FACTORS or dst not in _BLEND_FACTORS:
                raise CgJobsError(f"bad {k} {v!r}")
        else:
            if v not in _BLEND_OPS:
                raise CgJobsError(f"bad {k} {v!r}")
    if "blend" not in seen:
        raise CgJobsError("a blend field needs blend=<src>:<dst>")


def parse_cg_programs(text_in: str, read_file) -> list[CgProgram]:
    """Parses a port's `cg-programs.txt` manifest matching `render::parse_cg_programs` (`program_source.cpp`).

    `read_file(rel_name) -> bytes | str | None` returns the contents of a referenced `.cg` file (or `None` on error).
    """
    if len(text_in.encode("utf-8")) > MAX_MANIFEST_BYTES:
        raise CgJobsError(f"manifest exceeds {MAX_MANIFEST_BYTES} bytes")
    text = _normalize_crlf(text_in)
    header_seen = False
    seen_ids: set[tuple] = set()
    source_cache: dict[str, str] = {}
    out: list[CgProgram] = []

    for lineno, line in enumerate(text.split("\n"), start=1):
        at = f"line {lineno}: "
        if not line or line.startswith("#"):
            continue
        for ch in line:
            if ord(ch) < 0x20 and ch != "\t":
                raise CgJobsError(f"{at}a control character")
        if not header_seen:
            if line != MANIFEST_HEADER:
                raise CgJobsError(f'{at}expected "{MANIFEST_HEADER}"')
            header_seen = True
            continue
        fields = line.split("\t")
        if len(fields) not in (6, 7) or fields[0] != "program":
            raise CgJobsError(
                f"{at}expected program<TAB>shader<TAB>pass<TAB>keywords<TAB>vertex file<TAB>fragment file[<TAB>blend]"
            )
        shader = fields[1]
        if not shader or len(shader.encode("utf-8")) > 256 or shader[0] == " " or shader[-1] == " ":
            raise CgJobsError(f"{at}bad shader name {shader!r}")
        pass_str = fields[2]
        if (not pass_str or len(pass_str) > 3 or not pass_str.isascii() or not pass_str.isdigit()
                or (len(pass_str) > 1 and pass_str[0] == "0") or int(pass_str) > 255):
            raise CgJobsError(f"{at}pass {pass_str!r} is not a number from 0 to 255")
        pass_idx = int(pass_str)

        keywords: list[str] = []
        if fields[3] != "-":
            for kw in fields[3].split(" "):
                if not kw or len(kw) > 128 or not _WORD_RE.fullmatch(kw):
                    raise CgJobsError(f"{at}bad keyword list {fields[3]!r} (names separated by one space, or -)")
                if kw in keywords:
                    raise CgJobsError(f"{at}keyword {kw} given twice")
                keywords.append(kw)

        prog_id = (shader, pass_idx, tuple(sorted(keywords)))
        if prog_id in seen_ids:
            raise CgJobsError(f"{at}a second program for {shader} pass {pass_str} with the same keywords")
        seen_ids.add(prog_id)

        stages = []
        for s_idx in range(2):
            fname = fields[4 + s_idx]
            if not _is_plain_name(fname):
                raise CgJobsError(f"{at}{fname!r} is not a plain relative file name")
            if fname in source_cache:
                stages.append(source_cache[fname])
                continue
            raw = read_file(fname)
            if raw is None:
                raise CgJobsError(f"{at}{fname} can't be read")
            if isinstance(raw, (bytes, bytearray, memoryview)):
                raw_bytes = bytes(raw)
                if len(raw_bytes) > MAX_SOURCE_BYTES:
                    raise CgJobsError(f"{at}{fname} is over {MAX_SOURCE_BYTES >> 10} KiB")
                if b"\x00" in raw_bytes:
                    raise CgJobsError(f"{at}{fname} holds a NUL byte")
                try:
                    src = raw_bytes.decode("utf-8")
                except UnicodeDecodeError:
                    raise CgJobsError(f"{at}{fname} is not valid UTF-8") from None
            elif isinstance(raw, str):
                if len(raw.encode("utf-8")) > MAX_SOURCE_BYTES:
                    raise CgJobsError(f"{at}{fname} is over {MAX_SOURCE_BYTES >> 10} KiB")
                if "\x00" in raw:
                    raise CgJobsError(f"{at}{fname} holds a NUL byte")
                src = raw
            else:
                raise CgJobsError(f"{at}{fname}: unsupported reader result {type(raw).__name__}")
            src = _normalize_crlf(src)
            if not src.strip(" \t\n"):
                raise CgJobsError(f"{at}{fname} is empty")
            source_cache[fname] = src
            stages.append(src)

        if len(fields) == 7:
            try:
                _validate_blend_field(fields[6])
            except CgJobsError as exc:
                raise CgJobsError(f"{at}{exc}") from None

        if len(out) >= MAX_PROGRAMS:
            raise CgJobsError(f"more than {MAX_PROGRAMS} programs")
        out.append(CgProgram(
            shader=shader,
            pass_index=pass_idx,
            keywords=keywords,
            vertex=stages[0],
            fragment=stages[1],
            game=True,
        ))

    if not header_seen:
        raise CgJobsError(f'no "{MANIFEST_HEADER}" line')
    return out


def load_cg_programs(manifest_path: str | Path) -> list[CgProgram]:
    """Loads a port's `cg/cg-programs.txt` and its referenced `.cg` files from disk."""
    mp = Path(manifest_path)
    try:
        mp_st = mp.stat()
    except OSError as exc:
        raise CgJobsError(f"{mp}: {exc}") from None
    if not stat.S_ISREG(mp_st.st_mode):
        raise CgJobsError(f"{mp}: not a regular file")
    if mp_st.st_size > MAX_MANIFEST_BYTES:
        raise CgJobsError(f"{mp}: over {MAX_MANIFEST_BYTES >> 20} MiB")
    try:
        raw = mp.read_bytes()
    except OSError as exc:
        raise CgJobsError(f"{mp}: {exc}") from None
    if len(raw) > MAX_MANIFEST_BYTES:
        raise CgJobsError(f"{mp}: over {MAX_MANIFEST_BYTES >> 20} MiB")
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        raise CgJobsError(f"{mp}: not valid UTF-8") from None
    folder = mp.parent.resolve()

    def _read(rel: str) -> bytes:
        try:
            target = (folder / rel).resolve()
        except OSError as exc:
            raise CgJobsError(f"{rel}: {exc}") from None
        if folder not in target.parents or not target.is_file():
            raise CgJobsError(f"{rel} is not a file inside {folder}")
        try:
            st = target.stat()
        except OSError as exc:
            raise CgJobsError(f"{rel}: {exc}") from None
        if not stat.S_ISREG(st.st_mode):
            raise CgJobsError(f"{rel} is not a regular file inside {folder}")
        if st.st_size > MAX_SOURCE_BYTES:
            raise CgJobsError(f"{rel} is over {MAX_SOURCE_BYTES >> 10} KiB")
        try:
            data = target.read_bytes()
        except OSError as exc:
            raise CgJobsError(f"{rel}: {exc}") from None
        if len(data) > MAX_SOURCE_BYTES:
            raise CgJobsError(f"{rel} is over {MAX_SOURCE_BYTES >> 10} KiB")
        return data

    return parse_cg_programs(text, _read)


# ---- Program matching and defines (program_source.cpp) ---------------------------------------------------------

def _best_of(programs: list[CgProgram], shader: str, pass_index: int, keywords: list[str]) -> CgProgram | None:
    best: CgProgram | None = None
    kw_set = set(keywords)
    for p in programs:
        if p.pass_index != pass_index or p.shader != shader:
            continue
        if not all(k in kw_set for k in p.keywords):
            continue
        if p.allowed_keywords:
            allowed = set(p.allowed_keywords)
            if not all(k in allowed for k in keywords):
                continue
        if best is None or len(p.keywords) > len(best.keywords):
            best = p
    return best


def find_cg_program(
    game_programs: list[CgProgram],
    builtin_programs: list[CgProgram],
    shader: str,
    pass_index: int,
    keywords: list[str],
) -> CgProgram | None:
    p = _best_of(game_programs, shader, pass_index, keywords)
    if p is not None:
        return p
    return _best_of(builtin_programs, shader, pass_index, keywords)


def find_cg_pair_program(
    game_programs: list[CgProgram],
    builtin_programs: list[CgProgram],
    shader: str,
    pass_index: int,
    vertex_keywords: list[str],
    fragment_keywords: list[str],
) -> CgProgram | None:
    merged = list(vertex_keywords)
    seen = set(merged)
    for k in fragment_keywords:
        if k not in seen:
            seen.add(k)
            merged.append(k)
    return find_cg_program(game_programs, builtin_programs, shader, pass_index, merged)


def pick_cg_pair_program(
    vertex_own: CgProgram | None,
    fragment_own: CgProgram | None,
    game_programs: list[CgProgram],
    builtin_programs: list[CgProgram],
    shader: str,
    pass_index: int,
    vertex_keywords: list[str],
    fragment_keywords: list[str],
) -> CgProgram | None:
    if vertex_own is fragment_own and vertex_keywords == fragment_keywords:
        return vertex_own
    return find_cg_pair_program(
        game_programs, builtin_programs, shader, pass_index, vertex_keywords, fragment_keywords
    )


def cg_defines(
    program: CgProgram,
    stage: int,
    keywords: list[str],
    constants: list[str],
    pass_straight_alpha: bool = False,
    extra: list[str] | tuple[str, ...] = (),
) -> list[str]:
    merged_extra = list(extra)
    if program.match_pass_alpha_mode and stage == STAGE_FRAGMENT and pass_straight_alpha:
        merged_extra.append("RADICAL_UI_STRAIGHT")
    defines = list(keywords)
    seen = set(defines)
    for cname in constants:
        d = "HAS_" + cname.encode("utf-8").translate(_IDENT_BYTE_TABLE).decode("ascii")
        if d not in seen:
            seen.add(d)
            defines.append(d)
    for d in merged_extra:
        if d and d not in seen:
            seen.add(d)
            defines.append(d)
    return defines


def forward_add_vs_extra_defines(
    vs_keywords: list[str],
    vs_constants: list[str],
    ps_keywords: list[str],
    ps_constants: list[str],
) -> list[str]:
    extra: list[str] = []
    for kw in _LIGHT_KEYWORDS:
        if kw in ps_keywords and kw not in vs_keywords:
            extra.append(kw)
    if "_LightMatrix0" in ps_constants and "_LightMatrix0" not in vs_constants:
        extra.append("HAS__LightMatrix0")
    return extra


# ---- LZ4 block decompression (with pure-Python fallback) -------------------------------------------------------

def _lz4_block_decompress_pure(src: bytes, uncompressed_size: int) -> bytes:
    """Pure-Python LZ4 raw block decompressor matching `serialize::lz4_decompress` (`bundle.cpp`)."""
    if uncompressed_size < 0:
        raise CgJobsError(f"negative LZ4 uncompressed size: {uncompressed_size}")
    out = bytearray()
    i = 0
    n = len(src)
    while i < n:
        token = src[i]
        i += 1
        lit_len = token >> 4
        if lit_len == 15:
            while True:
                if i >= n:
                    raise CgJobsError("truncated LZ4 literal length")
                b = src[i]
                i += 1
                lit_len += b
                if b != 255:
                    break
        if lit_len > n - i or lit_len > uncompressed_size - len(out):
            raise CgJobsError("LZ4 literal runs past end of input or output")
        if lit_len:
            out.extend(src[i:i + lit_len])
            i += lit_len
        if i >= n:
            break  # final sequence has literals only
        if n - i < 2:
            raise CgJobsError("truncated LZ4 match offset")
        offset = src[i] | (src[i + 1] << 8)
        i += 2
        if offset == 0 or offset > len(out):
            raise CgJobsError("corrupt LZ4 block offset")
        match_len = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while True:
                if i >= n:
                    raise CgJobsError("truncated LZ4 match length")
                b = src[i]
                i += 1
                match_len += b
                if b != 255:
                    break
        if match_len > uncompressed_size - len(out):
            raise CgJobsError("LZ4 match runs past end of output")
        start = len(out) - offset
        if match_len <= offset:
            out.extend(out[start:start + match_len])
        else:
            for k in range(match_len):
                out.append(out[start + k])
    if len(out) != uncompressed_size:
        raise CgJobsError(f"LZ4 block size mismatch: got {len(out)}, expected {uncompressed_size}")
    return bytes(out)


def _validate_lz4_block(src: bytes, uncompressed_size: int) -> None:
    """Validates raw LZ4 block framing identically to `serialize::lz4_decompress` (`bundle.cpp`),
    including non-zero in-bounds match offsets that some `lz4.block` builds fail to reject."""
    if uncompressed_size < 0:
        raise CgJobsError(f"negative LZ4 uncompressed size: {uncompressed_size}")
    out_len = 0
    i = 0
    n = len(src)
    while i < n:
        token = src[i]
        i += 1
        lit_len = token >> 4
        if lit_len == 15:
            while True:
                if i >= n:
                    raise CgJobsError("truncated LZ4 literal length")
                b = src[i]
                i += 1
                lit_len += b
                if b != 255:
                    break
        if lit_len > n - i or lit_len > uncompressed_size - out_len:
            raise CgJobsError("LZ4 literal runs past end of input or output")
        i += lit_len
        out_len += lit_len
        if i >= n:
            break
        if n - i < 2:
            raise CgJobsError("truncated LZ4 match offset")
        offset = src[i] | (src[i + 1] << 8)
        i += 2
        if offset == 0 or offset > out_len:
            raise CgJobsError("corrupt LZ4 block offset")
        match_len = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while True:
                if i >= n:
                    raise CgJobsError("truncated LZ4 match length")
                b = src[i]
                i += 1
                match_len += b
                if b != 255:
                    break
        if match_len > uncompressed_size - out_len:
            raise CgJobsError("LZ4 match runs past end of output")
        out_len += match_len
    if out_len != uncompressed_size:
        raise CgJobsError(f"LZ4 block size mismatch: got {out_len}, expected {uncompressed_size}")


def _lz4_block_decompress_native(data: bytes, uncompressed_size: int) -> bytes:
    """Native `lz4.block` decompressor enforcing `bundle.cpp` offset/bounds checks and exact output size."""
    import lz4.block

    _validate_lz4_block(data, uncompressed_size)
    if uncompressed_size == 0:
        return b""
    try:
        out = lz4.block.decompress(data, uncompressed_size=uncompressed_size)
    except Exception as exc:  # noqa: BLE001 - normalize lz4.block.LZ4BlockError / ValueError
        raise CgJobsError(f"LZ4 block decompression failed: {exc}") from None
    if len(out) != uncompressed_size:
        raise CgJobsError(f"LZ4 block size mismatch: got {len(out)}, expected {uncompressed_size}")
    return out


def _lz4_decompress(data: bytes, uncompressed_size: int) -> bytes:
    if uncompressed_size < 0:
        raise CgJobsError(f"negative LZ4 uncompressed size: {uncompressed_size}")
    try:
        import lz4.block  # noqa: F401
    except ImportError:
        return _lz4_block_decompress_pure(data, uncompressed_size)
    return _lz4_block_decompress_native(data, uncompressed_size)


# ---- Unity serialized Shader (ClassID 48) reader ---------------------------------------------------------------

class _BlobReader:
    __slots__ = ("data", "n", "pos", "ok")

    def __init__(self, data: bytes):
        self.data = data
        self.n = len(data)
        self.pos = 0
        self.ok = True

    def i32(self) -> int:
        if self.pos + 4 > self.n:
            self.ok = False
            return 0
        v = struct.unpack_from("<i", self.data, self.pos)[0]
        self.pos += 4
        return v

    def align(self) -> None:
        self.pos = (self.pos + 3) & ~3

    def string(self) -> str:
        length = self.i32()
        if length < 0 or self.pos + length > self.n:
            self.ok = False
            return ""
        s = self.data[self.pos:self.pos + length].decode("utf-8", errors="replace")
        self.pos += length
        self.align()
        return s


def _read_code_size(r: _BlobReader, inline_params: bool) -> int:
    for _ in range(6):
        r.i32()
    for _ in range(2 if inline_params else 1):
        kws = r.i32()
        for _ in range(max(0, kws)):
            if not r.ok:
                break
            r.string()
    return r.i32()


def _parse_param_blob(data: bytes, inline_params: bool) -> list[tuple[str, int, list[str]]]:
    """Parses constant buffer names, bound slots, and parameter names from a Unity shader param blob entry.

    Returns `[(cb_name, slot, [param_names...]), ...]` matching `read_params()` in `runtime/render/shader.cpp`.
    """
    r = _BlobReader(data)
    if inline_params:
        size = _read_code_size(r, True)
        if not r.ok or size <= 0 or size > r.n - r.pos:
            return []
        r.pos += size
        r.align()
        r.i32()  # source channel mask
        channels = r.i32()
        if not r.ok or channels < 0 or channels > (r.n - r.pos) // 8:
            return []
        r.pos += channels * 8
    else:
        r.i32()  # blob version

    cbs: list[list] = []  # [name, slot, params]
    cb_count = r.i32()
    for _ in range(max(0, cb_count)):
        if not r.ok:
            break
        cb_name = r.string()
        _cb_size = r.i32()
        params: list[str] = []
        p_count = r.i32()
        for _ in range(max(0, p_count)):
            if not r.ok:
                break
            pname = r.string()
            for _ in range(6):
                r.i32()
            params.append(pname)
        s_count = r.i32()
        for _ in range(max(0, s_count)):
            if not r.ok:
                break
            sname = r.string()
            r.i32()  # index
            r.i32()  # array size
            r.i32()  # struct size
            m_count = r.i32()
            for _ in range(max(0, m_count)):
                if not r.ok:
                    break
                mname = r.string()
                for _ in range(6):
                    r.i32()
                params.append(f"{sname}.{mname}")
        cbs.append([cb_name, -1, params])

    binds = r.i32()
    for _ in range(max(0, binds)):
        if not r.ok:
            break
        bname = r.string()
        btype = r.i32()
        if btype == 0:
            r.i32()
            r.i32()
            r.i32()
        elif btype == 1:
            slot = r.i32()
            r.i32()  # array size
            for cb in cbs:
                if cb[0] == bname:
                    cb[1] = slot
        else:
            r.i32()
            r.i32()

    return [(cb[0], cb[1], cb[2]) for cb in cbs]


def _has_dxbc_code(data: bytes, inline_params: bool) -> bool:
    r = _BlobReader(data)
    code_size = _read_code_size(r, inline_params)
    if not r.ok or code_size <= 0 or r.pos + code_size > r.n:
        return False
    code = data[r.pos:r.pos + code_size]
    limit = min(code_size - 4, 127)
    if limit < 0:
        return False
    idx = code.find(b"DXBC", 0, limit + 4)
    return idx >= 0 and idx + 28 <= code_size


class _ShaderBlob:
    def __init__(self, raw_blob: bytes, offs: list[int], clens: list[int], dlens: list[int]):
        self.raw_blob = raw_blob
        self.offs = offs
        self.clens = clens
        self.dlens = dlens
        self._segs: dict[int, bytes] = {}
        self._entries: list[tuple[int, int, int]] | None = None

    def segment(self, idx: int) -> bytes | None:
        if idx < 0 or idx >= len(self.offs):
            return None
        if idx not in self._segs:
            off = self.offs[idx]
            cl = self.clens[idx]
            dl = self.dlens[idx]
            if off < 0 or cl < 0 or off + cl > len(self.raw_blob):
                return None
            self._segs[idx] = _lz4_decompress(self.raw_blob[off:off + cl], dl)
        return self._segs[idx]

    def entries(self) -> list[tuple[int, int, int]]:
        if self._entries is None:
            seg0 = self.segment(0)
            if seg0 is None or len(seg0) < 4:
                self._entries = []
                return self._entries
            count = struct.unpack_from("<i", seg0, 0)[0]
            if count < 0 or count > (len(seg0) - 4) // 12:
                self._entries = []
                return self._entries
            self._entries = [
                struct.unpack_from("<iii", seg0, 4 + 12 * i)
                for i in range(count)
            ]
        return self._entries

    def entry(self, idx: int) -> bytes | None:
        ents = self.entries()
        if idx < 0 or idx >= len(ents):
            return None
        off, length, seg_idx = ents[idx]
        if off < 0 or length < 0:
            return None
        seg = self.segment(seg_idx)
        if seg is None or off + length > len(seg):
            return None
        return seg[off:off + length]


def _read_pairs(items) -> list[tuple]:
    out = []
    if not items:
        return out
    if isinstance(items, dict):
        return list(items.items())
    for it in items:
        if isinstance(it, dict):
            out.append((it.get("first"), it.get("second")))
        elif isinstance(it, (list, tuple)) and len(it) == 2:
            out.append((it[0], it[1]))
    return out


def _as_bytes(raw) -> bytes:
    if isinstance(raw, (bytes, bytearray)):
        return bytes(raw)
    if isinstance(raw, memoryview):
        return raw.tobytes()
    if isinstance(raw, list):
        return bytes(raw)
    return b""


def _is_d3d11_type(gpu_type: int, stage: int) -> bool:
    return (gpu_type in (15, 16)) if stage == STAGE_VERTEX else (gpu_type in (17, 18))


def _parse_common_params(common: dict | None, names: dict[int, str]) -> tuple[list[tuple[str, list[str]]], list[tuple[str, int]]]:
    if not common:
        return [], []
    cbs: list[list] = []
    for c in common.get("m_ConstantBuffers") or ():
        cname = names.get(int(c.get("m_NameIndex", -1)), "")
        target = None
        for existing in cbs:
            if existing[0] == cname:
                target = existing
                break
        if target is None:
            target = [cname, []]
            cbs.append(target)
        for m in c.get("m_MatrixParams") or ():
            target[1].append(names.get(int(m.get("m_NameIndex", -1)), ""))
        for v in c.get("m_VectorParams") or ():
            target[1].append(names.get(int(v.get("m_NameIndex", -1)), ""))
    bindings = [
        (names.get(int(b.get("m_NameIndex", -1)), ""), int(b.get("m_Index", -1)))
        for b in (common.get("m_ConstantBufferBindings") or ())
    ]
    return [(c[0], c[1]) for c in cbs], bindings


def _merge_cbs(
    base_cbs: list[tuple[str, int, list[str]]],
    common_cbs: list[tuple[str, list[str]]],
    common_binds: list[tuple[str, int]],
) -> tuple[list[str], set[str], int]:
    cbs = [[name, slot, list(params)] for name, slot, params in base_cbs]
    for cname, cparams in common_cbs:
        target = None
        for cb in cbs:
            if cb[0] == cname:
                target = cb
                break
        if target is None:
            target = [cname, -1, []]
            cbs.append(target)
        target[2].extend(cparams)
    for bname, bslot in common_binds:
        for cb in cbs:
            if cb[0] == bname:
                cb[1] = bslot
    constants: list[str] = []
    all_param_names: set[str] = set()
    used_slots = 0
    for _name, slot, params in cbs:
        all_param_names.update(params)
        if slot < 0:
            continue
        if slot < 32:
            used_slots |= 1 << slot
        constants.extend(params)
    return constants, all_param_names, used_slots


def _materialize_deferred_variant(v: VariantSpec) -> bool:
    """Materializes a deferred `VariantSpec` parsed from a serialized Shader blob. Returns False if DXBC missing."""
    if v._materialize_failed:
        return False
    d = v._raw_deferred
    if d is None:
        return True
    blob, blob_idx, param_idx, inline_params, common_cbs, common_binds = d
    prog_entry = blob.entry(blob_idx)
    if prog_entry is None or not _has_dxbc_code(prog_entry, inline_params):
        v._materialize_failed = True
        v._raw_deferred = None
        return False
    base_cbs: list[tuple[str, int, list[str]]] = []
    if inline_params:
        base_cbs = _parse_param_blob(prog_entry, True)
    elif param_idx >= 0:
        param_entry = blob.entry(param_idx)
        if param_entry is not None:
            base_cbs = _parse_param_blob(param_entry, False)
    v.constants, v.all_param_names, v.used_cb_slots = _merge_cbs(base_cbs, common_cbs, common_binds)
    v._raw_deferred = None
    return True


def parse_shader_object(
    shader_dict: dict,
    *,
    cg_shader_names: set[str] | frozenset[str] | None = None,
) -> ShaderSpec | None:
    """Converts a Unity serialized Shader dict (ClassID 48, e.g. from `UnityPy` `read_typetree()` or
    `shaderlab.convert()`) into a `ShaderSpec`.

    If `cg_shader_names` is given and this shader's name is not in it, returns `None` immediately without
    decompressing its LZ4 shader blob.
    """
    pf = shader_dict.get("m_ParsedForm")
    if not isinstance(pf, dict):
        return None
    name = str(pf.get("m_Name") or "")
    if cg_shader_names is not None and name not in cg_shader_names:
        return None

    keyword_names = [str(k) for k in (pf.get("m_KeywordNames") or ())]
    platforms = shader_dict.get("platforms") or ()
    platform_index = -1
    for i, plat in enumerate(platforms):
        if int(plat) == 4:  # ShaderCompilerPlatform D3D11
            platform_index = i

    blob: _ShaderBlob | None = None
    if platform_index >= 0:
        offs_all = shader_dict.get("offsets") or ()
        clens_all = shader_dict.get("compressedLengths") or ()
        dlens_all = shader_dict.get("decompressedLengths") or ()
        if (platform_index < len(offs_all)
                and platform_index < len(clens_all)
                and platform_index < len(dlens_all)):
            offs = offs_all[platform_index]
            clens = clens_all[platform_index]
            dlens = dlens_all[platform_index]
            if not isinstance(offs, (list, tuple)):
                offs, clens, dlens = [int(offs)], [int(clens)], [int(dlens)]
            else:
                offs = [int(x) for x in offs]
                clens = [int(x) for x in clens]
                dlens = [int(x) for x in dlens]
            raw_blob = _as_bytes(shader_dict.get("compressedBlob"))
            cand = _ShaderBlob(raw_blob, offs, clens, dlens)
            if cand.entries():
                blob = cand

    subshaders: list[list[PassSpec]] = []
    for ss in pf.get("m_SubShaders") or ():
        passes: list[PassSpec] = []
        for pi, p in enumerate(ss.get("m_Passes") or ()):
            ptype = int(p.get("m_Type", 0))
            st = p.get("m_State") or {}
            tags = {str(k): str(v) for k, v in _read_pairs((st.get("m_Tags") or {}).get("tags"))}
            src_blend = (st.get("rtBlend0") or {}).get("srcBlend") or {}
            sb_name = str(src_blend.get("name") or "")
            sb_val = float(src_blend.get("val", 1.0))
            straight_alpha = (not sb_name or sb_name == "<noninit>") and sb_val == 5.0

            vs_variants: list[VariantSpec] = []
            ps_variants: list[VariantSpec] = []
            if blob is not None and ptype == 0:
                names = {int(idx): str(nm) for nm, idx in _read_pairs(p.get("m_NameIndices"))}
                for stage_key, stage_id, target_list in (
                    ("progVertex", STAGE_VERTEX, vs_variants),
                    ("progFragment", STAGE_FRAGMENT, ps_variants),
                ):
                    prog = p.get(stage_key) or {}
                    tiers = prog.get("m_PlayerSubPrograms") or ()
                    flat = prog.get("m_SubPrograms") or ()
                    inline_params = (
                        not tiers
                        and bool(flat)
                        and isinstance(flat[0], dict)
                        and "m_GlobalKeywordIndices" in flat[0]
                    )
                    param_tiers = prog.get("m_ParameterBlobIndices") or ()
                    common_cbs, common_binds = _parse_common_params(prog.get("m_CommonParameters"), names)
                    seen_kw_tuples: set[tuple[int, ...]] = set()
                    tier_list = [flat] if inline_params else tiers
                    num_entries = len(blob.entries())
                    for t_idx, sp_list in enumerate(tier_list):
                        p_list = param_tiers[t_idx] if (not inline_params and t_idx < len(param_tiers)) else ()
                        for i, sp in enumerate(sp_list or ()):
                            gpu_type = int(sp.get("m_GpuProgramType", 0))
                            if not _is_d3d11_type(gpu_type, stage_id):
                                continue
                            if inline_params:
                                kw_ids: list[int] = []
                                for field_name in ("m_GlobalKeywordIndices", "m_LocalKeywordIndices"):
                                    for name_idx in sp.get(field_name) or ():
                                        kname = names.get(int(name_idx))
                                        if kname is None:
                                            continue
                                        if kname not in keyword_names:
                                            keyword_names.append(kname)
                                        kw_ids.append(keyword_names.index(kname))
                            else:
                                kw_ids = [int(k) for k in (sp.get("m_KeywordIndices") or ())]
                            kw_ids.sort()
                            kw_tuple = tuple(kw_ids)
                            if kw_tuple in seen_kw_tuples:
                                continue
                            seen_kw_tuples.add(kw_tuple)
                            blob_idx = int(sp.get("m_BlobIndex", -1))
                            if blob_idx < 0 or blob_idx >= num_entries:
                                continue
                            param_idx = int(p_list[i]) if (not inline_params and i < len(p_list)) else -1
                            kw_names = [keyword_names[k] for k in kw_ids if k < len(keyword_names)]
                            target_list.append(VariantSpec(
                                keywords=kw_names,
                                _raw_deferred=(blob, blob_idx, param_idx, inline_params, common_cbs, common_binds),
                            ))

            passes.append(PassSpec(
                pass_index=pi,
                pass_type=ptype,
                tags=tags,
                pass_straight_alpha=straight_alpha,
                vs_variants=vs_variants,
                ps_variants=ps_variants,
            ))
        subshaders.append(passes)

    return ShaderSpec(name=name, subshaders=subshaders)


def _external_name(path: str) -> str:
    """Mirrors `AssetDatabase::external_name()` in `runtime/serialize/asset_db.cpp`."""
    norm = path.replace("\\", "/")
    low = norm.lower()
    if low.startswith("library/"):
        return "Resources/" + norm[8:]
    if low.startswith("resources/"):
        return "Resources/" + norm[10:]
    if low.startswith("archive:/"):
        return norm.rsplit("/", 1)[-1]
    return norm


def _close_unitypy_env(env) -> None:
    """Releases any underlying file handles held by a loaded UnityPy environment."""
    files = getattr(env, "files", None)
    if not isinstance(files, dict):
        return
    for item in files.values():
        reader = getattr(item, "reader", item)
        dispose = getattr(reader, "dispose", None)
        if callable(dispose):
            try:
                dispose()
            except Exception:  # noqa: BLE001 - best-effort cleanup
                pass
        else:
            stream = getattr(reader, "stream", None)
            close = getattr(stream, "close", None)
            if callable(close):
                try:
                    close()
                except Exception:  # noqa: BLE001 - best-effort cleanup
                    pass


def collect_shaders_from_data_dir(
    data_dir: str | Path,
    *,
    cg_shader_names: set[str] | frozenset[str] | None = None,
) -> list[ShaderSpec]:
    """Discovers serialized Unity files in `data_dir` following `AssetDatabase::discover()` order
    (`runtime/serialize/asset_db.cpp`) and parses all ClassID 48 (`Shader`) objects.

    Starts from `globalgamemanagers` (falling back to `mainData` for older builds), opens `level0..levelN`
    listed in `BuildSettings` (ClassID 141), and follows `m_Externals` transitively (supporting both loose
    files and `data.unity3d` bundles). Raises `CgJobsError` if a discovered serialized file fails to load
    or any `BuildSettings`/`Shader` object fails `read_typetree()`.
    """
    import UnityPy
    from UnityPy.files.BundleFile import BundleFile
    from UnityPy.files.SerializedFile import SerializedFile

    root = Path(data_dir).resolve()
    if not root.is_dir():
        raise CgJobsError(f"data directory not found: {root}")

    opened_envs: list = []
    disk_index: dict[str, Path] | None = None
    bundle_probed = False
    bundle_members: dict[str, object] = {}

    def _get_disk_index() -> dict[str, Path]:
        nonlocal disk_index
        if disk_index is None:
            idx: dict[str, Path] = {}
            for p in root.rglob("*"):
                if not p.is_file():
                    continue
                try:
                    resolved = p.resolve()
                except OSError:
                    continue
                if root not in resolved.parents:
                    continue
                rel = p.relative_to(root).as_posix().lower()
                idx.setdefault(rel, resolved)
            disk_index = idx
        return disk_index

    def _resolve_disk_file(rel_name: str) -> Path | None:
        norm = rel_name.replace("\\", "/")
        if not norm or norm.startswith("/"):
            return None
        parts = [p for p in norm.split("/") if p]
        if not parts or any(p in (".", "..") for p in parts) or ":" in parts[0]:
            return None
        cand = root.joinpath(*parts)
        try:
            resolved = cand.resolve()
        except OSError:
            return None
        if root in resolved.parents and resolved.is_file():
            return resolved
        return _get_disk_index().get("/".join(parts).lower())

    def _ensure_data_bundle() -> dict[str, object]:
        nonlocal bundle_probed, bundle_members
        if bundle_probed:
            return bundle_members
        bundle_probed = True
        bundle_path = _resolve_disk_file("data.unity3d")
        if bundle_path is None:
            return bundle_members
        try:
            env = UnityPy.load(str(bundle_path))
        except Exception as exc:  # noqa: BLE001
            raise CgJobsError(f"failed to load data.unity3d: {exc}") from None
        opened_envs.append(env)
        found_bundle = False
        for item in env.files.values():
            if isinstance(item, BundleFile):
                found_bundle = True
                for member_name, member_obj in item.files.items():
                    key = member_name.replace("\\", "/").lower()
                    bundle_members.setdefault(key, member_obj)
        if not found_bundle:
            raise CgJobsError("failed to load data.unity3d: not a valid UnityFS bundle")
        return bundle_members

    seen: set[str] = set()
    shaders: list[ShaderSpec] = []
    loose_loaded = 0

    def _collect_from_sf(file_name: str, sf) -> list[str]:
        for obj in sf.objects.values():
            if obj.type.value != 48:  # Shader
                continue
            try:
                tt = obj.read_typetree()
            except Exception as exc:  # noqa: BLE001
                raise CgJobsError(f"{file_name}: failed to read Shader object {obj.path_id}: {exc}") from None
            spec = parse_shader_object(tt, cg_shader_names=cg_shader_names)
            if spec is not None:
                shaders.append(spec)
        exts = []
        for ext in getattr(sf, "externals", ()):
            ext_path = getattr(ext, "path", "")
            if ext_path:
                exts.append(_external_name(str(ext_path)))
        return exts

    def _process_serialized(name: str, *, read_build_settings: bool = False):
        """Loads one serialized file (loose or from `data.unity3d`), extracts its Shaders and external names,
        and immediately releases loose `UnityPy` environments so browser Pyodide heaps don't retain every
        serialized file simultaneously. Returns `(found, scene_count, externals)`."""
        nonlocal loose_loaded
        norm = name.replace("\\", "/")
        key = norm.lower()
        if key in seen:
            return False, 0, []
        seen.add(key)
        if Path(norm).suffix.lower() in _SKIP_DATA_SUFFIXES:
            return False, 0, []

        disk_path = _resolve_disk_file(norm)
        if disk_path is not None:
            try:
                env = UnityPy.load(str(disk_path))
            except Exception as exc:  # noqa: BLE001
                raise CgJobsError(f"failed to load serialized file {norm}: {exc}") from None
            try:
                sfs = [f for f in env.files.values() if isinstance(f, SerializedFile)]
                if not sfs:
                    raise CgJobsError(f"failed to load serialized file {norm}: not a valid Unity serialized file")
                scene_count = 0
                if read_build_settings:
                    for obj in sfs[0].objects.values():
                        if obj.type.value != 141:  # BuildSettings
                            continue
                        try:
                            bs = obj.read_typetree()
                        except Exception as exc:  # noqa: BLE001
                            raise CgJobsError(
                                f"{norm}: failed to read BuildSettings object {obj.path_id}: {exc}"
                            ) from None
                        scene_count = max(scene_count, len(bs.get("scenes") or ()))
                exts: list[str] = []
                for sf in sfs:
                    exts.extend(_collect_from_sf(norm, sf))
                return True, scene_count, exts
            finally:
                _close_unitypy_env(env)
                del env
                loose_loaded += 1
                if loose_loaded % 8 == 0:
                    gc.collect()

        members = _ensure_data_bundle()
        if key in members:
            member = members[key]
            if not isinstance(member, SerializedFile):
                raise CgJobsError(f"failed to load serialized file {norm} from data.unity3d: not a valid Unity serialized file")
            scene_count = 0
            if read_build_settings:
                for obj in member.objects.values():
                    if obj.type.value != 141:  # BuildSettings
                        continue
                    try:
                        bs = obj.read_typetree()
                    except Exception as exc:  # noqa: BLE001
                        raise CgJobsError(
                            f"{norm}: failed to read BuildSettings object {obj.path_id}: {exc}"
                        ) from None
                    scene_count = max(scene_count, len(bs.get("scenes") or ()))
            exts = _collect_from_sf(norm, member)
            return True, scene_count, exts

        return False, 0, []

    try:
        found, scene_count, root_exts = _process_serialized("globalgamemanagers", read_build_settings=True)
        if not found:
            found, scene_count, root_exts = _process_serialized("mainData", read_build_settings=True)
        if not found:
            raise CgJobsError(f"no globalgamemanagers (or mainData) found in {root}")

        # Follow BuildSettings levels first, then externals in BFS order (matching AssetDatabase::discover()).
        queue: collections.deque[str] = collections.deque(f"level{i}" for i in range(scene_count))
        queue.extend(root_exts)
        while queue:
            cur_name = queue.popleft()
            ok, _, exts = _process_serialized(cur_name)
            if ok:
                queue.extend(exts)

        return shaders
    finally:
        for env in opened_envs:
            _close_unitypy_env(env)
        opened_envs.clear()
        bundle_members.clear()
        gc.collect()


# ---- Main job enumerator (matching hosts/common/host_common.cpp::export_cg_jobs) -------------------------------

def _pass_is_legacy_prepass(tags: dict[str, str]) -> bool:
    for tk, tv in tags.items():
        if tk.lower() == "lightmode" and tv.lower() in ("prepassbase", "prepassfinal"):
            return True
    return False


def _pass_is_prepass_final(tags: dict[str, str]) -> bool:
    for tk, tv in tags.items():
        if tk.lower() == "lightmode" and tv.lower() == "prepassfinal":
            return True
    return False


def _inject_prepass_final_light_constants(
    constants: list[str],
    used_cb_slots: int,
    program: CgProgram,
    stage: int,
    all_param_names: set[str] | None = None,
) -> list[str]:
    """Mirrors `inject_cg_prepass_final_light_params()` in `runtime/render/shader.cpp`."""
    src = program.vertex if stage == STAGE_VERTEX else program.fragment
    src_pos = "_WorldSpaceLightPos0" in src
    src_col = "_LightColor0" in src
    if not src_pos and not src_col:
        return constants
    present = all_param_names if all_param_names is not None else set(constants)
    add_pos = src_pos and ("_WorldSpaceLightPos0" not in present)
    add_col = src_col and ("_LightColor0" not in present)
    if not add_pos and not add_col:
        return constants
    free_slot = -1
    for s in range(14):
        if (used_cb_slots & (1 << s)) == 0:
            free_slot = s
            break
    if free_slot < 0:
        return constants
    out = list(constants)
    if add_pos:
        out.append("_WorldSpaceLightPos0")
    if add_col:
        out.append("_LightColor0")
    return out


def generate_cg_jobs(
    shaders: list[ShaderSpec],
    *,
    game_programs: list[CgProgram] = (),
    builtin_cg: BuiltinCgCatalog | dict | str | Path,
) -> list[CgCompileJob]:
    """Generates all unique Vita Cg -> GXP compile jobs sorted by ascending 64-bit cache key.

    Matches `export_cg_jobs()` in `hosts/common/host_common.cpp` identically.
    """
    catalog = load_builtin_cg(builtin_cg)
    game_list = list(game_programs)
    builtin_list = catalog.programs
    schema = catalog.cache_schema
    options = catalog.compile_options

    jobs: dict[int, CgCompileJob] = {}

    def add_job(stage: int, label: str, source: str, defines: list[str]) -> None:
        key = cache_key(stage, source, defines, cache_schema=schema, compile_options=options)
        if key in jobs:
            return
        jobs[key] = CgCompileJob(key=key, stage=stage, label=label, source=source, defines=list(defines))

    def add_internal(spec: InternalJobSpec) -> None:
        add_job(spec.stage, spec.label, spec.source, spec.defines)

    # Always include GXM's internal clear programs.
    for spec in catalog.clear_jobs:
        add_internal(spec)

    # Index programs by (shader, pass_index) for fast lookup.
    pass_programs: dict[tuple[str, int], list[CgProgram]] = {}
    for p in game_list:
        pass_programs.setdefault((p.shader, p.pass_index), []).append(p)
    for p in builtin_list:
        pass_programs.setdefault((p.shader, p.pass_index), []).append(p)

    any_legacy_prepass = False

    for sd in shaders:
        for sub in sd.subshaders:
            for pass_spec in sub:
                pi = pass_spec.pass_index
                candidates = pass_programs.get((sd.name, pi))
                if not candidates:
                    continue
                if not any_legacy_prepass and pass_spec.pass_type == 0 and _pass_is_legacy_prepass(pass_spec.tags):
                    any_legacy_prepass = True
                is_prepass_final = _pass_is_prepass_final(pass_spec.tags)

                def variant_allowed(kws: list[str], cands: list[CgProgram] = candidates) -> bool:
                    for p in cands:
                        if not p.allowed_keywords:
                            return True
                        allowed = set(p.allowed_keywords)
                        if all(k in allowed for k in kws):
                            return True
                    return False

                def emit_variant(
                    stage: int,
                    kws: list[str],
                    consts: list[str],
                    cg: CgProgram | None,
                    extra: list[str] | tuple[str, ...] = (),
                    *,
                    pass_idx: int = pi,
                    shader_name: str = sd.name,
                    straight_alpha: bool = pass_spec.pass_straight_alpha,
                ) -> None:
                    if cg is None:
                        return
                    if cg.sprite_spot_scissor and not cg.game and cg.pass_index == 0:
                        for spec in catalog.sprite_grid_jobs:
                            add_internal(spec)
                        if stage == STAGE_VERTEX and not extra:
                            gdefs = cg_defines(cg, stage, kws, consts, straight_alpha, ("RADICAL_SPRITE_GRID",))
                            kw_prefix = "".join(f"{kw} " for kw in kws)
                            glabel = f"{shader_name} pass {pass_idx} vs [{kw_prefix}RADICAL_SPRITE_GRID]"
                            add_job(STAGE_VERTEX, glabel, cg.vertex, gdefs)

                    vert = stage == STAGE_VERTEX
                    defs = cg_defines(cg, stage, kws, consts, straight_alpha, extra)
                    label = f"{shader_name} pass {pass_idx} {'vs' if vert else 'fs'}"
                    auto_straight = (not vert) and cg.match_pass_alpha_mode and straight_alpha
                    if kws or extra or auto_straight:
                        parts = list(kws) + list(extra)
                        if auto_straight:
                            parts.append("RADICAL_UI_STRAIGHT")
                        label += f" [{' '.join(parts)}]"
                    add_job(stage, label, cg.vertex if vert else cg.fragment, defs)
                    if vert and "RADICAL_RIGID_VS" in cg.vertex and "RADICAL_RIGID_VS" not in extra:
                        rigid = cg_defines(cg, stage, kws, consts, straight_alpha, [*extra, "RADICAL_RIGID_VS"])
                        add_job(stage, label + " [RADICAL_RIGID_VS]", cg.vertex, rigid)

                def maybe_emit_spot_cookie(
                    kws: list[str],
                    consts: list[str],
                    cg: CgProgram | None,
                ) -> None:
                    if cg is not None and cg.has_spot_cookie_variant and "SPOT" in kws:
                        emit_variant(STAGE_FRAGMENT, kws, consts, cg, ("RADICAL_SPOT_COOKIE",))

                # Materialize allowed VS and PS variants.
                active_vs: list[tuple[list[str], list[str], CgProgram | None]] = []
                for vs in pass_spec.vs_variants:
                    if not variant_allowed(vs.keywords):
                        continue
                    if not _materialize_deferred_variant(vs):
                        continue
                    own_cg = find_cg_program(game_list, builtin_list, sd.name, pi, vs.keywords)
                    consts = (
                        _inject_prepass_final_light_constants(
                            vs.constants, vs.used_cb_slots, own_cg, STAGE_VERTEX, vs.all_param_names
                        )
                        if (is_prepass_final and own_cg is not None)
                        else vs.constants
                    )
                    active_vs.append((vs.keywords, consts, own_cg))
                    emit_variant(STAGE_VERTEX, vs.keywords, consts, own_cg)

                active_ps: list[tuple[list[str], list[str], CgProgram | None]] = []
                for ps in pass_spec.ps_variants:
                    if not variant_allowed(ps.keywords):
                        continue
                    if not _materialize_deferred_variant(ps):
                        continue
                    own_cg = find_cg_program(game_list, builtin_list, sd.name, pi, ps.keywords)
                    consts = (
                        _inject_prepass_final_light_constants(
                            ps.constants, ps.used_cb_slots, own_cg, STAGE_FRAGMENT, ps.all_param_names
                        )
                        if (is_prepass_final and own_cg is not None)
                        else ps.constants
                    )
                    active_ps.append((ps.keywords, consts, own_cg))
                    emit_variant(STAGE_FRAGMENT, ps.keywords, consts, own_cg)
                    maybe_emit_spot_cookie(ps.keywords, consts, own_cg)

                # A stage only depends on the opposite stage through program selection
                # and the forward-light defines. Keep every variant on its own side,
                # but avoid repeating the same cross-product for unrelated keywords.
                required = {k for p in candidates for k in p.keywords}
                allowed = [set(p.allowed_keywords) for p in candidates if p.allowed_keywords]
                lights = any(p.cross_stage_light_defines for p in candidates)
                if lights:
                    required.update(_LIGHT_KEYWORDS)

                def signature(kws, consts):
                    return (frozenset(required.intersection(kws)),
                            tuple(a.issuperset(kws) for a in allowed),
                            lights and "_LightMatrix0" in consts)

                fragments = {}
                for ps_data in active_ps:
                    fragments.setdefault(signature(*ps_data[:2]), ps_data)
                seen = set()
                for vs_kws, vs_consts, vs_cg in active_vs:
                    key = signature(vs_kws, vs_consts)
                    # The first occurrence also emits all fragment jobs for this vertex signature.
                    partners = fragments.values() if key in seen else active_ps
                    seen.add(key)
                    for ps_kws, ps_consts, ps_cg in partners:
                        pair_cg = pick_cg_pair_program(
                            vs_cg, ps_cg, game_list, builtin_list, sd.name, pi, vs_kws, ps_kws
                        )
                        if pair_cg is None:
                            continue
                        vs_extra = (
                            forward_add_vs_extra_defines(vs_kws, vs_consts, ps_kws, ps_consts)
                            if pair_cg.cross_stage_light_defines
                            else []
                        )
                        if pair_cg is not vs_cg or vs_extra:
                            emit_variant(STAGE_VERTEX, vs_kws, vs_consts, pair_cg, vs_extra)
                        if pair_cg is not ps_cg:
                            emit_variant(STAGE_FRAGMENT, ps_kws, ps_consts, pair_cg)
                            maybe_emit_spot_cookie(ps_kws, ps_consts, pair_cg)

    if any_legacy_prepass:
        for spec in catalog.legacy_prepass_jobs:
            add_internal(spec)

    return [jobs[k] for k in sorted(jobs)]


def generate_cg_jobs_bytes(
    shaders: list[ShaderSpec],
    *,
    game_programs: list[CgProgram] = (),
    builtin_cg: BuiltinCgCatalog | dict | str | Path,
) -> bytes:
    """Convenience wrapper returning encoded RCGJ v1 `cg-jobs.bin` bytes."""
    return encode_cg_jobs(generate_cg_jobs(shaders, game_programs=game_programs, builtin_cg=builtin_cg))


def generate_cg_jobs_from_data_dir(
    data_dir: str | Path,
    *,
    cg_manifest: str | Path | None = None,
    builtin_cg: BuiltinCgCatalog | dict | str | Path,
) -> list[CgCompileJob]:
    """Scans a Unity `*_Data` directory and generates all Vita Cg -> GXP compile jobs."""
    catalog = load_builtin_cg(builtin_cg)
    game_progs = load_cg_programs(cg_manifest) if cg_manifest is not None else []
    cg_shader_names = {p.shader for p in game_progs} | {p.shader for p in catalog.programs}
    shaders = collect_shaders_from_data_dir(data_dir, cg_shader_names=cg_shader_names)
    return generate_cg_jobs(shaders, game_programs=game_progs, builtin_cg=catalog)
