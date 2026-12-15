"""Generic build-time tight sprite-atlas compactor for Unity games (Format 22 serialized files).

Re-packs eligible sparse Point-filtered Sprite sheets into compact NPOT textures (<= max_side x max_side) and
rewrites the serialized Texture2D and referencing Sprite records so the game renders pixel-for-pixel identically
with zero engine runtime changes.

    python -I -B tools/atlas-compact/atlas_compact.py <Game_Data> --out <dir> [--schemas <work/typetrees>]
        [--dry-run] [--verify] [--min-savings 0.15] [--min-pixels 65536] [--max-side 4096] [--max-pixels 0]
        [--gutter 1] [--storage stream|inline] [--readable-allowlist <json>] [--safe-shader <name>]
        [--allow-any-shader] [--trim-fullrect] [--dedup | --no-dedup] [--report <json>]

Strict fail-safe eligibility rules (every check must pass for a Texture2D to be compacted):
1. Across ALL serialized files discovered in <Game_Data> (including transitive m_Externals inside <Game_Data>),
   every incoming PPtr to the Texture2D is from a Sprite's m_RD.texture (excluding Unity's preload tables:
   PreloadData and ResourceManager.m_DependentAssets). Any Material, MonoBehaviour (e.g. RawImage), ParticleSystem,
   SpriteAtlas, AnimationClip, Light, ResourceManager m_Container, or Sprite secondary/alpha texture reference
   rejects the Texture2D.
2. Shader & consumer audit: every SpriteRenderer, MonoBehaviour (e.g. UI Image with custom Material), and
   AnimationClip (traced via AnimatorController / AnimatorOverrideController / Animation / PlayableDirector to its
   target SpriteRenderer or MonoBehaviour) referencing any Sprite of the Texture2D must use a standard UV-invariant
   built-in Unity sprite/UI shader (or a shader explicitly approved via --safe-shader). Unreadable SpriteRenderers,
   unreadable/untraceable Sprite-animating AnimationClips, or unresolved target renderers fail closed.
3. m_IsReadable == 0, unless explicitly approved in --readable-allowlist.
4. Single-image unmipped Point-filtered (m_FilterMode == 0) 2D texture in a proven Radical-equivalent RGBA8
   source format (RGBA32, ARGB32, BGRA32, RGB24, DXT1, DXT5, BC7, DXT1Crunched, DXT5Crunched).
5. All referencing Sprites live in writable Format-22 files, have no alphaTexture / secondaryTextures /
   SpriteAtlas binding / packing rotation / non-1.0 downscaleMultiplier, pass bit-exact TypeTree round-trip, and
   have valid decodable mesh/UV coordinates strictly inside [0, 1] texture bounds.
6. --trim-fullrect is opt-in (default False) because trimming empty alpha==0 borders on simple 4-vertex quads
   shrinks Sprite.bounds to the opaque bounding box. Even when enabled, trimming is refused for any Sprite with
   9-slice borders or referenced by a Sliced/Tiled SpriteRenderer or MonoBehaviour (UI Image).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import shutil
import stat
import struct
import sys
import time
import zlib
from collections import Counter, defaultdict, deque
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from packer import PackItem, pack_rects
from rtts import (
    TEXTURE_PPTR_TYPES,
    PPtrScanner,
    Schema,
    SchemaError,
    SchemaLoader,
    read_object,
    tree_fingerprint,
    write_object,
)
from serialized_file import (
    MONO_BEHAVIOUR_CID,
    ObjectRecord,
    SerializedFile,
    SerializedFileError,
    looks_like_serialized_file,
)

FORMAT = 1

CID_GAME_OBJECT = 1
CID_TRANSFORM = 4
CID_MATERIAL = 21
CID_MESH_RENDERER = 23
CID_RENDERER = 25
CID_TEXTURE2D = 28
CID_SHADER = 48
CID_ANIMATION_CLIP = 74
CID_ANIMATOR_CONTROLLER = 91
CID_ANIMATOR = 95
CID_ANIMATION = 111
CID_RESOURCE_MANAGER = 147
CID_PRELOAD_DATA = 150
CID_SPRITE_RENDERER = 212
CID_SPRITE = 213
CID_ANIMATOR_OVERRIDE_CONTROLLER = 221
CID_RECT_TRANSFORM = 224
CID_PLAYABLE_DIRECTOR = 320

# Only Unity TextureFormats whose RGBA8 decode matches Radical bit-for-bit.
TF_RGB24 = 3
TF_RGBA32 = 4
TF_ARGB32 = 5
TF_DXT1 = 10
TF_DXT5 = 12
TF_BGRA32 = 14
TF_BC7 = 25
TF_DXT1_CRUNCHED = 28
TF_DXT5_CRUNCHED = 29

ALLOWED_TEXTURE_FORMATS = frozenset((
    TF_RGB24,
    TF_RGBA32,
    TF_ARGB32,
    TF_BGRA32,
    TF_DXT1,
    TF_DXT5,
    TF_BC7,
    TF_DXT1_CRUNCHED,
    TF_DXT5_CRUNCHED,
))

# Unity's built-in standard sprite/UI shaders that sample _MainTex strictly at vertex UVs
# (no UV-space distortion, neighbor-texel blur/outline, or _MainTex_TexelSize dependency).
BUILTIN_SAFE_SHADERS = frozenset((
    "Sprites/Default",
    "Sprites/Diffuse",
    "Sprites/Mask",
    "UI/Default",
    "Universal Render Pipeline/2D/Sprite-Lit-Default",
    "Universal Render Pipeline/2D/Sprite-Unlit-Default",
    "Universal Render Pipeline/2D/Sprite-Mask-Default",
))

SKIP_SUFFIXES = (".resS", ".resource", ".dll", ".json", ".txt", ".config", ".info", ".bank", ".mp4", ".bytes")


class CompactError(Exception):
    pass


class PublishRollbackError(CompactError):
    """Raised when transactional publication fails and rollback cannot restore every backup."""

    def __init__(self, message: str, backup_dir: Path):
        super().__init__(message)
        self.backup_dir = backup_dir


@dataclass
class CompactConfig:
    min_savings: float = 0.15
    min_pixels: int = 65536
    max_side: int = 4096
    max_pixels: int = 0  # 0 = no extra pixel cap beyond max_side x max_side
    gutter: int = 1
    storage: str = "stream"  # "stream" or "inline"
    trim_fullrect: bool = False  # opt-in: shrinks Sprite.bounds on trimmed FullRect quads
    dedup: bool = True
    allow_resource_container: bool = False
    allow_any_shader: bool = False
    safe_shaders: set[str] = field(default_factory=set)
    readable_allowlist: set[tuple[str, int, str]] = field(default_factory=set)  # (file_lower, path_id, name)
    only_files: set[str] | None = None  # optional lower-case file names restricting writable files


def _resolve_contained_path(base_dir: Path, rel_path: str) -> Path:
    """Resolves `rel_path` strictly inside `base_dir`, rejecting absolute paths, drive letters, and `..` traversal."""
    if not rel_path:
        raise CompactError("empty relative path")
    s = rel_path.replace("\\", "/")
    if s.startswith("/") or ":" in s.split("/", 1)[0]:
        raise CompactError(f"path escapes data dir: {rel_path!r}")
    parts = [p for p in s.split("/") if p]
    if not parts or any(p in (".", "..") for p in parts):
        raise CompactError(f"path traversal not allowed: {rel_path!r}")
    base_res = base_dir.resolve()
    cand_res = (base_dir.joinpath(*parts)).resolve()
    if not cand_res.is_relative_to(base_res):
        raise CompactError(f"resolved path escapes data dir: {rel_path!r}")
    return cand_res


def _is_reparse_or_symlink(p: Path) -> bool:
    """Returns True if `p` is a symlink or Windows reparse point/junction (without following it)."""
    try:
        st = os.lstat(p)
    except FileNotFoundError:
        return False
    if stat.S_ISLNK(st.st_mode):
        return True
    attrs = getattr(st, "st_file_attributes", 0)
    reparse_flag = getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400)
    return bool(attrs & reparse_flag)


def _validate_out_path_safe(out_root: Path, dst_path: Path, expect_file: bool = False) -> None:
    """Rejects symlinks, junctions/reparse points, path escapes, and directory-vs-file collisions under `out_root`."""
    if _is_reparse_or_symlink(out_root):
        raise CompactError(f"output directory is a symlink/reparse point: {out_root}")
    root_res = out_root.resolve()
    try:
        rel = dst_path.relative_to(out_root)
    except ValueError as e:
        raise CompactError(f"destination path escapes output dir: {dst_path}") from e
    if any(part in (".", "..") for part in rel.parts):
        raise CompactError(f"destination path traversal not allowed: {dst_path}")
    cur = out_root
    for part in rel.parts:
        cur = cur / part
        if _is_reparse_or_symlink(cur):
            raise CompactError(f"destination path contains symlink/reparse point: {cur}")
        if cur.exists():
            cur_res = cur.resolve()
            if not cur_res.is_relative_to(root_res):
                raise CompactError(f"resolved destination path escapes output dir: {cur}")
    if expect_file:
        try:
            dst_st = os.lstat(dst_path)
        except FileNotFoundError:
            dst_st = None
        if dst_st is not None and stat.S_ISDIR(dst_st.st_mode):
            raise CompactError(f"refusing to overwrite existing directory with file: {dst_path}")


def _check_out_dir_safe(data_dir: Path, out_dir: Path) -> None:
    """Rejects --out aliasing, containing, residing inside --data, or being a symlink/reparse point."""
    if _is_reparse_or_symlink(out_dir):
        raise CompactError(f"--out ({out_dir}) must not be a symlink/reparse point")
    data_res = data_dir.resolve()
    out_res = out_dir.resolve()
    if out_res == data_res or data_res.is_relative_to(out_res) or out_res.is_relative_to(data_res):
        raise CompactError(f"--out ({out_dir}) must not alias, contain, or reside inside --data ({data_dir})")


def discover_serialized_files(data_dir: Path) -> list[tuple[str, Path]]:
    """Returns deterministic initial list of (rel_name, abs_path) for standard serialized files in data_dir."""
    out: list[tuple[str, Path]] = []
    for p in sorted(data_dir.iterdir()):
        if not p.is_file() or p.suffix in SKIP_SUFFIXES:
            continue
        if p.name.startswith(("level", "sharedassets", "resources.assets")) or p.name in (
            "globalgamemanagers",
            "globalgamemanagers.assets",
        ):
            out.append((p.name, p))
    res_dir = data_dir / "Resources"
    if res_dir.is_dir():
        for p in sorted(res_dir.iterdir()):
            if p.is_file() and not p.suffix:
                out.append((f"Resources/{p.name}", p))
    return out


def normalize_external_name(ext: str) -> str:
    """Normalizes a Unity SerializedFile external path to match lower-case data-relative keys."""
    s = ext.replace("\\", "/")
    low = s.lower()
    if low.startswith("library/"):
        return "resources/" + low[8:]
    if low.startswith("resources/"):
        return "resources/" + low[10:]
    if low.startswith("archive:/"):
        return s.rsplit("/", 1)[-1].lower()
    return low


def _resolve_external_in_data_dir(data_dir: Path, ext: str) -> tuple[str, Path] | None:
    """Attempts to resolve an external SerializedFile path strictly inside `data_dir`."""
    s = ext.replace("\\", "/")
    low = s.lower()
    if low.startswith("library/"):
        s = "Resources/" + s[8:]
    elif low.startswith("archive:/"):
        s = s.rsplit("/", 1)[-1]
    candidates = [s]
    base = s.rsplit("/", 1)[-1]
    if base != s:
        candidates.append(base)
    base_res = data_dir.resolve()
    for cand in candidates:
        try:
            p = _resolve_contained_path(data_dir, cand)
        except CompactError:
            continue
        if p.is_file() and looks_like_serialized_file(p):
            rel = p.relative_to(base_res).as_posix()
            return rel, p
    return None


def load_readable_allowlist(path: str | Path) -> set[tuple[str, int, str]]:
    """Loads approved readable textures from JSON (supports {"approved": [{"file", "path_id", "name"}]} or a list)."""
    doc = json.loads(Path(path).read_text(encoding="utf-8"))
    entries = doc["approved"] if isinstance(doc, dict) and "approved" in doc else doc
    if not isinstance(entries, list):
        raise CompactError(f"{path}: expected list or {{\"approved\": [...]}}")
    out: set[tuple[str, int, str]] = set()
    for item in entries:
        if not isinstance(item, dict) or not {"file", "path_id", "name"} <= set(item):
            raise CompactError(f"{path}: allowlist entry must have file, path_id, name: {item!r}")
        out.add((str(item["file"]).replace("\\", "/").lower(), int(item["path_id"]), str(item["name"])))
    return out


def _scan_raw_pptrs(
    raw: bytes,
    start: int,
    ids_by_fid: dict[int, np.ndarray],
    big_endian: bool = False,
) -> set[tuple[int, int]]:
    """Conservative endian-aware 4-byte-aligned (file_id, path_id) PPtr scan for MonoBehaviour / untyped objects."""
    if not ids_by_fid:
        return set()
    end = start + ((len(raw) - start) // 4) * 4
    if end - start < 12:
        return set()
    dt = ">i4" if big_endian else "<i4"
    a = np.frombuffer(raw, dtype=dt, count=(end - start) // 4, offset=start)
    fids = a[:-2]
    if big_endian:
        hi = a[1:-1].astype(np.int64)
        lo = a[2:].astype(np.int64) & 0xFFFFFFFF
        pids = (hi << 32) | lo
    else:
        lo = a[1:-1].astype(np.int64) & 0xFFFFFFFF
        hi = a[2:].astype(np.int64)
        pids = lo | (hi << 32)
    found: set[tuple[int, int]] = set()
    for fid, ids in ids_by_fid.items():
        at = np.nonzero(fids == fid)[0]
        if not at.size:
            continue
        cand = pids[at]
        hits = cand[np.isin(cand, ids)]
        for p in hits:
            found.add((fid, int(p)))
    return found


def _read_stream_bytes(data_dir: Path, stream_path: str, offset: int, size: int) -> bytes:
    """Reads a slice from a Unity .resS stream file strictly contained inside `data_dir`."""
    if offset < 0 or size < 0:
        raise CompactError(f"invalid stream range {offset}+{size} for {stream_path!r}")
    rel = stream_path.replace("\\", "/")
    if rel.lower().startswith("archive:/"):
        rel = rel.rsplit("/", 1)[-1]
    # Validate containment strictly (never fall back to basename on traversal!).
    p = _resolve_contained_path(data_dir, rel)
    if not p.is_file():
        raise CompactError(f"missing stream file {stream_path!r} in {data_dir}")
    with open(p, "rb") as f:
        f.seek(offset)
        buf = f.read(size)
    if len(buf) != size:
        raise CompactError(f"short stream read from {p} ({offset}+{size}, got {len(buf)})")
    return buf


def _decode_bc_color_blocks_bcdec(color_bytes: np.ndarray, only_opaque: bool) -> np.ndarray:
    """Decodes (N, 8) BC1/BC3 color blocks to (N, 16, 4) uint8 RGBA matching runtime/render/bc_decode.cpp (bcdec.h)."""
    n = color_bytes.shape[0]
    c0 = color_bytes[:, 0].astype(np.uint32) | (color_bytes[:, 1].astype(np.uint32) << 8)
    c1 = color_bytes[:, 2].astype(np.uint32) | (color_bytes[:, 3].astype(np.uint32) << 8)
    r0 = (c0 >> 11) & 0x1F
    g0 = (c0 >> 5) & 0x3F
    b0 = c0 & 0x1F
    r1 = (c1 >> 11) & 0x1F
    g1 = (c1 >> 5) & 0x3F
    b1 = c1 & 0x1F

    pal = np.zeros((n, 4, 4), dtype=np.uint8)
    pal[:, 0, 0] = (r0 * 527 + 23) >> 6
    pal[:, 0, 1] = (g0 * 259 + 33) >> 6
    pal[:, 0, 2] = (b0 * 527 + 23) >> 6
    pal[:, 0, 3] = 255

    pal[:, 1, 0] = (r1 * 527 + 23) >> 6
    pal[:, 1, 1] = (g1 * 259 + 33) >> 6
    pal[:, 1, 2] = (b1 * 527 + 23) >> 6
    pal[:, 1, 3] = 255

    opaque = np.ones(n, dtype=bool) if only_opaque else (c0 > c1)
    if opaque.any():
        ro0, go0, bo0 = r0[opaque], g0[opaque], b0[opaque]
        ro1, go1, bo1 = r1[opaque], g1[opaque], b1[opaque]
        pal[opaque, 2, 0] = ((2 * ro0 + ro1) * 351 + 61) >> 7
        pal[opaque, 2, 1] = ((2 * go0 + go1) * 2763 + 1039) >> 11
        pal[opaque, 2, 2] = ((2 * bo0 + bo1) * 351 + 61) >> 7
        pal[opaque, 2, 3] = 255
        pal[opaque, 3, 0] = ((ro0 + 2 * ro1) * 351 + 61) >> 7
        pal[opaque, 3, 1] = ((go0 + 2 * go1) * 2763 + 1039) >> 11
        pal[opaque, 3, 2] = ((bo0 + 2 * bo1) * 351 + 61) >> 7
        pal[opaque, 3, 3] = 255
    bc1a = ~opaque
    if bc1a.any():
        ra0, ga0, ba0 = r0[bc1a], g0[bc1a], b0[bc1a]
        ra1, ga1, ba1 = r1[bc1a], g1[bc1a], b1[bc1a]
        pal[bc1a, 2, 0] = ((ra0 + ra1) * 1053 + 125) >> 8
        pal[bc1a, 2, 1] = ((ga0 + ga1) * 4145 + 1019) >> 11
        pal[bc1a, 2, 2] = ((ba0 + ba1) * 1053 + 125) >> 8
        pal[bc1a, 2, 3] = 255
        # pal[bc1a, 3, :] remains (0, 0, 0, 0)

    idx_u32 = (
        color_bytes[:, 4].astype(np.uint32)
        | (color_bytes[:, 5].astype(np.uint32) << 8)
        | (color_bytes[:, 6].astype(np.uint32) << 16)
        | (color_bytes[:, 7].astype(np.uint32) << 24)
    )
    shifts = np.arange(0, 32, 2, dtype=np.uint32)
    idx = (idx_u32[:, None] >> shifts[None, :]) & 3
    return pal[np.arange(n)[:, None], idx]


def _decode_bc3_alpha_blocks_bcdec(alpha_bytes: np.ndarray) -> np.ndarray:
    """Decodes (N, 8) BC3 alpha blocks to (N, 16) uint8 matching runtime/render/bc_decode.cpp (bcdec.h)."""
    n = alpha_bytes.shape[0]
    a0 = alpha_bytes[:, 0].astype(np.uint32)
    a1 = alpha_bytes[:, 1].astype(np.uint32)
    apal = np.empty((n, 8), dtype=np.uint8)
    apal[:, 0] = a0
    apal[:, 1] = a1

    gt = a0 > a1
    if gt.any():
        ag0, ag1 = a0[gt], a1[gt]
        apal[gt, 2] = (6 * ag0 + ag1) // 7
        apal[gt, 3] = (5 * ag0 + 2 * ag1) // 7
        apal[gt, 4] = (4 * ag0 + 3 * ag1) // 7
        apal[gt, 5] = (3 * ag0 + 4 * ag1) // 7
        apal[gt, 6] = (2 * ag0 + 5 * ag1) // 7
        apal[gt, 7] = (ag0 + 6 * ag1) // 7
    le = ~gt
    if le.any():
        al0, al1 = a0[le], a1[le]
        apal[le, 2] = (4 * al0 + al1) // 5
        apal[le, 3] = (3 * al0 + 2 * al1) // 5
        apal[le, 4] = (2 * al0 + 3 * al1) // 5
        apal[le, 5] = (al0 + 4 * al1) // 5
        apal[le, 6] = 0
        apal[le, 7] = 255

    b = alpha_bytes[:, 2:8].astype(np.uint64)
    bits = b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16) | (b[:, 3] << 24) | (b[:, 4] << 32) | (b[:, 5] << 40)
    shifts = np.arange(0, 48, 3, dtype=np.uint64)
    aidx = (bits[:, None] >> shifts[None, :]) & 7
    return apal[np.arange(n)[:, None], aidx]


def decode_bc1_bcdec(raw: bytes, w: int, h: int) -> np.ndarray:
    """Bit-exact BC1 (DXT1) decoder matching runtime/render/bc_decode.cpp (bcdec_bc1)."""
    bw = (w + 3) // 4
    bh = (h + 3) // 4
    need = bw * bh * 8
    if len(raw) < need:
        raise CompactError(f"DXT1 truncated: {len(raw)} < {need}")
    blocks = np.frombuffer(raw, dtype=np.uint8, count=need).reshape(bw * bh, 8)
    rgba = _decode_bc_color_blocks_bcdec(blocks, only_opaque=False)
    img = rgba.reshape(bh, bw, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 4)
    return np.ascontiguousarray(img[:h, :w, :])


def decode_bc3_bcdec(raw: bytes, w: int, h: int) -> np.ndarray:
    """Bit-exact BC3 (DXT5) decoder matching runtime/render/bc_decode.cpp (bcdec_bc3)."""
    bw = (w + 3) // 4
    bh = (h + 3) // 4
    need = bw * bh * 16
    if len(raw) < need:
        raise CompactError(f"DXT5 truncated: {len(raw)} < {need}")
    blocks = np.frombuffer(raw, dtype=np.uint8, count=need).reshape(bw * bh, 16)
    rgba = _decode_bc_color_blocks_bcdec(blocks[:, 8:16], only_opaque=True)
    rgba[:, :, 3] = _decode_bc3_alpha_blocks_bcdec(blocks[:, 0:8])
    img = rgba.reshape(bh, bw, 4, 4, 4).transpose(0, 2, 1, 3, 4).reshape(bh * 4, bw * 4, 4)
    return np.ascontiguousarray(img[:h, :w, :])


def decode_texture_rgba(tex_obj: dict, data_dir: Path, unity_version: str, platform: int) -> np.ndarray:
    """Decodes an allowlisted Texture2D dict into a contiguous (H, W, 4) uint8 RGBA array (Unity bottom-up order)."""
    w = int(tex_obj["m_Width"])
    h = int(tex_obj["m_Height"])
    fmt = int(tex_obj["m_TextureFormat"])
    if w <= 0 or h <= 0:
        raise CompactError(f"invalid texture dimensions {w}x{h}")
    if fmt not in ALLOWED_TEXTURE_FORMATS:
        raise CompactError(f"unsupported TextureFormat {fmt}")

    sd = tex_obj.get("m_StreamData") or {}
    sd_size = int(sd.get("size", 0))
    sd_path = sd.get("path") or ""
    if sd_size > 0 and sd_path:
        raw = _read_stream_bytes(data_dir, sd_path, int(sd.get("offset", 0)), sd_size)
    else:
        raw = bytes(tex_obj.get("image data") or b"")
    if not raw:
        raise CompactError(f"texture {tex_obj.get('m_Name', '?')!r} has no texel bytes")

    if fmt == TF_RGBA32:
        need = w * h * 4
        if len(raw) < need:
            raise CompactError(f"RGBA32 truncated: {len(raw)} < {need}")
        return np.frombuffer(raw, dtype=np.uint8, count=need).reshape(h, w, 4).copy()
    if fmt == TF_ARGB32:
        need = w * h * 4
        if len(raw) < need:
            raise CompactError(f"ARGB32 truncated: {len(raw)} < {need}")
        arr = np.frombuffer(raw, dtype=np.uint8, count=need).reshape(h, w, 4)
        return np.ascontiguousarray(arr[..., [1, 2, 3, 0]])
    if fmt == TF_BGRA32:
        need = w * h * 4
        if len(raw) < need:
            raise CompactError(f"BGRA32 truncated: {len(raw)} < {need}")
        arr = np.frombuffer(raw, dtype=np.uint8, count=need).reshape(h, w, 4)
        return np.ascontiguousarray(arr[..., [2, 1, 0, 3]])
    if fmt == TF_RGB24:
        need = w * h * 3
        if len(raw) < need:
            raise CompactError(f"RGB24 truncated: {len(raw)} < {need}")
        rgb = np.frombuffer(raw, dtype=np.uint8, count=need).reshape(h, w, 3)
        out = np.empty((h, w, 4), dtype=np.uint8)
        out[..., :3] = rgb
        out[..., 3] = 255
        return out
    if fmt == TF_DXT1:
        return decode_bc1_bcdec(raw, w, h)
    if fmt == TF_DXT5:
        return decode_bc3_bcdec(raw, w, h)
    if fmt in (TF_DXT1_CRUNCHED, TF_DXT5_CRUNCHED):
        try:
            import texture2ddecoder

            parts = tuple(int(x) for x in unity_version.split(".")[:2]) if unity_version else (6000, 0)
            unpacked = (
                texture2ddecoder.unpack_unity_crunch(raw)
                if parts >= (2017, 3)
                else texture2ddecoder.unpack_crunch(raw)
            )
            return decode_bc1_bcdec(unpacked, w, h) if fmt == TF_DXT1_CRUNCHED else decode_bc3_bcdec(unpacked, w, h)
        except Exception as e:  # noqa: BLE001
            raise CompactError(f"cannot decode crunched TextureFormat {fmt}: {e}") from e
    if fmt == TF_BC7:
        try:
            import texture2ddecoder

            bw = (w + 3) // 4
            bh = (h + 3) // 4
            need = bw * bh * 16
            if len(raw) < need:
                raise CompactError(f"BC7 truncated: {len(raw)} < {need}")
            bgra = texture2ddecoder.decode_bc7(raw, w, h)
            arr = np.frombuffer(bgra, dtype=np.uint8, count=w * h * 4).reshape(h, w, 4)
            return np.ascontiguousarray(arr[..., [2, 1, 0, 3]])
        except Exception as e:  # noqa: BLE001
            raise CompactError(f"cannot decode BC7: {e}") from e
    raise CompactError(f"unsupported TextureFormat {fmt}")


def count_unique_colors(rgba: np.ndarray) -> int:
    """Unique RGBA8 colors after normalizing alpha == 0 to (0, 0, 0, 0) (matching tools/texture-subst/subst.py)."""
    a = np.ascontiguousarray(rgba, dtype=np.uint8)
    if (a[..., 3] == 0).any():
        a = a.copy()
        a[a[..., 3] == 0] = 0
    return int(np.unique(a.view("<u4")[..., 0]).size)


def estimate_paletted_bytes(w: int, h: int, n_colors: int) -> int | None:
    """Estimated Vita GXM P4_ABGR / P8_ABGR byte size if <= 4096 side and <= 4 MiB, else None."""
    if max(w, h) > 4096:
        return None
    px = w * h
    if n_colors <= 16 and px <= 8 * 1024 * 1024:
        return 64 + ((w + 1) // 2) * h
    if n_colors <= 256 and px <= 4 * 1024 * 1024:
        return 1024 + px
    return None


# ---- Sprite vertex & UV geometry helpers (matching runtime/render/sprite.cpp) ----

def _vertex_format_bytes(fmt: int) -> int:
    if fmt == 0:
        return 4
    if fmt == 1:
        return 2
    if fmt in (2, 3, 6, 7):
        return 1
    if fmt in (4, 5, 8, 9):
        return 2
    return 4


@dataclass
class SpriteGeom:
    """Decoded geometry and pixel bounding box of one Sprite referencing a candidate Texture2D."""

    file_key: str
    path_id: int
    name: str
    obj: dict
    vcount: int
    positions: list[tuple[float, float, float]]
    uvs: list[tuple[float, float]]  # normalized [0..1] in original texture
    uv_stream_populated: bool
    pos_stream_off: int
    pos_stride: int
    pos_ch_off: int
    uv_stream_off: int
    uv_stride: int
    uv_ch_off: int
    # Source integer crop rectangle [sx0, sx1) x [sy0, sy1) in original texture pixels.
    sx0: int
    sy0: int
    sx1: int
    sy1: int
    orig_sx0: int = 0
    orig_sy0: int = 0
    orig_sx1: int = 0
    orig_sy1: int = 0
    orig_tr_x: float = 0.0
    orig_tr_y: float = 0.0
    orig_tr_w: float = 0.0
    orig_tr_h: float = 0.0
    orig_tro_x: float = 0.0
    orig_tro_y: float = 0.0
    orig_uvx: tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0)
    trimmed: bool = False
    trimmed_box: tuple[int, int, int, int] | None = None  # (ox0, oy0, ox1, oy1) if fullrect-trimmed


def decode_sprite_geometry(
    file_key: str,
    path_id: int,
    sp: dict,
    tex_w: int,
    tex_h: int,
    big_endian: bool = False,
) -> tuple[SpriteGeom | None, str | None]:
    """Validates a Sprite and decodes its vertex positions, UVs, and used integer pixel bbox.

    Returns (SpriteGeom, None) on success or (None, reason) if unsafe/unsupported.
    """
    rd = sp["m_RD"]
    if rd["alphaTexture"]["m_PathID"] != 0:
        return None, "sprite has alphaTexture"
    if rd.get("secondaryTextures"):
        return None, "sprite has secondaryTextures"
    sa = sp.get("m_SpriteAtlas")
    if sa and sa.get("m_PathID", 0) != 0:
        return None, "sprite bound to SpriteAtlas"
    settings = int(rd["settingsRaw"])
    pack_rot = (settings >> 2) & 0xF
    if pack_rot != 0:
        return None, f"sprite has packingRotation={pack_rot}"
    downscale = float(rd.get("downscaleMultiplier", 1.0))
    if not math.isfinite(downscale) or downscale <= 0.0 or abs(downscale - 1.0) > 1e-5:
        return None, f"sprite has downscaleMultiplier={downscale}"

    endian = ">" if big_endian else "<"
    vd = rd["m_VertexData"]
    vcount = int(vd["m_VertexCount"])
    ib = bytes(rd.get("m_IndexBuffer") or b"")
    vdata = bytes(vd.get("m_DataSize") or b"")
    channels = vd.get("m_Channels") or []

    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    uv_stream_populated = False
    pos_stream_off = pos_stride = pos_ch_off = 0
    uv_stream_off = uv_stride = uv_ch_off = 0

    uvx = rd["uvTransform"]
    ux_s, ux_o, uy_s, uy_o = float(uvx["x"]), float(uvx["y"]), float(uvx["z"]), float(uvx["w"])
    if not all(math.isfinite(v) for v in (ux_s, ux_o, uy_s, uy_o)):
        return None, "sprite non-finite uvTransform"
    has_uv_xform = (ux_s != 0.0) or (uy_s != 0.0)

    if vcount > 0 and len(ib) >= 6:
        if vcount > 0x10000:
            return None, f"sprite vcount={vcount} > 65536"
        if not vdata or not channels:
            return None, "sprite vertex data missing channels/bytes"
        nch = min(len(channels), 16)
        chs = []
        for i in range(nch):
            c = channels[i]
            chs.append((int(c["stream"]), int(c["offset"]), int(c["format"]), int(c["dimension"]) & 0xF))
        cpos = chs[0]
        if cpos[3] < 2 or cpos[0] >= 4:
            return None, "sprite invalid position channel"
        if cpos[2] != 0:
            return None, f"sprite non-Float32 position format {cpos[2]}"

        stream_stride = [0, 0, 0, 0]
        for st, off, fmt, dim in chs:
            if dim == 0 or st >= 4:
                continue
            end = off + _vertex_format_bytes(fmt) * dim
            if end > stream_stride[st]:
                stream_stride[st] = end
        stream_off = [0, 0, 0, 0]
        cur = 0
        for s in range(4):
            stream_off[s] = cur
            if stream_stride[s] > 0:
                cur += vcount * stream_stride[s]
                cur = (cur + 15) & ~15

        pos_stream_off = stream_off[cpos[0]]
        pos_stride = stream_stride[cpos[0]]
        pos_ch_off = cpos[1]
        if pos_stream_off + vcount * pos_stride > len(vdata):
            return None, "sprite position stream out of bounds"

        has_uv_ch = (
            nch > 4
            and chs[4][3] >= 2
            and chs[4][0] < 4
            and stream_off[chs[4][0]] + vcount * stream_stride[chs[4][0]] <= len(vdata)
        )
        if has_uv_ch:
            cuv = chs[4]
            uv_stream_off = stream_off[cuv[0]]
            uv_stride = stream_stride[cuv[0]]
            uv_ch_off = cuv[1]
            if cuv[2] == 0:
                for i in range(vcount):
                    u, v = struct.unpack_from(endian + "2f", vdata, uv_stream_off + i * uv_stride + uv_ch_off)
                    if u != 0.0 or v != 0.0:
                        uv_stream_populated = True
                        break
            else:
                uv_bytes = _vertex_format_bytes(cuv[2]) * 2
                for i in range(vcount):
                    base = uv_stream_off + i * uv_stride + uv_ch_off
                    if any(vdata[base:base + uv_bytes]):
                        return None, f"sprite populated non-Float32 UV format {cuv[2]}"

        if not uv_stream_populated and not has_uv_xform:
            return None, "sprite has neither populated UV stream nor uvTransform"

        for i in range(vcount):
            pb = pos_stream_off + i * pos_stride + pos_ch_off
            if cpos[3] >= 3:
                px, py, pz = struct.unpack_from(endian + "3f", vdata, pb)
            else:
                px, py = struct.unpack_from(endian + "2f", vdata, pb)
                pz = 0.0
            if not (math.isfinite(px) and math.isfinite(py) and math.isfinite(pz)):
                return None, "sprite non-finite vertex position"
            positions.append((px, py, pz))
            if uv_stream_populated:
                u, v = struct.unpack_from(endian + "2f", vdata, uv_stream_off + i * uv_stride + uv_ch_off)
            else:
                u = (px * ux_s + ux_o) / float(tex_w)
                v = (py * uy_s + uy_o) / float(tex_h)
            if not (math.isfinite(u) and math.isfinite(v)):
                return None, "sprite non-finite UV"
            # Strictly reject UVs wrapping/extending outside [0, 1] (beyond 1e-4 float rounding).
            if u < -1e-4 or u > 1.0 + 1e-4 or v < -1e-4 or v > 1.0 + 1e-4:
                return None, f"sprite UV out of [0,1] bounds ({u:.5f},{v:.5f})"
            uvs.append((u, v))

    # Compute pixel bounds from textureRect (or rect fallback) unioned with all vertex UV pixel coords.
    tr = rd["textureRect"]
    tro = rd["textureRectOffset"]
    r = sp["m_Rect"]
    if not all(
        math.isfinite(float(v))
        for v in (
            tr["x"], tr["y"], tr["width"], tr["height"],
            tro["x"], tro["y"],
            r["x"], r["y"], r["width"], r["height"],
        )
    ):
        return None, "sprite non-finite rect/textureRect/textureRectOffset"
    has_tr = float(tr["width"]) > 0.0 and float(tr["height"]) > 0.0
    use_r = tr if has_tr else r
    rx0, ry0 = float(use_r["x"]), float(use_r["y"])
    rx1, ry1 = rx0 + float(use_r["width"]), ry0 + float(use_r["height"])
    if rx1 <= rx0 or ry1 <= ry0:
        return None, "sprite has empty rect/textureRect"

    xs = [rx0, rx1] + [u * tex_w for u, _ in uvs]
    ys = [ry0, ry1] + [v * tex_h for _, v in uvs]
    min_x, max_x = min(xs), max(xs)
    min_y, max_y = min(ys), max(ys)

    # Strictly reject pixel coordinates outside [0, W] x [0, H] beyond float rounding tolerance.
    px_eps = 1e-3
    if min_x < -px_eps or min_y < -px_eps or max_x > tex_w + px_eps or max_y > tex_h + px_eps:
        return None, f"sprite UVs out of bounds ({min_x:.3f},{min_y:.3f})..({max_x:.3f},{max_y:.3f}) vs {tex_w}x{tex_h}"

    sx0 = max(0, int(math.floor(min_x + 1e-5)))
    sy0 = max(0, int(math.floor(min_y + 1e-5)))
    sx1 = min(tex_w, int(math.ceil(max_x - 1e-5)))
    sy1 = min(tex_h, int(math.ceil(max_y - 1e-5)))
    if sx1 <= sx0 or sy1 <= sy0:
        return None, "sprite degenerate pixel box"

    return (
        SpriteGeom(
            file_key=file_key,
            path_id=path_id,
            name=str(sp.get("m_Name", "")),
            obj=sp,
            vcount=vcount,
            positions=positions,
            uvs=uvs,
            uv_stream_populated=uv_stream_populated,
            pos_stream_off=pos_stream_off,
            pos_stride=pos_stride,
            pos_ch_off=pos_ch_off,
            uv_stream_off=uv_stream_off,
            uv_stride=uv_stride,
            uv_ch_off=uv_ch_off,
            sx0=sx0,
            sy0=sy0,
            sx1=sx1,
            sy1=sy1,
            orig_sx0=sx0,
            orig_sy0=sy0,
            orig_sx1=sx1,
            orig_sy1=sy1,
            orig_tr_x=rx0,
            orig_tr_y=ry0,
            orig_tr_w=rx1 - rx0,
            orig_tr_h=ry1 - ry0,
            orig_tro_x=float(tro["x"]) if has_tr else 0.0,
            orig_tro_y=float(tro["y"]) if has_tr else 0.0,
            orig_uvx=(ux_s, ux_o, uy_s, uy_o),
        ),
        None,
    )


def _try_trim_fullrect(g: SpriteGeom, rgba: np.ndarray, tex_w: int, tex_h: int) -> None:
    """Optionally trims empty alpha == 0 borders on simple non-9-sliced 4-vertex axis-aligned quad sprites.

    Updates g.sx0..sy1 and sets g.trimmed=True when safe and saving pixels.
    """
    sp = g.obj
    if sp.get("m_IsPolygon", False):
        return
    if sp.get("m_Bones"):
        return
    b = sp["m_Border"]
    if any(float(b[k]) != 0.0 for k in ("x", "y", "z", "w")):
        return
    if g.vcount != 4 or len(g.positions) != 4:
        return
    rd = sp["m_RD"]
    ib = bytes(rd.get("m_IndexBuffer") or b"")
    if len(ib) != 12:
        return
    ux_s, ux_o, uy_s, uy_o = g.orig_uvx
    if ux_s <= 0.0 or uy_s <= 0.0:
        return

    xs = [p[0] for p in g.positions]
    ys = [p[1] for p in g.positions]
    if any(abs(p[2]) > 1e-6 for p in g.positions):
        return
    min_px, max_px = min(xs), max(xs)
    min_py, max_py = min(ys), max(ys)
    if max_px - min_px <= 1e-5 or max_py - min_py <= 1e-5:
        return
    corners = set()
    for (px, py, _), (u, v) in zip(g.positions, g.uvs):
        ix = 0 if abs(px - min_px) <= 1e-4 else (1 if abs(px - max_px) <= 1e-4 else -1)
        iy = 0 if abs(py - min_py) <= 1e-4 else (1 if abs(py - max_py) <= 1e-4 else -1)
        if ix < 0 or iy < 0:
            return
        corners.add((ix, iy))
        if abs(u * tex_w - (px * ux_s + ux_o)) > 1e-2 or abs(v * tex_h - (py * uy_s + uy_o)) > 1e-2:
            return
    if len(corners) != 4:
        return

    sub = rgba[g.sy0:g.sy1, g.sx0:g.sx1, 3]
    ys_nz, xs_nz = np.nonzero(sub > 0)
    if not xs_nz.size:
        return  # fully transparent quad: keep untouched rather than collapsing to 0
    ox0 = g.sx0 + int(xs_nz.min())
    oy0 = g.sy0 + int(ys_nz.min())
    ox1 = g.sx0 + int(xs_nz.max()) + 1
    oy1 = g.sy0 + int(ys_nz.max()) + 1
    old_area = (g.sx1 - g.sx0) * (g.sy1 - g.sy0)
    new_area = (ox1 - ox0) * (oy1 - oy0)
    if new_area >= old_area:
        return
    g.sx0, g.sy0, g.sx1, g.sy1 = ox0, oy0, ox1, oy1
    g.trimmed = True
    g.trimmed_box = (ox0, oy0, ox1, oy1)


def _expected_trimmed_positions(
    orig_positions: list[tuple[float, float, float]],
    orig_uvx: tuple[float, float, float, float],
    ox0: int,
    oy0: int,
    ox1: int,
    oy1: int,
) -> list[tuple[float, float, float]]:
    """Computes expected world-space quad vertex positions for a trimmed opaque box independent of rewritten UVs."""
    ux_s, ux_o, uy_s, uy_o = orig_uvx
    xs = [p[0] for p in orig_positions]
    ys = [p[1] for p in orig_positions]
    min_px, max_px = min(xs), max(xs)
    min_py, max_py = min(ys), max(ys)
    new_x0 = (ox0 - ux_o) / ux_s
    new_x1 = (ox1 - ux_o) / ux_s
    new_y0 = (oy0 - uy_o) / uy_s
    new_y1 = (oy1 - uy_o) / uy_s
    out: list[tuple[float, float, float]] = []
    for px, py, pz in orig_positions:
        nx = new_x0 if abs(px - min_px) <= abs(px - max_px) else new_x1
        ny = new_y0 if abs(py - min_py) <= abs(py - max_py) else new_y1
        out.append((float(nx), float(ny), float(pz)))
    return out


def _rewrite_sprite_dict(
    g: SpriteGeom,
    dx0: int,
    dy0: int,
    old_w: int,
    old_h: int,
    new_w: int,
    new_h: int,
    big_endian: bool = False,
) -> dict:
    """Applies exact translation (and optional FullRect quad trim) to a Sprite dict in-place and returns it."""
    endian = ">" if big_endian else "<"
    sp = g.obj
    rd = sp["m_RD"]
    shift_x = dx0 - g.sx0
    shift_y = dy0 - g.sy0

    uvx = rd["uvTransform"]
    old_ux_s, old_ux_o, old_uy_s, old_uy_o = g.orig_uvx
    has_uv_xform = (old_ux_s != 0.0) or (old_uy_s != 0.0)
    if has_uv_xform:
        uvx["y"] = float(old_ux_o + shift_x)
        uvx["w"] = float(old_uy_o + shift_y)

    # Mark as rect-packed in an atlas (bit 0 = packed=1, bit 1 = packingMode=Rectangle=1, bits 2..5 = rotation=0),
    # preserving meshType (bit 6) and any higher flags.
    rd["settingsRaw"] = (int(rd["settingsRaw"]) & ~0x3F) | 0x3

    vd = rd["m_VertexData"]
    buf = bytearray(bytes(vd.get("m_DataSize") or b""))

    if g.trimmed:
        assert g.trimmed_box is not None
        ox0, oy0, ox1, oy1 = g.trimmed_box
        exp_pos = _expected_trimmed_positions(g.positions, g.orig_uvx, ox0, oy0, ox1, oy1)
        for i, (nx, ny, _nz) in enumerate(exp_pos):
            pb = g.pos_stream_off + i * g.pos_stride + g.pos_ch_off
            struct.pack_into(endian + "2f", buf, pb, float(nx), float(ny))
            if g.uv_stream_populated:
                nu = (nx * old_ux_s + (old_ux_o + shift_x)) / float(new_w)
                nv = (ny * old_uy_s + (old_uy_o + shift_y)) / float(new_h)
                ub = g.uv_stream_off + i * g.uv_stride + g.uv_ch_off
                struct.pack_into(endian + "2f", buf, ub, float(nu), float(nv))
        vd["m_DataSize"] = bytes(buf)

        # Preserve prior textureRectOffset when already packed: offset += trim_delta!
        trim_dx = float(ox0) - g.orig_tr_x
        trim_dy = float(oy0) - g.orig_tr_y
        rd["textureRect"] = {
            "x": float(dx0),
            "y": float(dy0),
            "width": float(ox1 - ox0),
            "height": float(oy1 - oy0),
        }
        rd["textureRectOffset"] = {
            "x": float(g.orig_tro_x + trim_dx),
            "y": float(g.orig_tro_y + trim_dy),
        }
    else:
        tr = rd["textureRect"]
        if float(tr["width"]) > 0.0 and float(tr["height"]) > 0.0:
            tr["x"] = float(float(tr["x"]) + shift_x)
            tr["y"] = float(float(tr["y"]) + shift_y)
        else:
            r = sp["m_Rect"]
            rd["textureRect"] = {
                "x": float(float(r["x"]) + shift_x),
                "y": float(float(r["y"]) + shift_y),
                "width": float(r["width"]),
                "height": float(r["height"]),
            }
            rd["textureRectOffset"] = {"x": 0.0, "y": 0.0}
        if g.uv_stream_populated:
            for i, (u, v) in enumerate(g.uvs):
                nu = (u * float(old_w) + shift_x) / float(new_w)
                nv = (v * float(old_h) + shift_y) / float(new_h)
                ub = g.uv_stream_off + i * g.uv_stride + g.uv_ch_off
                struct.pack_into(endian + "2f", buf, ub, float(nu), float(nv))
            vd["m_DataSize"] = bytes(buf)

    return sp


# ---- Global audit & compaction pipeline ----

@dataclass
class TextureResult:
    file: str
    path_id: int
    name: str
    orig_w: int
    orig_h: int
    status: str  # "compacted" or "skipped"
    reason: str = ""
    new_w: int = 0
    new_h: int = 0
    sprites: int = 0
    unique_tiles: int = 0
    trimmed_sprites: int = 0
    unique_colors: int = 0
    orig_paletted_bytes: int | None = None
    new_paletted_bytes: int | None = None
    storage: str = ""


def _build_global_audit(
    data_dir: Path,
    initial_files: list[tuple[str, Path]],
    loader: SchemaLoader,
    cfg: CompactConfig,
):
    """Transitively opens all serialized files in data_dir and audits every Texture2D, Sprite, Shader,
    MonoBehaviour, SpriteRenderer, and AnimationClip consumer."""
    files_by_key: dict[str, tuple[str, Path, SerializedFile, Schema]] = {}
    queue: deque[tuple[str, Path]] = deque(initial_files)

    tex_pids_by_file: dict[str, set[int]] = defaultdict(set)
    sprite_pids_by_file: dict[str, set[int]] = defaultdict(set)
    mat_pids_by_file: dict[str, set[int]] = defaultdict(set)
    clip_pids_by_file: dict[str, set[int]] = defaultdict(set)
    ctrl_pids_by_file: dict[str, set[int]] = defaultdict(set)
    mb_pids_by_file: dict[str, set[int]] = defaultdict(set)
    tex_records: list[tuple[str, ObjectRecord]] = []

    while queue:
        rel_name, abs_path = queue.popleft()
        key = rel_name.replace("\\", "/").lower()
        if key in files_by_key:
            continue
        sf = SerializedFile.open(abs_path, schema_loader=loader)
        schema = loader.get(sf.unity_version)
        files_by_key[key] = (rel_name, abs_path, sf, schema)
        for rec in sf.objects:
            cid = rec.class_id
            if cid == CID_TEXTURE2D:
                tex_pids_by_file[key].add(rec.path_id)
                tex_records.append((key, rec))
            elif cid == CID_SPRITE:
                sprite_pids_by_file[key].add(rec.path_id)
            elif cid == CID_MATERIAL:
                mat_pids_by_file[key].add(rec.path_id)
            elif cid == CID_ANIMATION_CLIP:
                clip_pids_by_file[key].add(rec.path_id)
            elif cid in (CID_ANIMATOR_CONTROLLER, CID_ANIMATOR_OVERRIDE_CONTROLLER):
                ctrl_pids_by_file[key].add(rec.path_id)
            elif cid == MONO_BEHAVIOUR_CID:
                mb_pids_by_file[key].add(rec.path_id)
        # Transitively discover any nonstandard external serialized files inside data_dir.
        for ext in sf.externals:
            ext_key = normalize_external_name(ext)
            if ext_key in files_by_key:
                continue
            resolved = _resolve_external_in_data_dir(data_dir, ext)
            if resolved is not None:
                r_rel, r_path = resolved
                if r_rel.replace("\\", "/").lower() not in files_by_key:
                    queue.append((r_rel, r_path))

    tex_arrays = {k: np.array(sorted(v), dtype=np.int64) for k, v in tex_pids_by_file.items() if v}
    sprite_arrays = {k: np.array(sorted(v), dtype=np.int64) for k, v in sprite_pids_by_file.items() if v}
    mat_arrays = {k: np.array(sorted(v), dtype=np.int64) for k, v in mat_pids_by_file.items() if v}
    clip_arrays = {k: np.array(sorted(v), dtype=np.int64) for k, v in clip_pids_by_file.items() if v}
    ctrl_arrays = {k: np.array(sorted(v), dtype=np.int64) for k, v in ctrl_pids_by_file.items() if v}
    mb_arrays = {k: np.array(sorted(v), dtype=np.int64) for k, v in mb_pids_by_file.items() if v}
    all_mat_keys: set[tuple[str, int]] = {(fk, pid) for fk, pids in mat_pids_by_file.items() for pid in pids}

    # Cache PPtrScanners keyed by structural TypeTree fingerprint so distinct embedded trees never collide.
    scanner_cache: dict[tuple[bytes, frozenset[str]], PPtrScanner] = {}

    def get_scanner(schema: Schema, rec: ObjectRecord, sf: SerializedFile, skip_fields: frozenset[str]) -> PPtrScanner | None:
        tree = sf.type_tree_for(rec, schema)
        if tree is None:
            return None
        fp = tree_fingerprint(tree)
        ck = (fp, skip_fields)
        if ck not in scanner_cache:
            scanner_cache[ck] = PPtrScanner(tree, TEXTURE_PPTR_TYPES, skip_fields)
        return scanner_cache[ck]

    ext_keys_by_file: dict[str, list[str]] = {
        key: [key] + [normalize_external_name(e) for e in sf.externals]
        for key, (_rel, _abs, sf, _sch) in files_by_key.items()
    }

    sprite_refs: dict[tuple[str, int], list[tuple[str, ObjectRecord]]] = defaultdict(list)
    sprite_to_tex: dict[tuple[str, int], tuple[str, int]] = {}
    non_sprite_refs: dict[tuple[str, int], set[str]] = defaultdict(set)
    no_trim_sprites: set[tuple[str, int]] = set()

    sprite_renderers: list[tuple[str, ObjectRecord]] = []
    monobehaviours: list[tuple[str, ObjectRecord]] = []
    anim_clips: list[tuple[str, ObjectRecord]] = []
    anim_controllers: list[tuple[str, ObjectRecord]] = []
    animators: list[tuple[str, ObjectRecord]] = []
    directors: list[tuple[str, ObjectRecord]] = []

    # ---- Pass 1: Direct Texture2D PPtr audit + Sprite/consumer inventory ----
    for key, (_rel_name, _abs_path, sf, schema) in files_by_key.items():
        ext_keys = ext_keys_by_file[key]
        tex_ids_by_fid = {fid: tex_arrays[ek] for fid, ek in enumerate(ext_keys) if ek in tex_arrays}

        def resolve_tex(fid: int, pid: int) -> tuple[str, int] | None:
            if fid < 0 or fid >= len(ext_keys):
                return None
            ek = ext_keys[fid]
            if pid in tex_pids_by_file.get(ek, ()):
                return (ek, pid)
            return None

        for rec in sf.objects:
            cid = rec.class_id
            if cid == CID_TEXTURE2D or cid == CID_PRELOAD_DATA:
                continue

            if cid == CID_SPRITE_RENDERER:
                sprite_renderers.append((key, rec))
                continue

            if cid == CID_ANIMATOR_CONTROLLER or cid == CID_ANIMATOR_OVERRIDE_CONTROLLER:
                anim_controllers.append((key, rec))
                continue

            if cid == CID_ANIMATOR or cid == CID_ANIMATION:
                animators.append((key, rec))
                continue

            if cid == CID_ANIMATION_CLIP:
                anim_clips.append((key, rec))
            elif cid == CID_PLAYABLE_DIRECTOR:
                directors.append((key, rec))
            elif cid == MONO_BEHAVIOUR_CID:
                monobehaviours.append((key, rec))
                if tex_ids_by_fid:
                    raw = sf.read_object_bytes(rec)
                    # Skip fixed MonoBehaviour header: m_GameObject(12) + m_Enabled(4) + m_Script(12) = 28 bytes.
                    for fid, tpid in _scan_raw_pptrs(raw, 28, tex_ids_by_fid, sf.big_endian):
                        tgt = resolve_tex(fid, tpid)
                        if tgt:
                            non_sprite_refs[tgt].add("MonoBehaviour")
                continue

            if not tex_ids_by_fid:
                continue

            if cid == CID_SPRITE:
                tree = sf.type_tree_for(rec, schema)
                if tree is None:
                    raw = sf.read_object_bytes(rec)
                    for fid, tpid in _scan_raw_pptrs(raw, 0, tex_ids_by_fid, sf.big_endian):
                        tgt = resolve_tex(fid, tpid)
                        if tgt:
                            non_sprite_refs[tgt].add("Sprite(no-schema)")
                    continue
                raw = sf.read_object_bytes(rec)
                try:
                    sp = read_object(tree, raw, sf.big_endian)
                except SchemaError:
                    for fid, tpid in _scan_raw_pptrs(raw, 0, tex_ids_by_fid, sf.big_endian):
                        tgt = resolve_tex(fid, tpid)
                        if tgt:
                            non_sprite_refs[tgt].add("Sprite(unreadable)")
                    continue
                rd = sp["m_RD"]
                main_p = rd["texture"]
                main_tgt = resolve_tex(int(main_p["m_FileID"]), int(main_p["m_PathID"]))
                if main_tgt is not None:
                    sprite_refs[main_tgt].append((key, rec))
                    sprite_to_tex[(key, rec.path_id)] = main_tgt
                alpha_p = rd["alphaTexture"]
                alpha_tgt = resolve_tex(int(alpha_p["m_FileID"]), int(alpha_p["m_PathID"]))
                if alpha_tgt is not None:
                    non_sprite_refs[alpha_tgt].add("Sprite.alphaTexture")
                    if main_tgt is not None:
                        non_sprite_refs[main_tgt].add("Sprite.hasAlphaTexture")
                for sec in rd.get("secondaryTextures") or ():
                    sp2 = sec.get("texture") or {}
                    sec_tgt = resolve_tex(int(sp2.get("m_FileID", 0)), int(sp2.get("m_PathID", 0)))
                    if sec_tgt is not None:
                        non_sprite_refs[sec_tgt].add("Sprite.secondaryTexture")
                    if main_tgt is not None:
                        non_sprite_refs[main_tgt].add("Sprite.hasSecondaryTexture")
                continue

            skip_fields = (
                frozenset(("m_DependentAssets", "m_Container"))
                if (cid == CID_RESOURCE_MANAGER and cfg.allow_resource_container)
                else (frozenset(("m_DependentAssets",)) if cid == CID_RESOURCE_MANAGER else frozenset())
            )
            scanner = get_scanner(schema, rec, sf, skip_fields)
            if scanner is None:
                raw = sf.read_object_bytes(rec)
                for fid, tpid in _scan_raw_pptrs(raw, 0, tex_ids_by_fid, sf.big_endian):
                    tgt = resolve_tex(fid, tpid)
                    if tgt:
                        non_sprite_refs[tgt].add(f"ClassID({cid})")
                continue
            if not scanner.has_any:
                continue
            raw = sf.read_object_bytes(rec)
            cs = schema.classes.get(cid)
            cname = cs.name if cs else f"ClassID({cid})"
            try:
                hits = scanner.scan(raw, sf.big_endian)
            except SchemaError:
                hits = _scan_raw_pptrs(raw, 0, tex_ids_by_fid, sf.big_endian)
                cname = f"{cname}(raw-fallback)"
            for fid, tpid in hits:
                tgt = resolve_tex(fid, tpid)
                if tgt:
                    non_sprite_refs[tgt].add(cname)

    # ---- Pass 2: Material/Shader resolution, SpriteRenderer, MonoBehaviour (UI Image), and AnimationClip audit ----
    allowed_shaders = BUILTIN_SAFE_SHADERS | cfg.safe_shaders
    mat_shader_cache: dict[tuple[str, int], str | None] = {}

    def resolve_material_shader(mfk: str, mpid: int) -> str | None:
        mk = (mfk, mpid)
        if mk in mat_shader_cache:
            return mat_shader_cache[mk]
        entry = files_by_key.get(mfk)
        if entry is None:
            mat_shader_cache[mk] = "<unresolved-material>"
            return mat_shader_cache[mk]
        _mrel, _mabs, msf, msch = entry
        mrec = msf.objects_by_pid.get(mpid)
        if mrec is None or mrec.class_id != CID_MATERIAL:
            mat_shader_cache[mk] = "<unresolved-material>"
            return mat_shader_cache[mk]
        mtree = msf.type_tree_for(mrec, msch)
        if mtree is None:
            mat_shader_cache[mk] = "<no-material-schema>"
            return mat_shader_cache[mk]
        try:
            mobj = read_object(mtree, msf.read_object_bytes(mrec), msf.big_endian)
        except SchemaError:
            mat_shader_cache[mk] = "<unreadable-material>"
            return mat_shader_cache[mk]
        sh_p = mobj.get("m_Shader") or {}
        sfid, spid = int(sh_p.get("m_FileID", 0)), int(sh_p.get("m_PathID", 0))
        if spid == 0:
            mat_shader_cache[mk] = None  # null shader -> Unity default sprite shader
            return None
        mexts = ext_keys_by_file[mfk]
        if sfid < 0 or sfid >= len(mexts):
            mat_shader_cache[mk] = "<unresolved-shader>"
            return mat_shader_cache[mk]
        sfk = mexts[sfid]
        sentry = files_by_key.get(sfk)
        if sentry is None:
            mat_shader_cache[mk] = f"<external-shader:{sfk}>"
            return mat_shader_cache[mk]
        _srel, _sabs, ssf, ssch = sentry
        srec = ssf.objects_by_pid.get(spid)
        if srec is None or srec.class_id != CID_SHADER:
            mat_shader_cache[mk] = "<unresolved-shader>"
            return mat_shader_cache[mk]
        stree = ssf.type_tree_for(srec, ssch)
        if stree is None:
            mat_shader_cache[mk] = "<no-shader-schema>"
            return mat_shader_cache[mk]
        try:
            sobj = read_object(stree, ssf.read_object_bytes(srec), ssf.big_endian)
            pf = sobj.get("m_ParsedForm") or {}
            sname = str(pf.get("m_Name") or sobj.get("m_Name") or "<unnamed-shader>")
        except SchemaError:
            sname = "<unreadable-shader>"
        mat_shader_cache[mk] = sname
        return sname

    # Per-GameObject component summaries used by AnimationClip tracing.
    # go_sr_info[(fk, go_pid)] = [(list_of_mat_keys, draw_mode, readable_ok)]
    go_sr_info: dict[tuple[str, int], list[tuple[list[tuple[str, int]], int, bool]]] = defaultdict(list)
    # Static sprites attached to each GameObject via SpriteRenderer / MonoBehaviour (for animated Material swap tainting)
    go_sr_sprites: dict[tuple[str, int], set[tuple[str, int]]] = defaultdict(set)
    go_mb_sprites: dict[tuple[str, int], set[tuple[str, int]]] = defaultdict(set)
    # go_mb_mats[(fk, go_pid)] = set of (mat_fk, mat_pid) found in MonoBehaviours attached to that GO
    go_mb_mats: dict[tuple[str, int], set[tuple[str, int]]] = defaultdict(set)
    # GameObjects that own at least one MonoBehaviour
    go_has_mb: set[tuple[str, int]] = set()

    # 2A. SpriteRenderer audit (fail-closed on unreadable SpriteRenderer + drawMode tracking).
    for sr_fk, sr_rec in sprite_renderers:
        _rel, _abs, srsf, srsch = files_by_key[sr_fk]
        sr_exts = ext_keys_by_file[sr_fk]
        sr_tree = srsf.type_tree_for(sr_rec, srsch)
        raw = srsf.read_object_bytes(sr_rec)
        sr = None
        if sr_tree is not None:
            try:
                sr = read_object(sr_tree, raw, srsf.big_endian)
            except SchemaError:
                sr = None

        if sr is None:
            # Record unreadable SR on its GameObject (m_GameObject is the first 12 bytes of every Component).
            gpid_raw = 0
            if len(raw) >= 12:
                e = ">" if srsf.big_endian else "<"
                gfid, gpid_raw = struct.unpack_from(e + "iq", raw, 0)
                if gfid == 0 and gpid_raw != 0:
                    go_sr_info[(sr_fk, gpid_raw)].append(([], 1, False))
                else:
                    gpid_raw = 0
            # Fail closed: scan raw bytes for any referenced Sprite PPtr and taint its texture.
            sp_ids_by_fid = {fid: sprite_arrays[ek] for fid, ek in enumerate(sr_exts) if ek in sprite_arrays}
            for fid, spid in _scan_raw_pptrs(raw, 0, sp_ids_by_fid, srsf.big_endian):
                sp_key = (sr_exts[fid], spid)
                no_trim_sprites.add(sp_key)
                if gpid_raw != 0:
                    go_sr_sprites[(sr_fk, gpid_raw)].add(sp_key)
                tex_tgt = sprite_to_tex.get(sp_key)
                if tex_tgt is not None:
                    non_sprite_refs[tex_tgt].add("SpriteRenderer(unreadable)")
            continue

        go_p = sr.get("m_GameObject") or {}
        go_pid = int(go_p.get("m_PathID", 0)) if int(go_p.get("m_FileID", 0)) == 0 else 0
        draw_mode = int(sr.get("m_DrawMode", 0))
        mat_keys: list[tuple[str, int]] = []
        for mp in sr.get("m_Materials") or ():
            mfid, mpid = int(mp.get("m_FileID", 0)), int(mp.get("m_PathID", 0))
            if mpid != 0 and 0 <= mfid < len(sr_exts):
                mat_keys.append((sr_exts[mfid], mpid))
        if go_pid != 0:
            go_sr_info[(sr_fk, go_pid)].append((mat_keys, draw_mode, True))

        sp_p = sr.get("m_Sprite") or {}
        sp_fid, sp_pid = int(sp_p.get("m_FileID", 0)), int(sp_p.get("m_PathID", 0))
        if sp_pid == 0 or sp_fid < 0 or sp_fid >= len(sr_exts):
            continue
        sp_key = (sr_exts[sp_fid], sp_pid)
        if go_pid != 0:
            go_sr_sprites[(sr_fk, go_pid)].add(sp_key)
        if draw_mode != 0:
            no_trim_sprites.add(sp_key)
        tex_tgt = sprite_to_tex.get(sp_key)
        if tex_tgt is not None and not cfg.allow_any_shader:
            for mfk, mpid in mat_keys:
                sname = resolve_material_shader(mfk, mpid)
                if sname is not None and sname not in allowed_shaders:
                    non_sprite_refs[tex_tgt].add(f"Shader({sname})")

    # 2B. MonoBehaviour audit (UI Image & custom scripts holding Sprite + Material PPtrs).
    # Precompute per-file Sprite, Material, AnimationClip, Controller, and MonoBehaviour fid maps.
    sp_fids_by_file = {
        fk: {fid: sprite_arrays[ek] for fid, ek in enumerate(exts) if ek in sprite_arrays}
        for fk, exts in ext_keys_by_file.items()
    }
    mat_fids_by_file = {
        fk: {fid: mat_arrays[ek] for fid, ek in enumerate(exts) if ek in mat_arrays}
        for fk, exts in ext_keys_by_file.items()
    }
    clip_fids_by_file = {
        fk: {fid: clip_arrays[ek] for fid, ek in enumerate(exts) if ek in clip_arrays}
        for fk, exts in ext_keys_by_file.items()
    }
    ctrl_fids_by_file = {
        fk: {fid: ctrl_arrays[ek] for fid, ek in enumerate(exts) if ek in ctrl_arrays}
        for fk, exts in ext_keys_by_file.items()
    }
    mb_fids_by_file = {
        fk: {fid: mb_arrays[ek] for fid, ek in enumerate(exts) if ek in mb_arrays}
        for fk, exts in ext_keys_by_file.items()
    }

    for mb_fk, mb_rec in monobehaviours:
        _rel, _abs, mbsf, _mbsch = files_by_key[mb_fk]
        raw = mbsf.read_object_bytes(mb_rec)
        gpid = 0
        if len(raw) >= 12:
            e = ">" if mbsf.big_endian else "<"
            gfid, gpid_v = struct.unpack_from(e + "iq", raw, 0)
            if gfid == 0 and gpid_v != 0:
                gpid = gpid_v
                go_has_mb.add((mb_fk, gpid))
        sp_fids = sp_fids_by_file[mb_fk]
        mat_fids = mat_fids_by_file[mb_fk]
        if (not sp_fids and not mat_fids) or len(raw) < 40:
            continue
        mb_exts = ext_keys_by_file[mb_fk]
        mat_hits = _scan_raw_pptrs(raw, 28, mat_fids, mbsf.big_endian) if mat_fids else set()
        if mat_hits and gpid != 0:
            for mfid, mpid in mat_hits:
                go_mb_mats[(mb_fk, gpid)].add((mb_exts[mfid], mpid))
        sp_hits = _scan_raw_pptrs(raw, 28, sp_fids, mbsf.big_endian) if sp_fids else set()
        if not sp_hits:
            continue
        for sfid, spid in sp_hits:
            sp_key = (mb_exts[sfid], spid)
            if gpid != 0:
                go_mb_sprites[(mb_fk, gpid)].add(sp_key)
            # MonoBehaviour (e.g. UI Image) draw mode cannot be verified without script type trees -> never trim.
            no_trim_sprites.add(sp_key)
            if not cfg.allow_any_shader and mat_hits:
                tex_tgt = sprite_to_tex.get(sp_key)
                if tex_tgt is not None:
                    for mfid, mpid in mat_hits:
                        sname = resolve_material_shader(mb_exts[mfid], mpid)
                        if sname is not None and sname not in allowed_shaders:
                            non_sprite_refs[tex_tgt].add(f"MonoBehaviour.Shader({sname})")

    # 2C. AnimationClip -> Controller / OverrideController / PlayableDirector -> Animator / Animation -> Target audit.
    # Audited clips include BOTH Sprite-animating clips AND clips that swap Materials to unsafe/unresolvable shaders.
    # audited_clips[(cfk, cpid)] = (c_sprites, c_unsafe_mat_shaders, bindings[(path_crc, type_id, custom_type)], is_unreadable)
    audited_clips: dict[
        tuple[str, int],
        tuple[set[tuple[str, int]], set[str], list[tuple[int, int, int]], bool],
    ] = {}
    for cfk, crec in anim_clips:
        _rel, _abs, csf, csch = files_by_key[cfk]
        cexts = ext_keys_by_file[cfk]
        sp_fids = sp_fids_by_file[cfk]
        mat_fids = mat_fids_by_file[cfk]
        if not sp_fids and not mat_fids:
            continue
        ctree = csf.type_tree_for(crec, csch)
        raw = csf.read_object_bytes(crec)
        clip = None
        if ctree is not None:
            try:
                clip = read_object(ctree, raw, csf.big_endian)
            except SchemaError:
                clip = None
        if clip is None:
            # Fail closed on unreadable AnimationClip (for both animated Sprites and animated Materials).
            c_sprites_raw: set[tuple[str, int]] = set()
            for sfid, spid in _scan_raw_pptrs(raw, 0, sp_fids, csf.big_endian):
                sp_key = (cexts[sfid], spid)
                c_sprites_raw.add(sp_key)
                no_trim_sprites.add(sp_key)
                tex_tgt = sprite_to_tex.get(sp_key)
                if tex_tgt is not None and not cfg.allow_any_shader:
                    non_sprite_refs[tex_tgt].add("AnimationClip(unreadable)")
            c_unsafe_raw: set[str] = set()
            if not cfg.allow_any_shader and mat_fids:
                for mfid, mpid in _scan_raw_pptrs(raw, 0, mat_fids, csf.big_endian):
                    sname = resolve_material_shader(cexts[mfid], mpid)
                    if sname is not None and sname not in allowed_shaders:
                        c_unsafe_raw.add(sname)
            if c_unsafe_raw:
                audited_clips[(cfk, crec.path_id)] = (c_sprites_raw, c_unsafe_raw, [], True)
            continue

        cbc = clip.get("m_ClipBindingConstant") or {}
        pcm = cbc.get("pptrCurveMapping") or ()
        bindings: list[tuple[int, int, int]] = []
        has_renderer_mat_curve = False
        for gb in cbc.get("genericBindings") or ():
            if gb.get("isPPtrCurve"):
                bpath = int(gb.get("path", 0)) & 0xFFFFFFFF
                btype = int(gb.get("typeID", 0))
                bcustom = int(gb.get("customType", 0))
                bindings.append((bpath, btype, bcustom))
                if btype in (CID_RENDERER, CID_MESH_RENDERER) or bcustom == 21:
                    has_renderer_mat_curve = True

        c_sprites: set[tuple[str, int]] = set()
        c_unsafe_mats: set[str] = set()
        for p in pcm:
            fid, pid = int(p.get("m_FileID", 0)), int(p.get("m_PathID", 0))
            if pid == 0:
                continue
            if fid < 0 or fid >= len(cexts):
                if has_renderer_mat_curve and not cfg.allow_any_shader:
                    c_unsafe_mats.add("<unresolved-material>")
                continue
            target_key = (cexts[fid], pid)
            if target_key in sprite_to_tex:
                c_sprites.add(target_key)
            elif target_key in all_mat_keys and not cfg.allow_any_shader:
                sname = resolve_material_shader(target_key[0], target_key[1])
                if sname is not None and sname not in allowed_shaders:
                    c_unsafe_mats.add(sname)
            elif cexts[fid] not in files_by_key and has_renderer_mat_curve and not cfg.allow_any_shader:
                c_unsafe_mats.add(f"<external-material:{cexts[fid]}>")

        if c_sprites and c_unsafe_mats:
            no_trim_sprites.update(c_sprites)
            if not cfg.allow_any_shader:
                for sk in c_sprites:
                    tk = sprite_to_tex.get(sk)
                    if tk is not None:
                        for sname in c_unsafe_mats:
                            non_sprite_refs[tk].add(f"AnimationClip.AnimatedMaterial({sname})")

        if c_sprites or (c_unsafe_mats and not cfg.allow_any_shader):
            audited_clips[(cfk, crec.path_id)] = (c_sprites, c_unsafe_mats, bindings, False)

    if audited_clips:
        # Track clips / files tainted by unreadable animation controllers or players (NEVER masked by a valid player!).
        tainted_clips: dict[tuple[str, int], set[str]] = defaultdict(set)
        tainted_clip_files: dict[tuple[str, int], set[str]] = defaultdict(set)
        unscannable_roots: dict[str, set[str]] = defaultdict(set)
        unscannable_anim_files: dict[str, set[str]] = defaultdict(set)
        unreadable_ctrls: dict[tuple[str, int], str] = {}

        # Build controller -> set of clip_keys
        ctrl_clips: dict[tuple[str, int], set[tuple[str, int]]] = defaultdict(set)
        override_bases: dict[tuple[str, int], set[tuple[str, int]]] = defaultdict(set)
        for fk, rec in anim_controllers:
            _rel, _abs, sf, sch = files_by_key[fk]
            exts = ext_keys_by_file[fk]
            ckey = (fk, rec.path_id)
            cname = "AnimatorController" if rec.class_id == CID_ANIMATOR_CONTROLLER else "AnimatorOverrideController"
            tree = sf.type_tree_for(rec, sch)
            raw = sf.read_object_bytes(rec)
            obj = None
            if tree is not None:
                try:
                    obj = read_object(tree, raw, sf.big_endian)
                except SchemaError:
                    obj = None
            if obj is None:
                # Fail closed on unreadable controller: raw-scan for referenced clips & base controllers.
                unreadable_ctrls[ckey] = f"{cname}(unreadable)"
                found_any = False
                for fid, pid in _scan_raw_pptrs(raw, 0, clip_fids_by_file[fk], sf.big_endian):
                    cl = (exts[fid], pid)
                    if cl in audited_clips:
                        ctrl_clips[ckey].add(cl)
                        tainted_clips[cl].add(f"{cname}(unreadable)")
                        tainted_clip_files[cl].add(fk)
                        found_any = True
                for fid, pid in _scan_raw_pptrs(raw, 0, ctrl_fids_by_file[fk], sf.big_endian):
                    bkey = (exts[fid], pid)
                    if bkey != ckey:
                        override_bases[ckey].add(bkey)
                        found_any = True
                if not found_any:
                    unscannable_roots[fk].add(f"{cname}(unreadable)")
                continue

            if rec.class_id == CID_ANIMATOR_CONTROLLER:
                for cp in obj.get("m_AnimationClips") or ():
                    fid, pid = int(cp.get("m_FileID", 0)), int(cp.get("m_PathID", 0))
                    if pid != 0 and 0 <= fid < len(exts):
                        cl = (exts[fid], pid)
                        if cl in audited_clips:
                            ctrl_clips[ckey].add(cl)
            elif rec.class_id == CID_ANIMATOR_OVERRIDE_CONTROLLER:
                base_p = obj.get("m_Controller") or {}
                bfid, bpid = int(base_p.get("m_FileID", 0)), int(base_p.get("m_PathID", 0))
                if bpid != 0 and 0 <= bfid < len(exts):
                    override_bases[ckey].add((exts[bfid], bpid))
                for pair in obj.get("m_Clips") or ():
                    for fld in ("m_OriginalClip", "m_OverrideClip"):
                        cp = pair.get(fld) or {}
                        fid, pid = int(cp.get("m_FileID", 0)), int(cp.get("m_PathID", 0))
                        if pid != 0 and 0 <= fid < len(exts):
                            cl = (exts[fid], pid)
                            if cl in audited_clips:
                                ctrl_clips[ckey].add(cl)

        # Propagate base controller clips (and unreadable-controller taint) into override controllers.
        changed = True
        while changed:
            changed = False
            for ov_key, bases in override_bases.items():
                for base_key in bases:
                    bclips = ctrl_clips.get(base_key)
                    if bclips and not bclips.issubset(ctrl_clips[ov_key]):
                        ctrl_clips[ov_key].update(bclips)
                        changed = True
                    if ov_key in unreadable_ctrls:
                        for cl in ctrl_clips.get(ov_key, ()):
                            tainted_clips[cl].add(unreadable_ctrls[ov_key])
                            tainted_clip_files[cl].add(ov_key[0])
                    if base_key in unreadable_ctrls:
                        for cl in ctrl_clips.get(ov_key, ()):
                            tainted_clips[cl].add(unreadable_ctrls[base_key])
                            tainted_clip_files[cl].add(ov_key[0])
                            tainted_clip_files[cl].add(base_key[0])

        # Map clip_key -> set of consumer root (file_key, go_pid)
        clip_consumers: dict[tuple[str, int], set[tuple[str, int]]] = defaultdict(set)

        # Animator (95) and legacy Animation (111)
        for fk, rec in animators:
            _rel, _abs, sf, sch = files_by_key[fk]
            exts = ext_keys_by_file[fk]
            cname = "Animator" if rec.class_id == CID_ANIMATOR else "Animation"
            tree = sf.type_tree_for(rec, sch)
            raw = sf.read_object_bytes(rec)
            obj = None
            if tree is not None:
                try:
                    obj = read_object(tree, raw, sf.big_endian)
                except SchemaError:
                    obj = None
            if obj is None:
                # Fail closed on unreadable Animator / Animation: raw-scan for controllers/clips so another
                # valid Animator can NEVER mask this unreadable consumer.
                gpid_raw = 0
                if len(raw) >= 12:
                    e = ">" if sf.big_endian else "<"
                    gf, gp_v = struct.unpack_from(e + "iq", raw, 0)
                    if gf == 0 and gp_v in sf.objects_by_pid and sf.objects_by_pid[gp_v].class_id == CID_GAME_OBJECT:
                        gpid_raw = gp_v
                hit_clips: set[tuple[str, int]] = set()
                if rec.class_id == CID_ANIMATOR:
                    for fid, pid in _scan_raw_pptrs(raw, 0, ctrl_fids_by_file[fk], sf.big_endian):
                        hit_clips.update(ctrl_clips.get((exts[fid], pid), ()))
                for fid, pid in _scan_raw_pptrs(raw, 0, clip_fids_by_file[fk], sf.big_endian):
                    cl = (exts[fid], pid)
                    if cl in audited_clips:
                        hit_clips.add(cl)
                if hit_clips:
                    for cl in hit_clips:
                        tainted_clips[cl].add(f"{cname}(unreadable)")
                        tainted_clip_files[cl].add(fk)
                        if gpid_raw != 0:
                            clip_consumers[cl].add((fk, gpid_raw))
                else:
                    unscannable_roots[fk].add(f"{cname}(unreadable)")
                continue

            gp = obj.get("m_GameObject") or {}
            gpid = int(gp.get("m_PathID", 0)) if int(gp.get("m_FileID", 0)) == 0 else 0
            if gpid == 0:
                continue
            if rec.class_id == CID_ANIMATOR:
                cp = obj.get("m_Controller") or {}
                fid, pid = int(cp.get("m_FileID", 0)), int(cp.get("m_PathID", 0))
                if pid != 0 and 0 <= fid < len(exts):
                    for cl in ctrl_clips.get((exts[fid], pid), ()):
                        clip_consumers[cl].add((fk, gpid))
            elif rec.class_id == CID_ANIMATION:
                cands = []
                p0 = obj.get("m_Animation") or {}
                if p0:
                    cands.append(p0)
                cands.extend(obj.get("m_Animations") or ())
                for cp in cands:
                    fid, pid = int(cp.get("m_FileID", 0)), int(cp.get("m_PathID", 0))
                    if pid != 0 and 0 <= fid < len(exts):
                        cl = (exts[fid], pid)
                        if cl in audited_clips:
                            clip_consumers[cl].add((fk, gpid))

        # PlayableDirector (320): trace timeline MonoBehaviour assets to AnimationClips -> bound scene Animators/GOs.
        timeline_clip_cache: dict[tuple[str, int, frozenset[tuple[str, int]]], set[tuple[str, int]]] = {}

        def clips_from_playable(
            start_fk: str,
            start_pid: int,
            stop_at: frozenset[tuple[str, int]] = frozenset(),
        ) -> set[tuple[str, int]]:
            key0 = (start_fk, start_pid, stop_at)
            if key0 in timeline_clip_cache:
                return timeline_clip_cache[key0]
            found: set[tuple[str, int]] = set()
            seen = {(start_fk, start_pid)} | set(stop_at)
            stack = [(start_fk, start_pid)]
            while stack:
                cfk2, cpid2 = stack.pop()
                ent = files_by_key.get(cfk2)
                if ent is None:
                    continue
                _r, _a, s2, _sc = ent
                r2 = s2.objects_by_pid.get(cpid2)
                if r2 is None or r2.class_id != MONO_BEHAVIOUR_CID:
                    continue
                raw2 = s2.read_object_bytes(r2)
                ex2 = ext_keys_by_file[cfk2]
                for fid, pid in _scan_raw_pptrs(raw2, 28, clip_fids_by_file[cfk2], s2.big_endian):
                    cl = (ex2[fid], pid)
                    if cl in audited_clips:
                        found.add(cl)
                for fid, pid in _scan_raw_pptrs(raw2, 28, mb_fids_by_file[cfk2], s2.big_endian):
                    nxt = (ex2[fid], pid)
                    if nxt not in seen:
                        seen.add(nxt)
                        stack.append(nxt)
            timeline_clip_cache[key0] = found
            return found

        # PlayableDirector (320): bind each m_SceneBindings track key -> its AnimationClips -> its bound target GO.
        for fk, rec in directors:
            _rel, _abs, sf, sch = files_by_key[fk]
            exts = ext_keys_by_file[fk]
            tree = sf.type_tree_for(rec, sch)
            raw = sf.read_object_bytes(rec)
            obj = None
            if tree is not None:
                try:
                    obj = read_object(tree, raw, sf.big_endian)
                except SchemaError:
                    obj = None
            if obj is None:
                # Fail closed on unreadable PlayableDirector.
                gpid_raw = 0
                if len(raw) >= 12:
                    e = ">" if sf.big_endian else "<"
                    gf, gp_v = struct.unpack_from(e + "iq", raw, 0)
                    if gf == 0 and gp_v in sf.objects_by_pid and sf.objects_by_pid[gp_v].class_id == CID_GAME_OBJECT:
                        gpid_raw = gp_v
                hit_clips = set()
                for fid, pid in _scan_raw_pptrs(raw, 0, mb_fids_by_file[fk], sf.big_endian):
                    hit_clips.update(clips_from_playable(exts[fid], pid))
                for fid, pid in _scan_raw_pptrs(raw, 0, clip_fids_by_file[fk], sf.big_endian):
                    cl = (exts[fid], pid)
                    if cl in audited_clips:
                        hit_clips.add(cl)
                if hit_clips:
                    for cl in hit_clips:
                        tainted_clips[cl].add("PlayableDirector(unreadable)")
                        tainted_clip_files[cl].add(fk)
                        if gpid_raw != 0:
                            clip_consumers[cl].add((fk, gpid_raw))
                else:
                    unscannable_roots[fk].add("PlayableDirector(unreadable)")
                continue

            pa = obj.get("m_PlayableAsset") or {}
            pfid, ppid = int(pa.get("m_FileID", 0)), int(pa.get("m_PathID", 0))
            pa_key = (exts[pfid], ppid) if (ppid != 0 and 0 <= pfid < len(exts)) else None
            # Stop track walks from ascending via m_Parent back into the root TimelineAsset (and its sibling tracks).
            stop_set = frozenset((pa_key,)) if pa_key is not None else frozenset()
            bound_clips: set[tuple[str, int]] = set()
            for b in obj.get("m_SceneBindings") or ():
                key_p = b.get("key") or {}
                val_p = b.get("value") or {}
                kfid, kpid = int(key_p.get("m_FileID", 0)), int(key_p.get("m_PathID", 0))
                vfid, vpid = int(val_p.get("m_FileID", 0)), int(val_p.get("m_PathID", 0))
                if kpid == 0 or vpid == 0 or vfid != 0 or kfid < 0 or kfid >= len(exts):
                    continue
                t_clips = clips_from_playable(exts[kfid], kpid, stop_at=stop_set)
                if not t_clips:
                    continue
                target_go = 0
                if vpid in sf.objects_by_pid:
                    vrec = sf.objects_by_pid[vpid]
                    if vrec.class_id == CID_GAME_OBJECT:
                        target_go = vpid
                    else:
                        vraw = sf.read_object_bytes(vrec)
                        if len(vraw) >= 12:
                            e = ">" if sf.big_endian else "<"
                            gf, gp2 = struct.unpack_from(e + "iq", vraw, 0)
                            if gf == 0 and gp2 != 0:
                                target_go = gp2
                if target_go != 0:
                    for cl in t_clips:
                        clip_consumers[cl].add((fk, target_go))
                        bound_clips.add(cl)
            # Any clip in m_PlayableAsset not bound by a specific track falls back to the director's own GameObject.
            if pa_key is not None:
                gp = obj.get("m_GameObject") or {}
                if int(gp.get("m_FileID", 0)) == 0 and int(gp.get("m_PathID", 0)) != 0:
                    dir_go = int(gp["m_PathID"])
                    for cl in clips_from_playable(pa_key[0], pa_key[1]) - bound_clips:
                        clip_consumers[cl].add((fk, dir_go))

        # Lazily build per-file GameObject/Transform hierarchy only for files containing consumer roots.
        hierarchy_cache: dict[str, tuple[dict[int, str], dict[int, int], dict[int, int], dict[int, list[int]]]] = {}

        def get_hierarchy(fk: str):
            if fk not in hierarchy_cache:
                _rel, _abs, sf, sch = files_by_key[fk]
                go_name: dict[int, str] = {}
                go_tr: dict[int, int] = {}
                tr_go: dict[int, int] = {}
                tr_kids: dict[int, list[int]] = {}
                for rec in sf.objects:
                    if rec.class_id == CID_GAME_OBJECT:
                        t = sf.type_tree_for(rec, sch)
                        if t is None:
                            continue
                        try:
                            g = read_object(t, sf.read_object_bytes(rec), sf.big_endian)
                        except SchemaError:
                            continue
                        go_name[rec.path_id] = str(g.get("m_Name", ""))
                    elif rec.class_id in (CID_TRANSFORM, CID_RECT_TRANSFORM):
                        t = sf.type_tree_for(rec, sch)
                        if t is None:
                            continue
                        try:
                            tr = read_object(t, sf.read_object_bytes(rec), sf.big_endian)
                        except SchemaError:
                            continue
                        gp = tr.get("m_GameObject") or {}
                        if int(gp.get("m_FileID", 0)) == 0 and int(gp.get("m_PathID", 0)) != 0:
                            gpid = int(gp["m_PathID"])
                            tr_go[rec.path_id] = gpid
                            go_tr[gpid] = rec.path_id
                        kids = [
                            int(c["m_PathID"])
                            for c in (tr.get("m_Children") or ())
                            if int(c.get("m_FileID", 0)) == 0 and int(c.get("m_PathID", 0)) != 0
                        ]
                        tr_kids[rec.path_id] = kids
                hierarchy_cache[fk] = (go_name, go_tr, tr_go, tr_kids)
            return hierarchy_cache[fk]

        def subtree_by_crc(fk: str, root_go: int) -> dict[int, list[int]]:
            go_name, go_tr, tr_go, tr_kids = get_hierarchy(fk)
            by_crc: dict[int, list[int]] = defaultdict(list)
            stack = [(root_go, "")]
            seen = {root_go}
            while stack:
                cur_go, rel = stack.pop()
                crc = zlib.crc32(rel.encode("utf-8")) & 0xFFFFFFFF
                by_crc[crc].append(cur_go)
                tr_pid = go_tr.get(cur_go)
                if tr_pid is None:
                    continue
                for k_tr in tr_kids.get(tr_pid, ()):
                    k_go = tr_go.get(k_tr)
                    if k_go is not None and k_go not in seen:
                        seen.add(k_go)
                        cname = go_name.get(k_go, "")
                        nrel = f"{rel}/{cname}" if rel else cname
                        stack.append((k_go, nrel))
            return by_crc

        subtree_cache: dict[tuple[str, int], dict[int, list[int]]] = {}

        def get_subtree(cfk2: str, root_go: int) -> dict[int, list[int]]:
            ck = (cfk2, root_go)
            if ck not in subtree_cache:
                subtree_cache[ck] = subtree_by_crc(cfk2, root_go)
            return subtree_cache[ck]

        # Transitive file-external reachability helpers for unscannable animation players/controllers.
        reverse_ext_graph: dict[str, set[str]] = defaultdict(set)
        for src_fk, exts_list in ext_keys_by_file.items():
            for dst_fk in exts_list:
                if dst_fk != src_fk:
                    reverse_ext_graph[dst_fk].add(src_fk)

        def _transitive_externals(start_fk: str) -> set[str]:
            seen = {start_fk}
            dq = deque([start_fk])
            while dq:
                cur = dq.popleft()
                for nxt in ext_keys_by_file.get(cur, ()):
                    if nxt not in seen:
                        seen.add(nxt)
                        dq.append(nxt)
            return seen

        def _transitive_importers(start_fk: str) -> set[str]:
            seen = {start_fk}
            dq = deque([start_fk])
            while dq:
                cur = dq.popleft()
                for nxt in reverse_ext_graph.get(cur, ()):
                    if nxt not in seen:
                        seen.add(nxt)
                        dq.append(nxt)
            return seen

        unscannable_reachable_by_root: dict[str, set[str]] = {}
        for root_fk, reasons in unscannable_roots.items():
            reach = _transitive_externals(root_fk)
            unscannable_reachable_by_root[root_fk] = reach
            for rfk in reach:
                unscannable_anim_files[rfk].update(reasons)

        # First propagate animated Material swaps to all targeted GameObjects (tainting static & animated Sprites).
        go_unsafe_anim_mats: dict[tuple[str, int], set[str]] = defaultdict(set)
        if not cfg.allow_any_shader:
            gos_by_file: dict[str, set[int]] = defaultdict(set)
            for gfk, gpid in go_sr_sprites:
                gos_by_file[gfk].add(gpid)
            for gfk, gpid in go_mb_sprites:
                gos_by_file[gfk].add(gpid)
            for gfk, gpid in go_sr_info:
                gos_by_file[gfk].add(gpid)
            for gfk, gpid in go_has_mb:
                gos_by_file[gfk].add(gpid)

            for clip_key, (_c_sprites, c_unsafe_mats, bindings, is_unreadable) in audited_clips.items():
                if not c_unsafe_mats:
                    continue
                # If any unreadable/truncated player or controller can reach this unsafe-Material clip,
                # conservatively mark ALL GameObjects in the affected player file(s) and their transitive importers.
                affected_player_files: set[str] = set()
                for tfk in tainted_clip_files.get(clip_key, ()):
                    affected_player_files.update(_transitive_importers(tfk))
                for root_fk, reach in unscannable_reachable_by_root.items():
                    if clip_key[0] in reach:
                        affected_player_files.update(_transitive_importers(root_fk))
                for pfk in affected_player_files:
                    for gpid in gos_by_file.get(pfk, ()):
                        go_unsafe_anim_mats[(pfk, gpid)].update(c_unsafe_mats)

                consumers = clip_consumers.get(clip_key)
                if not consumers:
                    continue
                for cfk2, root_go in consumers:
                    by_crc = get_subtree(cfk2, root_go)
                    if is_unreadable or not bindings:
                        target_gos = [tgo for gos in by_crc.values() for tgo in gos]
                    else:
                        target_gos = []
                        for bpath, btype, _bcustom in bindings:
                            if btype in (CID_SPRITE_RENDERER, CID_RENDERER, CID_MESH_RENDERER, MONO_BEHAVIOUR_CID):
                                target_gos.extend(by_crc.get(bpath, ()))
                    for tgo in target_gos:
                        go_unsafe_anim_mats[(cfk2, tgo)].update(c_unsafe_mats)

            for (gfk, gpid), bad_shaders in go_unsafe_anim_mats.items():
                static_sps = go_sr_sprites.get((gfk, gpid), set()) | go_mb_sprites.get((gfk, gpid), set())
                for sp_key in static_sps:
                    no_trim_sprites.add(sp_key)
                    tex_tgt = sprite_to_tex.get(sp_key)
                    if tex_tgt is not None:
                        for sname in bad_shaders:
                            non_sprite_refs[tex_tgt].add(f"AnimationClip.AnimatedMaterial({sname})")

        # Next audit every Sprite-animating clip against all consumers & unreadable-player taints.
        for clip_key, (c_sprites, _c_unsafe_mats, bindings, is_unreadable) in audited_clips.items():
            if not c_sprites or is_unreadable:
                continue
            clip_texs = {sprite_to_tex[sk] for sk in c_sprites if sk in sprite_to_tex}

            # Unconditionally apply unreadable controller/player taints (never masked by another valid player).
            fail_reasons = set(tainted_clips.get(clip_key, ())) | set(unscannable_anim_files.get(clip_key[0], ()))
            if fail_reasons:
                no_trim_sprites.update(c_sprites)
                if not cfg.allow_any_shader:
                    for tk in clip_texs:
                        non_sprite_refs[tk].update(fail_reasons)

            consumers = clip_consumers.get(clip_key)
            if not consumers:
                # Untraceable Sprite-animating clip: fail closed on shaders and forbid FullRect trim.
                no_trim_sprites.update(c_sprites)
                if not cfg.allow_any_shader:
                    for tk in clip_texs:
                        non_sprite_refs[tk].add("AnimationClip(untraceable-consumer)")
                continue

            if not bindings:
                no_trim_sprites.update(c_sprites)
                if not cfg.allow_any_shader:
                    for tk in clip_texs:
                        non_sprite_refs[tk].add("AnimationClip(no-pptr-bindings)")
                continue

            for cfk2, root_go in consumers:
                by_crc = get_subtree(cfk2, root_go)
                for bpath, btype, _bcustom in bindings:
                    if btype not in (CID_SPRITE_RENDERER, MONO_BEHAVIOUR_CID):
                        continue
                    targets = by_crc.get(bpath, ())
                    if not targets:
                        continue
                    for tgo in targets:
                        if not cfg.allow_any_shader:
                            for sname in go_unsafe_anim_mats.get((cfk2, tgo), ()):
                                no_trim_sprites.update(c_sprites)
                                for tk in clip_texs:
                                    non_sprite_refs[tk].add(f"AnimationClip.AnimatedMaterial({sname})")
                        if btype == CID_SPRITE_RENDERER:
                            sr_list = go_sr_info.get((cfk2, tgo), ())
                            if not sr_list:
                                no_trim_sprites.update(c_sprites)
                                if not cfg.allow_any_shader:
                                    for tk in clip_texs:
                                        non_sprite_refs[tk].add("AnimationClip(missing-SpriteRenderer)")
                                continue
                            for mat_keys, draw_mode, readable_ok in sr_list:
                                if draw_mode != 0 or not readable_ok:
                                    no_trim_sprites.update(c_sprites)
                                if not cfg.allow_any_shader:
                                    if not readable_ok:
                                        for tk in clip_texs:
                                            non_sprite_refs[tk].add("AnimationClip.SpriteRenderer(unreadable)")
                                    for mfk, mpid in mat_keys:
                                        sname = resolve_material_shader(mfk, mpid)
                                        if sname is not None and sname not in allowed_shaders:
                                            for tk in clip_texs:
                                                non_sprite_refs[tk].add(f"AnimationClip.Shader({sname})")
                        elif btype == MONO_BEHAVIOUR_CID:
                            no_trim_sprites.update(c_sprites)
                            if (cfk2, tgo) not in go_has_mb:
                                if not cfg.allow_any_shader:
                                    for tk in clip_texs:
                                        non_sprite_refs[tk].add("AnimationClip(missing-MonoBehaviour)")
                                continue
                            if not cfg.allow_any_shader:
                                for mfk, mpid in go_mb_mats.get((cfk2, tgo), ()):
                                    sname = resolve_material_shader(mfk, mpid)
                                    if sname is not None and sname not in allowed_shaders:
                                        for tk in clip_texs:
                                            non_sprite_refs[tk].add(f"AnimationClip.MonoBehaviour.Shader({sname})")

            # Ensure at least one consumer actually resolved EVERY SpriteRenderer and MonoBehaviour binding target.
            for bpath, btype, _bcustom in bindings:
                if btype not in (CID_SPRITE_RENDERER, MONO_BEHAVIOUR_CID):
                    continue
                if btype == MONO_BEHAVIOUR_CID:
                    no_trim_sprites.update(c_sprites)
                matched_any = any(
                    bool(subtree_cache[(cfk2, rgo)].get(bpath)) for cfk2, rgo in consumers
                )
                if not matched_any:
                    no_trim_sprites.update(c_sprites)
                    if not cfg.allow_any_shader:
                        for tk in clip_texs:
                            non_sprite_refs[tk].add("AnimationClip(unresolved-target)")

    return files_by_key, tex_records, sprite_refs, non_sprite_refs, no_trim_sprites


def compact_game_data(
    data_dir: str | Path,
    out_dir: str | Path | None = None,
    schemas_dir: str | Path | None = None,
    config: CompactConfig | None = None,
    dry_run: bool = False,
    verify: bool = False,
) -> dict:
    """Audits, packs, optionally stages, verifies, and atomically publishes compacted sparse Sprite atlases.

    Returns a structured report dictionary.
    """
    t0 = time.time()
    data_dir = Path(data_dir)
    cfg = config or CompactConfig()
    if not dry_run and out_dir is None:
        raise CompactError("--out is required unless --dry-run is set")
    out_path = Path(out_dir) if out_dir is not None else None
    if out_path is not None:
        _check_out_dir_safe(data_dir, out_path)

    # Guard against unsearched asset bundles (same fail-safe discipline as scene_cuts.py).
    for p in data_dir.rglob("*"):
        if p.is_file() and p.suffix in (".bundle", ".unity3d", ".ab"):
            raise CompactError(f"{p}: asset bundles are not audited for texture references")

    file_list = discover_serialized_files(data_dir)
    if not file_list:
        raise CompactError(f"{data_dir}: no Unity serialized files found")

    loader = SchemaLoader(schemas_dir)
    files_by_key, tex_records, sprite_refs, non_sprite_refs, no_trim_sprites = _build_global_audit(
        data_dir, file_list, loader, cfg
    )

    results: list[TextureResult] = []
    modifications_by_file: dict[str, dict[int, bytes]] = defaultdict(dict)
    stream_fhs: dict[str, tuple[Path, object, int]] = {}  # tex_key -> (staged_path, binary fh, cur_offset)
    verify_plans: list[dict] = []
    stage_dir: Path | None = None
    keep_backup = False

    if not dry_run:
        assert out_path is not None
        _validate_out_path_safe(out_path, out_path)
        out_path.mkdir(parents=True, exist_ok=True)
        stage_dir = out_path / f".atlas-compact-stage-{os.getpid()}-{id(cfg)}"
        if stage_dir.exists() or _is_reparse_or_symlink(stage_dir):
            if _is_reparse_or_symlink(stage_dir):
                raise CompactError(f"staging path is a symlink/reparse point: {stage_dir}")
            shutil.rmtree(stage_dir)
        stage_dir.mkdir(parents=True, exist_ok=True)

    try:
        for tex_key, tex_rec in sorted(tex_records, key=lambda x: (x[0], x[1].path_id)):
            rel_name, _abs_path, sf, schema = files_by_key[tex_key]
            tex_tree = sf.type_tree_for(tex_rec, schema)
            if tex_tree is None:
                results.append(TextureResult(rel_name, tex_rec.path_id, "?", 0, 0, "skipped", "no Texture2D schema"))
                continue
            tex_raw = sf.read_object_bytes(tex_rec)
            try:
                tex_obj = read_object(tex_tree, tex_raw, sf.big_endian)
            except SchemaError:
                results.append(TextureResult(rel_name, tex_rec.path_id, "?", 0, 0, "skipped", "unreadable Texture2D"))
                continue
            tname = str(tex_obj.get("m_Name", ""))
            w = int(tex_obj["m_Width"])
            h = int(tex_obj["m_Height"])

            def skip(why: str) -> None:
                results.append(TextureResult(rel_name, tex_rec.path_id, tname, w, h, "skipped", why))

            # 1. Reference & shader audit
            sps = sprite_refs.get((tex_key, tex_rec.path_id), [])
            if not sps:
                skip("no referencing Sprites")
                continue
            bad_refs = non_sprite_refs.get((tex_key, tex_rec.path_id))
            if bad_refs:
                skip("non-Sprite refs: " + ",".join(sorted(bad_refs)))
                continue

            # 2. Writable file & format-22 check across texture and ALL referencing sprites
            involved_files = {tex_key} | {sk for sk, _ in sps}
            if cfg.only_files is not None and not involved_files <= cfg.only_files:
                skip("referencing Sprite outside --files")
                continue
            if any(files_by_key[fk][2].format != 22 or files_by_key[fk][2].big_endian for fk in involved_files):
                skip("non-format22 or big-endian file")
                continue

            # 3. Texture properties (Point-filtered, unmipped, allowlisted format, non-readable unless allowlisted)
            readable = bool(tex_obj.get("m_IsReadable", False))
            if readable and (tex_key, tex_rec.path_id, tname) not in cfg.readable_allowlist:
                skip("m_IsReadable=1 (not in allowlist)")
                continue
            fmt = int(tex_obj["m_TextureFormat"])
            if fmt not in ALLOWED_TEXTURE_FORMATS:
                skip(f"unsupported TextureFormat {fmt}")
                continue
            mip_count = int(tex_obj.get("m_MipCount", 1))
            mips_stripped = int(tex_obj.get("m_MipsStripped", 0))
            img_count = int(tex_obj.get("m_ImageCount", 1))
            tex_dim = int(tex_obj.get("m_TextureDimension", 2))
            if mip_count > 1 or mips_stripped != 0 or img_count != 1 or tex_dim != 2:
                skip(f"unsupported texture shape (mips={mip_count}, stripped={mips_stripped}, imgs={img_count}, dim={tex_dim})")
                continue
            ts = tex_obj.get("m_TextureSettings") or {}
            flt = int(ts.get("m_FilterMode", 0))
            if flt != 0:
                skip(f"m_FilterMode={flt} != Point")
                continue
            if w * h < cfg.min_pixels and max(w, h) <= cfg.max_side:
                skip(f"below min-pixels ({w}x{h})")
                continue

            # 4. Exact round-trip check on Texture2D
            if write_object(tex_tree, tex_obj, sf.big_endian) != tex_raw:
                skip("Texture2D round-trip mismatch")
                continue

            # 5. Decode and validate EVERY referencing Sprite
            geoms: list[SpriteGeom] = []
            sprite_err = None
            for sp_key, sp_rec in sorted(sps, key=lambda x: (x[0], x[1].path_id)):
                _srel, _spath, ssf, sschema = files_by_key[sp_key]
                stree = ssf.type_tree_for(sp_rec, sschema)
                if stree is None:
                    sprite_err = "no Sprite schema"
                    break
                sraw = ssf.read_object_bytes(sp_rec)
                sobj = read_object(stree, sraw, ssf.big_endian)
                if write_object(stree, sobj, ssf.big_endian) != sraw:
                    sprite_err = f"Sprite {sp_rec.path_id} round-trip mismatch"
                    break
                g, err = decode_sprite_geometry(sp_key, sp_rec.path_id, sobj, w, h, ssf.big_endian)
                if err is not None:
                    sprite_err = f"Sprite {sp_rec.path_id}: {err}"
                    break
                assert g is not None
                geoms.append(g)
            if sprite_err is not None:
                skip(sprite_err)
                continue

            # 6. Decode texture pixels
            try:
                src_rgba = decode_texture_rgba(tex_obj, data_dir, sf.unity_version, sf.platform)
            except CompactError as e:
                skip(str(e))
                continue

            # 7. Opt-in FullRect inner alpha == 0 trim (never on Sliced/Tiled/MonoBehaviour-referenced sprites)
            if cfg.trim_fullrect:
                for g in geoms:
                    if (g.file_key, g.path_id) not in no_trim_sprites:
                        _try_trim_fullrect(g, src_rgba, w, h)

            # 8. Build pack items (with optional exact pixel-tile deduplication)
            tile_map: dict[tuple[int, int, bytes], int] = {}
            pack_items: list[PackItem] = []
            geom_to_tile: dict[int, int] = {}
            tile_src_rect: dict[int, tuple[int, int, int, int]] = {}
            for idx, g in enumerate(geoms):
                sw = g.sx1 - g.sx0
                sh = g.sy1 - g.sy0
                if cfg.dedup:
                    tile_bytes = np.ascontiguousarray(src_rgba[g.sy0:g.sy1, g.sx0:g.sx1]).tobytes()
                    tkey = (sw, sh, tile_bytes)
                    if tkey not in tile_map:
                        tid = len(pack_items)
                        tile_map[tkey] = tid
                        pack_items.append(PackItem(tid, sw, sh))
                        tile_src_rect[tid] = (g.sx0, g.sy0, g.sx1, g.sy1)
                    geom_to_tile[idx] = tile_map[tkey]
                else:
                    tid = len(pack_items)
                    pack_items.append(PackItem(tid, sw, sh))
                    tile_src_rect[tid] = (g.sx0, g.sy0, g.sx1, g.sy1)
                    geom_to_tile[idx] = tid

            # 9. Pack rectangles
            packed = pack_rects(pack_items, max_side=cfg.max_side, gutter=cfg.gutter, max_pixels=cfg.max_pixels)
            if packed is None:
                skip(f"cannot pack {len(pack_items)} tiles into <= {cfg.max_side}x{cfg.max_side}")
                continue

            orig_px = w * h
            new_px = packed.width * packed.height
            savings = 1.0 - (new_px / orig_px)
            oversized_fixed = (max(w, h) > cfg.max_side) and (max(packed.width, packed.height) <= cfg.max_side)
            if not oversized_fixed and savings < cfg.min_savings:
                skip(f"savings {savings*100:.1f}% < {cfg.min_savings*100:.1f}% ({w}x{h} -> {packed.width}x{packed.height})")
                continue

            # 10. Blit compacted atlas
            atlas = np.zeros((packed.height, packed.width, 4), dtype=np.uint8)
            for tid, (dx0, dy0) in packed.positions.items():
                sx0, sy0, sx1, sy1 = tile_src_rect[tid]
                atlas[dy0:dy0 + (sy1 - sy0), dx0:dx0 + (sx1 - sx0)] = src_rgba[sy0:sy1, sx0:sx1]

            n_colors = count_unique_colors(atlas)
            orig_pal = estimate_paletted_bytes(w, h, count_unique_colors(src_rgba))
            new_pal = estimate_paletted_bytes(packed.width, packed.height, n_colors)

            trimmed_cnt = sum(1 for g in geoms if g.trimmed)
            results.append(
                TextureResult(
                    file=rel_name,
                    path_id=tex_rec.path_id,
                    name=tname,
                    orig_w=w,
                    orig_h=h,
                    status="compacted",
                    new_w=packed.width,
                    new_h=packed.height,
                    sprites=len(geoms),
                    unique_tiles=len(pack_items),
                    trimmed_sprites=trimmed_cnt,
                    unique_colors=n_colors,
                    orig_paletted_bytes=orig_pal,
                    new_paletted_bytes=new_pal,
                    storage=cfg.storage,
                )
            )

            if dry_run:
                continue

            # 11. Rewrite Texture2D & all referencing Sprites (staged into stage_dir)
            atlas_bytes = atlas.tobytes()
            tex_obj["m_Width"] = int(packed.width)
            tex_obj["m_Height"] = int(packed.height)
            tex_obj["m_TextureFormat"] = TF_RGBA32
            tex_obj["m_CompleteImageSize"] = len(atlas_bytes)
            tex_obj["m_MipCount"] = 1
            tex_obj["m_MipsStripped"] = 0
            if cfg.storage == "stream":
                assert stage_dir is not None
                stream_name = f"{rel_name.replace('/', '_')}.compact.resS"
                if tex_key not in stream_fhs:
                    spath = stage_dir / stream_name
                    stream_fhs[tex_key] = (spath, open(spath, "wb"), 0)
                spath, sfh, cur_off = stream_fhs[tex_key]
                rem = cur_off & 15
                if rem:
                    pad_n = 16 - rem
                    sfh.write(b"\0" * pad_n)
                    cur_off += pad_n
                soff = cur_off
                sfh.write(atlas_bytes)
                stream_fhs[tex_key] = (spath, sfh, cur_off + len(atlas_bytes))
                tex_obj["image data"] = b""
                tex_obj["m_StreamData"] = {"offset": soff, "size": len(atlas_bytes), "path": stream_name}
            elif cfg.storage == "inline":
                tex_obj["image data"] = atlas_bytes
                tex_obj["m_StreamData"] = {"offset": 0, "size": 0, "path": ""}
            else:
                raise CompactError(f"unknown storage mode {cfg.storage!r}")

            modifications_by_file[tex_key][tex_rec.path_id] = write_object(tex_tree, tex_obj, sf.big_endian)

            sprite_verify_list = []
            for idx, g in enumerate(geoms):
                dx0, dy0 = packed.positions[geom_to_tile[idx]]
                _srel, _spath, ssf, sschema = files_by_key[g.file_key]
                srec = ssf.objects_by_pid[g.path_id]
                stree = ssf.type_tree_for(srec, sschema)
                assert stree is not None
                if verify:
                    sprite_verify_list.append({
                        "file_key": g.file_key,
                        "path_id": g.path_id,
                        "name": g.name,
                        "orig_positions": list(g.positions),
                        "orig_uvs": list(g.uvs),
                        "orig_uvx": g.orig_uvx,
                        "orig_tr_x": g.orig_tr_x,
                        "orig_tr_y": g.orig_tr_y,
                        "orig_tr_w": g.orig_tr_w,
                        "orig_tr_h": g.orig_tr_h,
                        "orig_tro_x": g.orig_tro_x,
                        "orig_tro_y": g.orig_tro_y,
                        "sx0": g.sx0,
                        "sy0": g.sy0,
                        "sx1": g.sx1,
                        "sy1": g.sy1,
                        "orig_sx0": g.orig_sx0,
                        "orig_sy0": g.orig_sy0,
                        "orig_sx1": g.orig_sx1,
                        "orig_sy1": g.orig_sy1,
                        "dx0": dx0,
                        "dy0": dy0,
                        "trimmed": g.trimmed,
                    })
                _rewrite_sprite_dict(g, dx0, dy0, w, h, packed.width, packed.height, ssf.big_endian)
                modifications_by_file[g.file_key][g.path_id] = write_object(stree, g.obj, ssf.big_endian)

            if verify:
                verify_plans.append({
                    "tex_key": tex_key,
                    "tex_pid": tex_rec.path_id,
                    "tex_name": tname,
                    "orig_w": w,
                    "orig_h": h,
                    "new_w": packed.width,
                    "new_h": packed.height,
                    "sprites": sprite_verify_list,
                })

        written_files: list[dict] = []
        if not dry_run:
            assert out_path is not None and stage_dir is not None
            staged_streams: list[tuple[Path, Path]] = []
            staged_assets: list[tuple[Path, Path]] = []
            for fk, mods in sorted(modifications_by_file.items()):
                rel_name, abs_path, sf, _schema = files_by_key[fk]
                dst_final = out_path / rel_name
                _validate_out_path_safe(out_path, dst_final, expect_file=True)
                new_bytes = sf.rewrite(mods)
                staged_dst = stage_dir / rel_name
                staged_dst.parent.mkdir(parents=True, exist_ok=True)
                staged_dst.write_bytes(new_bytes)
                staged_assets.append((staged_dst, dst_final))
                written_files.append({
                    "name": rel_name,
                    "orig_size": abs_path.stat().st_size,
                    "new_size": len(new_bytes),
                    "sha256": hashlib.sha256(new_bytes).hexdigest(),
                    "modified_objects": len(mods),
                })
            for fk, (spath, sfh, size) in sorted(stream_fhs.items()):
                sfh.close()
                dst_final = out_path / spath.name
                _validate_out_path_safe(out_path, dst_final, expect_file=True)
                h_sha = hashlib.sha256()
                with open(spath, "rb") as rf:
                    for chunk in iter(lambda: rf.read(1 << 20), b""):
                        h_sha.update(chunk)
                staged_streams.append((spath, dst_final))
                written_files.append({
                    "name": spath.name,
                    "orig_size": 0,
                    "new_size": size,
                    "sha256": h_sha.hexdigest(),
                    "modified_objects": 0,
                })
            stream_fhs.clear()

            # Verify staged files BEFORE publishing into final out_path!
            if verify:
                _verify_written(data_dir, stage_dir, files_by_key, modifications_by_file, verify_plans, loader)

            # Transactionally publish .compact.resS streams BEFORE .assets files, with full backup & rollback on error.
            try:
                _publish_staged_files(out_path, stage_dir, staged_streams + staged_assets)
            except PublishRollbackError:
                keep_backup = True
                raise

    finally:
        for _spath, sfh, _size in stream_fhs.values():
            try:
                sfh.close()
            except OSError:
                pass
        for _rel, _abs, sf, _sch in files_by_key.values():
            sf.close()
        if stage_dir is not None and stage_dir.exists() and not keep_backup:
            shutil.rmtree(stage_dir, ignore_errors=True)

    compacted = [r for r in results if r.status == "compacted"]
    skipped = [r for r in results if r.status == "skipped"]

    def _bucket_reason(reason: str) -> str:
        if reason.startswith("below min-pixels"):
            return "below min-pixels"
        if reason.startswith("savings "):
            return "below min-savings"
        if reason.startswith("unsupported texture shape"):
            return "unsupported texture shape"
        if reason.startswith("cannot pack "):
            return "cannot pack within max-side"
        return reason

    reason_counts = Counter(_bucket_reason(r.reason) for r in skipped)
    total_orig_px = sum(r.orig_w * r.orig_h for r in compacted)
    total_new_px = sum(r.new_w * r.new_h for r in compacted)

    report = {
        "format": FORMAT,
        "data_dir": str(data_dir),
        "dry_run": dry_run,
        "verified": bool(verify and not dry_run),
        "seconds": round(time.time() - t0, 2),
        "summary": {
            "textures_total": len(results),
            "textures_compacted": len(compacted),
            "textures_skipped": len(skipped),
            "sprites_rewritten": sum(r.sprites for r in compacted),
            "sprites_trimmed": sum(r.trimmed_sprites for r in compacted),
            "orig_pixels": total_orig_px,
            "new_pixels": total_new_px,
            "pixel_savings_pct": round(100.0 * (1.0 - total_new_px / total_orig_px), 2) if total_orig_px else 0.0,
            "skip_reasons": dict(sorted(reason_counts.items())),
        },
        "compacted": [r.__dict__ for r in compacted],
        "written_files": written_files,
    }
    return report


def _publish_staged_files(out_path: Path, stage_dir: Path, staged_to_final: list[tuple[Path, Path]]) -> None:
    """Publishes staged files into `out_path` transactionally with symlink/junction/dir checks and full rollback."""
    if not staged_to_final:
        return
    for _src, dst in staged_to_final:
        _validate_out_path_safe(out_path, dst, expect_file=True)

    backup_dir = stage_dir / ".rollback-backup"
    backup_dir.mkdir(parents=True, exist_ok=True)
    backed_up: list[tuple[Path, Path]] = []
    newly_created: list[Path] = []
    try:
        for i, (src_staged, dst_final) in enumerate(staged_to_final):
            dst_final.parent.mkdir(parents=True, exist_ok=True)
            _validate_out_path_safe(out_path, dst_final, expect_file=True)
            if _is_reparse_or_symlink(dst_final):
                raise CompactError(f"refusing to overwrite symlink/reparse point: {dst_final}")
            if dst_final.exists():
                bkp = backup_dir / f"{i}_{dst_final.name}"
                os.replace(dst_final, bkp)
                backed_up.append((dst_final, bkp))
            else:
                newly_created.append(dst_final)
            os.replace(src_staged, dst_final)
    except Exception as exc:
        # Roll back in reverse order: unlink newly created destinations and restore every backed-up destination.
        rollback_errors: list[str] = []
        for dst_final in reversed(newly_created):
            try:
                if dst_final.exists():
                    dst_final.unlink()
            except OSError as re:
                rollback_errors.append(f"unlink {dst_final}: {re}")
        for dst_final, bkp in reversed(backed_up):
            try:
                if bkp.exists():
                    os.replace(bkp, dst_final)
            except OSError as re:
                rollback_errors.append(f"restore {bkp} -> {dst_final}: {re}")
        if rollback_errors:
            raise PublishRollbackError(
                f"publish failed ({exc}) and rollback failed ({'; '.join(rollback_errors)}); "
                f"preserved backup at {backup_dir}",
                backup_dir=backup_dir,
            ) from exc
        raise


def _f32(val: float) -> float:
    return struct.unpack("<f", struct.pack("<f", float(val)))[0]


def _require_finite(val: float, label: str) -> float:
    f = float(val)
    if not math.isfinite(f):
        raise CompactError(f"verify {label}: non-finite float {f!r}")
    return f


def _verify_written(
    data_dir: Path,
    out_dir: Path,
    orig_files: dict[str, tuple[str, Path, SerializedFile, Schema]],
    modifications_by_file: dict[str, dict[int, bytes]],
    verify_plans: list[dict],
    loader: SchemaLoader,
) -> None:
    """Reads every staged/written file back from disk and proves 0-diff pixel, geometry, offset, and untouched-object integrity."""
    reopened: dict[str, tuple[SerializedFile, Schema]] = {}
    try:
        # 1. Verify every modified SerializedFile structure & every untouched object byte-for-byte.
        for fk, mods in sorted(modifications_by_file.items()):
            rel_name, orig_abs, orig_sf, _orig_schema = orig_files[fk]
            new_path = out_dir / rel_name
            new_sf = SerializedFile.open(new_path, schema_loader=loader)
            new_schema = loader.get(new_sf.unity_version)
            reopened[fk] = (new_sf, new_schema)
            if [o.path_id for o in new_sf.objects] != [o.path_id for o in orig_sf.objects]:
                raise CompactError(f"verify {rel_name}: object table path_ids differ")
            orig_bytes = orig_abs.read_bytes()
            new_bytes = new_path.read_bytes()
            for o_orig, o_new in zip(orig_sf.objects, new_sf.objects):
                if o_orig.type_index != o_new.type_index or o_orig.class_id != o_new.class_id:
                    raise CompactError(f"verify {rel_name} {o_orig.path_id}: type differs")
                if o_orig.path_id not in mods:
                    if orig_bytes[o_orig.byte_start:o_orig.byte_start + o_orig.byte_size] != new_bytes[
                        o_new.byte_start:o_new.byte_start + o_new.byte_size
                    ]:
                        raise CompactError(f"verify {rel_name} {o_orig.path_id}: untouched object bytes differ")

        # 2. Verify every compacted Texture2D and every rewritten Sprite renders pixel-for-pixel identically.
        for plan in verify_plans:
            tk = plan["tex_key"]
            tpid = plan["tex_pid"]
            tname = plan["tex_name"]
            orig_w, orig_h = plan["orig_w"], plan["orig_h"]
            new_w, new_h = plan["new_w"], plan["new_h"]

            _orel, _oabs, orig_sf, orig_schema = orig_files[tk]
            otrec = orig_sf.objects_by_pid[tpid]
            ottree = orig_sf.type_tree_for(otrec, orig_schema)
            assert ottree is not None
            orig_tex_obj = read_object(ottree, orig_sf.read_object_bytes(otrec), orig_sf.big_endian)
            orig_rgba = decode_texture_rgba(orig_tex_obj, data_dir, orig_sf.unity_version, orig_sf.platform)

            new_sf, new_schema = reopened[tk]
            trec = new_sf.objects_by_pid[tpid]
            ttree = new_sf.type_tree_for(trec, new_schema)
            assert ttree is not None
            tex_obj = read_object(ttree, new_sf.read_object_bytes(trec), new_sf.big_endian)
            if tex_obj["m_Width"] != new_w or tex_obj["m_Height"] != new_h:
                raise CompactError(f"verify {tname}: dimensions {tex_obj['m_Width']}x{tex_obj['m_Height']} != {new_w}x{new_h}")
            new_rgba = decode_texture_rgba(tex_obj, out_dir, new_sf.unity_version, new_sf.platform)

            for sv in plan["sprites"]:
                sf_sp, sch_sp = reopened[sv["file_key"]]
                srec = sf_sp.objects_by_pid[sv["path_id"]]
                stree = sf_sp.type_tree_for(srec, sch_sp)
                assert stree is not None
                sobj = read_object(stree, sf_sp.read_object_bytes(srec), sf_sp.big_endian)
                g_new, err = decode_sprite_geometry(sv["file_key"], sv["path_id"], sobj, new_w, new_h, sf_sp.big_endian)
                if err is not None or g_new is None:
                    raise CompactError(f"verify {tname} Sprite {sv['path_id']}: {err}")

                sx0, sy0, sx1, sy1 = sv["sx0"], sv["sy0"], sv["sx1"], sv["sy1"]
                dx0, dy0 = sv["dx0"], sv["dy0"]
                shift_x, shift_y = dx0 - sx0, dy0 - sy0

                # Exact 0-diff comparison on every texel inside the sprite's source vs compacted rectangle.
                orig_patch = orig_rgba[sy0:sy1, sx0:sx1]
                new_patch = new_rgba[dy0:dy0 + (sy1 - sy0), dx0:dx0 + (sx1 - sx0)]
                if orig_patch.shape != new_patch.shape or not np.array_equal(orig_patch, new_patch):
                    raise CompactError(f"verify {tname} Sprite {sv['path_id']} ({sv['name']}): pixel mismatch!")

                # Verify finite floats across downscaleMultiplier, textureRect, textureRectOffset, uvTransform, vertices, and UVs.
                sp_label = f"{tname} Sprite {sv['path_id']}"
                downscale = _require_finite(sobj["m_RD"].get("downscaleMultiplier", 1.0), f"{sp_label} downscaleMultiplier")
                if downscale <= 0.0 or abs(downscale - 1.0) > 1e-5:
                    raise CompactError(f"verify {sp_label}: downscaleMultiplier={downscale} != 1.0")
                new_tr = sobj["m_RD"]["textureRect"]
                got_tr_x = _require_finite(new_tr["x"], f"{sp_label} textureRect.x")
                got_tr_y = _require_finite(new_tr["y"], f"{sp_label} textureRect.y")
                got_tr_w = _require_finite(new_tr["width"], f"{sp_label} textureRect.width")
                got_tr_h = _require_finite(new_tr["height"], f"{sp_label} textureRect.height")
                orig_tr_x = _require_finite(sv["orig_tr_x"], f"{sp_label} orig textureRect.x")
                orig_tr_y = _require_finite(sv["orig_tr_y"], f"{sp_label} orig textureRect.y")
                orig_tr_w = _require_finite(sv["orig_tr_w"], f"{sp_label} orig textureRect.width")
                orig_tr_h = _require_finite(sv["orig_tr_h"], f"{sp_label} orig textureRect.height")
                if sv["trimmed"]:
                    exp_tr = (_f32(dx0), _f32(dy0), _f32(sx1 - sx0), _f32(sy1 - sy0))
                else:
                    exp_tr = (_f32(orig_tr_x + shift_x), _f32(orig_tr_y + shift_y), _f32(orig_tr_w), _f32(orig_tr_h))
                if (_f32(got_tr_x), _f32(got_tr_y), _f32(got_tr_w), _f32(got_tr_h)) != exp_tr:
                    raise CompactError(
                        f"verify {sp_label}: textureRect ({got_tr_x},{got_tr_y},{got_tr_w},{got_tr_h}) "
                        f"!= expected float32 {exp_tr}"
                    )
                new_uvx = sobj["m_RD"]["uvTransform"]
                for k_uvx in ("x", "y", "z", "w"):
                    _require_finite(new_uvx[k_uvx], f"{sp_label} uvTransform.{k_uvx}")

                # Verify exact IEEE-754 float32 textureRectOffset preservation/update independent of uvTransform.
                new_tro = sobj["m_RD"]["textureRectOffset"]
                got_tro_x = _require_finite(new_tro["x"], f"{sp_label} textureRectOffset.x")
                got_tro_y = _require_finite(new_tro["y"], f"{sp_label} textureRectOffset.y")
                orig_tro_x = _require_finite(sv["orig_tro_x"], f"{sp_label} orig textureRectOffset.x")
                orig_tro_y = _require_finite(sv["orig_tro_y"], f"{sp_label} orig textureRectOffset.y")
                if sv["trimmed"]:
                    exp_tro_x = _f32(orig_tro_x + (float(sx0) - orig_tr_x))
                    exp_tro_y = _f32(orig_tro_y + (float(sy0) - orig_tr_y))
                else:
                    exp_tro_x = _f32(orig_tro_x)
                    exp_tro_y = _f32(orig_tro_y)
                if _f32(got_tro_x) != exp_tro_x or _f32(got_tro_y) != exp_tro_y:
                    raise CompactError(
                        f"verify {sp_label}: textureRectOffset ({got_tro_x},{got_tro_y}) "
                        f"!= expected float32 ({exp_tro_x},{exp_tro_y})"
                    )

                for px, py, pz in g_new.positions:
                    _require_finite(px, f"{sp_label} pos.x")
                    _require_finite(py, f"{sp_label} pos.y")
                    _require_finite(pz, f"{sp_label} pos.z")
                for un, vn in g_new.uvs:
                    _require_finite(un, f"{sp_label} uv.x")
                    _require_finite(vn, f"{sp_label} uv.y")

                # Verify vertex positions & UVs independently against original world-space geometry.
                if not sv["trimmed"]:
                    if g_new.positions != sv["orig_positions"]:
                        raise CompactError(f"verify {sp_label}: vertex positions changed")
                    for (uo, vo), (un, vn) in zip(sv["orig_uvs"], g_new.uvs):
                        if abs(un * new_w - (uo * orig_w + shift_x)) > 1e-3 or abs(vn * new_h - (vo * orig_h + shift_y)) > 1e-3:
                            raise CompactError(f"verify {sp_label}: vertex UV drift")
                else:
                    # Verify every trimmed-away pixel in the original rect had alpha == 0.
                    osx0, osy0, osx1, osy1 = sv["orig_sx0"], sv["orig_sy0"], sv["orig_sx1"], sv["orig_sy1"]
                    alpha_orig = orig_rgba[osy0:osy1, osx0:osx1, 3].copy()
                    alpha_orig[sy0 - osy0:sy1 - osy0, sx0 - osx0:sx1 - osx0] = 0
                    if (alpha_orig != 0).any():
                        raise CompactError(f"verify {sp_label}: trimmed non-transparent pixel!")

                    # Independently compute expected world-space quad vertex positions from original geometry!
                    exp_pos = _expected_trimmed_positions(sv["orig_positions"], sv["orig_uvx"], sx0, sy0, sx1, sy1)
                    if len(g_new.positions) != len(exp_pos):
                        raise CompactError(f"verify {sp_label}: trimmed vertex count changed")
                    ux_s, ux_o, uy_s, uy_o = sv["orig_uvx"]
                    for (px, py, pz), (ex, ey, ez), (un, vn) in zip(g_new.positions, exp_pos, g_new.uvs):
                        if abs(px - ex) > 1e-4 or abs(py - ey) > 1e-4 or abs(pz - ez) > 1e-4:
                            raise CompactError(
                                f"verify {sp_label}: trimmed vertex ({px},{py},{pz}) != expected ({ex},{ey},{ez})"
                            )
                        exp_tx = ex * ux_s + ux_o + shift_x
                        exp_ty = ey * uy_s + uy_o + shift_y
                        if abs(un * new_w - exp_tx) > 1e-3 or abs(vn * new_h - exp_ty) > 1e-3:
                            raise CompactError(f"verify {sp_label}: trimmed vertex UV drift")
    finally:
        for sf, _ in reopened.values():
            sf.close()


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("data_dir", type=Path, help="Unity <Game>_Data folder (read-only)")
    ap.add_argument("--out", type=Path, help="Output folder for rewritten serialized files (and .compact.resS)")
    ap.add_argument("--schemas", type=Path, default=None, help="Directory holding Radical RTTS <version>.bin schemas")
    ap.add_argument("--min-savings", type=float, default=0.15, help="Minimum fractional area savings (default 0.15)")
    ap.add_argument("--min-pixels", type=int, default=65536, help="Skip textures below this pixel count (default 65536)")
    ap.add_argument("--max-side", type=int, default=4096, help="Maximum compacted texture side (default 4096)")
    ap.add_argument("--max-pixels", type=int, default=0, help="Optional maximum compacted pixel count (0 = unlimited)")
    ap.add_argument("--gutter", type=int, default=1, help="Transparent gutter between packed sprites in px (default 1)")
    ap.add_argument("--storage", choices=("stream", "inline"), default="stream", help="Storage for compacted RGBA32 texels")
    ap.add_argument("--readable-allowlist", type=Path, default=None, help="Optional JSON allowlist for m_IsReadable textures")
    ap.add_argument("--trim-fullrect", dest="trim_fullrect", action="store_true", default=False,
                    help="Opt-in: trim empty alpha==0 borders on simple 4-vertex FullRect quads (changes Sprite.bounds)")
    ap.add_argument("--no-trim-fullrect", dest="trim_fullrect", action="store_false",
                    help="Disable FullRect alpha==0 border trimming (default)")
    ap.add_argument("--dedup", dest="dedup", action="store_true", default=True,
                    help="Deduplicate bit-identical sprite tiles within an atlas (default: on)")
    ap.add_argument("--no-dedup", dest="dedup", action="store_false", help="Disable identical tile deduplication")
    ap.add_argument("--allow-resource-container", action="store_true",
                    help="Allow textures listed in ResourceManager.m_Container")
    ap.add_argument("--safe-shader", action="append", default=[],
                    help="Additional UV-invariant Shader name allowed on SpriteRenderers (repeatable or comma-separated)")
    ap.add_argument("--allow-any-shader", action="store_true",
                    help="Skip SpriteRenderer/MonoBehaviour/AnimationClip Shader UV-invariance check")
    ap.add_argument("--files", help="Comma-separated list of writable serialized files (default: all)")
    ap.add_argument("--dry-run", action="store_true", help="Audit and plan compaction without writing files")
    ap.add_argument("--verify", action="store_true", help="Verify staged output before atomic publication")
    ap.add_argument("--report", type=Path, default=None, help="Write JSON report to this path")
    a = ap.parse_args(argv)

    cfg = CompactConfig(
        min_savings=a.min_savings,
        min_pixels=a.min_pixels,
        max_side=a.max_side,
        max_pixels=a.max_pixels,
        gutter=a.gutter,
        storage=a.storage,
        trim_fullrect=a.trim_fullrect,
        dedup=a.dedup,
        allow_resource_container=a.allow_resource_container,
        allow_any_shader=a.allow_any_shader,
        safe_shaders={s.strip() for item in a.safe_shader for s in item.split(",") if s.strip()},
        readable_allowlist=load_readable_allowlist(a.readable_allowlist) if a.readable_allowlist else set(),
        only_files={x.strip().lower() for x in a.files.split(",") if x.strip()} if a.files else None,
    )

    try:
        report = compact_game_data(
            a.data_dir,
            out_dir=a.out,
            schemas_dir=a.schemas,
            config=cfg,
            dry_run=a.dry_run,
            verify=a.verify,
        )
    except (CompactError, SerializedFileError, SchemaError) as e:
        print(f"atlas-compact: ERROR: {e}", file=sys.stderr)
        return 1

    if a.report is not None:
        a.report.parent.mkdir(parents=True, exist_ok=True)
        a.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    elif not a.dry_run and a.out is not None:
        (a.out / "atlas-compact.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    s = report["summary"]
    print(
        f"atlas-compact: {s['textures_compacted']}/{s['textures_total']} textures compacted, "
        f"{s['sprites_rewritten']} sprites rewritten ({s['sprites_trimmed']} fullrect-trimmed), "
        f"{s['orig_pixels']/1e6:.2f}M -> {s['new_pixels']/1e6:.2f}M px (-{s['pixel_savings_pct']:.1f}%), "
        f"verified={report['verified']}, {report['seconds']:.1f}s",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
