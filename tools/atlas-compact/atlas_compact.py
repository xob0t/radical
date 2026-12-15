"""Generic build-time tight sprite-atlas compactor for Unity games (Format 22 serialized files).

Re-packs eligible sparse Sprite sheets into compact NPOT textures (<= max_side x max_side) and rewrites the
serialized Texture2D and referencing Sprite records so the game renders pixel-for-pixel identically with zero engine
runtime changes.

    python -I -B tools/atlas-compact/atlas_compact.py <Game_Data> --out <dir> [--schemas <work/typetrees>]
        [--dry-run] [--verify] [--min-savings 0.15] [--min-pixels 65536] [--max-side 4096] [--max-pixels 0]
        [--gutter 1] [--filter point|any] [--storage stream|inline] [--readable-allowlist <json>]
        [--safe-shader <name>] [--allow-any-shader] [--trim-fullrect | --no-trim-fullrect]
        [--dedup | --no-dedup] [--report <json>]

Strict fail-safe eligibility rules (every check must pass for a Texture2D to be compacted):
1. Across ALL serialized files in <Game_Data>, every incoming PPtr to the Texture2D is from a Sprite's
   m_RD.texture (excluding Unity's preload tables: PreloadData and ResourceManager.m_DependentAssets). Any
   Material, MonoBehaviour (e.g. RawImage), ParticleSystem, SpriteAtlas, AnimationClip, Light, ResourceManager
   m_Container, or Sprite secondary/alpha texture reference rejects the Texture2D.
2. Every SpriteRenderer referencing a Sprite of the Texture2D must use a standard UV-invariant built-in Unity
   sprite/UI shader (or a shader explicitly approved via --safe-shader), preventing UV-space distortion/sway/blur
   shaders from breaking when atlas dimensions change.
3. m_IsReadable == 0, unless explicitly approved in --readable-allowlist.
4. Single-image unmipped 2D texture (m_MipCount <= 1, m_MipsStripped == 0, m_ImageCount == 1, m_TextureDimension == 2).
5. Filter mode matches --filter (default: Point / m_FilterMode == 0).
6. All referencing Sprites live in writable Format-22 files, have no alphaTexture / secondaryTextures /
   SpriteAtlas binding / packing rotation / non-1.0 downscaleMultiplier, pass bit-exact TypeTree round-trip, and
   have valid decodable mesh/UV coordinates inside the texture bounds.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
import sys
import time
from collections import Counter, defaultdict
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
    write_object,
)
from serialized_file import MONO_BEHAVIOUR_CID, ObjectRecord, SerializedFile, SerializedFileError

FORMAT = 1

CID_MATERIAL = 21
CID_TEXTURE2D = 28
CID_SHADER = 48
CID_RESOURCE_MANAGER = 147
CID_PRELOAD_DATA = 150
CID_SPRITE_RENDERER = 212
CID_SPRITE = 213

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

TF_ALPHA8 = 1
TF_RGB24 = 3
TF_RGBA32 = 4
TF_ARGB32 = 5
TF_RGBA4444 = 13
TF_BGRA32 = 14
TF_R8 = 63

SKIP_SUFFIXES = (".resS", ".resource", ".dll", ".json", ".txt", ".config", ".info", ".bank", ".mp4", ".bytes")


class CompactError(Exception):
    pass


@dataclass
class CompactConfig:
    min_savings: float = 0.15
    min_pixels: int = 65536
    max_side: int = 4096
    max_pixels: int = 0  # 0 = no extra pixel cap beyond max_side x max_side
    gutter: int = 1
    filter_mode: str = "point"  # "point" or "any"
    storage: str = "stream"  # "stream" or "inline"
    trim_fullrect: bool = True
    dedup: bool = True
    allow_resource_container: bool = False
    allow_any_shader: bool = False
    safe_shaders: set[str] = field(default_factory=set)
    readable_allowlist: set[tuple[str, int, str]] = field(default_factory=set)  # (file_lower, path_id, name)
    only_files: set[str] | None = None  # optional lower-case file names restricting writable files


def discover_serialized_files(data_dir: Path) -> list[tuple[str, Path]]:
    """Returns deterministic list of (rel_name, abs_path) for serialized files in data_dir."""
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
    """Normalizes a Unity SerializedFile external path to match discover_serialized_files keys (lower-case)."""
    s = ext.replace("\\", "/")
    low = s.lower()
    if low.startswith("library/"):
        return "resources/" + low[8:]
    if low.startswith("resources/"):
        return "resources/" + low[10:]
    if low.startswith("archive:/"):
        return s.rsplit("/", 1)[-1].lower()
    return low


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


def _scan_raw_pptrs(raw: bytes, start: int, ids_by_fid: dict[int, np.ndarray]) -> set[tuple[int, int]]:
    """Conservative 4-byte-aligned (file_id, path_id) PPtr scan for MonoBehaviour / untyped objects."""
    end = start + ((len(raw) - start) // 4) * 4
    if end - start < 12:
        return set()
    a = np.frombuffer(raw, dtype="<i4", count=(end - start) // 4, offset=start)
    fids = a[:-2]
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
    """Reads a slice from a Unity .resS stream file under data_dir."""
    rel = stream_path.replace("\\", "/")
    if rel.lower().startswith("archive:/"):
        rel = rel.rsplit("/", 1)[-1]
    p = data_dir / rel
    if not p.is_file():
        p = data_dir / Path(rel).name
    if not p.is_file():
        raise CompactError(f"missing stream file {stream_path!r} in {data_dir}")
    with open(p, "rb") as f:
        f.seek(offset)
        buf = f.read(size)
    if len(buf) != size:
        raise CompactError(f"short stream read from {p} ({offset}+{size}, got {len(buf)})")
    return buf


def decode_texture_rgba(tex_obj: dict, data_dir: Path, unity_version: str, platform: int) -> np.ndarray:
    """Decodes a Texture2D dict into a contiguous (H, W, 4) uint8 RGBA array in Unity bottom-up row order."""
    w = int(tex_obj["m_Width"])
    h = int(tex_obj["m_Height"])
    fmt = int(tex_obj["m_TextureFormat"])
    if w <= 0 or h <= 0:
        raise CompactError(f"invalid texture dimensions {w}x{h}")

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
    if fmt == TF_ALPHA8:
        need = w * h
        if len(raw) < need:
            raise CompactError(f"Alpha8 truncated: {len(raw)} < {need}")
        out = np.full((h, w, 4), 255, dtype=np.uint8)
        out[..., 3] = np.frombuffer(raw, dtype=np.uint8, count=need).reshape(h, w)
        return out
    if fmt == TF_R8:
        need = w * h
        if len(raw) < need:
            raise CompactError(f"R8 truncated: {len(raw)} < {need}")
        out = np.zeros((h, w, 4), dtype=np.uint8)
        out[..., 0] = np.frombuffer(raw, dtype=np.uint8, count=need).reshape(h, w)
        out[..., 3] = 255
        return out
    if fmt == TF_RGBA4444:
        need = w * h * 2
        if len(raw) < need:
            raise CompactError(f"RGBA4444 truncated: {len(raw)} < {need}")
        v = np.frombuffer(raw, dtype="<u2", count=w * h).reshape(h, w)
        out = np.empty((h, w, 4), dtype=np.uint8)
        out[..., 0] = ((v >> 12) & 0xF) * 17
        out[..., 1] = ((v >> 8) & 0xF) * 17
        out[..., 2] = ((v >> 4) & 0xF) * 17
        out[..., 3] = (v & 0xF) * 17
        return out

    # Fallback to UnityPy's compressed texture decoder (DXT1/DXT5/BC7/ETC2/ASTC/Crunch).
    try:
        from UnityPy.enums import BuildTarget, TextureFormat
        from UnityPy.export.Texture2DConverter import parse_image_data

        parts = tuple(int(x) for x in unity_version.split(".")[:2]) if unity_version else (6000, 0)
        img = parse_image_data(raw, w, h, TextureFormat(fmt), parts, BuildTarget(platform), flip=False)
        return np.ascontiguousarray(np.asarray(img.convert("RGBA"), dtype=np.uint8))
    except Exception as e:  # noqa: BLE001
        raise CompactError(f"cannot decode TextureFormat {fmt}: {e}") from e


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
    if abs(downscale - 1.0) > 1e-5:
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
            # Check if UV stream has any non-zero coordinate.
            if cuv[2] == 0:
                for i in range(vcount):
                    u, v = struct.unpack_from(endian + "2f", vdata, uv_stream_off + i * uv_stride + uv_ch_off)
                    if u != 0.0 or v != 0.0:
                        uv_stream_populated = True
                        break
            else:
                # Non-Float32 UV stream: check if any bytes are non-zero; reject if populated.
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
            uvs.append((u, v))

    # Compute pixel bounds from textureRect (or rect fallback) unioned with all vertex UV pixel coords.
    tr = rd["textureRect"]
    r = sp["m_Rect"]
    use_r = tr if (float(tr["width"]) > 0.0 and float(tr["height"]) > 0.0) else r
    rx0, ry0 = float(use_r["x"]), float(use_r["y"])
    rx1, ry1 = rx0 + float(use_r["width"]), ry0 + float(use_r["height"])
    if rx1 <= rx0 or ry1 <= ry0:
        return None, "sprite has empty rect/textureRect"

    xs = [rx0, rx1] + [u * tex_w for u, _ in uvs]
    ys = [ry0, ry1] + [v * tex_h for _, v in uvs]
    min_x, max_x = min(xs), max(xs)
    min_y, max_y = min(ys), max(ys)

    # Reject sprites whose UVs intentionally wrap or extend outside texture bounds.
    eps = 0.05
    if min_x < -eps or min_y < -eps or max_x > tex_w + eps or max_y > tex_h + eps:
        return None, f"sprite UVs out of bounds ({min_x:.2f},{min_y:.2f})..({max_x:.2f},{max_y:.2f}) vs {tex_w}x{tex_h}"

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
    uvx = rd["uvTransform"]
    ux_s, ux_o, uy_s, uy_o = float(uvx["x"]), float(uvx["y"]), float(uvx["z"]), float(uvx["w"])
    if ux_s <= 0.0 or uy_s <= 0.0:
        return

    # Verify planar axis-aligned 4-corner quad whose UVs match uvTransform.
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
    old_ux_s, old_ux_o = float(uvx["x"]), float(uvx["y"])
    old_uy_s, old_uy_o = float(uvx["z"]), float(uvx["w"])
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
        # Update 4 quad vertex positions so world-space positions of every opaque pixel stay 100% identical.
        xs = [p[0] for p in g.positions]
        ys = [p[1] for p in g.positions]
        min_px, max_px = min(xs), max(xs)
        min_py, max_py = min(ys), max(ys)
        new_x0 = (ox0 - old_ux_o) / old_ux_s
        new_x1 = (ox1 - old_ux_o) / old_ux_s
        new_y0 = (oy0 - old_uy_o) / old_uy_s
        new_y1 = (oy1 - old_uy_o) / old_uy_s
        for i, (px, py, pz) in enumerate(g.positions):
            nx = new_x0 if abs(px - min_px) <= abs(px - max_px) else new_x1
            ny = new_y0 if abs(py - min_py) <= abs(py - max_py) else new_y1
            pb = g.pos_stream_off + i * g.pos_stride + g.pos_ch_off
            struct.pack_into(endian + "2f", buf, pb, float(nx), float(ny))
            if g.uv_stream_populated:
                nu = (nx * old_ux_s + (old_ux_o + shift_x)) / float(new_w)
                nv = (ny * old_uy_s + (old_uy_o + shift_y)) / float(new_h)
                ub = g.uv_stream_off + i * g.uv_stride + g.uv_ch_off
                struct.pack_into(endian + "2f", buf, ub, float(nu), float(nv))
        vd["m_DataSize"] = bytes(buf)

        r = sp["m_Rect"]
        rd["textureRect"] = {
            "x": float(dx0),
            "y": float(dy0),
            "width": float(ox1 - ox0),
            "height": float(oy1 - oy0),
        }
        rd["textureRectOffset"] = {
            "x": float(ox0) - float(r["x"]),
            "y": float(oy0) - float(r["y"]),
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
    file_list: list[tuple[str, Path]],
    loader: SchemaLoader,
    cfg: CompactConfig,
):
    """Scans every serialized file in data_dir to find all Texture2Ds and every incoming PPtr to them."""
    files_by_key: dict[str, tuple[str, Path, SerializedFile, Schema]] = {}
    tex_pids_by_file: dict[str, set[int]] = defaultdict(set)
    tex_records: list[tuple[str, ObjectRecord]] = []

    for rel_name, abs_path in file_list:
        key = rel_name.replace("\\", "/").lower()
        sf = SerializedFile.open(abs_path)
        schema = loader.get(sf.unity_version)
        files_by_key[key] = (rel_name, abs_path, sf, schema)
        for rec in sf.objects:
            if rec.class_id == CID_TEXTURE2D:
                tex_pids_by_file[key].add(rec.path_id)
                tex_records.append((key, rec))

    tex_arrays = {k: np.array(sorted(v), dtype=np.int64) for k, v in tex_pids_by_file.items() if v}

    # Cache PPtrScanners per (unity_version, class_id, skip_fields).
    scanner_cache: dict[tuple[str, int, frozenset[str]], PPtrScanner | None] = {}

    def get_scanner(schema: Schema, rec: ObjectRecord, sf: SerializedFile, skip_fields: frozenset[str]) -> PPtrScanner | None:
        ck = (schema.unity_version, rec.class_id, skip_fields)
        if ck not in scanner_cache:
            tree = sf.type_tree_for(rec, schema)
            scanner_cache[ck] = PPtrScanner(tree, TEXTURE_PPTR_TYPES, skip_fields) if tree is not None else None
        return scanner_cache[ck]

    sprite_refs: dict[tuple[str, int], list[tuple[str, ObjectRecord]]] = defaultdict(list)
    sprite_to_tex: dict[tuple[str, int], tuple[str, int]] = {}
    non_sprite_refs: dict[tuple[str, int], set[str]] = defaultdict(set)
    sprite_renderers: list[tuple[str, ObjectRecord]] = []

    for key, (rel_name, _abs_path, sf, schema) in files_by_key.items():
        ext_keys = [key] + [normalize_external_name(e) for e in sf.externals]
        ids_by_fid = {fid: tex_arrays[ek] for fid, ek in enumerate(ext_keys) if ek in tex_arrays}
        if not ids_by_fid:
            for rec in sf.objects:
                if rec.class_id == CID_SPRITE_RENDERER:
                    sprite_renderers.append((key, rec))
            continue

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

            if cid == CID_SPRITE:
                tree = sf.type_tree_for(rec, schema)
                if tree is None:
                    # Unknown Sprite schema: fail-safe raw scan marks any hit as non-sprite!
                    raw = sf.read_object_bytes(rec)
                    for fid, tpid in _scan_raw_pptrs(raw, 0, ids_by_fid):
                        tgt = resolve_tex(fid, tpid)
                        if tgt:
                            non_sprite_refs[tgt].add("Sprite(no-schema)")
                    continue
                raw = sf.read_object_bytes(rec)
                sp = read_object(tree, raw, sf.big_endian)
                rd = sp["m_RD"]
                main_p = rd["texture"]
                main_tgt = resolve_tex(int(main_p["m_FileID"]), int(main_p["m_PathID"]))
                if main_tgt is not None:
                    sprite_refs[main_tgt].append((key, rec))
                    sprite_to_tex[(key, rec.path_id)] = main_tgt
                # Alpha or secondary textures cannot be compacted safely; reject BOTH them and the main sprite's tex.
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

            if cid == CID_SPRITE_RENDERER:
                sprite_renderers.append((key, rec))
                continue

            if cid == MONO_BEHAVIOUR_CID:
                raw = sf.read_object_bytes(rec)
                # Skip fixed MonoBehaviour header: m_GameObject(12) + m_Enabled(4) + m_Script(12) = 28 bytes.
                for fid, tpid in _scan_raw_pptrs(raw, 28, ids_by_fid):
                    tgt = resolve_tex(fid, tpid)
                    if tgt:
                        non_sprite_refs[tgt].add("MonoBehaviour")
                continue

            skip_fields = (
                frozenset(("m_DependentAssets", "m_Container"))
                if (cid == CID_RESOURCE_MANAGER and cfg.allow_resource_container)
                else (frozenset(("m_DependentAssets",)) if cid == CID_RESOURCE_MANAGER else frozenset())
            )
            scanner = get_scanner(schema, rec, sf, skip_fields)
            if scanner is None:
                # Unknown class without schema: conservative raw scan.
                raw = sf.read_object_bytes(rec)
                for fid, tpid in _scan_raw_pptrs(raw, 0, ids_by_fid):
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
                # Schema drift (e.g. point-release PlayerSettings): fall back to conservative raw PPtr scan.
                hits = _scan_raw_pptrs(raw, 0, ids_by_fid)
                cname = f"{cname}(raw-fallback)"
            for fid, tpid in hits:
                tgt = resolve_tex(fid, tpid)
                if tgt:
                    non_sprite_refs[tgt].add(cname)

    # Shader safety pass: reject any Texture2D drawn by a SpriteRenderer using a non-standard/UV-dependent shader
    # unless explicitly approved via --safe-shader or --allow-any-shader.
    if not cfg.allow_any_shader and sprite_renderers and sprite_to_tex:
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
            mexts = [mfk] + [normalize_external_name(e) for e in msf.externals]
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

        for sr_fk, sr_rec in sprite_renderers:
            _rel, _abs, srsf, srsch = files_by_key[sr_fk]
            sr_tree = srsf.type_tree_for(sr_rec, srsch)
            if sr_tree is None:
                continue
            try:
                sr = read_object(sr_tree, srsf.read_object_bytes(sr_rec), srsf.big_endian)
            except SchemaError:
                continue
            sp_p = sr.get("m_Sprite") or {}
            sp_fid, sp_pid = int(sp_p.get("m_FileID", 0)), int(sp_p.get("m_PathID", 0))
            if sp_pid == 0:
                continue
            sr_exts = [sr_fk] + [normalize_external_name(e) for e in srsf.externals]
            if sp_fid < 0 or sp_fid >= len(sr_exts):
                continue
            tex_tgt = sprite_to_tex.get((sr_exts[sp_fid], sp_pid))
            if tex_tgt is None:
                continue
            for mp in sr.get("m_Materials") or ():
                mfid, mpid = int(mp.get("m_FileID", 0)), int(mp.get("m_PathID", 0))
                if mpid == 0 or mfid < 0 or mfid >= len(sr_exts):
                    continue
                sname = resolve_material_shader(sr_exts[mfid], mpid)
                if sname is not None and sname not in allowed_shaders:
                    non_sprite_refs[tex_tgt].add(f"Shader({sname})")

    return files_by_key, tex_records, sprite_refs, non_sprite_refs


def compact_game_data(
    data_dir: str | Path,
    out_dir: str | Path | None = None,
    schemas_dir: str | Path | None = None,
    config: CompactConfig | None = None,
    dry_run: bool = False,
    verify: bool = False,
) -> dict:
    """Audits, packs, optionally writes and verifies compacted sparse Sprite atlases in `data_dir`.

    Returns a structured report dictionary.
    """
    t0 = time.time()
    data_dir = Path(data_dir)
    cfg = config or CompactConfig()
    if not dry_run and out_dir is None:
        raise CompactError("--out is required unless --dry-run is set")
    out_path = Path(out_dir) if out_dir is not None else None

    # Guard against unsearched asset bundles (same fail-safe discipline as scene_cuts.py).
    for p in data_dir.rglob("*"):
        if p.is_file() and p.suffix in (".bundle", ".unity3d", ".ab"):
            raise CompactError(f"{p}: asset bundles are not audited for texture references")

    file_list = discover_serialized_files(data_dir)
    if not file_list:
        raise CompactError(f"{data_dir}: no Unity serialized files found")

    loader = SchemaLoader(schemas_dir)
    files_by_key, tex_records, sprite_refs, non_sprite_refs = _build_global_audit(data_dir, file_list, loader, cfg)

    results: list[TextureResult] = []
    modifications_by_file: dict[str, dict[int, bytes]] = defaultdict(dict)
    stream_fhs: dict[str, tuple[Path, object, int]] = {}  # tex_key -> (path, binary fh, cur_offset)
    # Keep lightweight verification metadata for --verify (orig_rgba is re-decoded on demand to bound RAM).
    verify_plans: list[dict] = []

    if not dry_run:
        assert out_path is not None
        out_path.mkdir(parents=True, exist_ok=True)

    try:
        for tex_key, tex_rec in sorted(tex_records, key=lambda x: (x[0], x[1].path_id)):
            rel_name, _abs_path, sf, schema = files_by_key[tex_key]
            tex_tree = sf.type_tree_for(tex_rec, schema)
            if tex_tree is None:
                results.append(TextureResult(rel_name, tex_rec.path_id, "?", 0, 0, "skipped", "no Texture2D schema"))
                continue
            tex_raw = sf.read_object_bytes(tex_rec)
            tex_obj = read_object(tex_tree, tex_raw, sf.big_endian)
            tname = str(tex_obj.get("m_Name", ""))
            w = int(tex_obj["m_Width"])
            h = int(tex_obj["m_Height"])

            def skip(why: str) -> None:
                results.append(TextureResult(rel_name, tex_rec.path_id, tname, w, h, "skipped", why))

            # 1. Reference audit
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

            # 3. Texture properties
            readable = bool(tex_obj.get("m_IsReadable", False))
            if readable and (tex_key, tex_rec.path_id, tname) not in cfg.readable_allowlist:
                skip("m_IsReadable=1 (not in allowlist)")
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
            if cfg.filter_mode == "point" and flt != 0:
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

            # 7. Optional FullRect inner alpha == 0 trim
            if cfg.trim_fullrect:
                for g in geoms:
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

            # 11. Rewrite Texture2D & all referencing Sprites
            atlas_bytes = atlas.tobytes()
            tex_obj["m_Width"] = int(packed.width)
            tex_obj["m_Height"] = int(packed.height)
            tex_obj["m_TextureFormat"] = TF_RGBA32
            tex_obj["m_CompleteImageSize"] = len(atlas_bytes)
            tex_obj["m_MipCount"] = 1
            tex_obj["m_MipsStripped"] = 0
            if cfg.storage == "stream":
                assert out_path is not None
                stream_name = f"{rel_name.replace('/', '_')}.compact.resS"
                if tex_key not in stream_fhs:
                    spath = out_path / stream_name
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
            assert out_path is not None
            for fk, mods in sorted(modifications_by_file.items()):
                rel_name, abs_path, sf, _schema = files_by_key[fk]
                new_bytes = sf.rewrite(mods)
                dst = out_path / rel_name
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(new_bytes)
                written_files.append({
                    "name": rel_name,
                    "orig_size": abs_path.stat().st_size,
                    "new_size": len(new_bytes),
                    "sha256": hashlib.sha256(new_bytes).hexdigest(),
                    "modified_objects": len(mods),
                })
            for fk, (spath, sfh, size) in sorted(stream_fhs.items()):
                sfh.close()
                h_sha = hashlib.sha256()
                with open(spath, "rb") as rf:
                    for chunk in iter(lambda: rf.read(1 << 20), b""):
                        h_sha.update(chunk)
                written_files.append({
                    "name": spath.name,
                    "orig_size": 0,
                    "new_size": size,
                    "sha256": h_sha.hexdigest(),
                    "modified_objects": 0,
                })
            stream_fhs.clear()

            if verify:
                _verify_written(data_dir, out_path, files_by_key, modifications_by_file, verify_plans, loader)

    finally:
        for _spath, sfh, _size in stream_fhs.values():
            sfh.close()
        for _rel, _abs, sf, _sch in files_by_key.values():
            sf.close()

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


def _verify_written(
    data_dir: Path,
    out_dir: Path,
    orig_files: dict[str, tuple[str, Path, SerializedFile, Schema]],
    modifications_by_file: dict[str, dict[int, bytes]],
    verify_plans: list[dict],
    loader: SchemaLoader,
) -> None:
    """Reads every written file back from disk and proves 0-diff pixel and untouched-object integrity."""
    reopened: dict[str, tuple[SerializedFile, Schema]] = {}
    try:
        # 1. Verify every modified SerializedFile structure & every untouched object byte-for-byte.
        for fk, mods in sorted(modifications_by_file.items()):
            rel_name, orig_abs, orig_sf, _orig_schema = orig_files[fk]
            new_path = out_dir / rel_name
            new_sf = SerializedFile.open(new_path)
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

                # Verify vertex positions & UVs map to exact translated texels.
                if not sv["trimmed"]:
                    if g_new.positions != sv["orig_positions"]:
                        raise CompactError(f"verify {tname} Sprite {sv['path_id']}: vertex positions changed")
                    for (uo, vo), (un, vn) in zip(sv["orig_uvs"], g_new.uvs):
                        if abs(un * new_w - (uo * orig_w + shift_x)) > 1e-2 or abs(vn * new_h - (vo * orig_h + shift_y)) > 1e-2:
                            raise CompactError(f"verify {tname} Sprite {sv['path_id']}: vertex UV drift")
                else:
                    # Verify every trimmed-away pixel in the original rect had alpha == 0.
                    osx0, osy0, osx1, osy1 = sv["orig_sx0"], sv["orig_sy0"], sv["orig_sx1"], sv["orig_sy1"]
                    alpha_orig = orig_rgba[osy0:osy1, osx0:osx1, 3].copy()
                    alpha_orig[sy0 - osy0:sy1 - osy0, sx0 - osx0:sx1 - osx0] = 0
                    if (alpha_orig != 0).any():
                        raise CompactError(f"verify {tname} Sprite {sv['path_id']}: trimmed non-transparent pixel!")
                    # For trimmed quads, every vertex UV must lie inside [dx0, dx0+sw] x [dy0, dy0+sh],
                    # and agree with uvTransform.
                    uvx = sobj["m_RD"]["uvTransform"]
                    for (px, py, _), (un, vn) in zip(g_new.positions, g_new.uvs):
                        tx_new = un * new_w
                        ty_new = vn * new_h
                        if abs(tx_new - (px * uvx["x"] + uvx["y"])) > 1e-2 or abs(ty_new - (py * uvx["z"] + uvx["w"])) > 1e-2:
                            raise CompactError(f"verify {tname} Sprite {sv['path_id']}: trimmed UV/uvTransform mismatch")
                        if tx_new < dx0 - 1e-2 or tx_new > dx0 + (sx1 - sx0) + 1e-2:
                            raise CompactError(f"verify {tname} Sprite {sv['path_id']}: trimmed U out of packed box")
                        if ty_new < dy0 - 1e-2 or ty_new > dy0 + (sy1 - sy0) + 1e-2:
                            raise CompactError(f"verify {tname} Sprite {sv['path_id']}: trimmed V out of packed box")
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
    ap.add_argument("--filter", choices=("point", "any"), default="point", help="Allowed Texture2D filter mode")
    ap.add_argument("--storage", choices=("stream", "inline"), default="stream", help="Storage for compacted RGBA32 texels")
    ap.add_argument("--readable-allowlist", type=Path, default=None, help="Optional JSON allowlist for m_IsReadable textures")
    ap.add_argument("--trim-fullrect", dest="trim_fullrect", action="store_true", default=True,
                    help="Trim empty alpha==0 borders on simple 4-vertex FullRect quad sprites (default: on)")
    ap.add_argument("--no-trim-fullrect", dest="trim_fullrect", action="store_false",
                    help="Disable FullRect alpha==0 border trimming")
    ap.add_argument("--dedup", dest="dedup", action="store_true", default=True,
                    help="Deduplicate bit-identical sprite tiles within an atlas (default: on)")
    ap.add_argument("--no-dedup", dest="dedup", action="store_false", help="Disable identical tile deduplication")
    ap.add_argument("--allow-resource-container", action="store_true",
                    help="Allow textures listed in ResourceManager.m_Container")
    ap.add_argument("--safe-shader", action="append", default=[],
                    help="Additional UV-invariant Shader name allowed on SpriteRenderers (repeatable or comma-separated)")
    ap.add_argument("--allow-any-shader", action="store_true",
                    help="Skip SpriteRenderer Material/Shader UV-invariance check")
    ap.add_argument("--files", help="Comma-separated list of writable serialized files (default: all)")
    ap.add_argument("--dry-run", action="store_true", help="Audit and plan compaction without writing files")
    ap.add_argument("--verify", action="store_true", help="Read back written files and assert 0-diff pixel accuracy")
    ap.add_argument("--report", type=Path, default=None, help="Write JSON report to this path")
    a = ap.parse_args(argv)

    cfg = CompactConfig(
        min_savings=a.min_savings,
        min_pixels=a.min_pixels,
        max_side=a.max_side,
        max_pixels=a.max_pixels,
        gutter=a.gutter,
        filter_mode=a.filter,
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
