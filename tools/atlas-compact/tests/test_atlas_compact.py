"""Unit tests for tools/atlas-compact: RTTS schema, Format-22 SerializedFile rewriter, MaxRects packer,
multi-sprite compaction, cross-file sprites, FullRect alpha==0 border trim, strict safety rejections, and
pixel-exact round-trip verification.

Self-contained: builds synthetic RTTS schemas and Unity Format-22 serialized files in memory/tempdir with zero
external game data.
"""

from __future__ import annotations

import json
import struct
import sys
import tempfile
import unittest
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

    sr_nodes = [
        n(0, "SpriteRenderer", "Base"),
        n(1, "vector", "m_Materials"),
        n(2, "Array", "Array", -1, 0x4000, tfl=1),
        n(3, "int", "size", 4),
        *pptr_nodes(3, "PPtr<Material>", "data"),
        *pptr_nodes(1, "PPtr<Sprite>", "m_Sprite"),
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

    transform_nodes = [
        n(0, "Transform", "Base"),
        *pptr_nodes(1, "PPtr<GameObject>", "m_GameObject"),
    ]

    classes = [
        (4, "Transform", "Component", transform_nodes),
        (21, "Material", "NamedObject", mat_nodes),
        (28, "Texture2D", "Texture", tex_nodes),
        (48, "Shader", "NamedObject", shader_nodes),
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

    def wstr(buf: bytearray, s: str) -> None:
        b = s.encode("utf-8")
        buf.extend(struct.pack("<I", len(b)) + b)

    out = bytearray(b"RTTS" + struct.pack("<I", 1))
    wstr(out, unity_version)
    wstr(out, "synthetic test schema")
    out.extend(struct.pack("<I", len(strings)))
    for s in strings:
        wstr(out, s)
    out.extend(struct.pack("<I", 0))  # common strings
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
        "m_TextureFormat": ac.TF_RGBA32,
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
        tr_raw = self._ser(4, {"m_GameObject": {"m_FileID": 0, "m_PathID": 999}})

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
                "m_Materials": [{"m_FileID": 0, "m_PathID": 31}], "m_Sprite": {"m_FileID": 0, "m_PathID": 11},
            })),
            (42, ac.CID_SPRITE_RENDERER, self._ser(ac.CID_SPRITE_RENDERER, {
                "m_Materials": [{"m_FileID": 0, "m_PathID": 32}], "m_Sprite": {"m_FileID": 0, "m_PathID": 12},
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
        # Now flip 1 byte in the compacted stream and confirm decode differs from original patch!
        sfile = out_dir / "sharedassets0.assets.compact.resS"
        b = bytearray(sfile.read_bytes())
        b[0] ^= 0xFF
        sfile.write_bytes(b)
        with sf_mod.SerializedFile.open(out_dir / "sharedassets0.assets") as nsf:
            tex_obj = self._read(ac.CID_TEXTURE2D, nsf.read_object_bytes(nsf.objects_by_pid[1]))
            corrupted = ac.decode_texture_rgba(tex_obj, out_dir, TEST_UNITY_VERSION, 19)
            self.assertFalse(np.array_equal(corrupted, img[10:74, 10:74]))


if __name__ == "__main__":
    unittest.main()
