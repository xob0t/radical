"""Unit tests for tools/atlas-compact: RTTS schema, Format-22 SerializedFile rewriter, MaxRects packer,
multi-sprite compaction, cross-file sprites, FullRect alpha==0 border trim, strict safety rejections, and
pixel-exact round-trip verification.

Self-contained: builds synthetic RTTS schemas and Unity Format-22 serialized files in memory/tempdir with zero
external game data.
"""

from __future__ import annotations

import json
import os
import shutil
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import atlas_compact as ac  # noqa: E402
import packer  # noqa: E402
import rtts  # noqa: E402
import serialized_file as sf_mod  # noqa: E402

TEST_UNITY_VERSION = "6000.0.60f1"


def _write_test_rtts(path: Path, unity_version: str = TEST_UNITY_VERSION) -> None:
    """Writes a minimal valid RTTS v1 binary schema covering Texture2D, Sprite, Material, ParticleSystem,
    PreloadData, ResourceManager, and Transform."""
    strings: list[str] = []
    sidx: dict[str, int] = {}

    def sid(s: str) -> int:
        if s not in sidx:
            sidx[s] = len(strings)
            strings.append(s)
        return sidx[s]

    sid("")

    # Helper to build (lvl, tfl, ver, type_name, field_name, byte_size, meta_flag)
    def n(lvl: int, t: str, f: str, sz: int = -1, mfl: int = 0, tfl: int = 0) -> tuple:
        return (lvl, tfl, 1, t, f, sz, mfl)

    def string_nodes(lvl: int, name: str) -> list[tuple]:
        return [
            n(lvl, "string", name, -1, 0x8000),
            n(lvl + 1, "Array", "Array", -1, 0x4000, tfl=1),
            n(lvl + 2, "int", "size", 4, 0),
            n(lvl + 2, "char", "data", 1, 0),
        ]

    def pptr_nodes(lvl: int, tname: str, fname: str, mfl: int = 0) -> list[tuple]:
        return [
            n(lvl, tname, fname, 12, mfl),
            n(lvl + 1, "int", "m_FileID", 4, 0),
            n(lvl + 1, "SInt64", "m_PathID", 8, 0),
        ]

    def rect_nodes(lvl: int, fname: str) -> list[tuple]:
        return [
            n(lvl, "Rectf", fname, 16, 0),
            n(lvl + 1, "float", "x", 4, 0),
            n(lvl + 1, "float", "y", 4, 0),
            n(lvl + 1, "float", "width", 4, 0),
            n(lvl + 1, "float", "height", 4, 0),
        ]

    def vec2_nodes(lvl: int, fname: str) -> list[tuple]:
        return [
            n(lvl, "Vector2f", fname, 8, 0),
            n(lvl + 1, "float", "x", 4, 0),
            n(lvl + 1, "float", "y", 4, 0),
        ]

    def vec4_nodes(lvl: int, fname: str) -> list[tuple]:
        return [
            n(lvl, "Vector4f", fname, 16, 0),
            n(lvl + 1, "float", "x", 4, 0),
            n(lvl + 1, "float", "y", 4, 0),
            n(lvl + 1, "float", "z", 4, 0),
            n(lvl + 1, "float", "w", 4, 0),
        ]

    tex_nodes = [
        n(0, "Texture2D", "Base"),
        *string_nodes(1, "m_Name"),
        n(1, "int", "m_Width", 4),
        n(1, "int", "m_Height", 4),
        n(1, "unsigned int", "m_CompleteImageSize", 4),
        n(1, "int", "m_MipsStripped", 4),
        n(1, "int", "m_TextureFormat", 4),
        n(1, "int", "m_MipCount", 4),
        n(1, "bool", "m_IsReadable", 1, 0x4000),
        n(1, "int", "m_ImageCount", 4),
        n(1, "int", "m_TextureDimension", 4),
        n(1, "GLTextureSettings", "m_TextureSettings", 24),
        n(2, "int", "m_FilterMode", 4),
        n(2, "int", "m_Aniso", 4),
        n(2, "float", "m_MipBias", 4),
        n(2, "int", "m_WrapU", 4),
        n(2, "int", "m_WrapV", 4),
        n(2, "int", "m_WrapW", 4),
        n(1, "TypelessData", "image data", -1, 0x4000),
        n(2, "int", "size", 4),
        n(2, "UInt8", "data", 1),
        n(1, "StreamingInfo", "m_StreamData"),
        n(2, "UInt64", "offset", 8),
        n(2, "unsigned int", "size", 4),
        *string_nodes(2, "path"),
    ]

    sprite_nodes = [
        n(0, "Sprite", "Base"),
        *string_nodes(1, "m_Name"),
        *rect_nodes(1, "m_Rect"),
        *vec2_nodes(1, "m_Offset"),
        *vec4_nodes(1, "m_Border"),
        n(1, "float", "m_PixelsToUnits", 4),
        *vec2_nodes(1, "m_Pivot"),
        n(1, "unsigned int", "m_Extrude", 4),
        n(1, "bool", "m_IsPolygon", 1, 0x4000),
        *pptr_nodes(1, "PPtr<SpriteAtlas>", "m_SpriteAtlas", 0x4000),
        n(1, "SpriteRenderData", "m_RD", -1, 0x4000),
        *pptr_nodes(2, "PPtr<Texture2D>", "texture"),
        *pptr_nodes(2, "PPtr<Texture2D>", "alphaTexture"),
        n(2, "vector", "secondaryTextures"),
        n(3, "Array", "Array", -1, 0x4000, tfl=1),
        n(4, "int", "size", 4),
        n(4, "SecondarySpriteTexture", "data"),
        *pptr_nodes(5, "PPtr<Texture2D>", "texture"),
        *string_nodes(5, "name"),
        n(2, "vector", "m_IndexBuffer"),
        n(3, "Array", "Array", -1, 0x4000, tfl=1),
        n(4, "int", "size", 4),
        n(4, "UInt8", "data", 1),
        n(2, "VertexData", "m_VertexData"),
        n(3, "unsigned int", "m_VertexCount", 4),
        n(3, "vector", "m_Channels"),
        n(4, "Array", "Array", -1, 0x4000, tfl=1),
        n(5, "int", "size", 4),
        n(5, "ChannelInfo", "data", 4),
        n(6, "UInt8", "stream", 1),
        n(6, "UInt8", "offset", 1),
        n(6, "UInt8", "format", 1),
        n(6, "UInt8", "dimension", 1),
        n(3, "TypelessData", "m_DataSize", -1, 0x4000),
        n(4, "int", "size", 4),
        n(4, "UInt8", "data", 1),
        *rect_nodes(2, "textureRect"),
        *vec2_nodes(2, "textureRectOffset"),
        n(2, "unsigned int", "settingsRaw", 4),
        *vec4_nodes(2, "uvTransform"),
        n(2, "float", "downscaleMultiplier", 4),
        n(1, "vector", "m_Bones"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        n(3, "int", "data", 4),
    ]

    mat_nodes = [
        n(0, "Material", "Base"),
        *string_nodes(1, "m_Name"),
        *pptr_nodes(1, "PPtr<Shader>", "m_Shader"),
        *pptr_nodes(1, "PPtr<Texture>", "m_MainTex"),
    ]

    shader_nodes = [
        n(0, "Shader", "Base"),
        *string_nodes(1, "m_Name"),
    ]

    go_nodes = [
        n(0, "GameObject", "Base"),
        n(1, "vector", "m_Component"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        n(3, "ComponentPair", "data"),
        *pptr_nodes(4, "PPtr<Component>", "component"),
        *string_nodes(1, "m_Name"),
    ]

    transform_nodes = [
        n(0, "Transform", "Base"),
        *pptr_nodes(1, "PPtr<GameObject>", "m_GameObject"),
        n(1, "vector", "m_Children"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        *pptr_nodes(3, "PPtr<Transform>", "data"),
    ]

    sr_nodes = [
        n(0, "SpriteRenderer", "Base"),
        *pptr_nodes(1, "PPtr<GameObject>", "m_GameObject"),
        n(1, "vector", "m_Materials"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        *pptr_nodes(3, "PPtr<Material>", "data"),
        *pptr_nodes(1, "PPtr<Sprite>", "m_Sprite"),
        n(1, "int", "m_DrawMode", 4),
    ]

    clip_nodes = [
        n(0, "AnimationClip", "Base"),
        *string_nodes(1, "m_Name"),
        n(1, "ClipBindingConstant", "m_ClipBindingConstant"),
        n(2, "vector", "genericBindings"),
        n(3, "Array", "Array", -1, 0x4000, tfl=1),
        n(4, "int", "size", 4),
        n(4, "GenericBinding", "data"),
        n(5, "unsigned int", "path", 4),
        n(5, "unsigned int", "attribute", 4),
        *pptr_nodes(5, "PPtr<Object>", "script"),
        n(5, "int", "typeID", 4),
        n(5, "UInt8", "isPPtrCurve", 1, 0x4000),
        n(2, "vector", "pptrCurveMapping"),
        n(3, "Array", "Array", -1, 0x4000, tfl=1),
        n(4, "int", "size", 4),
        *pptr_nodes(4, "PPtr<Object>", "data"),
    ]

    ctrl_nodes = [
        n(0, "AnimatorController", "Base"),
        *string_nodes(1, "m_Name"),
        n(1, "vector", "m_AnimationClips"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        *pptr_nodes(3, "PPtr<AnimationClip>", "data"),
    ]

    animator_nodes = [
        n(0, "Animator", "Base"),
        *pptr_nodes(1, "PPtr<GameObject>", "m_GameObject"),
        *pptr_nodes(1, "PPtr<RuntimeAnimatorController>", "m_Controller"),
    ]

    ps_nodes = [
        n(0, "ParticleSystem", "Base"),
        *pptr_nodes(1, "PPtr<Texture2D>", "m_ShapeTexture"),
    ]

    preload_nodes = [
        n(0, "PreloadData", "Base"),
        n(1, "vector", "m_Assets"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        *pptr_nodes(3, "PPtr<Object>", "data"),
    ]

    rm_nodes = [
        n(0, "ResourceManager", "Base"),
        n(1, "map", "m_Container"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        n(3, "pair", "data"),
        *string_nodes(4, "first"),
        *pptr_nodes(4, "PPtr<Object>", "second"),
        n(1, "vector", "m_DependentAssets"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        *pptr_nodes(3, "PPtr<Object>", "data"),
    ]

    classes = [
        (1, "GameObject", "EditorExtension", go_nodes),
        (4, "Transform", "Component", transform_nodes),
        (21, "Material", "NamedObject", mat_nodes),
        (28, "Texture2D", "Texture", tex_nodes),
        (48, "Shader", "NamedObject", shader_nodes),
        (74, "AnimationClip", "Motion", clip_nodes),
        (91, "AnimatorController", "RuntimeAnimatorController", ctrl_nodes),
        (95, "Animator", "Behaviour", animator_nodes),
        (147, "ResourceManager", "GlobalGameManager", rm_nodes),
        (150, "PreloadData", "NamedObject", preload_nodes),
        (198, "ParticleSystem", "Component", ps_nodes),
        (212, "SpriteRenderer", "Renderer", sr_nodes),
        (213, "Sprite", "NamedObject", sprite_nodes),
    ]

    # Register all strings first.
    for _cid, cname, bname, nodes in classes:
        sid(cname)
        sid(bname)
        for _lvl, _tfl, _ver, tname, fname, _sz, _mfl in nodes:
            sid(tname)
            sid(fname)

    common_entries = [(688, "PPtr<Texture>"), (700, "m_FileID"), (712, "m_PathID"), (724, "int"), (736, "SInt64")]
    for _off, s in common_entries:
        sid(s)

    def wstr(buf: bytearray, s: str) -> None:
        b = s.encode("utf-8")
        buf.extend(struct.pack("<I", len(b)) + b)

    out = bytearray(b"RTTS" + struct.pack("<I", 1))
    wstr(out, unity_version)
    wstr(out, "synthetic test schema")
    out.extend(struct.pack("<I", len(strings)))
    for s in strings:
        wstr(out, s)
    out.extend(struct.pack("<I", len(common_entries)))
    for coff, s in common_entries:
        out.extend(struct.pack("<II", coff, sid(s)))
    out.extend(struct.pack("<I", len(classes)))
    for cid, cname, bname, nodes in classes:
        out.extend(struct.pack("<iIIIQI", cid, sid(cname), sid(bname), 0, 0, len(nodes)))
        for lvl, tfl, ver, tname, fname, bsz, mfl in nodes:
            out.extend(struct.pack("<BBhIIiI", lvl, tfl, ver, sid(tname), sid(fname), bsz, mfl))
    path.write_bytes(out)


def _make_tex_dict(
    name: str,
    rgba: np.ndarray,
    readable: bool = False,
    filter_mode: int = 0,
    mip_count: int = 1,
    texture_format: int = ac.TF_RGBA32,
    stream: tuple[int, int, str] | None = None,
) -> dict:
    h, w = rgba.shape[:2]
    raw = rgba.tobytes()
    return {
        "m_Name": name,
        "m_Width": w,
        "m_Height": h,
        "m_CompleteImageSize": len(raw),
        "m_MipsStripped": 0,
        "m_TextureFormat": texture_format,
        "m_MipCount": mip_count,
        "m_IsReadable": readable,
        "m_ImageCount": 1,
        "m_TextureDimension": 2,
        "m_TextureSettings": {
            "m_FilterMode": filter_mode,
            "m_Aniso": 1,
            "m_MipBias": 0.0,
            "m_WrapU": 1,
            "m_WrapV": 1,
            "m_WrapW": 1,
        },
        "image data": b"" if stream is not None else raw,
        "m_StreamData": {
            "offset": stream[0] if stream is not None else 0,
            "size": stream[1] if stream is not None else 0,
            "path": stream[2] if stream is not None else "",
        },
    }


def _make_quad_sprite_dict(
    name: str,
    tex_fid: int,
    tex_pid: int,
    tex_w: int,
    tex_h: int,
    rect: tuple[float, float, float, float],
    tex_rect: tuple[float, float, float, float] | None = None,
    pivot: tuple[float, float] = (0.5, 0.5),
    ppu: float = 100.0,
    border: tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0),
    settings_raw: int = 64,
    populate_uv_stream: bool = False,
    alpha_pid: int = 0,
    secondary_pids: list[int] = (),
    atlas_pid: int = 0,
) -> dict:
    rx, ry, rw, rh = rect
    tr = tex_rect if tex_rect is not None else rect
    trx, try_, trw, trh = tr
    trox, troy = trx - rx, try_ - ry

    # Pivot in original texture pixel coordinates:
    piv_px = rx + pivot[0] * rw
    piv_py = ry + pivot[1] * rh

    # Quad vertex positions in local units covering [trx..trx+trw] x [try_..try_+trh].
    x0 = (trx - piv_px) / ppu
    x1 = (trx + trw - piv_px) / ppu
    y0 = (try_ - piv_py) / ppu
    y1 = (try_ + trh - piv_py) / ppu
    pts = [(x0, y0, 0.0), (x0, y1, 0.0), (x1, y1, 0.0), (x1, y0, 0.0)]

    pos_buf = b"".join(struct.pack("<3f", *p) for p in pts)
    pad = (-len(pos_buf)) % 16
    if populate_uv_stream:
        uv_buf = b"".join(
            struct.pack("<2f", (p[0] * ppu + piv_px) / tex_w, (p[1] * ppu + piv_py) / tex_h) for p in pts
        )
    else:
        uv_buf = b"\0" * (4 * 8)
    vdata = pos_buf + b"\0" * pad + uv_buf

    channels = [{"stream": 0, "offset": 0, "format": 0, "dimension": 0} for _ in range(6)]
    channels[0] = {"stream": 0, "offset": 0, "format": 0, "dimension": 3}
    channels[4] = {"stream": 1, "offset": 0, "format": 0, "dimension": 2}
    ib = struct.pack("<6H", 0, 1, 2, 0, 2, 3)

    return {
        "m_Name": name,
        "m_Rect": {"x": float(rx), "y": float(ry), "width": float(rw), "height": float(rh)},
        "m_Offset": {"x": 0.0, "y": 0.0},
        "m_Border": {"x": float(border[0]), "y": float(border[1]), "z": float(border[2]), "w": float(border[3])},
        "m_PixelsToUnits": float(ppu),
        "m_Pivot": {"x": float(pivot[0]), "y": float(pivot[1])},
        "m_Extrude": 0,
        "m_IsPolygon": False,
        "m_SpriteAtlas": {"m_FileID": 0, "m_PathID": atlas_pid},
        "m_RD": {
            "texture": {"m_FileID": tex_fid, "m_PathID": tex_pid},
            "alphaTexture": {"m_FileID": 0, "m_PathID": alpha_pid},
            "secondaryTextures": [
                {"texture": {"m_FileID": 0, "m_PathID": spid}, "name": f"_Sec{i}"}
                for i, spid in enumerate(secondary_pids)
            ],
            "m_IndexBuffer": ib,
            "m_VertexData": {
                "m_VertexCount": 4,
                "m_Channels": channels,
                "m_DataSize": vdata,
            },
            "textureRect": {"x": float(trx), "y": float(try_), "width": float(trw), "height": float(trh)},
            "textureRectOffset": {"x": float(trox), "y": float(troy)},
            "settingsRaw": int(settings_raw),
            "uvTransform": {"x": float(ppu), "y": float(piv_px), "z": float(ppu), "w": float(piv_py)},
            "downscaleMultiplier": 1.0,
        },
        "m_Bones": [],
    }


class PackerTests(unittest.TestCase):
    def test_pack_no_overlap_and_gutter(self):
        items = [packer.PackItem(f"s{i}", 40 + (i % 5) * 17, 30 + (i % 4) * 23) for i in range(25)]
        res = packer.pack_rects(items, max_side=512, gutter=2)
        self.assertIsNotNone(res)
        assert res is not None
        self.assertLessEqual(res.width, 512)
        self.assertLessEqual(res.height, 512)
        boxes = [(res.positions[it.key][0], res.positions[it.key][1], it.w, it.h) for it in items]
        for i in range(len(boxes)):
            x0, y0, w0, h0 = boxes[i]
            self.assertGreaterEqual(x0, 0)
            self.assertGreaterEqual(y0, 0)
            self.assertLessEqual(x0 + w0, res.width)
            self.assertLessEqual(y0 + h0, res.height)
            for j in range(i + 1, len(boxes)):
                x1, y1, w1, h1 = boxes[j]
                sep_x = (x0 + w0 + 2 <= x1) or (x1 + w1 + 2 <= x0)
                sep_y = (y0 + h0 + 2 <= y1) or (y1 + h1 + 2 <= y0)
                self.assertTrue(sep_x or sep_y, f"overlap/gutter violated: {boxes[i]} vs {boxes[j]}")

    def test_pack_rejects_oversized_item(self):
        self.assertIsNone(packer.pack_rects([packer.PackItem("big", 4097, 64)], max_side=4096))

    def test_pack_deterministic(self):
        items = [packer.PackItem(i, 50 + (i * 13) % 70, 40 + (i * 29) % 60) for i in range(18)]
        r1 = packer.pack_rects(items, max_side=1024, gutter=1)
        r2 = packer.pack_rects(items, max_side=1024, gutter=1)
        self.assertEqual(r1, r2)


class AtlasCompactTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="atlas_compact_test_"))
        self.addCleanup(shutil.rmtree, self.tmp)
        self.schemas_dir = self.tmp / "schemas"
        self.schemas_dir.mkdir()
        _write_test_rtts(self.schemas_dir / f"{TEST_UNITY_VERSION}.bin")
        self.schema = rtts.load_rtts(self.schemas_dir / f"{TEST_UNITY_VERSION}.bin")

    def _ser(self, cid: int, obj: dict) -> bytes:
        tree = self.schema.classes[cid].root
        assert tree is not None
        return rtts.write_object(tree, obj)

    def _read(self, cid: int, raw: bytes) -> dict:
        tree = self.schema.classes[cid].root
        assert tree is not None
        return rtts.read_object(tree, raw)

    def _make_pattern(self, h: int, w: int, seed: int) -> np.ndarray:
        rng = np.random.default_rng(seed)
        arr = rng.integers(1, 256, size=(h, w, 4), dtype=np.uint8)
        arr[..., 3] = 255
        return arr

    def test_multi_sprite_compaction_dedup_9slice_and_both_storages(self):
        data_dir = self.tmp / "game_multi"
        data_dir.mkdir()
        # Giant sparse 1024x512 atlas with 4 small sprites (2 duplicate tiles, 1 with 9-slice border, 1 with UV stream).
        w, h = 1024, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        p0 = self._make_pattern(64, 80, seed=1)
        p1 = self._make_pattern(50, 60, seed=2)
        p2 = self._make_pattern(40, 40, seed=3)
        img[20:84, 30:110] = p0
        img[300:364, 700:780] = p0  # duplicate tile of sprite 0!
        img[120:170, 400:460] = p1
        img[420:460, 900:940] = p2

        tex_raw = self._ser(ac.CID_TEXTURE2D, _make_tex_dict("BossSheet", img))
        sp0 = self._ser(
            ac.CID_SPRITE,
            _make_quad_sprite_dict("sp0", 0, 10, w, h, (0, 0, 160, 128), (30, 20, 80, 64), pivot=(0.25, 0.75), ppu=50.0),
        )
        sp1 = self._ser(
            ac.CID_SPRITE,
            _make_quad_sprite_dict("sp1_dup", 0, 10, w, h, (680, 290, 120, 90), (700, 300, 80, 64), pivot=(0.5, 0.5), ppu=50.0),
        )
        sp2 = self._ser(
            ac.CID_SPRITE,
            _make_quad_sprite_dict(
                "sp2_uvstream", 0, 10, w, h, (400, 120, 60, 50), (400, 120, 60, 50),
                pivot=(0.5, 0.5), ppu=100.0, populate_uv_stream=True,
            ),
        )
        sp3 = self._ser(
            ac.CID_SPRITE,
            _make_quad_sprite_dict(
                "sp3_9slice", 0, 10, w, h, (900, 420, 40, 40), (900, 420, 40, 40),
                pivot=(0.5, 0.5), ppu=100.0, border=(4, 5, 6, 7),
            ),
        )
        # Untouched Transform object to verify non-modified objects stay bit-identical.
        tr_raw = self._ser(4, {"m_GameObject": {"m_FileID": 0, "m_PathID": 999}, "m_Children": []})

        sf_bytes = sf_mod.build_synthetic_format22(
            TEST_UNITY_VERSION,
            [(10, ac.CID_TEXTURE2D, tex_raw), (20, ac.CID_SPRITE, sp0), (21, ac.CID_SPRITE, sp1),
             (22, ac.CID_SPRITE, sp2), (23, ac.CID_SPRITE, sp3), (30, 4, tr_raw)],
        )
        (data_dir / "sharedassets0.assets").write_bytes(sf_bytes)

        for storage in ("stream", "inline"):
            out_dir = self.tmp / f"out_multi_{storage}"
            cfg = ac.CompactConfig(storage=storage, min_savings=0.15, min_pixels=1024, gutter=1, dedup=True)
            rep = ac.compact_game_data(data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir, config=cfg, verify=True)
            self.assertEqual(rep["summary"]["textures_compacted"], 1)
            self.assertEqual(rep["summary"]["sprites_rewritten"], 4)
            self.assertTrue(rep["verified"])
            entry = rep["compacted"][0]
            self.assertEqual(entry["unique_tiles"], 3)  # sp0 & sp1 deduplicated!
            self.assertLess(entry["new_w"] * entry["new_h"], 20000)  # << 524,288 orig px!

            # Re-read and check 9-slice border & pivot preserved, settingsRaw marked rect-packed.
            with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as nsf:
                sp3_new = self._read(ac.CID_SPRITE, nsf.read_object_bytes(nsf.objects_by_pid[23]))
                self.assertEqual(sp3_new["m_Border"], {"x": 4.0, "y": 5.0, "z": 6.0, "w": 7.0})
                self.assertEqual(sp3_new["m_Rect"], {"x": 900.0, "y": 420.0, "width": 40.0, "height": 40.0})
                self.assertEqual(sp3_new["m_RD"]["settingsRaw"] & 0x3, 0x3)  # packed=1, Rectangle=1
                self.assertEqual((sp3_new["m_RD"]["settingsRaw"] >> 2) & 0xF, 0)  # rot=0
                # Check untouched Transform bytes
                self.assertEqual(nsf.read_object_bytes(nsf.objects_by_pid[30]), tr_raw)
                # Check stream file created iff storage == "stream"
                self.assertEqual((out_dir / "sharedassets0.assets.compact.resS").is_file(), storage == "stream")

    def test_single_sprite_fullrect_alpha_border_trim(self):
        """Single-sprite FullRect quad covering 1024x512 with 98% empty alpha==0 border."""
        data_dir = self.tmp / "game_splash"
        data_dir.mkdir()
        w, h = 1024, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        island = self._make_pattern(80, 120, seed=42)
        img[210:290, 400:520] = island

        tex_raw = self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SparseFullRectFrame", img))
        sp_raw = self._ser(
            ac.CID_SPRITE,
            _make_quad_sprite_dict(
                "SparseFullRectFrame", 0, 1, w, h,
                rect=(0, 0, w, h), tex_rect=(0, 0, w, h),
                pivot=(0.5, 0.5), ppu=100.0, settings_raw=0, populate_uv_stream=True,
            ),
        )
        (data_dir / "resources.assets").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [(1, ac.CID_TEXTURE2D, tex_raw), (2, ac.CID_SPRITE, sp_raw)])
        )

        out_dir = self.tmp / "out_splash"
        cfg = ac.CompactConfig(trim_fullrect=True, min_savings=0.15, min_pixels=1024)
        rep = ac.compact_game_data(data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir, config=cfg, verify=True)
        self.assertEqual(rep["summary"]["textures_compacted"], 1)
        self.assertEqual(rep["summary"]["sprites_trimmed"], 1)
        entry = rep["compacted"][0]
        self.assertEqual((entry["new_w"], entry["new_h"]), (120, 80))

        with sf_mod.SerializedFile.open(out_dir / "resources.assets") as nsf:
            sp_new = self._read(ac.CID_SPRITE, nsf.read_object_bytes(nsf.objects_by_pid[2]))
            # Logical rect and pivot are preserved unchanged.
            self.assertEqual(sp_new["m_Rect"], {"x": 0.0, "y": 0.0, "width": 1024.0, "height": 512.0})
            self.assertEqual(sp_new["m_Pivot"], {"x": 0.5, "y": 0.5})
            # textureRectOffset reflects the exact trimmed offset (400, 210) relative to m_Rect.
            self.assertEqual(sp_new["m_RD"]["textureRectOffset"], {"x": 400.0, "y": 210.0})
            self.assertEqual(sp_new["m_RD"]["textureRect"], {"x": 0.0, "y": 0.0, "width": 120.0, "height": 80.0})
            # Verify world-space quad vertices cover exact original opaque island in world units!
            g_new, err = ac.decode_sprite_geometry("resources.assets", 2, sp_new, 120, 80)
            self.assertIsNone(err)
            assert g_new is not None
            xs = sorted({round(p[0], 5) for p in g_new.positions})
            ys = sorted({round(p[1], 5) for p in g_new.positions})
            # Original pivot was at (512, 256) with ppu=100 -> island [400..520] x [210..290] is [-1.12..0.08] x [-0.46..0.34]
            self.assertEqual(xs, [-1.12, 0.08])
            self.assertEqual(ys, [-0.46, 0.34])

    def test_cross_file_sprites_and_only_files_guard(self):
        data_dir = self.tmp / "game_cross"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[10:74, 10:74] = self._make_pattern(64, 64, seed=7)
        img[300:364, 300:364] = self._make_pattern(64, 64, seed=8)

        tex_raw = self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SharedBoss", img))
        sp_local = self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_local", 0, 5, w, h, (10, 10, 64, 64)))
        sp_ext = self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_ext", 1, 5, w, h, (300, 300, 64, 64)))

        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [(5, ac.CID_TEXTURE2D, tex_raw), (10, ac.CID_SPRITE, sp_local)])
        )
        (data_dir / "sharedassets1.assets").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [(20, ac.CID_SPRITE, sp_ext)], externals=["sharedassets0.assets"])
        )

        # Restricting --files to sharedassets0.assets alone must safely skip because sp_ext is in sharedassets1.assets.
        cfg_partial = ac.CompactConfig(min_pixels=1024, only_files={"sharedassets0.assets"})
        rep_partial = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=cfg_partial, dry_run=True)
        self.assertEqual(rep_partial["summary"]["textures_compacted"], 0)
        self.assertIn("referencing Sprite outside --files", rep_partial["summary"]["skip_reasons"])

        # Compaction across all files rewrites BOTH files and passes pixel-exact verification!
        out_dir = self.tmp / "out_cross"
        rep = ac.compact_game_data(
            data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), verify=True
        )
        self.assertEqual(rep["summary"]["textures_compacted"], 1)
        self.assertEqual(rep["summary"]["sprites_rewritten"], 2)
        self.assertTrue((out_dir / "sharedassets0.assets").is_file())
        self.assertTrue((out_dir / "sharedassets1.assets").is_file())

    def test_strict_safety_rejections(self):
        data_dir = self.tmp / "game_reject"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=9)
        full_img = self._make_pattern(h, w, seed=10)

        objs = []
        # 1: Material-referenced texture
        objs.append((1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("MatTex", img))))
        objs.append((101, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s1", 0, 1, w, h, (0, 0, 64, 64)))))
        objs.append((201, 21, self._ser(21, {
            "m_Name": "M",
            "m_Shader": {"m_FileID": 0, "m_PathID": 0},
            "m_MainTex": {"m_FileID": 0, "m_PathID": 1},
        })))

        # 2: MonoBehaviour (RawImage) referenced texture (header 28B + PPtr(0, 2))
        objs.append((2, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("RawImgTex", img))))
        objs.append((102, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s2", 0, 2, w, h, (0, 0, 64, 64)))))
        mb_raw = b"\0" * 28 + struct.pack("<iq", 0, 2)
        objs.append((202, sf_mod.MONO_BEHAVIOUR_CID, mb_raw))

        # 3: ParticleSystem-referenced texture
        objs.append((3, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("PartTex", img))))
        objs.append((103, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s3", 0, 3, w, h, (0, 0, 64, 64)))))
        objs.append((203, 198, self._ser(198, {"m_ShapeTexture": {"m_FileID": 0, "m_PathID": 3}})))

        # 4: m_IsReadable == 1 (rejected without allowlist, accepted with allowlist)
        objs.append((4, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("ReadableTex", img, readable=True))))
        objs.append((104, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s4", 0, 4, w, h, (0, 0, 64, 64)))))

        # 5 & 6: Sprite with alphaTexture != 0 (BOTH 5 and 6 must be rejected!)
        objs.append((5, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("MainWithAlpha", img))))
        objs.append((6, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("AlphaSplitTex", img))))
        objs.append((105, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s5", 0, 5, w, h, (0, 0, 64, 64), alpha_pid=6))))

        # 7 & 8: Sprite with secondaryTextures (BOTH 7 and 8 must be rejected!)
        objs.append((7, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("MainWithSec", img))))
        objs.append((8, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("NormalMapTex", img))))
        objs.append((107, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s7", 0, 7, w, h, (0, 0, 64, 64), secondary_pids=[8]))))

        # 9: No savings (full opaque image)
        objs.append((9, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("DenseTex", full_img))))
        objs.append((109, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s9", 0, 9, w, h, (0, 0, w, h)))))

        # 10: Bilinear texture (rejected under --filter point)
        objs.append((10, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("BilinearTex", img, filter_mode=1))))
        objs.append((110, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s10", 0, 10, w, h, (0, 0, 64, 64)))))

        # 11: Mipped texture
        objs.append((11, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("MippedTex", img, mip_count=4))))
        objs.append((111, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s11", 0, 11, w, h, (0, 0, 64, 64)))))

        # 12: Unpackable >max_side sprite (max_side=256 in test)
        objs.append((12, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("TooBigSprite", full_img))))
        objs.append((112, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s12", 0, 12, w, h, (0, 0, 300, 300)))))

        # 13: ResourceManager m_Container reference (rejected!)
        objs.append((13, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("ResContainerTex", img))))
        objs.append((113, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s13", 0, 13, w, h, (0, 0, 64, 64)))))

        # 14: PreloadData + ResourceManager.m_DependentAssets ONLY -> MUST BE ACCEPTED!
        objs.append((14, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("PreloadedOnlyTex", img))))
        objs.append((114, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s14", 0, 14, w, h, (0, 0, 64, 64)))))
        objs.append((214, ac.CID_PRELOAD_DATA, self._ser(ac.CID_PRELOAD_DATA, {"m_Assets": [{"m_FileID": 0, "m_PathID": 14}]})))
        objs.append((
            215,
            ac.CID_RESOURCE_MANAGER,
            self._ser(
                ac.CID_RESOURCE_MANAGER,
                {
                    "m_Container": [{"first": "textures/res13", "second": {"m_FileID": 0, "m_PathID": 13}}],
                    "m_DependentAssets": [{"m_FileID": 0, "m_PathID": 14}],
                },
            ),
        ))

        # 15: Rotated sprite (packingRotation = 1) -> rejected!
        objs.append((15, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("RotatedSpriteTex", img))))
        objs.append((115, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s15", 0, 15, w, h, (0, 0, 64, 64), settings_raw=(1 << 2) | 64))))

        # 16: Sprite bound to SpriteAtlas -> rejected!
        objs.append((16, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("AtlasBoundTex", img))))
        objs.append((116, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s16", 0, 16, w, h, (0, 0, 64, 64), atlas_pid=999))))

        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))

        # Default config: ONLY texture 14 (PreloadedOnlyTex) should pass!
        cfg = ac.CompactConfig(min_pixels=1024, max_side=256)
        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=cfg, dry_run=True)
        self.assertEqual([c["name"] for c in rep["compacted"]], ["PreloadedOnlyTex"])

        # With readable allowlist approving ReadableTex (4), BOTH 4 and 14 pass!
        al_path = self.tmp / "allowlist.json"
        al_path.write_text(
            json.dumps({"approved": [{"file": "sharedassets0.assets", "path_id": 4, "name": "ReadableTex"}]}),
            encoding="utf-8",
        )
        cfg2 = ac.CompactConfig(min_pixels=1024, max_side=256, readable_allowlist=ac.load_readable_allowlist(al_path))
        rep2 = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=cfg2, dry_run=True)
        self.assertEqual(sorted(c["name"] for c in rep2["compacted"]), ["PreloadedOnlyTex", "ReadableTex"])

    def test_shader_safety_audit(self):
        """Rejects textures rendered with non-standard/UV-dependent shaders unless approved via --safe-shader."""
        data_dir = self.tmp / "game_shaders"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=77)

        objs = [
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("DefaultShaderTex", img))),
            (2, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("WindSwayTex", img))),
            (11, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s1", 0, 1, w, h, (0, 0, 64, 64)))),
            (12, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s2", 0, 2, w, h, (0, 0, 64, 64)))),
            (21, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default"})),
            (22, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Custom/WindSway"})),
            (31, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "MatDefault", "m_Shader": {"m_FileID": 0, "m_PathID": 21}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (32, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "MatWind", "m_Shader": {"m_FileID": 0, "m_PathID": 22}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (41, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 0},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 31}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 11},
                "m_DrawMode": 0,
            })),
            (42, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 0},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 32}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 12},
                "m_DrawMode": 0,
            })),
        ]
        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))

        # Default: Sprites/Default accepted, Custom/WindSway rejected!
        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual([c["name"] for c in rep["compacted"]], ["DefaultShaderTex"])
        self.assertIn("non-Sprite refs: Shader(Custom/WindSway)", rep["summary"]["skip_reasons"])

        # Approving Custom/WindSway via safe_shaders accepts both.
        cfg_safe = ac.CompactConfig(min_pixels=1024, safe_shaders={"Custom/WindSway"})
        rep2 = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=cfg_safe, dry_run=True)
        self.assertEqual(sorted(c["name"] for c in rep2["compacted"]), ["DefaultShaderTex", "WindSwayTex"])

    def test_9slice_quad_is_not_trimmed_and_cli_roundtrip(self):
        """A 9-sliced FullRect quad with transparent borders must NOT be fullrect-trimmed."""
        data_dir = self.tmp / "game_9slice"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[50:150, 50:150] = self._make_pattern(100, 100, seed=55)
        objs = [
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SlicedBox", img))),
            (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict(
                "SlicedBox", 0, 1, w, h, rect=(0, 0, 200, 200), tex_rect=(0, 0, 200, 200),
                border=(10, 10, 10, 10), settings_raw=0,
            ))),
        ]
        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))
        out_dir = self.tmp / "out_9slice"
        rc = ac.main([
            str(data_dir), "--out", str(out_dir), "--schemas", str(self.schemas_dir),
            "--min-pixels", "1024", "--verify",
        ])
        self.assertEqual(rc, 0)
        rep = json.loads((out_dir / "atlas-compact.json").read_text(encoding="utf-8"))
        self.assertEqual(rep["summary"]["textures_compacted"], 1)
        self.assertEqual(rep["summary"]["sprites_trimmed"], 0)
        self.assertEqual((rep["compacted"][0]["new_w"], rep["compacted"][0]["new_h"]), (200, 200))

    def test_verify_detects_corrupted_stream(self):
        """Sanity check: _verify_written must fail if the written compacted texels don't match the original."""
        data_dir = self.tmp / "game_corrupt"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[10:74, 10:74] = self._make_pattern(64, 64, seed=99)
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [
                    (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("T", img))),
                    (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("S", 0, 1, w, h, (10, 10, 64, 64)))),
                ],
            )
        )
        out_dir = self.tmp / "out_corrupt"
        ac.compact_game_data(
            data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), verify=True
        )
        sfile = out_dir / "sharedassets0.assets.compact.resS"
        b = bytearray(sfile.read_bytes())
        b[0] ^= 0xFF
        sfile.write_bytes(b)
        with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as nsf:
            tex_obj = self._read(ac.CID_TEXTURE2D, nsf.read_object_bytes(nsf.objects_by_pid[1]))
            corrupted = ac.decode_texture_rgba(tex_obj, out_dir, TEST_UNITY_VERSION, 19)
            self.assertFalse(np.array_equal(corrupted, img[10:74, 10:74]))

    # ---- Regression tests for Astra 6.3 review findings ----

    def test_finding1_ui_image_animclip_and_unreadable_spriterenderer(self):
        """Finding 1: MonoBehaviour (UI Image) with custom Material, AnimationClip with custom-shader target,
        untraceable AnimationClip, and unreadable SpriteRenderer must ALL fail closed."""
        import zlib

        data_dir = self.tmp / "game_f1"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=11)

        objs = [
            # Shaders & Materials
            (500, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default"})),
            (501, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Custom/DistortFX"})),
            (510, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "MatSafe", "m_Shader": {"m_FileID": 0, "m_PathID": 500}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (511, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "MatUnsafe", "m_Shader": {"m_FileID": 0, "m_PathID": 501}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            # 1: UI Image (MonoBehaviour) referencing Sprite 101 + unsafe Material 511 -> REJECTED
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("UIImageCustomMat", img))),
            (101, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_ui", 0, 1, w, h, (0, 0, 64, 64)))),
            (201, sf_mod.MONO_BEHAVIOUR_CID, b"\0" * 28 + struct.pack("<iq", 0, 101) + struct.pack("<iq", 0, 511)),
            # 2: AnimationClip animating Sprite 102 onto child "Body" whose SpriteRenderer uses unsafe Material 511 -> REJECTED
            (2, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("AnimUnsafeTex", img))),
            (102, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_anim_bad", 0, 2, w, h, (0, 0, 64, 64)))),
            (300, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "BossRoot"})),
            (301, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "Body"})),
            (302, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300}, "m_Children": [{"m_FileID": 0, "m_PathID": 303}],
            })),
            (303, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 301}, "m_Children": [],
            })),
            (304, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 301},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 511}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 0},
                "m_DrawMode": 0,
            })),
            (305, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "BadAttack",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": zlib.crc32(b"Body"), "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_SPRITE_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 102}],
                },
            })),
            (306, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "BadCtrl", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 305}],
            })),
            (307, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300}, "m_Controller": {"m_FileID": 0, "m_PathID": 306},
            })),
            # 3: AnimationClip animating Sprite 103 onto "SafeBody" using Sprites/Default -> ACCEPTED!
            (3, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("AnimSafeTex", img))),
            (103, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_anim_ok", 0, 3, w, h, (0, 0, 64, 64)))),
            (310, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "SafeRoot"})),
            (311, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 310}, "m_Children": [],
            })),
            (312, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 310},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 0},
                "m_DrawMode": 0,
            })),
            (313, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "GoodAttack",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": 0, "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_SPRITE_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 103}],
                },
            })),
            (314, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "GoodCtrl", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 313}],
            })),
            (315, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 310}, "m_Controller": {"m_FileID": 0, "m_PathID": 314},
            })),
            # 4: Unreadable/truncated SpriteRenderer referencing Sprite 104 -> REJECTED!
            (4, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("UnreadableSRTex", img))),
            (104, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_bad_sr", 0, 4, w, h, (0, 0, 64, 64)))),
            (320, ac.CID_SPRITE_RENDERER, struct.pack("<iq", 0, 0) + struct.pack("<iq", 0, 104)),  # truncated invalid SR!
            # 5: Untraceable AnimationClip (no Animator references it) -> REJECTED!
            (5, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("OrphanClipTex", img))),
            (105, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_orphan", 0, 5, w, h, (0, 0, 64, 64)))),
            (330, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "OrphanClip",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": 0, "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_SPRITE_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 105}],
                },
            })),
        ]
        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))
        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual([c["name"] for c in rep["compacted"]], ["AnimSafeTex"])
        sr_keys = rep["summary"]["skip_reasons"]
        self.assertIn("non-Sprite refs: MonoBehaviour.Shader(Custom/DistortFX)", sr_keys)
        self.assertIn("non-Sprite refs: AnimationClip.Shader(Custom/DistortFX)", sr_keys)
        self.assertIn("non-Sprite refs: SpriteRenderer(unreadable)", sr_keys)
        self.assertIn("non-Sprite refs: AnimationClip(untraceable-consumer)", sr_keys)

    def test_finding2_trim_opt_in_and_sliced_tiled_ui_exclusion(self):
        """Finding 2: --trim-fullrect defaults to False; when True, excludes Sliced/Tiled SpriteRenderers and MonoBehaviours."""
        data_dir = self.tmp / "game_f2"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[50:114, 50:114] = self._make_pattern(64, 64, seed=21)

        objs = [
            # 1: Simple quad (no non-simple consumer) -> trimmed ONLY when trim_fullrect=True
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SimpleQuad", img))),
            (11, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_simple", 0, 1, w, h, (0, 0, w, h), settings_raw=0))),
            (21, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 0}, "m_Materials": [],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 11}, "m_DrawMode": 0,
            })),
            # 2: Sliced SpriteRenderer (m_DrawMode=1) -> NEVER trimmed even with trim_fullrect=True!
            (2, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SlicedQuad", img))),
            (12, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_sliced", 0, 2, w, h, (0, 0, w, h), settings_raw=0))),
            (22, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 0}, "m_Materials": [],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 12}, "m_DrawMode": 1,
            })),
            # 3: MonoBehaviour (UI Image, untraceable draw mode) -> NEVER trimmed even with trim_fullrect=True!
            (3, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("UIQuad", img))),
            (13, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_ui", 0, 3, w, h, (0, 0, w, h), settings_raw=0))),
            (23, sf_mod.MONO_BEHAVIOUR_CID, b"\0" * 28 + struct.pack("<iq", 0, 13)),
        ]
        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))

        # Default config: trim_fullrect is False -> 0 trimmed, 0 compacted (full-size quads have 0% savings untrimmed).
        self.assertFalse(ac.CompactConfig().trim_fullrect)
        rep_def = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep_def["summary"]["textures_compacted"], 0)

        # Opt-in trim_fullrect=True: ONLY SimpleQuad is trimmed; SlicedQuad and UIQuad stay untrimmed!
        rep_trim = ac.compact_game_data(
            data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024, trim_fullrect=True), dry_run=True
        )
        self.assertEqual([c["name"] for c in rep_trim["compacted"]], ["SimpleQuad"])
        self.assertEqual(rep_trim["summary"]["sprites_trimmed"], 1)

    def test_finding3_already_packed_sprite_texture_rect_offset(self):
        """Finding 3: Trimming an already-packed Sprite by 2px must set textureRectOffset = old_offset + (2, 2)."""
        data_dir = self.tmp / "game_f3"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        # Packed sprite sits at atlas [20..120) x [30..130), opaque island inset by 2px at [22..118) x [32..128).
        img[32:128, 22:118] = self._make_pattern(96, 96, seed=33)

        sp = _make_quad_sprite_dict(
            "AlreadyPacked", 0, 1, w, h,
            rect=(1000.0, 2000.0, 100.0, 100.0),  # logical m_Rect in original sheet space (far from atlas coords!)
            tex_rect=(20.0, 30.0, 100.0, 100.0),  # packed atlas coords
            settings_raw=0x3,  # already packed=1, Rectangle=1
        )
        # Override textureRectOffset to (0, 0) as Unity stores for an untrimmed atlas-packed sprite
        # and align uvTransform to atlas coords (20..120, 30..130) centered on pivot (0.5, 0.5).
        sp["m_RD"]["textureRectOffset"] = {"x": 0.0, "y": 0.0}
        sp["m_RD"]["uvTransform"] = {"x": 100.0, "y": 70.0, "z": 100.0, "w": 80.0}
        # Set quad positions covering [-0.5..0.5] x [-0.5..0.5] in local units -> maps via uvTransform to [20..120] x [30..130]
        pts = [(-0.5, -0.5, 0.0), (-0.5, 0.5, 0.0), (0.5, 0.5, 0.0), (0.5, -0.5, 0.0)]
        pos_buf = b"".join(struct.pack("<3f", *p) for p in pts)
        sp["m_RD"]["m_VertexData"]["m_DataSize"] = pos_buf + b"\0" * ((-len(pos_buf)) % 16) + b"\0" * 32

        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("PackedSheet", img))),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, sp))],
            )
        )
        out_dir = self.tmp / "out_f3"
        rep = ac.compact_game_data(
            data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir,
            config=ac.CompactConfig(min_pixels=1024, trim_fullrect=True), verify=True,
        )
        self.assertEqual(rep["summary"]["sprites_trimmed"], 1)
        with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as nsf:
            sp_new = self._read(ac.CID_SPRITE, nsf.read_object_bytes(nsf.objects_by_pid[2]))
            self.assertEqual(sp_new["m_RD"]["textureRectOffset"], {"x": 2.0, "y": 2.0})
            self.assertEqual(sp_new["m_RD"]["textureRect"], {"x": 0.0, "y": 0.0, "width": 96.0, "height": 96.0})

    def test_finding4_rejects_non_allowlisted_texture_formats(self):
        """Finding 4: Rejects BC4 (26), RGBAHalf (17), Alpha8 (1), and R8 (63)."""
        data_dir = self.tmp / "game_f4"
        data_dir.mkdir()
        w, h = 256, 256
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:32, 0:32] = self._make_pattern(32, 32, seed=44)

        objs = []
        for idx, (fmt, name) in enumerate([(26, "BC4Tex"), (17, "RGBAHalfTex"), (1, "Alpha8Tex"), (63, "R8Tex")], start=1):
            objs.append((idx, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict(name, img, texture_format=fmt))))
            objs.append((100 + idx, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict(f"s{idx}", 0, idx, w, h, (0, 0, 32, 32)))))
        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))
        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep["summary"]["textures_compacted"], 0)
        for fmt in (26, 17, 1, 63):
            self.assertIn(f"unsupported TextureFormat {fmt}", rep["summary"]["skip_reasons"])

    def test_finding5_embedded_common_strings_big_endian_and_transitive_externals(self):
        """Finding 5: Embedded TypeTree common-string resolution, big-endian raw PPtr fallback, and transitive external discovery."""
        # 5A: Embedded TypeTree using common-string offset 688 -> "PPtr<Texture>"
        data_dir = self.tmp / "game_f5a"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=51)

        # Build Material class (cid=21) with embedded TypeTree referencing common strings 688, 700, 712, 724, 736!
        # Local string table: 0="CustomMat\0", 10="Base\0", 15="m_Tex\0"
        strbuf = b"CustomMat\0Base\0m_Tex\0"
        mat_embedded = (
            [
                (1, 0, 0, 0, 10, -1, 0),                    # CustomMat Base
                (1, 1, 0, 0x80000000 | 688, 15, 12, 0),     # PPtr<Texture> m_Tex (via common string 688!)
                (1, 2, 0, 0x80000000 | 724, 0x80000000 | 700, 4, 0),  # int m_FileID
                (1, 2, 0, 0x80000000 | 736, 0x80000000 | 712, 8, 0),  # SInt64 m_PathID
            ],
            strbuf,
        )
        # Put Texture2D + Sprite in sharedassets0.assets, and put Material with embedded TypeTree in a NONSTANDARD
        # external file "custom_ext_pack.bin" referenced ONLY via sharedassets0.assets's m_Externals (also tests 5C!).
        (data_dir / "custom_ext_pack.bin").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(50, 21, struct.pack("<iq", 1, 1))],
                externals=["sharedassets0.assets"],
                embedded_trees={21: mat_embedded},
            )
        )
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("ExtMatTex", img))),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s", 0, 1, w, h, (0, 0, 64, 64))))],
                externals=["custom_ext_pack.bin"],
            )
        )
        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep["summary"]["textures_compacted"], 0)
        self.assertIn("non-Sprite refs: Material", rep["summary"]["skip_reasons"])

        # 5B: Big-endian raw PPtr fallback finds big-endian (fid=1, pid=1) in MonoBehaviour!
        be_raw = b"\0" * 28 + struct.pack(">iq", 1, 777)
        hits_be = ac._scan_raw_pptrs(be_raw, 28, {1: np.array([777], dtype=np.int64)}, big_endian=True)
        self.assertEqual(hits_be, {(1, 777)})
        hits_le = ac._scan_raw_pptrs(be_raw, 28, {1: np.array([777], dtype=np.int64)}, big_endian=False)
        self.assertEqual(hits_le, set())

    def test_finding6_path_containment_and_atomic_stage_cleanup(self):
        """Finding 6: Rejects --out aliasing/containing --data, rejects .. stream traversal, and cleans up on verify failure."""
        data_dir = self.tmp / "game_f6"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=61)
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SafeTex", img))),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("s", 0, 1, w, h, (0, 0, 64, 64))))],
            )
        )

        # 6A: --out == --data, parent of --data, or inside --data must be rejected.
        for bad_out in (data_dir, data_dir.parent, data_dir / "sub_out"):
            with self.assertRaises(ac.CompactError):
                ac.compact_game_data(data_dir, out_dir=bad_out, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024))

        # 6B: Stream path traversal ("../escape.resS") must be rejected even if file exists outside data_dir.
        (self.tmp / "escape.resS").write_bytes(b"\0" * 16)
        with self.assertRaises(ac.CompactError):
            ac._read_stream_bytes(data_dir, "../escape.resS", 0, 16)

        # 6C: Forced verification failure must leave out_dir clean with zero published or temp files.
        out_dir = self.tmp / "out_f6_fail"
        orig_verify = ac._verify_written

        def failing_verify(*args, **kwargs):
            raise ac.CompactError("forced verification failure")

        ac._verify_written = failing_verify
        try:
            with self.assertRaises(ac.CompactError):
                ac.compact_game_data(
                    data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir,
                    config=ac.CompactConfig(min_pixels=1024), verify=True,
                )
        finally:
            ac._verify_written = orig_verify
        self.assertEqual(list(out_dir.iterdir()), [])

    def test_finding7_uv_wrap_rejection_and_verify_catches_displacement_and_offset(self):
        """Finding 7: Rejects out-of-[0,1] Repeat UVs, and _verify_written catches 0.25-unit vertex displacement and bogus textureRectOffset."""
        # 7A: Sprite with UV > 1.0 (Repeat-wrapped) must be rejected.
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=71)
        sp_wrap = _make_quad_sprite_dict("WrapSprite", 0, 1, w, h, (0, 0, 64, 64), populate_uv_stream=True)
        # Overwrite UV[0] to u = 1.25 (wrapping outside [0, 1]).
        vbuf = bytearray(sp_wrap["m_RD"]["m_VertexData"]["m_DataSize"])
        uv_off = (4 * 12 + 15) & ~15
        struct.pack_into("<2f", vbuf, uv_off, 1.25, 0.0)
        sp_wrap["m_RD"]["m_VertexData"]["m_DataSize"] = bytes(vbuf)
        g_wrap, err = ac.decode_sprite_geometry("sharedassets0.assets", 2, sp_wrap, w, h)
        self.assertIsNone(g_wrap)
        self.assertIn("out of [0,1]", err or "")

        # 7B: _verify_written must catch BOTH a 0.25-unit vertex displacement AND a bogus textureRectOffset = 888!
        data_dir = self.tmp / "game_f7"
        data_dir.mkdir()
        img2 = np.zeros((h, w, 4), dtype=np.uint8)
        img2[100:164, 100:164] = self._make_pattern(64, 64, seed=72)
        tex_raw = self._ser(ac.CID_TEXTURE2D, _make_tex_dict("TrimVerifyTex", img2))
        sp_raw = self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("TrimVerifySp", 0, 1, w, h, (0, 0, w, h), settings_raw=0))
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [(1, ac.CID_TEXTURE2D, tex_raw), (2, ac.CID_SPRITE, sp_raw)])
        )
        out_dir = self.tmp / "out_f7"
        ac.compact_game_data(
            data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir,
            config=ac.CompactConfig(min_pixels=1024, trim_fullrect=True), verify=True,
        )

        # Build verify inputs from disk and tamper (i) vertex position by +0.25 units, (ii) textureRectOffset = 888.
        loader = rtts.SchemaLoader(self.schemas_dir)
        orig_sf = sf_mod.SerializedFile.open(data_dir / "sharedassets0.assets", schema_loader=loader)
        try:
            orig_files = {"sharedassets0.assets": ("sharedassets0.assets", data_dir / "sharedassets0.assets", orig_sf, self.schema)}
            sp_orig = self._read(ac.CID_SPRITE, sp_raw)
            g_orig, _ = ac.decode_sprite_geometry("sharedassets0.assets", 2, sp_orig, w, h)
            assert g_orig is not None
            plan = [{
                "tex_key": "sharedassets0.assets", "tex_pid": 1, "tex_name": "TrimVerifyTex",
                "orig_w": w, "orig_h": h, "new_w": 64, "new_h": 64,
                "sprites": [{
                    "file_key": "sharedassets0.assets", "path_id": 2, "name": "TrimVerifySp",
                    "orig_positions": list(g_orig.positions), "orig_uvs": list(g_orig.uvs),
                    "orig_uvx": g_orig.orig_uvx, "orig_tr_x": 0.0, "orig_tr_y": 0.0,
                    "orig_tr_w": float(w), "orig_tr_h": float(h),
                    "orig_tro_x": 0.0, "orig_tro_y": 0.0,
                    "sx0": 100, "sy0": 100, "sx1": 164, "sy1": 164,
                    "orig_sx0": 0, "orig_sy0": 0, "orig_sx1": w, "orig_sy1": h,
                    "dx0": 0, "dy0": 0, "trimmed": True,
                }],
            }]
            mods = {"sharedassets0.assets": {1: b"", 2: b""}}

            # Case (i): tamper vertex position by +0.25 AND shift uvTransform to match so naive UV check would miss it!
            t1_dir = self.tmp / "tamper_pos"
            t1_dir.mkdir()
            (t1_dir / "sharedassets0.assets.compact.resS").write_bytes((out_dir / "sharedassets0.assets.compact.resS").read_bytes())
            with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as good_sf:
                sp_tamper = self._read(ac.CID_SPRITE, good_sf.read_object_bytes(good_sf.objects_by_pid[2]))
                vbuf = bytearray(sp_tamper["m_RD"]["m_VertexData"]["m_DataSize"])
                for i in range(4):
                    px, py, pz = struct.unpack_from("<3f", vbuf, i * 12)
                    struct.pack_into("<3f", vbuf, i * 12, px + 0.25, py, pz)
                sp_tamper["m_RD"]["m_VertexData"]["m_DataSize"] = bytes(vbuf)
                sp_tamper["m_RD"]["uvTransform"]["y"] -= 25.0  # compensates uvTransform!
                (t1_dir / "sharedassets0.assets").write_bytes(good_sf.rewrite({2: self._ser(ac.CID_SPRITE, sp_tamper)}))
            with self.assertRaisesRegex(ac.CompactError, "trimmed vertex"):
                ac._verify_written(data_dir, t1_dir, orig_files, mods, plan, loader)

            # Case (ii): tamper textureRectOffset = 888!
            t2_dir = self.tmp / "tamper_tro"
            t2_dir.mkdir()
            (t2_dir / "sharedassets0.assets.compact.resS").write_bytes((out_dir / "sharedassets0.assets.compact.resS").read_bytes())
            with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as good_sf:
                sp_tamper2 = self._read(ac.CID_SPRITE, good_sf.read_object_bytes(good_sf.objects_by_pid[2]))
                sp_tamper2["m_RD"]["textureRectOffset"]["x"] = 888.0
                (t2_dir / "sharedassets0.assets").write_bytes(good_sf.rewrite({2: self._ser(ac.CID_SPRITE, sp_tamper2)}))
            with self.assertRaisesRegex(ac.CompactError, "textureRectOffset"):
                ac._verify_written(data_dir, t2_dir, orig_files, mods, plan, loader)
        finally:
            orig_sf.close()

    def test_r2_finding1_unresolved_monobehaviour_and_unreadable_animator_unmasked(self):
        """R2 Finding 1: Unresolved MonoBehaviour animation targets fail closed; unreadable Animator is never masked."""
        data_dir = self.tmp / "game_r2_f1"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=101)

        objs = [
            (500, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default", "m_ParsedForm": {"m_Name": "Sprites/Default"}})),
            (510, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SafeMat", "m_Shader": {"m_FileID": 0, "m_PathID": 500}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            # Case A: Clip with unresolved MonoBehaviour binding on a valid Animator -> REJECTED + no trim!
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("UnresolvedMBAnimTex", img))),
            (101, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_unres_mb", 0, 1, w, h, (0, 0, 64, 64)))),
            (200, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "UIRoot"})),
            (201, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {"m_GameObject": {"m_FileID": 0, "m_PathID": 200}, "m_Children": []})),
            (202, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "MissingMBClip",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": zlib.crc32(b"MissingChild"), "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": sf_mod.MONO_BEHAVIOUR_CID, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 101}],
                },
            })),
            (203, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "UICtrl", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 202}],
            })),
            (204, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 200}, "m_Controller": {"m_FileID": 0, "m_PathID": 203},
            })),
            # Case B: One valid safe Animator + one unreadable/truncated Animator referencing SAME controller -> REJECTED!
            (2, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("MaskedUnreadableAnimTex", img))),
            (102, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_masked", 0, 2, w, h, (0, 0, 64, 64)))),
            (300, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "SafeBoss"})),
            (301, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {"m_GameObject": {"m_FileID": 0, "m_PathID": 300}, "m_Children": []})),
            (302, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 0},
                "m_DrawMode": 0,
            })),
            (303, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "SharedClip",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": 0, "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_SPRITE_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 102}],
                },
            })),
            (304, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "SharedCtrl", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 303}],
            })),
            # Valid safe Animator referencing SharedCtrl:
            (305, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300}, "m_Controller": {"m_FileID": 0, "m_PathID": 304},
            })),
            # Unreadable/truncated Animator (16 bytes < 24-byte schema) containing m_Controller=(0, 304) at 4-byte offset:
            (306, ac.CID_ANIMATOR, b"\0\0\0\0" + struct.pack("<iq", 0, 304)),
        ]
        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))
        rep = ac.compact_game_data(
            data_dir, schemas_dir=self.schemas_dir,
            config=ac.CompactConfig(min_pixels=1024, trim_fullrect=True), dry_run=True,
        )
        self.assertEqual(rep["summary"]["textures_compacted"], 0)
        sr = rep["summary"]["skip_reasons"]
        self.assertIn("non-Sprite refs: AnimationClip(unresolved-target)", sr)
        self.assertIn("non-Sprite refs: Animator(unreadable)", sr)

        # Case C: Completely truncated 4-byte unreadable Animator (cannot even raw-scan a PPtr) fails closed on file!
        data_dir_c = self.tmp / "game_r2_f1_c"
        data_dir_c.mkdir()
        objs_c = [
            (500, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default", "m_ParsedForm": {"m_Name": "Sprites/Default"}})),
            (510, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SafeMat", "m_Shader": {"m_FileID": 0, "m_PathID": 500}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (2, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SafeTexWithCorruptAnim", img))),
            (102, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_c", 0, 2, w, h, (0, 0, 64, 64)))),
            (300, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "SafeBoss"})),
            (301, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {"m_GameObject": {"m_FileID": 0, "m_PathID": 300}, "m_Children": []})),
            (302, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 0}, "m_DrawMode": 0,
            })),
            (303, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "SharedClip",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": 0, "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_SPRITE_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 102}],
                },
            })),
            (304, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "SharedCtrl", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 303}],
            })),
            (305, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300}, "m_Controller": {"m_FileID": 0, "m_PathID": 304},
            })),
            (306, ac.CID_ANIMATOR, b"\xDE\xAD\xBE\xEF"),  # totally corrupt 4-byte Animator -> unscannable fail-closed!
        ]
        (data_dir_c / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs_c))
        rep_c = ac.compact_game_data(data_dir_c, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep_c["summary"]["textures_compacted"], 0)
        self.assertIn("non-Sprite refs: Animator(unreadable)", rep_c["summary"]["skip_reasons"])

    def test_r2_finding2_animated_material_swaps(self):
        """R2 Finding 2: AnimationClip Material swaps taint both animated Sprites and static Sprites on targeted GOs."""
        data_dir = self.tmp / "game_r2_f2"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=102)

        objs = [
            (500, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default", "m_ParsedForm": {"m_Name": "Sprites/Default"}})),
            (501, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Custom/SwapFX", "m_ParsedForm": {"m_Name": "Custom/SwapFX"}})),
            (510, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SafeMat", "m_Shader": {"m_FileID": 0, "m_PathID": 500}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (511, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SwapFXMat", "m_Shader": {"m_FileID": 0, "m_PathID": 501}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            # Case A: Clip swaps BOTH Sprite 101 AND Material 511 on a safe SpriteRenderer -> REJECTED!
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("AnimBothTex", img))),
            (101, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_both", 0, 1, w, h, (0, 0, 64, 64)))),
            (200, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "RootA"})),
            (201, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {"m_GameObject": {"m_FileID": 0, "m_PathID": 200}, "m_Children": []})),
            (202, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 200},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 0}, "m_DrawMode": 0,
            })),
            (203, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "ClipBoth",
                "m_ClipBindingConstant": {
                    "genericBindings": [
                        {"path": 0, "attribute": 0, "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_SPRITE_RENDERER, "isPPtrCurve": 1},
                        {"path": 0, "attribute": 0, "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_RENDERER, "isPPtrCurve": 1},
                    ],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 101}, {"m_FileID": 0, "m_PathID": 511}],
                },
            })),
            (204, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "CtrlA", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 203}],
            })),
            (205, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 200}, "m_Controller": {"m_FileID": 0, "m_PathID": 204},
            })),
            # Case B: Static Sprite 102 on SafeMat SR whose GO's Material is swapped dynamically by ClipMatOnly -> REJECTED!
            (2, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("StaticMatSwappedTex", img))),
            (102, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_static_swap", 0, 2, w, h, (0, 0, 64, 64)))),
            (300, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "RootB"})),
            (301, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "SwappedChild"})),
            (302, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "UntouchedChild"})),
            (303, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300},
                "m_Children": [{"m_FileID": 0, "m_PathID": 304}, {"m_FileID": 0, "m_PathID": 305}],
            })),
            (304, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {"m_GameObject": {"m_FileID": 0, "m_PathID": 301}, "m_Children": []})),
            (305, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {"m_GameObject": {"m_FileID": 0, "m_PathID": 302}, "m_Children": []})),
            (306, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 301},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 102}, "m_DrawMode": 0,
            })),
            (307, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "ClipMatOnly",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": zlib.crc32(b"SwappedChild"), "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 511}],
                },
            })),
            (308, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "CtrlB", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 307}],
            })),
            (309, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 300}, "m_Controller": {"m_FileID": 0, "m_PathID": 308},
            })),
            # Case C (Control): UntouchedChild static Sprite 103 with SafeMat -> ACCEPTED!
            (3, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("ControlSafeTex", img))),
            (103, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_ctrl_ok", 0, 3, w, h, (0, 0, 64, 64)))),
            (310, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 302},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 103}, "m_DrawMode": 0,
            })),
        ]
        (data_dir / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs))
        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual([c["name"] for c in rep["compacted"]], ["ControlSafeTex"])
        self.assertEqual(rep["summary"]["skip_reasons"].get("non-Sprite refs: AnimationClip.AnimatedMaterial(Custom/SwapFX)"), 2)

    def test_r2_finding3_transactional_rollback_and_symlink_junction_rejection(self):
        """R2 Finding 3: Streams publish before assets, mid-publish failure rolls back completely, junctions/symlinks rejected."""
        import subprocess
        from unittest.mock import patch

        data_dir = self.tmp / "game_r2_f3"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=103)
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("RollbackTex", img))),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_rb", 0, 1, w, h, (0, 0, 64, 64))))],
            )
        )

        # 3A: Pre-existing files in out_dir: fail on publishing .assets (after .compact.resS has already replaced) -> full rollback!
        out_dir = self.tmp / "out_r2_f3_existing"
        out_dir.mkdir()
        (out_dir / "sharedassets0.assets").write_bytes(b"SENTINEL_OLD_ASSETS")
        (out_dir / "sharedassets0.assets.compact.resS").write_bytes(b"SENTINEL_OLD_STREAM")

        real_replace = os.replace
        publish_dsts: list[str] = []

        def flaky_replace(src, dst):
            src_p, dst_p = Path(src), Path(dst)
            # Only intercept forward publishes from stage_dir -> out_dir (not backup moves or rollbacks).
            if ".atlas-compact-stage-" in str(src_p) and ".rollback-backup" not in str(src_p) and dst_p.parent == out_dir:
                publish_dsts.append(dst_p.name)
                if dst_p.name == "sharedassets0.assets":
                    raise OSError("simulated mid-publish disk error")
            return real_replace(src, dst)

        with patch("atlas_compact.os.replace", side_effect=flaky_replace):
            with self.assertRaisesRegex(OSError, "simulated mid-publish"):
                ac.compact_game_data(
                    data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir,
                    config=ac.CompactConfig(min_pixels=1024), verify=True,
                )
        # Verify .compact.resS was published BEFORE .assets!
        self.assertEqual(publish_dsts, ["sharedassets0.assets.compact.resS", "sharedassets0.assets"])
        # Verify BOTH pre-existing files were restored byte-for-byte and zero staging leftovers remain!
        self.assertEqual((out_dir / "sharedassets0.assets").read_bytes(), b"SENTINEL_OLD_ASSETS")
        self.assertEqual((out_dir / "sharedassets0.assets.compact.resS").read_bytes(), b"SENTINEL_OLD_STREAM")
        self.assertEqual(sorted(p.name for p in out_dir.iterdir()), ["sharedassets0.assets", "sharedassets0.assets.compact.resS"])

        # 3B: Empty out_dir: fail on publishing .assets -> newly created .compact.resS is unlinked on rollback!
        out_empty = self.tmp / "out_r2_f3_empty"
        out_empty.mkdir()

        def flaky_replace_empty(src, dst):
            src_p, dst_p = Path(src), Path(dst)
            if ".atlas-compact-stage-" in str(src_p) and ".rollback-backup" not in str(src_p) and dst_p.parent == out_empty:
                if dst_p.name == "sharedassets0.assets":
                    raise OSError("simulated empty-out error")
            return real_replace(src, dst)

        with patch("atlas_compact.os.replace", side_effect=flaky_replace_empty):
            with self.assertRaisesRegex(OSError, "simulated empty-out"):
                ac.compact_game_data(
                    data_dir, out_dir=out_empty, schemas_dir=self.schemas_dir,
                    config=ac.CompactConfig(min_pixels=1024), verify=True,
                )
        self.assertEqual(list(out_empty.iterdir()), [])

        # 3C: Symlink / Windows NTFS junction inside out_dir must be rejected before staging/publishing!
        outside = self.tmp / "outside_escape"
        outside.mkdir()
        link_out = self.tmp / "out_r2_f3_link"
        created_link = False
        if os.name == "nt":
            res = subprocess.run(["cmd", "/c", "mklink", "/J", str(link_out), str(outside)], capture_output=True)
            created_link = res.returncode == 0
        else:
            os.symlink(outside, link_out)
            created_link = True
        self.assertTrue(created_link, "failed to create test junction/symlink")
        try:
            with self.assertRaisesRegex(ac.CompactError, "symlink/reparse point"):
                ac.compact_game_data(
                    data_dir, out_dir=link_out, schemas_dir=self.schemas_dir,
                    config=ac.CompactConfig(min_pixels=1024), verify=True,
                )
            self.assertEqual(list(outside.iterdir()), [])
        finally:
            if os.name == "nt":
                subprocess.run(["cmd", "/c", "rmdir", str(link_out)], capture_output=True)
            elif link_out.is_symlink():
                link_out.unlink()

        # Also test a junction/symlink as a subdirectory inside out_dir (Resources -> outside)!
        data_sub = self.tmp / "game_r2_f3_sub"
        (data_sub / "Resources").mkdir(parents=True)
        (data_sub / "Resources" / "subpack").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("SubTex", img))),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_sub", 0, 1, w, h, (0, 0, 64, 64))))],
            )
        )
        out_sub = self.tmp / "out_r2_f3_sub"
        out_sub.mkdir()
        sub_link = out_sub / "Resources"
        if os.name == "nt":
            res = subprocess.run(["cmd", "/c", "mklink", "/J", str(sub_link), str(outside)], capture_output=True)
            self.assertEqual(res.returncode, 0)
        else:
            os.symlink(outside, sub_link)
        try:
            with self.assertRaisesRegex(ac.CompactError, "symlink/reparse point"):
                ac.compact_game_data(
                    data_sub, out_dir=out_sub, schemas_dir=self.schemas_dir,
                    config=ac.CompactConfig(min_pixels=1024), verify=True,
                )
            self.assertEqual(list(outside.iterdir()), [])
        finally:
            if os.name == "nt":
                subprocess.run(["cmd", "/c", "rmdir", str(sub_link)], capture_output=True)
            elif sub_link.is_symlink():
                sub_link.unlink()

    def test_r2_finding4_bcdec_exact_dxt1_and_dxt5_decode(self):
        """R2 Finding 4: DXT1/DXT5 decode matches runtime/render/bc_decode.cpp (bcdec) bit-for-bit (00180000... -> red=25)."""
        # BC1 block 0018000000000000: c0=0x1800 (r0=3, g0=0, b0=0), c1=0, all indices=0 -> red = (3*527+23)>>6 = 25!
        bc1_blk = bytes.fromhex("0018000000000000")
        tex_dxt1 = {
            "m_Name": "BC1Exact", "m_Width": 4, "m_Height": 4, "m_TextureFormat": ac.TF_DXT1,
            "m_StreamData": {"offset": 0, "size": 0, "path": ""}, "image data": bc1_blk,
        }
        rgba1 = ac.decode_texture_rgba(tex_dxt1, self.tmp, TEST_UNITY_VERSION, 19)
        self.assertEqual(rgba1.shape, (4, 4, 4))
        self.assertTrue(np.all(rgba1 == np.array([25, 0, 0, 255], dtype=np.uint8)))

        # BC1A mode (c0 <= c1): c0=0x0000, c1=0x1800 -> idx 2 = 1/2*(0+r1) = ((3)*1053+125)>>8 = 12, idx 3 = transparent (0,0,0,0)
        bc1a_blk = struct.pack("<HHI", 0x0000, 0x1800, 0b11_10_01_00)
        rgba1a = ac.decode_bc1_bcdec(bc1a_blk, 4, 4)
        self.assertEqual(tuple(int(x) for x in rgba1a[0, 0]), (0, 0, 0, 255))
        self.assertEqual(tuple(int(x) for x in rgba1a[0, 1]), (25, 0, 0, 255))
        self.assertEqual(tuple(int(x) for x in rgba1a[0, 2]), (12, 0, 0, 255))
        self.assertEqual(tuple(int(x) for x in rgba1a[0, 3]), (0, 0, 0, 0))

        # BC3 (DXT5): smooth alpha (a0=200, a1=100 -> idx 2 = (6*200+100)//7 = 185) + color block 0018000000000000 (red=25)
        alpha_blk = struct.pack("<BB", 200, 100) + (2 | (7 << 3)).to_bytes(6, "little")
        bc3_blk = alpha_blk + bc1_blk
        tex_dxt5 = {
            "m_Name": "BC3Exact", "m_Width": 4, "m_Height": 4, "m_TextureFormat": ac.TF_DXT5,
            "m_StreamData": {"offset": 0, "size": 0, "path": ""}, "image data": bc3_blk,
        }
        rgba3 = ac.decode_texture_rgba(tex_dxt5, self.tmp, TEST_UNITY_VERSION, 19)
        self.assertEqual(tuple(int(x) for x in rgba3[0, 0]), (25, 0, 0, 185))
        self.assertEqual(tuple(int(x) for x in rgba3[0, 1]), (25, 0, 0, (200 + 6 * 100) // 7))

        # End-to-end compaction + --verify on a sparse 256x256 DXT1 texture preserves red=25!
        data_dir = self.tmp / "game_r2_f4"
        data_dir.mkdir()
        w, h = 256, 256
        blocks = bytearray((w // 4) * (h // 4) * 8)
        for by in range(16):
            for bx in range(16):
                off = (by * (w // 4) + bx) * 8
                blocks[off:off + 8] = bc1_blk
        td = _make_tex_dict("SparseDXT1", np.zeros((4, 4, 4), dtype=np.uint8))
        td["m_Width"] = w
        td["m_Height"] = h
        td["m_TextureFormat"] = ac.TF_DXT1
        td["m_CompleteImageSize"] = len(blocks)
        td["image data"] = bytes(blocks)
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, td)),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_dxt1", 0, 1, w, h, (0, 0, 64, 64))))],
            )
        )
        out_dir = self.tmp / "out_r2_f4"
        rep = ac.compact_game_data(
            data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir,
            config=ac.CompactConfig(min_pixels=1024), verify=True,
        )
        self.assertEqual(rep["summary"]["textures_compacted"], 1)
        self.assertTrue(rep["verified"])
        with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as nsf:
            ntex = self._read(ac.CID_TEXTURE2D, nsf.read_object_bytes(nsf.objects_by_pid[1]))
            nrgba = ac.decode_texture_rgba(ntex, out_dir, TEST_UNITY_VERSION, 19)
            self.assertEqual(tuple(int(x) for x in nrgba[0, 0]), (25, 0, 0, 255))

    def test_r2_finding5_strict_float32_and_finite_verify(self):
        """R2 Finding 5: _verify_written rejects NaN/Inf floats AND sub-millipixel (5e-4) textureRectOffset drift."""
        data_dir = self.tmp / "game_r2_f5"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[100:164, 100:164] = self._make_pattern(64, 64, seed=105)
        tex_raw = self._ser(ac.CID_TEXTURE2D, _make_tex_dict("StrictFloatTex", img))
        sp_raw = self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("StrictFloatSp", 0, 1, w, h, (0, 0, w, h), settings_raw=0))
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [(1, ac.CID_TEXTURE2D, tex_raw), (2, ac.CID_SPRITE, sp_raw)])
        )
        out_dir = self.tmp / "out_r2_f5"
        ac.compact_game_data(
            data_dir, out_dir=out_dir, schemas_dir=self.schemas_dir,
            config=ac.CompactConfig(min_pixels=1024, trim_fullrect=True), verify=True,
        )

        loader = rtts.SchemaLoader(self.schemas_dir)
        orig_sf = sf_mod.SerializedFile.open(data_dir / "sharedassets0.assets", schema_loader=loader)
        try:
            orig_files = {"sharedassets0.assets": ("sharedassets0.assets", data_dir / "sharedassets0.assets", orig_sf, self.schema)}
            sp_orig = self._read(ac.CID_SPRITE, sp_raw)
            g_orig, _ = ac.decode_sprite_geometry("sharedassets0.assets", 2, sp_orig, w, h)
            assert g_orig is not None
            plan = [{
                "tex_key": "sharedassets0.assets", "tex_pid": 1, "tex_name": "StrictFloatTex",
                "orig_w": w, "orig_h": h, "new_w": 64, "new_h": 64,
                "sprites": [{
                    "file_key": "sharedassets0.assets", "path_id": 2, "name": "StrictFloatSp",
                    "orig_positions": list(g_orig.positions), "orig_uvs": list(g_orig.uvs),
                    "orig_uvx": g_orig.orig_uvx, "orig_tr_x": 0.0, "orig_tr_y": 0.0,
                    "orig_tr_w": float(w), "orig_tr_h": float(h),
                    "orig_tro_x": 0.0, "orig_tro_y": 0.0,
                    "sx0": 100, "sy0": 100, "sx1": 164, "sy1": 164,
                    "orig_sx0": 0, "orig_sy0": 0, "orig_sx1": w, "orig_sy1": h,
                    "dx0": 0, "dy0": 0, "trimmed": True,
                }],
            }]
            mods = {"sharedassets0.assets": {1: b"", 2: b""}}

            # Case (i): NaN in textureRectOffset -> rejected!
            t_nan = self.tmp / "tamper_nan"
            t_nan.mkdir()
            (t_nan / "sharedassets0.assets.compact.resS").write_bytes((out_dir / "sharedassets0.assets.compact.resS").read_bytes())
            with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as good_sf:
                sp_t = self._read(ac.CID_SPRITE, good_sf.read_object_bytes(good_sf.objects_by_pid[2]))
                sp_t["m_RD"]["textureRectOffset"]["x"] = float("nan")
                (t_nan / "sharedassets0.assets").write_bytes(good_sf.rewrite({2: self._ser(ac.CID_SPRITE, sp_t)}))
            with self.assertRaisesRegex(ac.CompactError, "non-finite"):
                ac._verify_written(data_dir, t_nan, orig_files, mods, plan, loader)

            # Case (ii): 5e-4 drift in textureRectOffset (smaller than old 1e-3 slack) -> rejected!
            t_drift = self.tmp / "tamper_drift"
            t_drift.mkdir()
            (t_drift / "sharedassets0.assets.compact.resS").write_bytes((out_dir / "sharedassets0.assets.compact.resS").read_bytes())
            with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as good_sf:
                sp_t2 = self._read(ac.CID_SPRITE, good_sf.read_object_bytes(good_sf.objects_by_pid[2]))
                sp_t2["m_RD"]["textureRectOffset"]["x"] += 5e-4
                (t_drift / "sharedassets0.assets").write_bytes(good_sf.rewrite({2: self._ser(ac.CID_SPRITE, sp_t2)}))
            with self.assertRaisesRegex(ac.CompactError, "textureRectOffset"):
                ac._verify_written(data_dir, t_drift, orig_files, mods, plan, loader)

            # Case (iii): Inf in uvTransform -> rejected!
            t_inf = self.tmp / "tamper_inf"
            t_inf.mkdir()
            (t_inf / "sharedassets0.assets.compact.resS").write_bytes((out_dir / "sharedassets0.assets.compact.resS").read_bytes())
            with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as good_sf:
                sp_t3 = self._read(ac.CID_SPRITE, good_sf.read_object_bytes(good_sf.objects_by_pid[2]))
                sp_t3["m_RD"]["uvTransform"]["y"] = float("inf")
                (t_inf / "sharedassets0.assets").write_bytes(good_sf.rewrite({2: self._ser(ac.CID_SPRITE, sp_t3)}))
            with self.assertRaisesRegex(ac.CompactError, "non-finite"):
                ac._verify_written(data_dir, t_inf, orig_files, mods, plan, loader)
        finally:
            orig_sf.close()

    def test_r3_finding1_transitive_unscannable_animator(self):
        """R3 Finding 1: Unscannable Animator in file A transitively taints clip in file C via A -> B -> C externals."""
        data_dir = self.tmp / "game_r3_f1"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=201)

        # File C (sharedassets2.assets): Texture + Sprite + Sprite-animating Clip
        objs_c = [
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("TransitiveClipTex", img))),
            (10, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_trans", 0, 1, w, h, (0, 0, 64, 64)))),
            (20, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "ClipInC",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": 0, "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_SPRITE_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 10}],
                },
            })),
        ]
        (data_dir / "sharedassets2.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs_c))

        # File B (sharedassets1.assets -> external sharedassets2.assets): AnimatorController referencing Clip 20 in file C
        objs_b = [
            (30, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "CtrlInB", "m_AnimationClips": [{"m_FileID": 1, "m_PathID": 20}],
            })),
        ]
        (data_dir / "sharedassets1.assets").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs_b, externals=["sharedassets2.assets"])
        )

        # File A (level0 -> external sharedassets1.assets ONLY): valid safe Animator + 4-byte unscannable Animator!
        objs_a = [
            (500, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default", "m_ParsedForm": {"m_Name": "Sprites/Default"}})),
            (510, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SafeMat", "m_Shader": {"m_FileID": 0, "m_PathID": 500}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (100, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "Boss"})),
            (101, ac.CID_TRANSFORM, self._ser(ac.CID_TRANSFORM, {"m_GameObject": {"m_FileID": 0, "m_PathID": 100}, "m_Children": []})),
            (102, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 100},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 0}, "m_DrawMode": 0,
            })),
            (103, ac.CID_ANIMATOR, self._ser(ac.CID_ANIMATOR, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 100}, "m_Controller": {"m_FileID": 1, "m_PathID": 30},
            })),
            (104, ac.CID_ANIMATOR, b"\xCA\xFE\xBA\xBE"),  # unscannable Animator in A; C is 2 hops away!
        ]
        (data_dir / "level0").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs_a, externals=["sharedassets1.assets"])
        )

        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep["summary"]["textures_compacted"], 0)
        self.assertIn("non-Sprite refs: Animator(unreadable)", rep["summary"]["skip_reasons"])

    def test_r3_finding2_truncated_animator_with_material_only_unsafe_clip(self):
        """R3 Finding 2: Truncated/unscannable Animator + material-only unsafe clip taints static SpriteRenderers."""
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=202)

        # Case A: Single file with static safe SpriteRenderer, material-only unsafe clip, and truncated 16-byte Animator.
        data_a = self.tmp / "game_r3_f2_a"
        data_a.mkdir()
        objs_a = [
            (500, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default", "m_ParsedForm": {"m_Name": "Sprites/Default"}})),
            (501, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Custom/SwapFX", "m_ParsedForm": {"m_Name": "Custom/SwapFX"}})),
            (510, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SafeMat", "m_Shader": {"m_FileID": 0, "m_PathID": 500}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (511, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SwapFXMat", "m_Shader": {"m_FileID": 0, "m_PathID": 501}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("StaticTexUnderTruncAnim", img))),
            (10, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_static", 0, 1, w, h, (0, 0, 64, 64)))),
            (100, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "Hero"})),
            (101, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 100},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 10}, "m_DrawMode": 0,
            })),
            # Material-only clip (no Sprite in pptrCurveMapping!)
            (200, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "MatOnlySwap",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": 0, "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 511}],
                },
            })),
            (201, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "MatCtrl", "m_AnimationClips": [{"m_FileID": 0, "m_PathID": 200}],
            })),
            # Truncated 16-byte Animator raw-referencing controller 201 (without valid m_GameObject)
            (202, ac.CID_ANIMATOR, b"\0\0\0\0" + struct.pack("<iq", 0, 201)),
        ]
        (data_a / "sharedassets0.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, objs_a))
        rep_a = ac.compact_game_data(data_a, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep_a["summary"]["textures_compacted"], 0)
        self.assertIn("non-Sprite refs: AnimationClip.AnimatedMaterial(Custom/SwapFX)", rep_a["summary"]["skip_reasons"])

        # Case B: Transitive 3-file unscannable 4-byte Animator in level0 -> sharedassets1 (ctrl) -> sharedassets2 (mat-only clip).
        data_b = self.tmp / "game_r3_f2_b"
        data_b.mkdir()
        (data_b / "sharedassets2.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [
            (501, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Custom/SwapFX", "m_ParsedForm": {"m_Name": "Custom/SwapFX"}})),
            (511, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SwapFXMat", "m_Shader": {"m_FileID": 0, "m_PathID": 501}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (200, ac.CID_ANIMATION_CLIP, self._ser(ac.CID_ANIMATION_CLIP, {
                "m_Name": "MatOnlySwapC",
                "m_ClipBindingConstant": {
                    "genericBindings": [{
                        "path": 0, "attribute": 0,
                        "script": {"m_FileID": 0, "m_PathID": 0}, "typeID": ac.CID_RENDERER, "isPPtrCurve": 1,
                    }],
                    "pptrCurveMapping": [{"m_FileID": 0, "m_PathID": 511}],
                },
            })),
        ]))
        (data_b / "sharedassets1.assets").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [
            (201, ac.CID_ANIMATOR_CONTROLLER, self._ser(ac.CID_ANIMATOR_CONTROLLER, {
                "m_Name": "MatCtrlB", "m_AnimationClips": [{"m_FileID": 1, "m_PathID": 200}],
            })),
        ], externals=["sharedassets2.assets"]))
        (data_b / "level0").write_bytes(sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [
            (500, ac.CID_SHADER, self._ser(ac.CID_SHADER, {"m_Name": "Sprites/Default", "m_ParsedForm": {"m_Name": "Sprites/Default"}})),
            (510, ac.CID_MATERIAL, self._ser(ac.CID_MATERIAL, {
                "m_Name": "SafeMat", "m_Shader": {"m_FileID": 0, "m_PathID": 500}, "m_MainTex": {"m_FileID": 0, "m_PathID": 0},
            })),
            (1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("StaticTexTransitiveUnscannable", img))),
            (10, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_st_b", 0, 1, w, h, (0, 0, 64, 64)))),
            (100, ac.CID_GAME_OBJECT, self._ser(ac.CID_GAME_OBJECT, {"m_Component": [], "m_Name": "HeroB"})),
            (101, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_GameObject": {"m_FileID": 0, "m_PathID": 100},
                "m_Materials": [{"m_FileID": 0, "m_PathID": 510}],
                "m_Sprite": {"m_FileID": 0, "m_PathID": 10}, "m_DrawMode": 0,
            })),
            (202, ac.CID_ANIMATOR, b"\xDE\xAD\xBE\xEF"),  # unscannable 4-byte Animator in level0
        ], externals=["sharedassets1.assets"]))
        rep_b = ac.compact_game_data(data_b, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep_b["summary"]["textures_compacted"], 0)
        self.assertIn("non-Sprite refs: AnimationClip.AnimatedMaterial(Custom/SwapFX)", rep_b["summary"]["skip_reasons"])

    def test_r3_finding3_destination_dir_rejection_and_preserved_rollback_backup(self):
        """R3 Finding 3: Rejects existing directory at destination path, and preserves .rollback-backup if rollback fails."""
        from unittest.mock import patch

        data_dir = self.tmp / "game_r3_f3"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=203)
        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("DirGuardTex", img))),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, _make_quad_sprite_dict("sp_dg", 0, 1, w, h, (0, 0, 64, 64))))],
            )
        )

        # 3A: Destination path already exists as a directory -> refuse without touching it!
        out_dir_coll = self.tmp / "out_r3_f3_dir"
        bad_dir = out_dir_coll / "sharedassets0.assets"
        bad_dir.mkdir(parents=True)
        sentinel = bad_dir / "keep.txt"
        sentinel.write_text("DO_NOT_DELETE", encoding="utf-8")
        with self.assertRaisesRegex(ac.CompactError, "existing directory"):
            ac.compact_game_data(
                data_dir, out_dir=out_dir_coll, schemas_dir=self.schemas_dir,
                config=ac.CompactConfig(min_pixels=1024), verify=True,
            )
        self.assertTrue(bad_dir.is_dir())
        self.assertEqual(sentinel.read_text(encoding="utf-8"), "DO_NOT_DELETE")

        # 3B: Mid-publish failure AND rollback restore failure -> PublishRollbackError + .rollback-backup preserved!
        out_rb_fail = self.tmp / "out_r3_f3_rbfail"
        out_rb_fail.mkdir()
        (out_rb_fail / "sharedassets0.assets").write_bytes(b"PRECIOUS_ASSETS")
        (out_rb_fail / "sharedassets0.assets.compact.resS").write_bytes(b"PRECIOUS_STREAM")

        real_replace = os.replace

        def double_fail_replace(src, dst):
            src_p, dst_p = Path(src), Path(dst)
            # Fail forward publish of .assets
            if ".atlas-compact-stage-" in str(src_p) and ".rollback-backup" not in str(src_p) and dst_p.name == "sharedassets0.assets":
                raise OSError("simulated publish failure")
            # Also fail rollback restore of .compact.resS backup!
            if ".rollback-backup" in str(src_p) and dst_p.name == "sharedassets0.assets.compact.resS":
                raise OSError("simulated rollback restore failure")
            return real_replace(src, dst)

        with patch("atlas_compact.os.replace", side_effect=double_fail_replace):
            with self.assertRaises(ac.PublishRollbackError) as ctx:
                ac.compact_game_data(
                    data_dir, out_dir=out_rb_fail, schemas_dir=self.schemas_dir,
                    config=ac.CompactConfig(min_pixels=1024), verify=True,
                )
        err = ctx.exception
        self.assertIn("preserved backup at", str(err))
        self.assertTrue(err.backup_dir.is_dir())
        # Verify the un-restorable stream backup is still safely preserved inside backup_dir!
        preserved_stream = err.backup_dir / "0_sharedassets0.assets.compact.resS"
        self.assertTrue(preserved_stream.is_file())
        self.assertEqual(preserved_stream.read_bytes(), b"PRECIOUS_STREAM")
        # And the assets file whose rollback DID succeed was restored!
        self.assertEqual((out_rb_fail / "sharedassets0.assets").read_bytes(), b"PRECIOUS_ASSETS")

        # 3C: Retrying with the EXACT SAME CompactConfig instance uses a fresh staging dir and NEVER deletes
        # the previously preserved .rollback-backup!
        same_cfg = ac.CompactConfig(min_pixels=1024)
        out_retry = self.tmp / "out_r3_f3_retry"
        out_retry.mkdir()
        (out_retry / "sharedassets0.assets").write_bytes(b"PRECIOUS_ASSETS_2")
        (out_retry / "sharedassets0.assets.compact.resS").write_bytes(b"PRECIOUS_STREAM_2")
        with patch("atlas_compact.os.replace", side_effect=double_fail_replace):
            with self.assertRaises(ac.PublishRollbackError) as ctx2:
                ac.compact_game_data(data_dir, out_dir=out_retry, schemas_dir=self.schemas_dir, config=same_cfg, verify=True)
        first_backup = ctx2.exception.backup_dir
        self.assertTrue((first_backup / "0_sharedassets0.assets.compact.resS").is_file())
        # Retry with the exact same `same_cfg` object (succeeds cleanly): first_backup MUST still survive intact!
        ac.compact_game_data(data_dir, out_dir=out_retry, schemas_dir=self.schemas_dir, config=same_cfg, verify=True)
        self.assertTrue((first_backup / "0_sharedassets0.assets.compact.resS").is_file())
        self.assertEqual((first_backup / "0_sharedassets0.assets.compact.resS").read_bytes(), b"PRECIOUS_STREAM_2")

        # 3D: Stream destination directory collision is rejected BEFORE opening any staged stream file!
        out_stream_dir = self.tmp / "out_r3_f3_stream_dir"
        out_stream_dir.mkdir()
        (out_stream_dir / "sharedassets0.assets.compact.resS").mkdir()
        opened_staged: list[str] = []
        real_open = open

        def spy_open(file, mode="r", *args, **kwargs):
            if "w" in str(mode) and ".compact.resS" in str(file):
                opened_staged.append(str(file))
            return real_open(file, mode, *args, **kwargs)

        with patch("builtins.open", side_effect=spy_open):
            with self.assertRaisesRegex(ac.CompactError, "directory"):
                ac.compact_game_data(
                    data_dir, out_dir=out_stream_dir, schemas_dir=self.schemas_dir,
                    config=ac.CompactConfig(min_pixels=1024), verify=True,
                )
        self.assertEqual(opened_staged, [])
        self.assertTrue((out_stream_dir / "sharedassets0.assets.compact.resS").is_dir())

    def test_r3_finding4_nan_downscale_multiplier_rejected(self):
        """R3 Finding 4: NaN/non-finite downscaleMultiplier is rejected by decode_sprite_geometry and _verify_written."""
        data_dir = self.tmp / "game_r3_f4"
        data_dir.mkdir()
        w, h = 512, 512
        img = np.zeros((h, w, 4), dtype=np.uint8)
        img[0:64, 0:64] = self._make_pattern(64, 64, seed=204)

        sp_nan = _make_quad_sprite_dict("sp_nan_ds", 0, 1, w, h, (0, 0, 64, 64))
        sp_nan["m_RD"]["downscaleMultiplier"] = float("nan")
        g, err = ac.decode_sprite_geometry("sharedassets0.assets", 2, sp_nan, w, h)
        self.assertIsNone(g)
        self.assertIn("downscaleMultiplier", err or "")

        (data_dir / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(
                TEST_UNITY_VERSION,
                [(1, ac.CID_TEXTURE2D, self._ser(ac.CID_TEXTURE2D, _make_tex_dict("NaNDownscaleTex", img))),
                 (2, ac.CID_SPRITE, self._ser(ac.CID_SPRITE, sp_nan))],
            )
        )
        rep = ac.compact_game_data(data_dir, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), dry_run=True)
        self.assertEqual(rep["summary"]["textures_compacted"], 0)
        self.assertTrue(any("downscaleMultiplier" in k for k in rep["summary"]["skip_reasons"]))

        # Also prove _verify_written catches a tampered NaN downscaleMultiplier!
        data_ok = self.tmp / "game_r3_f4_ok"
        data_ok.mkdir()
        tex_raw = self._ser(ac.CID_TEXTURE2D, _make_tex_dict("GoodTex", img))
        sp_ok = _make_quad_sprite_dict("sp_ok_ds", 0, 1, w, h, (0, 0, 64, 64))
        sp_raw = self._ser(ac.CID_SPRITE, sp_ok)
        (data_ok / "sharedassets0.assets").write_bytes(
            sf_mod.build_synthetic_format22(TEST_UNITY_VERSION, [(1, ac.CID_TEXTURE2D, tex_raw), (2, ac.CID_SPRITE, sp_raw)])
        )
        out_ok = self.tmp / "out_r3_f4_ok"
        ac.compact_game_data(data_ok, out_dir=out_ok, schemas_dir=self.schemas_dir, config=ac.CompactConfig(min_pixels=1024), verify=True)

        loader = rtts.SchemaLoader(self.schemas_dir)
        orig_sf = sf_mod.SerializedFile.open(data_ok / "sharedassets0.assets", schema_loader=loader)
        try:
            orig_files = {"sharedassets0.assets": ("sharedassets0.assets", data_ok / "sharedassets0.assets", orig_sf, self.schema)}
            g_orig, _ = ac.decode_sprite_geometry("sharedassets0.assets", 2, sp_ok, w, h)
            assert g_orig is not None
            plan = [{
                "tex_key": "sharedassets0.assets", "tex_pid": 1, "tex_name": "GoodTex",
                "orig_w": w, "orig_h": h, "new_w": 64, "new_h": 64,
                "sprites": [{
                    "file_key": "sharedassets0.assets", "path_id": 2, "name": "sp_ok_ds",
                    "orig_positions": list(g_orig.positions), "orig_uvs": list(g_orig.uvs),
                    "orig_uvx": g_orig.orig_uvx, "orig_tr_x": 0.0, "orig_tr_y": 0.0,
                    "orig_tr_w": 64.0, "orig_tr_h": 64.0,
                    "orig_tro_x": 0.0, "orig_tro_y": 0.0,
                    "sx0": 0, "sy0": 0, "sx1": 64, "sy1": 64,
                    "orig_sx0": 0, "orig_sy0": 0, "orig_sx1": 64, "orig_sy1": 64,
                    "dx0": 0, "dy0": 0, "trimmed": False,
                }],
            }]
            t_ds = self.tmp / "tamper_ds_nan"
            t_ds.mkdir()
            (t_ds / "sharedassets0.assets.compact.resS").write_bytes((out_ok / "sharedassets0.assets.compact.resS").read_bytes())
            with sf_mod.SerializedFile.open(out_ok / "sharedassets0.assets") as good_sf:
                sp_t = self._read(ac.CID_SPRITE, good_sf.read_object_bytes(good_sf.objects_by_pid[2]))
                sp_t["m_RD"]["downscaleMultiplier"] = float("nan")
                (t_ds / "sharedassets0.assets").write_bytes(good_sf.rewrite({2: self._ser(ac.CID_SPRITE, sp_t)}))
            with self.assertRaisesRegex(ac.CompactError, "downscaleMultiplier"):
                ac._verify_written(data_ok, t_ds, orig_files, {"sharedassets0.assets": {1: b"", 2: b""}}, plan, loader)
        finally:
            orig_sf.close()


if __name__ == "__main__":
    unittest.main()
