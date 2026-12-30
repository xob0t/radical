"""Tests of tools/texture-subst/subst.py: the writer's output read back with the engine's checks, the refusals, the
encoders, verification of a damaged pack, and which stream files a pack lets a stager leave out.

    python -I -B -m unittest discover -s tools/texture-subst/tests
"""

import dataclasses
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import numpy as np  # noqa: E402

import subst  # noqa: E402


def asset(name='t', w=100, h=60, tf=4, kind=subst.STREAM, path='sharedassets0.assets.resS', off=0, size=24000):
    return subst.AssetInfo(name, w, h, tf, 1, size, kind, path if kind == subst.STREAM else None,
                           off if kind == subst.STREAM else 0, size, b'\x01' * 32)


def rgba(w, h, seed=0, binary=False):
    r = np.random.RandomState(seed)
    a = (r.rand(h, w, 4) * 255).astype(np.uint8)
    if binary:
        a[..., 3] = np.where(a[..., 3] > 127, 255, 0)
    return a


class WriterTest(unittest.TestCase):
    def pack(self, folder, lz4=True):
        w = subst.Writer('test build', lz4=lz4)
        w.add('sharedassets0.assets', 7, asset('b'), subst.DXT5, 128, 64, 1, subst.encode(rgba(128, 64), subst.DXT5))
        w.add('sharedassets0.assets', -3, asset('a', off=24000), subst.RGBA4444, 64, 32, 7,
              subst.mip_chain(np.zeros((32, 64, 4), np.uint8), subst.RGBA4444, 7))
        w.add('resources.assets', 1, asset('font', 2048, 2048, subst.TF_ALPHA8, subst.INLINE, size=4194304), subst.A8,
              1024, 1024, 1, subst.encode(rgba(1024, 1024), subst.A8))
        return w.write(folder)

    def test_round_trip(self):
        with tempfile.TemporaryDirectory() as d:
            for lz4 in (True, False):
                man = self.pack(d, lz4)
                m, digests = subst.verify_pack(man)
                self.assertEqual(len(m.textures), 3)
                self.assertEqual([(r.file, r.path_id) for r in m.textures],
                                 [('sharedassets0.assets', -3), ('sharedassets0.assets', 7), ('resources.assets', 1)])
                r = m.find('SHAREDASSETS0.assets', 7)
                self.assertEqual((r.width, r.height, r.fmt, r.asset.width), (128, 64, subst.DXT5, 100))
                self.assertEqual(r.codec == subst.CODEC_LZ4, False)  # noise doesn't compress
                self.assertEqual(m.find('sharedassets0.assets', -3).codec, subst.CODEC_LZ4 if lz4 else subst.CODEC_NONE)
                self.assertIn('textures.bin', digests)

    def test_damage_is_found(self):
        with tempfile.TemporaryDirectory() as d:
            man = self.pack(d)
            c = Path(d) / 'textures.bin'
            b = bytearray(c.read_bytes())
            b[5] ^= 1
            c.write_bytes(bytes(b))
            with self.assertRaises(subst.SubstError):
                subst.verify_pack(man)
            c.write_bytes(bytes(b[:-1]))
            with self.assertRaises(subst.SubstError):
                subst.verify_pack(man)

    def test_writer_refuses(self):
        w = subst.Writer('b')
        with self.assertRaises(subst.SubstError):
            w.add('f', 1, asset(), subst.DXT5, 96, 64, 1, b'\0' * subst.chain_bytes(subst.DXT5, 96, 64, 1))
        with self.assertRaises(subst.SubstError):
            w.add('f', 1, asset(), subst.DXT5, 64, 64, 1, b'\0' * 10)
        w.add('f', 1, asset(), subst.DXT1, 4, 4, 1, b'\0' * 8)
        w.add('f', 1, asset(), subst.DXT1, 4, 4, 1, b'\0' * 8)
        with tempfile.TemporaryDirectory() as d, self.assertRaises(subst.SubstError):
            w.write(d)
        w = subst.Writer('b')
        w.add('f', 1, asset(tf=4), subst.A8, 4, 4, 1, b'\0' * 16)
        with tempfile.TemporaryDirectory() as d, self.assertRaises(subst.SubstError):
            w.write(d)  # A8 for an RGBA32 asset: the reader refuses what was written

    def test_long_names_are_whole(self):
        with tempfile.TemporaryDirectory() as d:
            w = subst.Writer('b', lz4=False)
            w.add('f', 1, asset('n' * 339), subst.RGBA8, 4, 4, 1, b'\0' * 64)
            self.assertEqual(subst.read_manifest(w.write(d).read_bytes()).textures[0].asset.name, 'n' * 339)

    def test_small_blocks_and_missing_source_hash_refused(self):
        w = subst.Writer('b')
        with self.assertRaises(subst.SubstError):
            w.add('f', 1, asset(), subst.DXT1, 2, 2, 1, b'\0' * 8)  # D3D11 makes BC only of whole blocks
        with self.assertRaises(subst.SubstError):
            w.add('f', 1, dataclasses.replace(asset(), source_sha256=bytes(32)), subst.RGBA8, 4, 4, 1, b'\0' * 64)

    def test_readable_only_approved(self):
        readable = dataclasses.replace(asset('r', kind=subst.INLINE), readable=True)
        texels = b'\0' * 8
        w = subst.Writer('b')
        with self.assertRaises(subst.SubstError):
            w.add('f', 1, readable, subst.DXT1, 4, 4, 1, texels)
        with self.assertRaises(subst.SubstError):
            w.add('f', 2, asset('n'), subst.DXT1, 4, 4, 1, texels, approved_readable=True)
        w.add('f', 1, readable, subst.DXT1, 4, 4, 1, texels, approved_readable=True)
        w.add('f', 2, asset('n'), subst.DXT1, 4, 4, 1, texels)
        with tempfile.TemporaryDirectory() as d:
            data = w.write(d).read_bytes()
        m = subst.read_manifest(data)
        self.assertEqual([(r.path_id, r.asset.readable) for r in m.textures], [(1, True), (2, False)])
        # The flags byte follows data_kind; any other bit is refused, as the engine refuses it.
        at = data.index(b'\x00\x01\x00\x00\xff\xff\xff\xff') + 1  # texture 0: inline, approved, reserved, no stream
        bad = bytearray(data)
        bad[at] = 3
        with self.assertRaises(subst.SubstError):
            subst.read_manifest(bytes(bad))
        bad[at] = 0
        bad[at + 1] = 1
        with self.assertRaises(subst.SubstError):
            subst.read_manifest(bytes(bad))

    def test_reader_refuses(self):
        with tempfile.TemporaryDirectory() as d:
            data = self.pack(d).read_bytes()
        subst.read_manifest(data)
        for n in range(len(data)):
            with self.assertRaises(subst.SubstError):
                subst.read_manifest(data[:n])
        with self.assertRaises(subst.SubstError):
            subst.read_manifest(data + b'\0')
        bad = bytearray(data)
        bad[4] = 2
        with self.assertRaises(subst.SubstError):
            subst.read_manifest(bytes(bad))


class EncodeTest(unittest.TestCase):
    def test_sizes(self):
        pal_img = np.zeros((32, 64, 4), np.uint8)
        for i in range(16):
            pal_img[:, i * 4:(i + 1) * 4] = [i * 17, 255 - i * 17, (i * 53) & 255, 255 if i else 0]
        for fmt in subst.FORMAT_NAMES:
            if fmt in (subst.A8, subst.R8):
                continue
            src = pal_img if fmt in subst.PALETTED else rgba(64, 32)
            self.assertEqual(len(subst.encode(src, fmt)), subst.level_bytes(fmt, 64, 32), fmt)
        self.assertEqual(len(subst.mip_chain(rgba(64, 32), subst.DXT5, 7)), subst.chain_bytes(subst.DXT5, 64, 32, 7))

    def test_bc1a_keeps_transparency(self):
        a = rgba(64, 64, 3, binary=True)
        out = subst.bc1_decode(subst.encode(a, subst.DXT1A), 64, 64)
        self.assertTrue(np.array_equal(out[..., 3], a[..., 3]))
        opaque = a[..., 3] == 255
        diff = np.abs(out[..., :3].astype(int) - a[..., :3].astype(int))[opaque]
        self.assertLess(diff.mean(), 128)

    def test_bc1a_same_with_32_bit_default_int(self):
        """numpy's default integer is 32 bits on wasm32 (Pyodide: a port's browser builder runs this encoder there):
        the endpoints search must not depend on it."""
        a = rgba(64, 64, 3, binary=True)
        want = subst.encode(a, subst.DXT1A)

        class Np32:
            def __getattr__(self, name):
                return getattr(np, name)

            def array(self, obj, dtype=None, *args, **kwargs):
                if dtype is None and isinstance(obj, list) and all(isinstance(x, int) for x in obj):
                    dtype = np.int32
                return np.array(obj, dtype, *args, **kwargs)

        real = subst._np
        subst._np = lambda: Np32()
        try:
            got = subst.encode(a, subst.DXT1A)
        finally:
            subst._np = real
        self.assertEqual(got, want)

    def test_dxt1_is_opaque(self):
        out = subst.bc1_decode(subst.encode(rgba(16, 16, 4, binary=True), subst.DXT1), 16, 16)
        self.assertTrue((out[..., 3] == 255).all())

    def test_rgba4444_layout(self):
        px = np.array([[[255, 0, 0, 0], [0, 0, 0, 255]]], np.uint8)
        self.assertEqual(struct.unpack('<2H', subst.encode(px, subst.RGBA4444)), (0x000F, 0xF000))

    def test_downsample_premultiplied_vs_straight_alpha(self):
        # DXT5nm normal-map texels with A=0 (normal.x = -1) and G=128 (normal.y = 0):
        # straight-alpha downsampling must preserve G=128 (and R=255, B=255) instead of zeroing RGB.
        nm = np.zeros((8, 8, 4), np.uint8)
        nm[..., 0] = 255
        nm[..., 1] = 128
        nm[..., 2] = 255
        nm[..., 3] = 0

        straight = subst.downsample(nm, premultiply_alpha=False)
        self.assertEqual(straight.shape, (4, 4, 4))
        self.assertTrue(np.all(straight[..., 0] == 255))
        self.assertTrue(np.all(straight[..., 1] == 128))
        self.assertTrue(np.all(straight[..., 2] == 255))
        self.assertTrue(np.all(straight[..., 3] == 0))

        # Default premultiply_alpha=True preserves backward-compatible edge behavior (zeroes RGB when all A==0).
        premul = subst.downsample(nm)
        self.assertTrue(np.all(premul == 0))

        # Mixed A=0 and A=255 block: premultiply weights G toward opaque texels, straight averages independently.
        mixed = np.array([
            [[255, 100, 255, 0], [255, 200, 255, 255]],
            [[255, 100, 255, 0], [255, 200, 255, 255]],
        ], np.uint8)
        self.assertEqual(tuple(int(c) for c in subst.downsample(mixed, premultiply_alpha=False)[0, 0]),
                         (255, 150, 255, 128))
        self.assertEqual(tuple(int(c) for c in subst.downsample(mixed, premultiply_alpha=True)[0, 0]),
                         (255, 200, 255, 128))

        # mip_chain forwards premultiply_alpha=False through every mip level.
        chain_rgba = subst.mip_chain(nm, subst.RGBA8, 4, premultiply_alpha=False)
        self.assertEqual(len(chain_rgba), subst.chain_bytes(subst.RGBA8, 8, 8, 4))
        # Levels: 8x8 (256B), 4x4 (64B), 2x2 (16B), 1x1 (4B). Check mip 1 (4x4) and mip 3 (1x1).
        mip1 = np.frombuffer(chain_rgba[256:256 + 64], dtype=np.uint8).reshape(4, 4, 4)
        mip3 = np.frombuffer(chain_rgba[-4:], dtype=np.uint8).reshape(1, 1, 4)
        self.assertTrue(np.all(mip1[..., 1] == 128) and np.all(mip1[..., 3] == 0))
        self.assertEqual(tuple(int(c) for c in mip3[0, 0]), (255, 128, 255, 0))

        # Verify default mip_chain stays backward-compatible (premultiplied) and DXT5 straight-alpha differs from premul.
        dxt5_straight = subst.mip_chain(nm, subst.DXT5, 4, premultiply_alpha=False)
        dxt5_premul = subst.mip_chain(nm, subst.DXT5, 4)
        self.assertEqual(len(dxt5_straight), subst.chain_bytes(subst.DXT5, 8, 8, 4))
        self.assertNotEqual(dxt5_straight, dxt5_premul)

    def test_paletted_transparent_normalization_and_determinism(self):
        # Different RGB garbage under alpha == 0 must collapse to one (0, 0, 0, 0) slot.
        img = np.array([
            [[255, 10, 20, 0], [30, 40, 50, 0], [10, 20, 30, 255]],
            [[0, 0, 0, 0], [99, 88, 77, 0], [200, 100, 50, 128]],
        ], np.uint8)
        self.assertEqual(subst.count_unique_colors(img), 3)
        p4_a = subst.encode_paletted(img, bits=4)
        p4_b = subst.encode_paletted(img, bits=4)
        self.assertEqual(p4_a, p4_b)
        # Palette[0] must be (0, 0, 0, 0) and palette entries sorted ascending by '<u4'.
        pal = np.frombuffer(p4_a[:64], dtype='<u4')
        self.assertEqual(int(pal[0]), 0)
        self.assertTrue(np.all(pal[:3] == np.sort(pal[:3])))
        want = img.copy()
        want[want[..., 3] == 0] = 0
        self.assertTrue(np.array_equal(subst.decode_paletted(p4_a, 3, 2, subst.P4_ABGR), want))
        p8 = subst.encode_paletted(img, bits=8)
        self.assertTrue(np.array_equal(subst.decode_paletted(p8, 3, 2, subst.P8_ABGR), want))

    def test_paletted_nibble_order_and_odd_sizes(self):
        # Verify explicit P4 nibble packing: low nibble = even x, high nibble = odd x, odd-width high nibble = 0.
        row = np.array([[
            [10, 0, 0, 255],
            [20, 0, 0, 255],
            [30, 0, 0, 255],
        ]], np.uint8)
        raw = subst.encode_paletted(row, bits=4)
        self.assertEqual(len(raw), 64 + 2)
        # Sorted '<u4': (10,0,0,255)=idx 0, (20,0,0,255)=idx 1, (30,0,0,255)=idx 2.
        self.assertEqual(raw[64], 0 | (1 << 4))
        self.assertEqual(raw[65], 2 | (0 << 4))

        for w, h in ((1, 1), (3, 5), (15, 7), (16, 16), (17, 9), (256, 256)):
            r = np.random.RandomState(w * 31 + h)
            pal4 = r.randint(0, 256, size=(16, 4), dtype=np.uint8)
            pal4[0] = [0, 0, 0, 0]
            pal4[1:, 3] = np.maximum(pal4[1:, 3], 1)
            idx4 = r.randint(0, 16, size=(h, w))
            img4 = pal4[idx4]
            enc4 = subst.encode(img4, subst.P4_ABGR)
            self.assertEqual(len(enc4), subst.level_bytes(subst.P4_ABGR, w, h))
            self.assertTrue(np.array_equal(subst.decode_paletted(enc4, w, h, subst.P4_ABGR), img4))

            pal8 = r.randint(0, 256, size=(256, 4), dtype=np.uint8)
            pal8[0] = [0, 0, 0, 0]
            pal8[1:, 3] = np.maximum(pal8[1:, 3], 1)
            idx8 = r.randint(0, 256, size=(h, w))
            img8 = pal8[idx8]
            enc8 = subst.encode(img8, subst.P8_ABGR)
            self.assertEqual(len(enc8), subst.level_bytes(subst.P8_ABGR, w, h))
            self.assertTrue(np.array_equal(subst.decode_paletted(enc8, w, h, subst.P8_ABGR), img8))

    def test_paletted_overflow_and_quantize(self):
        img = rgba(32, 32, seed=7)
        img[0, 0] = [123, 45, 67, 0]  # transparent pixel must remain exact (0, 0, 0, 0)
        self.assertGreater(subst.count_unique_colors(img), 256)
        with self.assertRaises(subst.SubstError):
            subst.encode_paletted(img, bits=4, quantize=False)
        with self.assertRaises(subst.SubstError):
            subst.encode_paletted(img, bits=8, quantize=False)
        q4_a = subst.encode_paletted(img, bits=4, quantize=True)
        q4_b = subst.encode_paletted(img, bits=4, quantize=True)
        self.assertEqual(q4_a, q4_b)
        dec4 = subst.decode_paletted(q4_a, 32, 32, subst.P4_ABGR)
        self.assertTrue(np.array_equal(dec4[0, 0], [0, 0, 0, 0]))
        q8_a = subst.encode_paletted(img, bits=8, quantize=True)
        q8_b = subst.encode_paletted(img, bits=8, quantize=True)
        self.assertEqual(q8_a, q8_b)
        dec8 = subst.decode_paletted(q8_a, 32, 32, subst.P8_ABGR)
        self.assertTrue(np.array_equal(dec8[0, 0], [0, 0, 0, 0]))

    def test_paletted_writer_round_trip_and_mips_refusal(self):
        img4 = np.zeros((7, 15, 4), np.uint8)
        for y in range(7):
            for x in range(15):
                c = (x + y * 3) % 16
                img4[y, x] = [c * 17, 255 - c * 17, (c * 53) & 255, 255 if c else 0]
        img8 = np.zeros((9, 17, 4), np.uint8)
        for y in range(9):
            for x in range(17):
                c = (x * 13 + y * 29) % 256
                img8[y, x] = [c, (c * 3) & 255, (255 - c) & 255, 255 if c else 0]
        with tempfile.TemporaryDirectory() as d:
            for lz4 in (True, False):
                w = subst.Writer('paletted build', lz4=lz4)
                w.add('sharedassets0.assets', 1, asset('p4', 15, 7), subst.P4_ABGR, 15, 7, 1,
                      subst.encode(img4, subst.P4_ABGR))
                w.add('sharedassets0.assets', 2, asset('p8', 17, 9, off=100), subst.P8_ABGR, 17, 9, 1,
                      subst.encode(img8, subst.P8_ABGR))
                man = w.write(d)
                m, _ = subst.verify_pack(man)
                self.assertEqual([(r.fmt, r.width, r.height, r.mips) for r in m.textures],
                                 [(subst.P4_ABGR, 15, 7, 1), (subst.P8_ABGR, 17, 9, 1)])
            bad = subst.Writer('b')
            with self.assertRaises(subst.SubstError):
                bad.add('f', 1, asset(), subst.P4_ABGR, 16, 16, 2, b'\0' * subst.chain_bytes(subst.P4_ABGR, 16, 16, 2))
            with self.assertRaises(subst.SubstError):
                bad.add('f', 1, asset(), subst.P8_ABGR, 16, 16, 2, b'\0' * subst.chain_bytes(subst.P8_ABGR, 16, 16, 2))


class StreamsTest(unittest.TestCase):
    def test_skippable(self):
        with tempfile.TemporaryDirectory() as d:
            w = subst.Writer('b', lz4=False)
            w.add('sharedassets0.assets', 1, asset(off=0, size=10), subst.DXT1, 4, 4, 1, b'\0' * 8)
            w.add('sharedassets0.assets', 2, asset(off=10, size=10), subst.DXT1, 4, 4, 1, b'\0' * 8)
            w.add('sharedassets1.assets', 1, asset(path='sharedassets1.assets.resS', off=0, size=5), subst.DXT1, 4, 4, 1,
                  b'\0' * 8)
            m = subst.read_manifest(w.write(d).read_bytes())
        inv = {'streams': [
            {'file': 'sharedassets0.assets', 'path_id': 1, 'class': 'Texture2D', 'path': 'sharedassets0.assets.resS', 'offset': 0, 'size': 10},
            {'file': 'sharedassets0.assets', 'path_id': 2, 'class': 'Texture2D', 'path': 'sharedassets0.assets.resS', 'offset': 10, 'size': 10},
            {'file': 'sharedassets1.assets', 'path_id': 1, 'class': 'Texture2D', 'path': 'sharedassets1.assets.resS', 'offset': 0, 'size': 5},
            {'file': 'sharedassets1.assets', 'path_id': 9, 'class': 'AudioClip', 'path': 'sharedassets1.assets.resS', 'offset': 5, 'size': 5},
            {'file': 'sharedassets2.assets', 'path_id': 1, 'class': 'Texture2D', 'path': 'sharedassets2.assets.resS', 'offset': 0, 'size': 5},
        ]}
        self.assertEqual(subst.skippable_streams(m, inv), ['sharedassets0.assets.ress'])
        # An AudioClip naming the file in other letter case: the engine opens the same file for it.
        inv['streams'].append({'file': 'level1', 'path_id': 4, 'class': 'AudioClip', 'path': 'SharedAssets0.assets.resS',
                               'offset': 30, 'size': 2})
        self.assertEqual(subst.skippable_streams(m, inv), [])
        inv['streams'].pop()
        inv['streams'][1]['size'] = 11  # the asset's range differs from what the pack was made from
        self.assertEqual(subst.skippable_streams(m, inv), [])


class PreswizzleDxtTest(unittest.TestCase):
    @staticmethod
    def _scalar_swizzle_index(x, y, w, h):
        """Independent scalar reference matching runtime/gfx/gxm/gxm_swizzle.h swizzle_index_ref."""
        side = min(w, h)
        square = x // side if w > h else y // side
        x %= side
        y %= side
        m = 0
        bit = 0
        while (1 << bit) < side:
            m |= ((y >> bit) & 1) << (2 * bit)
            m |= ((x >> bit) & 1) << (2 * bit + 1)
            bit += 1
        return square * side * side + m

    @classmethod
    def _scalar_swizzle_chain(cls, fmt, w, h, mips, data):
        eb = 8 if fmt in (subst.DXT1, subst.DXT1A) else 16
        gxm_levels = subst.gxm_chain_levels(w, h, mips)
        out = bytearray()
        pos = 0
        for m in range(gxm_levels):
            lw, lh = max(1, w >> m), max(1, h >> m)
            bw, bh = (lw + 3) // 4, (lh + 3) // 4
            n = bw * bh * eb
            lvl = data[pos:pos + n]
            dst = bytearray(n)
            for y in range(bh):
                for x in range(bw):
                    si = (y * bw + x) * eb
                    di = cls._scalar_swizzle_index(x, y, bw, bh) * eb
                    dst[di:di + eb] = lvl[si:si + eb]
            out += dst
            pos += n
        out += data[pos:]  # preserve trailing PC levels beyond GXM's shorter-side mip limit
        return bytes(out)

    @staticmethod
    def _pattern(n, seed=0):
        # Structured pattern so LZ4 compresses while keeping every 8/16-byte block distinct.
        out = bytearray(n)
        for i in range(n):
            out[i] = ((i // 8) * 37 + (i % 8) * 13 + seed) & 0xFF
        return bytes(out)

    def test_morton_parity_shapes_orientations_tiny_and_trailing_pc_mips(self):
        cases = [
            (subst.DXT1, 4, 4, 1),
            (subst.DXT1, 4, 4, 3),       # tiny square down to 2x2, 1x1
            (subst.DXT1, 8, 4, 4),       # tiny landscape + trailing PC level (1x1)
            (subst.DXT5, 4, 8, 4),       # tiny portrait + trailing PC level (1x1)
            (subst.DXT1A, 16, 4, 5),     # 4:1 landscape + trailing PC levels
            (subst.DXT5, 4, 16, 5),      # 1:4 portrait + trailing PC levels
            (subst.DXT1, 64, 64, 7),     # square full chain (16x16..1x1 blocks)
            (subst.DXT1A, 64, 16, 7),    # landscape + 2 trailing PC levels
            (subst.DXT5, 16, 64, 7),     # portrait + 2 trailing PC levels
            (subst.DXT1, 128, 128, 8),   # square >= 8x8 tile threshold
            (subst.DXT5, 256, 64, 9),    # landscape multi-square >= 8x8 tile threshold + trailing PC levels
            (subst.DXT1, 64, 256, 9),    # portrait multi-square >= 8x8 tile threshold + trailing PC levels
        ]
        for idx, (fmt, w, h, mips) in enumerate(cases):
            with self.subTest(fmt=subst.FORMAT_NAMES[fmt], w=w, h=h, mips=mips):
                raw = self._pattern(subst.chain_bytes(fmt, w, h, mips), seed=idx * 19 + 5)
                want = self._scalar_swizzle_chain(fmt, w, h, mips, raw)
                got = subst.swizzle_dxt_chain(fmt, w, h, mips, raw)
                self.assertEqual(got, want)
                self.assertEqual(subst.unswizzle_dxt_chain(fmt, w, h, mips, got), raw)
                # Confirm trailing PC levels beyond GXM's shorter-side limit are preserved byte-for-byte.
                gxm_levels = subst.gxm_chain_levels(w, h, mips)
                gxm_bytes = subst.chain_bytes(fmt, w, h, gxm_levels)
                self.assertEqual(got[gxm_bytes:], raw[gxm_bytes:])

    def test_swizzle_same_with_32_bit_default_int(self):
        raw = self._pattern(subst.chain_bytes(subst.DXT5, 64, 16, 7), seed=11)
        want = subst.swizzle_dxt_chain(subst.DXT5, 64, 16, 7, raw)

        class Np32:
            def __getattr__(self, name):
                return getattr(np, name)

            def array(self, obj, dtype=None, *args, **kwargs):
                if dtype is None and isinstance(obj, list) and all(isinstance(x, int) for x in obj):
                    dtype = np.int32
                return np.array(obj, dtype, *args, **kwargs)

        real = subst._np
        subst._np = lambda: Np32()
        try:
            got = subst.swizzle_dxt_chain(subst.DXT5, 64, 16, 7, raw)
            back = subst.unswizzle_dxt_chain(subst.DXT5, 64, 16, 7, got)
        finally:
            subst._np = real
        self.assertEqual(got, want)
        self.assertEqual(back, raw)

    def test_opt_in_default_off_mixed_layouts_and_ineligible_formats(self):
        dxt1_lin = self._pattern(subst.chain_bytes(subst.DXT1, 64, 16, 7), seed=1)
        dxt1a_lin = self._pattern(subst.chain_bytes(subst.DXT1A, 16, 64, 7), seed=2)
        dxt5_lin = subst.encode(rgba(64, 64, seed=9), subst.DXT5)  # incompressible noise -> stays CODEC_NONE
        a8_raw = b'\x5a' * (32 * 32)
        rgba4_raw = b'\x12\x34' * (16 * 16)
        with tempfile.TemporaryDirectory() as d:
            # Default (preswizzle_dxt=False): all records have LAYOUT_LINEAR (0), identical to legacy packs.
            w_lin = subst.Writer('b', lz4=True)
            w_lin.add('sharedassets0.assets', 1, asset('d1'), subst.DXT1, 64, 16, 7, dxt1_lin)
            w_lin.add('sharedassets0.assets', 2, asset('d1a', off=100), subst.DXT1A, 16, 64, 7, dxt1a_lin)
            w_lin.add('sharedassets0.assets', 3, asset('d5', off=200), subst.DXT5, 64, 64, 1, dxt5_lin)
            w_lin.add('sharedassets0.assets', 4, asset('a8', tf=subst.TF_ALPHA8, off=300), subst.A8, 32, 32, 1, a8_raw)
            w_lin.add('sharedassets0.assets', 5, asset('r4', off=400), subst.RGBA4444, 16, 16, 1, rgba4_raw)
            man_lin = w_lin.write(Path(d) / 'lin')
            m_lin, _ = subst.verify_pack(man_lin)
            self.assertTrue(all(r.layout == subst.LAYOUT_LINEAR for r in m_lin.textures))

            # Opt-in preswizzle_dxt=True: DXT1/DXT1A/DXT5 become LAYOUT_GXM_SWIZZLED, A8/RGBA4444 stay LAYOUT_LINEAR.
            w_swiz = subst.Writer('b', lz4=True, preswizzle_dxt=True)
            w_swiz.add('sharedassets0.assets', 1, asset('d1'), subst.DXT1, 64, 16, 7, dxt1_lin)
            w_swiz.add('sharedassets0.assets', 2, asset('d1a', off=100), subst.DXT1A, 16, 64, 7, dxt1a_lin)
            w_swiz.add('sharedassets0.assets', 3, asset('d5', off=200), subst.DXT5, 64, 64, 1, dxt5_lin)
            w_swiz.add('sharedassets0.assets', 4, asset('a8', tf=subst.TF_ALPHA8, off=300), subst.A8, 32, 32, 1, a8_raw)
            w_swiz.add('sharedassets0.assets', 5, asset('r4', off=400), subst.RGBA4444, 16, 16, 1, rgba4_raw)
            man_swiz = w_swiz.write(Path(d) / 'swiz')
            m_swiz, _ = subst.verify_pack(man_swiz)
            self.assertEqual([r.layout for r in m_swiz.textures], [
                subst.LAYOUT_GXM_SWIZZLED, subst.LAYOUT_GXM_SWIZZLED, subst.LAYOUT_GXM_SWIZZLED,
                subst.LAYOUT_LINEAR, subst.LAYOUT_LINEAR,
            ])
            # Noise DXT5 stays raw (CODEC_NONE), structured DXT1 compresses with LZ4.
            self.assertEqual(m_swiz.find('sharedassets0.assets', 1).codec, subst.CODEC_LZ4)
            self.assertEqual(m_swiz.find('sharedassets0.assets', 3).codec, subst.CODEC_NONE)
            # Raw stored DXT5 bytes match swizzle_dxt_chain directly.
            r5 = m_swiz.find('sharedassets0.assets', 3)
            raw_blob = (Path(d) / 'swiz' / 'textures.bin').read_bytes()[r5.offset:r5.offset + r5.stored_size]
            self.assertEqual(raw_blob, subst.swizzle_dxt_chain(subst.DXT5, 64, 64, 1, dxt5_lin))

            # Mixed layouts in one pack (explicit layout override on Writer.add).
            w_mix = subst.Writer('b', lz4=False)
            w_mix.add('sharedassets0.assets', 1, asset('swiz'), subst.DXT1, 64, 16, 7,
                      subst.swizzle_dxt_chain(subst.DXT1, 64, 16, 7, dxt1_lin), layout=subst.LAYOUT_GXM_SWIZZLED)
            w_mix.add('sharedassets0.assets', 2, asset('lin', off=100), subst.DXT1, 64, 16, 7, dxt1_lin,
                      layout=subst.LAYOUT_LINEAR)
            m_mix, _ = subst.verify_pack(w_mix.write(Path(d) / 'mix'))
            self.assertEqual([r.layout for r in m_mix.textures], [subst.LAYOUT_GXM_SWIZZLED, subst.LAYOUT_LINEAR])

    def test_unsupported_layout_and_format_combinations_rejected(self):
        w = subst.Writer('b', lz4=False)
        for fmt, tf in ((subst.A8, subst.TF_ALPHA8), (subst.R8, subst.TF_R8), (subst.RGBA8, 4),
                        (subst.RGBA4444, 4), (subst.P4_ABGR, 4), (subst.P8_ABGR, 4)):
            self.assertFalse(subst.layout_supported(subst.LAYOUT_GXM_SWIZZLED, fmt))
            buf = b'\0' * subst.chain_bytes(fmt, 16, 16, 1)
            with self.assertRaises(subst.SubstError):
                w.add('f', 1, asset(tf=tf), fmt, 16, 16, 1, buf, layout=subst.LAYOUT_GXM_SWIZZLED)
            with self.assertRaises(subst.SubstError):
                w.add_stored('f', 1, asset(tf=tf), fmt, 16, 16, 1, buf, subst.CODEC_NONE,
                             layout=subst.LAYOUT_GXM_SWIZZLED)
            with self.assertRaises(subst.SubstError):
                subst.swizzle_dxt_chain(fmt, 16, 16, 1, buf)
        with self.assertRaises(subst.SubstError):
            w.add('f', 1, asset(), subst.DXT1, 16, 16, 1, b'\0' * 128, layout=2)

        # Corrupt the layout byte in a valid manifest and confirm read_manifest rejects unknown & ineligible layouts.
        with tempfile.TemporaryDirectory() as d:
            w2 = subst.Writer('b', lz4=False)
            w2.add('f', 1, asset('a8', tf=subst.TF_ALPHA8), subst.A8, 16, 16, 1, b'\0' * 256)
            w2.add('f', 2, asset('d1', off=100), subst.DXT1, 16, 16, 1, b'\0' * 128)
            raw = bytearray(w2.write(d).read_bytes())
        # Locate record 0's (fmt=A8=6, codec=0, mips=1, layout=0, w=16, h=16) and flip layout to 1 (ineligible) & 2 (unknown).
        needle_a8 = struct.pack('<BBBBHH', subst.A8, subst.CODEC_NONE, 1, subst.LAYOUT_LINEAR, 16, 16)
        pos_a8 = raw.index(needle_a8)
        bad = bytearray(raw)
        bad[pos_a8 + 3] = subst.LAYOUT_GXM_SWIZZLED
        with self.assertRaisesRegex(subst.SubstError, 'GXM swizzled'):
            subst.read_manifest(bytes(bad))
        bad[pos_a8 + 3] = 2
        with self.assertRaisesRegex(subst.SubstError, 'unknown layout'):
            subst.read_manifest(bytes(bad))

    def test_worker_pack_merge_repack_hashes_and_required_marker(self):
        d1 = self._pattern(subst.chain_bytes(subst.DXT1, 64, 16, 7), seed=3)
        d5 = self._pattern(subst.chain_bytes(subst.DXT5, 16, 64, 7), seed=7)
        a8 = b'\x22' * (32 * 32)
        readable_asset = dataclasses.replace(asset('r_dxt', kind=subst.INLINE), readable=True)
        d1a = self._pattern(subst.chain_bytes(subst.DXT1A, 32, 32, 6), seed=13)

        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            # Single-process reference pack with preswizzle_dxt=True.
            w_all = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            w_all.add('sharedassets0.assets', 1, asset('d1', off=0), subst.DXT1, 64, 16, 7, d1)
            w_all.add('sharedassets0.assets', 2, asset('d5', off=100), subst.DXT5, 16, 64, 7, d5)
            w_all.add('resources.assets', 3, asset('a8', tf=subst.TF_ALPHA8, off=200), subst.A8, 32, 32, 1, a8)
            w_all.add('resources.assets', 4, readable_asset, subst.DXT1A, 32, 32, 6, d1a, approved_readable=True)
            man_all = w_all.write(tmp / 'single')

            # Split across 2 parallel worker packs and merge via merge_packs + CLI merge.
            w1 = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            w1.add('sharedassets0.assets', 1, asset('d1', off=0), subst.DXT1, 64, 16, 7, d1)
            w1.add('resources.assets', 3, asset('a8', tf=subst.TF_ALPHA8, off=200), subst.A8, 32, 32, 1, a8)
            p1 = w1.write(tmp / 'worker1')

            w2 = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            w2.add('sharedassets0.assets', 2, asset('d5', off=100), subst.DXT5, 16, 64, 7, d5)
            w2.add('resources.assets', 4, readable_asset, subst.DXT1A, 32, 32, 6, d1a, approved_readable=True)
            p2 = w2.write(tmp / 'worker2')

            req_dir = tmp / 'Game_Data'
            self.assertEqual(subst.main(['merge', str(tmp / 'merged'), str(p1), str(p2),
                                         '--file-order', 'sharedassets0.assets',
                                         '--file-order', 'resources.assets',
                                         '--write-required', str(req_dir)]), 0)
            man_merged = tmp / 'merged' / 'manifest.bin'
            # Exact byte-for-byte parity between single-process pack and merged worker packs!
            self.assertEqual(man_merged.read_bytes(), man_all.read_bytes())
            self.assertEqual((tmp / 'merged' / 'textures.bin').read_bytes(), (tmp / 'single' / 'textures.bin').read_bytes())
            req_raw = (req_dir / subst.REQUIRED_NAME).read_bytes()
            self.assertEqual(len(req_raw), 65)
            self.assertTrue(req_raw.endswith(b'\n'))
            self.assertNotIn(b'\r', req_raw)
            self.assertEqual(req_raw.decode('ascii').strip(), subst.manifest_sha256(man_all))

            # Disjoint serialized files across workers: merging [wA, wB] and [wB, wA] MUST produce byte-for-byte
            # identical manifests, containers, and SHA-256 (both canonical default order and explicit file_order).
            wa = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            wa.add('level0', 10, asset('lv0_d1', path='level0.resS', off=0), subst.DXT1, 64, 16, 7, d1)
            pa = wa.write(tmp / 'disjoint_a')

            wb = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            wb.add('sharedassets1.assets', 20, asset('sa1_d5', path='sharedassets1.assets.resS', off=0),
                   subst.DXT5, 16, 64, 7, d5)
            pb = wb.write(tmp / 'disjoint_b')

            m_ab = subst.merge_packs([pa, pb], tmp / 'merge_ab')
            m_ba = subst.merge_packs([pb, pa], tmp / 'merge_ba')
            self.assertEqual(m_ab.read_bytes(), m_ba.read_bytes())
            self.assertEqual((tmp / 'merge_ab' / 'textures.bin').read_bytes(),
                             (tmp / 'merge_ba' / 'textures.bin').read_bytes())
            self.assertEqual(subst.manifest_sha256(m_ab), subst.manifest_sha256(m_ba))

            order = ['sharedassets1.assets', 'level0']
            m_ab_ord = subst.merge_packs([pa, pb], tmp / 'merge_ab_ord', file_order=order)
            m_ba_ord = subst.merge_packs([pb, pa], tmp / 'merge_ba_ord', file_order=order)
            self.assertEqual(m_ab_ord.read_bytes(), m_ba_ord.read_bytes())
            self.assertEqual(subst.manifest_sha256(m_ab_ord), subst.manifest_sha256(m_ba_ord))
            self.assertEqual([r.file for r in subst.read_manifest(m_ab_ord.read_bytes()).textures],
                             ['sharedassets1.assets', 'level0'])

            # Writer.write(..., file_order=...) must register asset and stream names in final sorted order so
            # inserting b.assets before a.assets matches inserting a.assets before b.assets AND matches merge_packs.
            order_ab = ['a.assets', 'b.assets']
            w_ba = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            w_ba.add('b.assets', 20, asset('b_d5', path='b.assets.resS', off=0), subst.DXT5, 16, 64, 7, d5)
            w_ba.add('a.assets', 10, asset('a_d1', path='a.assets.resS', off=0), subst.DXT1, 64, 16, 7, d1)
            man_w_ba = w_ba.write(tmp / 'writer_ba', file_order=order_ab)

            w_ab = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            w_ab.add('a.assets', 10, asset('a_d1', path='a.assets.resS', off=0), subst.DXT1, 64, 16, 7, d1)
            w_ab.add('b.assets', 20, asset('b_d5', path='b.assets.resS', off=0), subst.DXT5, 16, 64, 7, d5)
            man_w_ab = w_ab.write(tmp / 'writer_ab', file_order=order_ab)

            w_only_a = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            w_only_a.add('a.assets', 10, asset('a_d1', path='a.assets.resS', off=0), subst.DXT1, 64, 16, 7, d1)
            p_only_a = w_only_a.write(tmp / 'only_a')

            w_only_b = subst.Writer('build-913', lz4=True, preswizzle_dxt=True)
            w_only_b.add('b.assets', 20, asset('b_d5', path='b.assets.resS', off=0), subst.DXT5, 16, 64, 7, d5)
            p_only_b = w_only_b.write(tmp / 'only_b')

            man_m_ab = subst.merge_packs([p_only_b, p_only_a], tmp / 'merge_only_ab', file_order=order_ab)
            self.assertEqual(man_w_ba.read_bytes(), man_w_ab.read_bytes())
            self.assertEqual(man_w_ba.read_bytes(), man_m_ab.read_bytes())
            self.assertEqual(subst.manifest_sha256(man_w_ba), subst.manifest_sha256(man_w_ab))
            self.assertEqual(subst.manifest_sha256(man_w_ba), subst.manifest_sha256(man_m_ab))

            # Repack linear -> --preswizzle-dxt -> linear round-trip via CLI.
            w_lin = subst.Writer('build-913', lz4=True, preswizzle_dxt=False)
            w_lin.add('sharedassets0.assets', 1, asset('d1', off=0), subst.DXT1, 64, 16, 7, d1)
            w_lin.add('sharedassets0.assets', 2, asset('d5', off=100), subst.DXT5, 16, 64, 7, d5)
            w_lin.add('resources.assets', 3, asset('a8', tf=subst.TF_ALPHA8, off=200), subst.A8, 32, 32, 1, a8)
            w_lin.add('resources.assets', 4, readable_asset, subst.DXT1A, 32, 32, 6, d1a, approved_readable=True)
            man_lin = w_lin.write(tmp / 'linear')

            req_repack = tmp / 'Repack_Data'
            self.assertEqual(subst.main(['repack', str(man_lin), str(tmp / 'repacked_swiz'),
                                         '--preswizzle-dxt', '--write-required', str(req_repack)]), 0)
            man_re_swiz = tmp / 'repacked_swiz' / 'manifest.bin'
            # Repacking linear with --preswizzle-dxt produces the exact same bytes and SHA-256 as fresh Writer(..., preswizzle_dxt=True)!
            self.assertEqual(man_re_swiz.read_bytes(), man_all.read_bytes())
            self.assertEqual((tmp / 'repacked_swiz' / 'textures.bin').read_bytes(),
                             (tmp / 'single' / 'textures.bin').read_bytes())
            repack_req_raw = (req_repack / subst.REQUIRED_NAME).read_bytes()
            self.assertEqual(len(repack_req_raw), 65)
            self.assertTrue(repack_req_raw.endswith(b'\n'))
            self.assertNotIn(b'\r', repack_req_raw)
            self.assertEqual(repack_req_raw.decode('ascii').strip(), subst.manifest_sha256(man_all))

            # Idempotency: repacking an already-swizzled pack with --preswizzle-dxt does NOT double-swizzle.
            man_re_again = subst.repack(man_re_swiz, tmp / 'repacked_again', preswizzle_dxt=True)
            self.assertEqual(man_re_again.read_bytes(), man_all.read_bytes())

            # Repacking swizzled back to linear restores the exact original linear pack byte-for-byte!
            self.assertEqual(subst.main(['repack', str(man_re_swiz), str(tmp / 'repacked_lin')]), 0)
            self.assertEqual((tmp / 'repacked_lin' / 'manifest.bin').read_bytes(), man_lin.read_bytes())
            self.assertEqual((tmp / 'repacked_lin' / 'textures.bin').read_bytes(),
                             (tmp / 'linear' / 'textures.bin').read_bytes())

            # Summary CLI succeeds on pre-swizzled packs.
            self.assertEqual(subst.main([str(man_all), 'summary']), 0)
            self.assertEqual(subst.main([str(man_all), 'verify']), 0)

    def test_legacy_10_field_worker_tuples_and_mixed_11_field_append(self):
        """Existing port browser builders append 10-field tuples directly to Writer.items; keep 100% compatible."""
        d1 = self._pattern(subst.chain_bytes(subst.DXT1, 32, 16, 6), seed=21)
        d5_swiz = subst.swizzle_dxt_chain(subst.DXT5, 16, 32, 6,
                                          self._pattern(subst.chain_bytes(subst.DXT5, 16, 32, 6), seed=22))
        a8 = b'\x7f' * (16 * 16)
        with tempfile.TemporaryDirectory() as d:
            w = subst.Writer('legacy-port', lz4=False)
            # Exact 10-field tuple format appended by port web/builder.py scripts:
            # (file, path_id, asset, fmt, codec, mips, width, height, stored, texel_bytes)
            w.items.append(('sharedassets0.assets', 1, asset('leg_d1'), subst.DXT1, subst.CODEC_NONE, 6, 32, 16, d1, len(d1)))
            w.items.append(('sharedassets0.assets', 2, asset('leg_a8', tf=subst.TF_ALPHA8, off=100),
                            subst.A8, subst.CODEC_NONE, 1, 16, 16, a8, len(a8)))
            # Alongside add_stored(..., layout=LAYOUT_GXM_SWIZZLED) and explicit 11-field tuple append.
            w.add_stored('sharedassets0.assets', 3, asset('swiz_d5', off=200), subst.DXT5, 16, 32, 6, d5_swiz,
                         subst.CODEC_NONE, layout=subst.LAYOUT_GXM_SWIZZLED)
            w.items.append(('sharedassets0.assets', 4, asset('t11_d5', off=300), subst.DXT5, subst.CODEC_NONE, 6,
                            16, 32, d5_swiz, len(d5_swiz), subst.LAYOUT_GXM_SWIZZLED))
            # Existing 0..9 tuple indices on items added by Writer.add_stored must remain at their legacy positions.
            self.assertEqual(w.items[2][6:10], (16, 32, d5_swiz, len(d5_swiz)))
            man = w.write(d)
            m, _ = subst.verify_pack(man)
            self.assertEqual([(r.path_id, r.layout) for r in m.textures], [
                (1, subst.LAYOUT_LINEAR),
                (2, subst.LAYOUT_LINEAR),
                (3, subst.LAYOUT_GXM_SWIZZLED),
                (4, subst.LAYOUT_GXM_SWIZZLED),
            ])
            # Invalid 11-field layout/format pair appended directly to w.items is rejected on write().
            bad = subst.Writer('bad', lz4=False)
            bad.items.append(('f', 1, asset('a8', tf=subst.TF_ALPHA8), subst.A8, subst.CODEC_NONE, 1, 16, 16, a8, len(a8),
                              subst.LAYOUT_GXM_SWIZZLED))
            with self.assertRaisesRegex(subst.SubstError, 'GXM swizzled'):
                bad.write(Path(d) / 'bad')

    def test_linear_payload_helpers_for_browser_staging_verification(self):
        d1 = self._pattern(subst.chain_bytes(subst.DXT1, 64, 16, 7), seed=41)
        d5 = self._pattern(subst.chain_bytes(subst.DXT5, 16, 64, 7), seed=42)
        a8 = b'\x33' * (32 * 32)
        self.assertEqual(subst.target_layout(subst.DXT1, preswizzle_dxt=False), subst.LAYOUT_LINEAR)
        self.assertEqual(subst.target_layout(subst.DXT1, preswizzle_dxt=True), subst.LAYOUT_GXM_SWIZZLED)
        self.assertEqual(subst.target_layout(subst.DXT1A, preswizzle_dxt=True), subst.LAYOUT_GXM_SWIZZLED)
        self.assertEqual(subst.target_layout(subst.DXT5, preswizzle_dxt=True), subst.LAYOUT_GXM_SWIZZLED)
        self.assertEqual(subst.target_layout(subst.A8, preswizzle_dxt=True), subst.LAYOUT_LINEAR)

        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            for preswiz in (False, True):
                w = subst.Writer('stage-verify', lz4=True, preswizzle_dxt=preswiz)
                w.add('sharedassets0.assets', 1, asset('d1', off=0), subst.DXT1, 64, 16, 7, d1)
                w.add('sharedassets0.assets', 2, asset('d5', off=100), subst.DXT5, 16, 64, 7, d5)
                w.add('sharedassets0.assets', 3, asset('a8', tf=subst.TF_ALPHA8, off=200), subst.A8, 32, 32, 1, a8)
                man = w.write(tmp / ('swiz' if preswiz else 'lin'))
                m = subst.read_manifest(man.read_bytes())
                expected = {1: d1, 2: d5, 3: a8}
                for r in m.textures:
                    # read_linear_payload returns exact linear bytes regardless of whether the pack is pre-swizzled.
                    got_lin = subst.read_linear_payload(man, r, manifest=m)
                    self.assertEqual(got_lin, expected[r.path_id])
                    # payload_from_linear matches read_payload (stored layout) byte for byte.
                    got_stored = subst.read_payload(man, r, manifest=m)
                    self.assertEqual(
                        subst.payload_from_linear(r.fmt, r.width, r.height, r.mips, expected[r.path_id], layout=r.layout),
                        got_stored,
                    )
                    self.assertEqual(subst.payload_to_linear(r, got_stored), expected[r.path_id])
        with self.assertRaisesRegex(subst.SubstError, 'GXM swizzled'):
            subst.payload_from_linear(subst.A8, 32, 32, 1, a8, layout=subst.LAYOUT_GXM_SWIZZLED)
        with self.assertRaisesRegex(subst.SubstError, 'unknown layout'):
            subst.payload_from_linear(subst.DXT1, 64, 16, 7, d1, layout=9)

    def test_cross_language_golden_sha256_parity_with_cpp_gxm_image(self):
        """Must match the identical golden SHA-256 table checked against C++ gxm_image.h in texture_subst_test.cpp."""
        import hashlib

        def pat(n):
            return bytes((((i * 2654435761) & 0xFFFFFFFF) >> 13) & 0xFF for i in range(n))

        goldens = [
            (subst.DXT1, 64, 64, 7,
             'aa9c02eec80a7a70e5df621f54da088104e93933788b1a526fded01d6bd499c3',
             'aa9c02eec80a7a70e5df621f54da088104e93933788b1a526fded01d6bd499c3'),
            (subst.DXT5, 64, 16, 7,
             '464a43eb6d3c5c8edd0c3c149cd3bcf5d7923a0fce37f8c2b859352f575234e7',
             'd27eca8ab405d89da06500b4dc31e492f2a13385581c827f74fa9295d304dab2'),
            (subst.DXT1A, 16, 64, 7,
             'b161886903bb827f5a8a1c30da301ab49f670d94a41562a2ec83db5323c4bc2e',
             'c4015f14372e025ba965c0f6e1cf4dc1395ff1daf5e1d8fe71c61920f02fca66'),
            (subst.DXT1, 256, 64, 9,
             '0e739538767e5226d2431ff6288f0b41aa478d7ad183b611b5a2362a9b6ae0c2',
             '9912b1fb52cc17e5d8ee6371ad4b8d329590a981496cabc65dfdb67bda271dc1'),
            (subst.DXT5, 64, 256, 9,
             '2c116510ffe758596a44090188b8fe8fd86fcbaa3c51cf021a9b6799f192b007',
             '58f2c3b1035c29bbf517810794ab69a0ae58058066391f683e24749591ece62e'),
            (subst.DXT1, 8, 4, 4,
             '3b595cf703330a69950b9a8c1e4094173aed964009d841922d60e9b011d2cb83',
             '82b0cdcba1f8de1a1f79a7ba07fd1277c790776d3f7f58b985f0e6019e586296'),
            (subst.DXT5, 4, 8, 4,
             'f261d82db34b8971042fd779c17ad06c5fab7592ac29e7563c4e5761139a205e',
             'fc134a3ea0e6c07d4df416a6751701becfd8675a944dd57ed6a5bfbed3b38a3e'),
        ]
        for fmt, w, h, mips, want_full, want_gxm in goldens:
            raw = pat(subst.chain_bytes(fmt, w, h, mips))
            sw = subst.swizzle_dxt_chain(fmt, w, h, mips, raw)
            gxm_n = subst.chain_bytes(fmt, w, h, subst.gxm_chain_levels(w, h, mips))
            self.assertEqual(hashlib.sha256(sw).hexdigest(), want_full)
            self.assertEqual(hashlib.sha256(sw[:gxm_n]).hexdigest(), want_gxm)
            self.assertEqual(subst.unswizzle_dxt_chain(fmt, w, h, mips, sw), raw)


class InventoryFastPathTest(unittest.TestCase):
    @staticmethod
    def _node(name, typ, children=()):
        class _N:
            pass
        n = _N()
        n.m_Name = name
        n.m_Type = typ
        n.m_Children = list(children)
        return n

    def _streaming_info_node(self, off_type='UInt64', name='m_StreamData'):
        return self._node(name, 'StreamingInfo', [
            self._node('offset', off_type),
            self._node('size', 'unsigned int'),
            self._node('path', 'string'),
        ])

    def test_typetree_stream_plan(self):
        # Font: no stream fields anywhere.
        font = self._node('Base', 'Font', [
            self._node('m_Name', 'string'),
            self._node('m_FontData', 'vector'),
        ])
        self.assertEqual(subst._typetree_stream_plan(font), (False, 0))

        # Mesh (Unity 2020+): single trailing StreamingInfo with UInt64 offset -> 16-byte empty tail.
        mesh64 = self._node('Base', 'Mesh', [
            self._node('m_Name', 'string'),
            self._streaming_info_node('UInt64'),
        ])
        self.assertEqual(subst._typetree_stream_plan(mesh64), (True, 16))

        # Mesh (Unity 2018/2019): trailing StreamingInfo with 32-bit offset -> 12-byte empty tail.
        mesh32 = self._node('Base', 'Mesh', [
            self._node('m_Name', 'string'),
            self._streaming_info_node('unsigned int'),
        ])
        self.assertEqual(subst._typetree_stream_plan(mesh32), (True, 12))

        # Cubemap: StreamingInfo is NOT the last child (m_SourceTextures follows) -> no tail shortcut.
        cubemap = self._node('Base', 'Cubemap', [
            self._streaming_info_node('UInt64'),
            self._node('m_SourceTextures', 'vector'),
        ])
        self.assertEqual(subst._typetree_stream_plan(cubemap), (True, 0))

        # AudioClip: StreamedResource (not StreamingInfo) -> no tail shortcut.
        audio = self._node('Base', 'AudioClip', [
            self._node('m_Resource', 'StreamedResource', [
                self._node('m_Source', 'string'),
                self._node('m_Offset', 'FileSize'),
                self._node('m_Size', 'UInt64'),
            ]),
        ])
        self.assertEqual(subst._typetree_stream_plan(audio), (True, 0))

        # Nested or duplicate stream fields -> no tail shortcut.
        dup = self._node('Base', 'Custom', [
            self._streaming_info_node('UInt64', 'm_Resource'),
            self._streaming_info_node('UInt64', 'm_StreamData'),
        ])
        self.assertEqual(subst._typetree_stream_plan(dup), (True, 0))

    def test_can_skip_stream_parse_and_inventory_fast_path(self):
        import types
        from unittest import mock

        class FakeReader:
            def __init__(self, data):
                self._data = data
                self.Length = len(data)
                self.Position = 7

            def read_bytes(self, n):
                out = self._data[self.Position:self.Position + n]
                self.Position += len(out)
                return out

        class FakeObj:
            def __init__(self, af, pid, cls, type_id, reader, start, size, node, parsed=None, fail_parse=False):
                self.assets_file = af
                self.path_id = pid
                self.type = types.SimpleNamespace(name=cls)
                self.type_id = type_id
                self.serialized_type = types.SimpleNamespace(script_id=None)
                self.reader = reader
                self.byte_start = start
                self.byte_size = size
                self._node = node
                self._parsed = parsed
                self._fail_parse = fail_parse
                self.parse_calls = 0

            def _get_typetree_node(self):
                if isinstance(self._node, Exception):
                    raise self._node
                return self._node

            def parse_as_dict(self):
                self.parse_calls += 1
                if self._fail_parse:
                    raise RuntimeError('corrupt object')
                return self._parsed

        af = types.SimpleNamespace(name='sharedassets0.assets')
        font_node = self._node('Base', 'Font', [self._node('m_FontData', 'vector')])
        mesh_node = self._node('Base', 'Mesh', [self._node('m_Name', 'string'), self._streaming_info_node('UInt64')])
        audio_node = self._node('Base', 'AudioClip', [self._node('m_Resource', 'StreamedResource', [])])

        # Layout: [32B font | 24B inline mesh (16 zero tail) | 24B streamed mesh (non-zero tail) | 16B audio]
        buf = (
            b'\xaa' * 32
            + (b'\xbb' * 8 + b'\x00' * 16)
            + (b'\xcc' * 8 + b'\x00' * 12 + b'\x01\x00\x00\x00')
            + b'\xdd' * 16
        )
        reader = FakeReader(buf)

        o_font = FakeObj(af, 1, 'Font', 128, reader, 0, 32, font_node, fail_parse=True)
        o_mesh_inline = FakeObj(af, 2, 'Mesh', 43, reader, 32, 24, mesh_node, fail_parse=True)
        o_mesh_stream = FakeObj(
            af, 3, 'Mesh', 43, reader, 56, 24, mesh_node,
            parsed={'m_StreamData': {'offset': 64, 'size': 128, 'path': 'sharedassets0.assets.resS'}},
        )
        o_audio = FakeObj(
            af, 4, 'AudioClip', 83, reader, 80, 16, audio_node,
            parsed={'m_Resource': {'m_Source': 'sharedassets0.resource', 'm_Offset': 0, 'm_Size': 512}},
        )

        # Truncated Font object must NOT be skipped so unreadable data still raises SubstError.
        o_trunc = FakeObj(af, 5, 'Font', 128, reader, len(buf) - 4, 32, font_node, fail_parse=True)
        self.assertFalse(subst._can_skip_stream_parse(o_trunc, {}))

        # Missing/broken TypeTree falls back safely to parse_as_dict.
        o_notree = FakeObj(af, 6, 'Mesh', 43, reader, 32, 24, RuntimeError('no tree'))
        self.assertFalse(subst._can_skip_stream_parse(o_notree, {}))

        loaded = []

        def fake_load(path):
            loaded.append(Path(path).name)
            return types.SimpleNamespace(objects=[o_font, o_mesh_inline, o_mesh_stream, o_audio])

        fake_unitypy = types.SimpleNamespace(load=fake_load)
        with mock.patch.dict(sys.modules, {'UnityPy': fake_unitypy}):
            inv = subst.inventory('/fake', files=['sharedassets0.assets'])

        self.assertEqual(loaded, ['sharedassets0.assets'])
        self.assertEqual(o_font.parse_calls, 0)
        self.assertEqual(o_mesh_inline.parse_calls, 0)
        self.assertEqual(o_mesh_stream.parse_calls, 1)
        self.assertEqual(o_audio.parse_calls, 1)
        self.assertEqual(reader.Position, 7)
        self.assertEqual(inv['textures'], [])
        self.assertEqual(inv['streams'], [
            {'file': 'sharedassets0.assets', 'path_id': 3, 'class': 'Mesh',
             'path': 'sharedassets0.assets.resS', 'offset': 64, 'size': 128},
            {'file': 'sharedassets0.assets', 'path_id': 4, 'class': 'AudioClip',
             'path': 'sharedassets0.resource', 'offset': 0, 'size': 512},
        ])

        # Verify truncated object raises SubstError via inventory().
        def fake_load_trunc(path):
            return types.SimpleNamespace(objects=[o_trunc])

        with mock.patch.dict(sys.modules, {'UnityPy': types.SimpleNamespace(load=fake_load_trunc)}):
            with self.assertRaisesRegex(subst.SubstError, 'unreadable'):
                subst.inventory('/fake', files=['sharedassets0.assets'])

    def test_inventory_disposes_readers_on_success_and_error(self):
        import types
        from unittest import mock

        open_now = set()
        peak_open = 0

        def _make_env(name, fail=False):
            open_now.add(name)
            nonlocal peak_open
            peak_open = max(peak_open, len(open_now))
            af = types.SimpleNamespace(name=name)
            if fail:
                obj = types.SimpleNamespace(
                    assets_file=af, path_id=2, type=types.SimpleNamespace(name='AudioClip'),
                    _get_typetree_node=lambda: (_ for _ in ()).throw(RuntimeError('no tree')),
                    parse_as_dict=lambda: (_ for _ in ()).throw(RuntimeError('boom')),
                )
            else:
                tex = types.SimpleNamespace(
                    m_Name='t', m_Width=4, m_Height=4, m_TextureFormat=4, m_MipCount=1,
                    m_CompleteImageSize=64, m_StreamData=None, image_data=b'\x00' * 64, m_IsReadable=False,
                )
                obj = types.SimpleNamespace(
                    assets_file=af, path_id=1, type=types.SimpleNamespace(name='Texture2D'),
                    read=lambda t=tex: t,
                )
            sf = types.SimpleNamespace(
                reader=types.SimpleNamespace(dispose=lambda n=name: open_now.discard(n)),
            )
            return types.SimpleNamespace(objects=[obj], files={name: sf})

        with mock.patch.dict(sys.modules, {'UnityPy': types.SimpleNamespace(load=lambda p: _make_env(Path(p).name))}):
            inv = subst.inventory('/fake', files=['a.assets', 'b.assets', 'c.assets'])
        self.assertEqual(len(inv['textures']), 3)
        self.assertEqual(peak_open, 1)
        self.assertEqual(open_now, set())

        def load_fail_second(p):
            name = Path(p).name
            return _make_env(name, fail=(name == 'b.assets'))

        with mock.patch.dict(sys.modules, {'UnityPy': types.SimpleNamespace(load=load_fail_second)}):
            with self.assertRaisesRegex(subst.SubstError, 'unreadable'):
                subst.inventory('/fake', files=['a.assets', 'b.assets'])
        self.assertEqual(open_now, set())


def _align4(b: bytes) -> bytes:
    rem = len(b) & 3
    return b + (b'\x00' * (4 - rem) if rem else b'')


def _unity_str(s: str) -> bytes:
    e = s.encode('utf-8')
    return _align4(struct.pack('<I', len(e)) + e)


def _make_tex2d_payload(name, w, h, *, stream_path='', stream_off=0, stream_size=0, inline_data=b'', readable=False):
    """Minimal Unity 2020.3.36f1 RGBA32 Texture2D object bytes parseable by UnityPy."""
    b = bytearray()
    b += _unity_str(name)
    b += struct.pack('<iBB', 4, 0, 0)
    b = bytearray(_align4(b))
    b += struct.pack('<iiIiii', w, h, w * h * 4, 0, 4, 1)  # RGBA32 = 4, mips = 1
    b += struct.pack('<BBBB', int(readable), 0, 0, 0)
    b += struct.pack('<iii', 0, 1, 2)  # priority, imageCount=1, dim=2D
    b += struct.pack('<iifiii', 1, 1, 0.0, 0, 0, 0)
    b += struct.pack('<ii', 0, 1)
    b += struct.pack('<I', 0)  # m_PlatformBlob
    b += _align4(struct.pack('<I', len(inline_data)) + inline_data)
    b += struct.pack('<QI', stream_off, stream_size) + _unity_str(stream_path)
    return bytes(b)


def _make_serialized_file(objects, version='2020.3.36f1'):
    """Minimal format-17 SerializedFile from [(path_id, class_id, payload_bytes), ...]."""
    class_ids = []
    for _, cid, _ in objects:
        if cid not in class_ids:
            class_ids.append(cid)
    type_idx = {cid: i for i, cid in enumerate(class_ids)}

    meta = bytearray(version.encode('ascii') + b'\x00')
    meta += struct.pack('<IB', 5, 0)  # target_platform=5, enable_type_tree=False
    meta += struct.pack('<I', len(class_ids))
    for cid in class_ids:
        meta += struct.pack('<iBh', cid, 0, -1) + b'\x00' * 16
    meta += struct.pack('<I', len(objects))
    meta = bytearray(_align4(meta))

    data = bytearray()
    for pid, cid, payload in objects:
        off = len(data)
        data += payload
        data = bytearray(_align4(data))
        meta += struct.pack('<qIII', pid, off, len(payload), type_idx[cid])
    meta += struct.pack('<II', 0, 0) + b'\x00'

    data_off = max(128, (20 + len(meta) + 15) & ~15)
    file_size = data_off + len(data)
    head = struct.pack('>IIII', len(meta), file_size, 17, data_off) + b'\x00' * 4
    return head + bytes(meta) + b'\x00' * (data_off - 20 - len(meta)) + bytes(data)


def _make_unityfs_bundle(entries, *, compress_lz4=False, revision='2020.3.36f1'):
    """Minimal UnityFS format-7 bundle from [(entry_path, bytes, flags), ...]."""
    stream = bytearray()
    dir_entries = []
    for path, payload, flags in entries:
        dir_entries.append((len(stream), len(payload), flags, path))
        stream += payload
    raw_stream = bytes(stream)
    if compress_lz4:
        import lz4.block

        comp_stream = lz4.block.compress(raw_stream, store_size=False)
        bflags = 2  # LZ4
    else:
        comp_stream = raw_stream
        bflags = 0

    info = bytearray(16)  # 16-byte hash
    info += struct.pack('>i', 1)
    info += struct.pack('>IIH', len(raw_stream), len(comp_stream), bflags)
    info += struct.pack('>i', len(dir_entries))
    for off, size, flags, path in dir_entries:
        info += struct.pack('>QQI', off, size, flags) + path.encode('utf-8') + b'\x00'
    info_bytes = bytes(info)

    prefix = b'UnityFS\x00' + struct.pack('>I', 7) + b'5.x.x\x00' + revision.encode('ascii') + b'\x00'
    hdr_len = len(prefix) + 20
    pad = (-hdr_len) & 15
    total = hdr_len + pad + len(info_bytes) + len(comp_stream)
    return prefix + struct.pack('>QIII', total, len(info_bytes), len(info_bytes), 0) + b'\x00' * pad + info_bytes + comp_stream


class BundleSubstTest(unittest.TestCase):
    def test_normalize_stream_path_and_asset_info(self):
        import types

        self.assertEqual(subst.normalize_stream_path('sharedassets0.assets.resS'), 'sharedassets0.assets.resS')
        self.assertEqual(subst.normalize_stream_path('archive:/CAB-deadbeef/CAB-deadbeef.resS'), 'CAB-deadbeef.resS')
        self.assertEqual(subst.normalize_stream_path('ARCHIVE:/CAB-deadbeef/CAB-deadbeef.resS'), 'CAB-deadbeef.resS')
        self.assertEqual(subst.normalize_stream_path('archive:\\CAB-deadbeef\\CAB-deadbeef.resS'), 'CAB-deadbeef.resS')
        self.assertEqual(subst.normalize_stream_path('archive:/CAB-deadbeef/nested/CAB-deadbeef.resS'), 'CAB-deadbeef.resS')
        self.assertEqual(subst.normalize_stream_path('library/unity default resources'), 'Resources/unity default resources')
        self.assertEqual(subst.normalize_stream_path('resources/unity_builtin_extra'), 'Resources/unity_builtin_extra')
        self.assertIsNone(subst.normalize_stream_path(None))
        self.assertEqual(subst.normalize_stream_path(''), '')

        # asset_info normalizes archive:/... so Writer writes a valid v1 manifest without colons.
        fake_tex = types.SimpleNamespace(
            m_Name='bundled_albedo',
            m_Width=4,
            m_Height=4,
            m_TextureFormat=4,
            m_MipCount=1,
            m_CompleteImageSize=64,
            m_StreamData=types.SimpleNamespace(
                path='archive:/CAB-deadbeef/CAB-deadbeef.resS', offset=128, size=64,
            ),
            image_data=b'',
            m_IsReadable=False,
        )
        info = subst.asset_info(fake_tex, sha=b'\x02' * 32)
        self.assertEqual(info.data_kind, subst.STREAM)
        self.assertEqual(info.stream_path, 'CAB-deadbeef.resS')
        self.assertEqual((info.data_offset, info.data_size), (128, 64))

        with tempfile.TemporaryDirectory() as d:
            w = subst.Writer('bundle-build', lz4=False)
            w.add('CAB-deadbeef', 42, info, subst.RGBA8, 4, 4, 1, b'\x7f' * 64)
            man = w.write(d)
            m, _ = subst.verify_pack(man)
            self.assertEqual(m.names, ['CAB-deadbeef', 'CAB-deadbeef.resS'])
            rec = m.find('cab-deadbeef', 42)
            self.assertIsNotNone(rec)
            self.assertEqual(rec.asset.stream_path, 'CAB-deadbeef.resS')

    def test_skippable_streams_with_bundle_cab_streams(self):
        with tempfile.TemporaryDirectory() as d:
            w = subst.Writer('b', lz4=False)
            w.add('CAB-deadbeef', 10, asset('t0', path='CAB-deadbeef.resS', off=0, size=64),
                  subst.DXT1, 4, 4, 1, b'\0' * 8)
            w.add('CAB-deadbeef', 11, asset('t1', path='CAB-deadbeef.resS', off=64, size=64),
                  subst.DXT1, 4, 4, 1, b'\0' * 8)
            m = subst.read_manifest(w.write(d).read_bytes())

        # Both normalized CAB-*.resS and raw archive:/CAB-.../CAB-*.resS inventory records match cleanly.
        inv = {'streams': [
            {'file': 'CAB-deadbeef', 'path_id': 10, 'class': 'Texture2D',
             'path': 'CAB-deadbeef.resS', 'offset': 0, 'size': 64},
            {'file': 'CAB-deadbeef', 'path_id': 11, 'class': 'Texture2D',
             'path': 'archive:/CAB-deadbeef/CAB-deadbeef.resS', 'offset': 64, 'size': 64},
        ]}
        self.assertEqual(subst.skippable_streams(m, inv), ['cab-deadbeef.ress'])

        # A Mesh or AudioClip sharing CAB-deadbeef.resS (even via archive:/ and other letter case) keeps it.
        inv['streams'].append({
            'file': 'CAB-deadbeef', 'path_id': 99, 'class': 'Mesh',
            'path': 'archive:/CAB-DEADBEEF/CAB-DEADBEEF.resS', 'offset': 128, 'size': 32,
        })
        self.assertEqual(subst.skippable_streams(m, inv), [])
        inv['streams'].pop()

        # Range mismatch keeps it.
        inv['streams'][1]['offset'] = 65
        self.assertEqual(subst.skippable_streams(m, inv), [])

    def test_bundle_files_discovery_and_globs(self):
        with tempfile.TemporaryDirectory() as d:
            data = Path(d) / 'Game_Data'
            aa = data / 'StreamingAssets' / 'aa' / 'Standalone'
            aa.mkdir(parents=True)
            (aa / 'b_second.bundle').write_bytes(b'x')
            (aa / 'a_first.ab').write_bytes(b'x')
            (aa / 'ignored.json').write_bytes(b'{}')
            (data / 'StreamingAssets' / 'extra.unity3d').write_bytes(b'x')
            (data / 'data.unity3d').write_bytes(b'x')

            auto = subst.bundle_files(data)
            rels = [p.relative_to(data).as_posix() for p in auto]
            self.assertEqual(rels, [
                'data.unity3d',
                'StreamingAssets/aa/Standalone/a_first.ab',
                'StreamingAssets/aa/Standalone/b_second.bundle',
                'StreamingAssets/extra.unity3d',
            ])

            # Explicit dir + glob + duplicate file are deduplicated and sorted deterministically.
            explicit = subst.bundle_files(data, bundles=[
                'StreamingAssets/aa',
                'StreamingAssets/aa/Standalone/*.bundle',
                str(aa / 'b_second.bundle'),
            ])
            self.assertEqual([p.relative_to(data).as_posix() for p in explicit], [
                'StreamingAssets/aa/Standalone/a_first.ab',
                'StreamingAssets/aa/Standalone/b_second.bundle',
            ])

            with self.assertRaisesRegex(subst.SubstError, 'not found'):
                subst.bundle_files(data, bundles=['StreamingAssets/missing.bundle'])

    def test_synthetic_unityfs_bundle_inventory_iter_and_pack_end_to_end(self):
        import hashlib
        import json

        # Build a 4x4 RGBA32 texture with distinct bottom (y=0) and top (y=3) rows so vertical flip is verified!
        bottom_first = np.zeros((4, 4, 4), dtype=np.uint8)
        bottom_first[0, :] = [255, 0, 0, 255]    # Unity bottom row (y=0): red
        bottom_first[1, :] = [0, 255, 0, 255]    # y=1: green
        bottom_first[2, :] = [0, 0, 255, 255]    # y=2: blue
        bottom_first[3, :] = [255, 255, 0, 255]  # Unity top row (y=3): yellow
        stream_tex_bytes = bottom_first.tobytes()

        # Prefix 32 padding bytes in CAB-deadbeef.resS so offset != 0 is exercised too.
        pad_prefix = b'\xee' * 32
        ress_bytes = pad_prefix + stream_tex_bytes

        # Second texture: readable (must be skipped by default pack rule, still listed in inventory).
        readable_inline = bytes([12, 34, 56, 255] * 16)

        sf_bytes = _make_serialized_file([
            (42, 28, _make_tex2d_payload(
                'bundle_hero', 4, 4,
                stream_path='archive:/CAB-deadbeef/CAB-deadbeef.resS',
                stream_off=len(pad_prefix),
                stream_size=len(stream_tex_bytes),
                readable=False,
            )),
            (43, 28, _make_tex2d_payload(
                'bundle_cpu_readable', 4, 4,
                inline_data=readable_inline,
                readable=True,
            )),
        ])
        bundle_bytes = _make_unityfs_bundle([
            ('CAB-deadbeef', sf_bytes, 4),
            ('CAB-deadbeef.resS', ress_bytes, 0),
        ], compress_lz4=True)

        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            data = tmp / 'Game_Data'
            aa = data / 'StreamingAssets' / 'aa'
            aa.mkdir(parents=True)
            bpath = aa / 'textures_01.bundle'
            bpath.write_bytes(bundle_bytes)

            # Default inventory(data) scans loose files only -> unchanged behavior, sees 0 bundled textures.
            inv_default = subst.inventory(data)
            self.assertEqual(inv_default, {'textures': [], 'streams': []})

            # Opt-in include_bundles=True scans StreamingAssets/*.bundle and normalizes archive:/... paths.
            inv = subst.inventory(data, include_bundles=True)
            self.assertEqual(len(inv['textures']), 2)
            by_pid = {t['path_id']: t for t in inv['textures']}
            self.assertEqual(by_pid[42]['file'], 'CAB-deadbeef')
            self.assertEqual(by_pid[42]['bundle'], 'StreamingAssets/aa/textures_01.bundle')
            self.assertEqual(by_pid[42]['info']['name'], 'bundle_hero')
            self.assertEqual(by_pid[42]['info']['stream_path'], 'CAB-deadbeef.resS')
            self.assertEqual(by_pid[42]['info']['data_offset'], 32)
            self.assertEqual(by_pid[42]['info']['data_size'], 64)
            self.assertEqual(by_pid[43]['info']['readable'], True)
            self.assertEqual(inv['streams'], [{
                'file': 'CAB-deadbeef',
                'path_id': 42,
                'bundle': 'StreamingAssets/aa/textures_01.bundle',
                'class': 'Texture2D',
                'path': 'CAB-deadbeef.resS',
                'offset': 32,
                'size': 64,
            }])

            # CLI inventory --bundles + --bundles-only + --json.
            inv_json = tmp / 'inv.json'
            self.assertEqual(subst.main([
                'inventory', str(data), '--bundles', 'StreamingAssets/aa/*.bundle',
                '--bundles-only', '--json', str(inv_json),
            ]), 0)
            self.assertEqual(json.loads(inv_json.read_text()), inv)

            # iter_textures streams bundled Texture2D with exact source_sha256 from CAB-deadbeef.resS and
            # bottom-first RGBA pixels matching Unity's row order!
            items = []
            for item in subst.iter_textures(data, files=[], include_bundles=True):
                items.append((item.file, item.path_id, item.bundle, item.asset, item.rgba()))
            self.assertEqual(len(items), 2)
            f0, pid0, b0, a0, rgba0 = items[0]
            self.assertEqual((f0, pid0, b0), ('CAB-deadbeef', 42, 'StreamingAssets/aa/textures_01.bundle'))
            self.assertEqual(a0.stream_path, 'CAB-deadbeef.resS')
            self.assertEqual(a0.source_sha256, hashlib.sha256(stream_tex_bytes).digest())
            self.assertTrue(np.array_equal(rgba0, bottom_first))

            # CLI pack --bundles --bundles-only --format RGBA8 --write-required produces a verified v1 pack.
            pack_dir = tmp / 'packed'
            req_dir = tmp / 'req_out'
            self.assertEqual(subst.main([
                'pack', str(data), str(pack_dir),
                '--build', 'bundle-test',
                '--format', 'rgba8',
                '--no-lz4',
                '--bundles', 'StreamingAssets/aa',
                '--bundles-only',
                '--write-required', str(req_dir),
            ]), 0)
            man_path = pack_dir / 'manifest.bin'
            m, _ = subst.verify_pack(man_path)
            self.assertEqual(m.build, 'bundle-test')
            self.assertEqual(m.names, ['CAB-deadbeef', 'CAB-deadbeef.resS'])
            self.assertEqual(len(m.textures), 1)  # readable texture 43 skipped by default
            rec = m.find('CAB-deadbeef', 42)
            self.assertIsNotNone(rec)
            self.assertEqual(rec.asset.stream_path, 'CAB-deadbeef.resS')
            self.assertEqual(rec.asset.data_offset, 32)
            self.assertEqual(rec.asset.data_size, 64)
            self.assertEqual(rec.asset.source_sha256, hashlib.sha256(stream_tex_bytes).digest())
            self.assertEqual(subst.read_linear_payload(man_path, rec, manifest=m), stream_tex_bytes)
            self.assertEqual(subst.skippable_streams(m, inv), ['cab-deadbeef.ress'])
            self.assertEqual((req_dir / subst.REQUIRED_NAME).read_text().strip(), subst.manifest_sha256(man_path))

    def test_bundle_inventory_streams_one_bundle_at_a_time_and_disposes_readers(self):
        import types
        from unittest import mock

        open_now = set()
        peak_open = 0

        def _make_bundle_env(bundle_name, fail=False):
            open_now.add(bundle_name)
            nonlocal peak_open
            peak_open = max(peak_open, len(open_now))
            cab_name = f'CAB-{bundle_name.split(".")[0]}'
            sf = types.SimpleNamespace(
                name=cab_name,
                objects=[],
                reader=types.SimpleNamespace(dispose=lambda n=bundle_name: open_now.discard(n)),
            )
            external_sf = types.SimpleNamespace(name='sharedassets0.assets', objects=[])
            if fail:
                obj = types.SimpleNamespace(
                    assets_file=sf, path_id=2, type=types.SimpleNamespace(name='AudioClip'),
                    _get_typetree_node=lambda: (_ for _ in ()).throw(RuntimeError('no tree')),
                    parse_as_dict=lambda: (_ for _ in ()).throw(RuntimeError('corrupt')),
                )
                ext_obj = None
            else:
                tex = types.SimpleNamespace(
                    m_Name=f'tex_{bundle_name}', m_Width=4, m_Height=4, m_TextureFormat=4, m_MipCount=1,
                    m_CompleteImageSize=64,
                    m_StreamData=types.SimpleNamespace(
                        path=f'archive:/{cab_name}/{cab_name}.resS', offset=0, size=64,
                    ),
                    image_data=b'', m_IsReadable=False,
                )
                obj = types.SimpleNamespace(
                    assets_file=sf, path_id=1, type=types.SimpleNamespace(name='Texture2D'),
                    read=lambda t=tex: t,
                )
                # External dependency object NOT owned by BundleFile.files must be ignored!
                ext_obj = types.SimpleNamespace(
                    assets_file=external_sf, path_id=999, type=types.SimpleNamespace(name='Texture2D'),
                    read=lambda: (_ for _ in ()).throw(AssertionError('external file must not be scanned')),
                )
            bf = types.SimpleNamespace(
                files={cab_name: sf},
                reader=types.SimpleNamespace(dispose=lambda n=bundle_name: open_now.discard(n)),
            )
            objs = [obj] + ([ext_obj] if ext_obj is not None else [])
            return types.SimpleNamespace(objects=objs, files={bundle_name: bf}, cabs={cab_name.lower(): sf})

        with tempfile.TemporaryDirectory() as d:
            data = Path(d) / 'Game_Data'
            sa = data / 'StreamingAssets'
            sa.mkdir(parents=True)
            for name in ('one.bundle', 'two.bundle', 'three.bundle'):
                (sa / name).write_bytes(b'dummy')

            with mock.patch.dict(sys.modules, {'UnityPy': types.SimpleNamespace(load=lambda p: _make_bundle_env(Path(p).name))}):
                inv = subst.inventory(data, files=[], include_bundles=True)
            self.assertEqual(len(inv['textures']), 3)
            self.assertEqual([t['file'] for t in inv['textures']], ['CAB-one', 'CAB-three', 'CAB-two'])
            self.assertEqual([t['info']['stream_path'] for t in inv['textures']],
                             ['CAB-one.resS', 'CAB-three.resS', 'CAB-two.resS'])
            self.assertEqual(peak_open, 1)
            self.assertEqual(open_now, set())

            def load_fail_second(p):
                name = Path(p).name
                return _make_bundle_env(name, fail=(name == 'three.bundle'))

            with mock.patch.dict(sys.modules, {'UnityPy': types.SimpleNamespace(load=load_fail_second)}):
                with self.assertRaisesRegex(subst.SubstError, 'unreadable'):
                    subst.inventory(data, files=[], include_bundles=True)
            self.assertEqual(open_now, set())

    def test_rejects_non_unityfs_corrupt_truncated_and_loose_serialized_bundles(self):
        tex_bytes = bytes([10, 20, 30, 255] * 16)
        sf_bytes = _make_serialized_file([
            (1, 28, _make_tex2d_payload('loose_tex', 4, 4, inline_data=tex_bytes)),
        ])
        valid_raw = _make_unityfs_bundle([('CAB-ok', sf_bytes, 4)], compress_lz4=False)
        valid_lz4 = _make_unityfs_bundle([('CAB-ok', sf_bytes, 4)], compress_lz4=True)

        with tempfile.TemporaryDirectory() as d:
            data = Path(d) / 'Game_Data'
            sa = data / 'StreamingAssets'
            sa.mkdir(parents=True)

            bad_cases = {
                'garbage.bundle': b'not a unityfs bundle at all' * 8,
                'truncated_hdr.bundle': valid_raw[:24],
                'truncated_raw.bundle': valid_raw[:-8],
                'truncated_lz4.bundle': valid_lz4[:-8],
                'loose.assets': sf_bytes,
            }
            for fname, payload in bad_cases.items():
                p = sa / fname
                p.write_bytes(payload)
                rel = f'StreamingAssets/{fname}'
                with self.subTest(case=fname):
                    with self.assertRaisesRegex(subst.SubstError, 'not a valid UnityFS bundle'):
                        subst.inventory(data, files=[], bundles=[rel])
                    with self.assertRaisesRegex(subst.SubstError, 'not a valid UnityFS bundle'):
                        list(subst.iter_textures(data, files=[], bundles=[rel]))

    def test_case_insensitive_and_duplicate_key_collisions_rejected(self):
        from unittest import mock

        tex_bytes = b'\x11\x22\x33\xff' * 16
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)

            # 1. Writer.write(): same-case duplicate (file, path_id) and differing-case names (file & stream_path).
            w_same = subst.Writer('b', lz4=False)
            w_same.add('CAB-deadbeef', 42, asset('t0', kind=subst.INLINE, size=64), subst.RGBA8, 4, 4, 1, tex_bytes)
            w_same.add('CAB-deadbeef', 42, asset('t1', kind=subst.INLINE, size=64), subst.RGBA8, 4, 4, 1, tex_bytes)
            with self.assertRaisesRegex(subst.SubstError, 'added twice'):
                w_same.write(tmp / 'w_same')

            for file_order in (None, ['CAB-deadbeef', 'CAB-DEADBEEF']):
                w_case = subst.Writer('b', lz4=False)
                w_case.add('CAB-deadbeef', 1, asset('t0', kind=subst.INLINE, size=64), subst.RGBA8, 4, 4, 1, tex_bytes)
                w_case.add('CAB-DEADBEEF', 2, asset('t1', kind=subst.INLINE, size=64), subst.RGBA8, 4, 4, 1, tex_bytes)
                with self.assertRaisesRegex(subst.SubstError, 'collides case-insensitively'):
                    w_case.write(tmp / 'w_case', file_order=file_order)

            w_stream_case = subst.Writer('b', lz4=False)
            w_stream_case.add('CAB-aaa', 1, asset('t0', path='CAB-deadbeef.resS', off=0, size=64),
                              subst.RGBA8, 4, 4, 1, tex_bytes)
            w_stream_case.add('CAB-bbb', 2, asset('t1', path='CAB-DEADBEEF.resS', off=0, size=64),
                              subst.RGBA8, 4, 4, 1, tex_bytes)
            with self.assertRaisesRegex(subst.SubstError, 'collides case-insensitively'):
                w_stream_case.write(tmp / 'w_stream_case')

            # 2. verify_pack(): hand-crafted v1 manifest with case-colliding names ['CAB-deadbeef', 'CAB-DEADBEEF'].
            w_ok = subst.Writer('b', lz4=False)
            w_ok.add('CAB-aaaa1111', 1, asset('t0', kind=subst.INLINE, size=64), subst.RGBA8, 4, 4, 1, tex_bytes)
            w_ok.add('CAB-bbbb2222', 2, asset('t1', kind=subst.INLINE, size=64), subst.RGBA8, 4, 4, 1, tex_bytes)
            man_ok = w_ok.write(tmp / 'verify_case')
            raw_man = man_ok.read_bytes()
            patched = raw_man.replace(b'CAB-aaaa1111', b'CAB-deadbeef').replace(b'CAB-bbbb2222', b'CAB-DEADBEEF')
            self.assertNotEqual(patched, raw_man)
            man_ok.write_bytes(patched)
            with self.assertRaisesRegex(subst.SubstError, 'collides case-insensitively'):
                subst.verify_pack(man_ok)

            # 3. pack_textures(): both same-case duplicate (file, path_id) and differing-case CAB names across bundles
            # fail upfront BEFORE encoding the colliding texture, naming both colliding sources.
            data = tmp / 'Game_Data'
            sa = data / 'StreamingAssets'
            sa.mkdir(parents=True)

            sf_a = _make_serialized_file([
                (42, 28, _make_tex2d_payload('tex_a', 4, 4, inline_data=tex_bytes)),
            ])
            sf_b_same_pid = _make_serialized_file([
                (42, 28, _make_tex2d_payload('tex_b', 4, 4, inline_data=tex_bytes)),
            ])
            sf_b_diff_pid = _make_serialized_file([
                (99, 28, _make_tex2d_payload('tex_b', 4, 4, inline_data=tex_bytes)),
            ])

            (sa / 'a.bundle').write_bytes(_make_unityfs_bundle([('CAB-deadbeef', sf_a, 4)]))
            (sa / 'b_same.bundle').write_bytes(_make_unityfs_bundle([('CAB-deadbeef', sf_b_same_pid, 4)]))
            (sa / 'b_case.bundle').write_bytes(_make_unityfs_bundle([('CAB-DEADBEEF', sf_b_diff_pid, 4)]))

            encode_calls = []
            real_encode = subst.encode

            def spy_encode(arr, fmt):
                encode_calls.append(fmt)
                return real_encode(arr, fmt)

            with mock.patch.object(subst, 'encode', side_effect=spy_encode):
                with self.assertRaises(subst.SubstError) as ctx_same:
                    subst.pack_textures(
                        data, tmp / 'out_same', files=[],
                        bundles=['StreamingAssets/a.bundle', 'StreamingAssets/b_same.bundle'],
                        fmt=subst.RGBA8, lz4=False,
                    )
            self.assertIn('StreamingAssets/a.bundle', str(ctx_same.exception))
            self.assertIn('StreamingAssets/b_same.bundle', str(ctx_same.exception))
            self.assertEqual(len(encode_calls), 1)  # failed before encoding the second texture

            encode_calls.clear()
            with mock.patch.object(subst, 'encode', side_effect=spy_encode):
                with self.assertRaises(subst.SubstError) as ctx_case:
                    subst.pack_textures(
                        data, tmp / 'out_case', files=[],
                        bundles=['StreamingAssets/a.bundle', 'StreamingAssets/b_case.bundle'],
                        fmt=subst.RGBA8, lz4=False,
                    )
            self.assertIn('StreamingAssets/a.bundle', str(ctx_case.exception))
            self.assertIn('StreamingAssets/b_case.bundle', str(ctx_case.exception))
            self.assertIn('CAB-deadbeef', str(ctx_case.exception))
            self.assertIn('CAB-DEADBEEF', str(ctx_case.exception))
            self.assertEqual(len(encode_calls), 1)  # failed before encoding the second texture

    def test_missing_and_truncated_streamed_ress_not_swallowed(self):
        import types

        # 1. Missing paired CAB-*.resS inside a UnityFS bundle (and not in data_dir) raises SubstError.
        sf_miss = _make_serialized_file([
            (42, 28, _make_tex2d_payload(
                'hero_miss', 4, 4,
                stream_path='archive:/CAB-miss/CAB-miss.resS',
                stream_off=0,
                stream_size=64,
            )),
        ])
        b_miss = _make_unityfs_bundle([('CAB-miss', sf_miss, 4)])
        # 2. Truncated paired CAB-*.resS inside a UnityFS bundle raises SubstError.
        b_trunc = _make_unityfs_bundle([
            ('CAB-miss', sf_miss, 4),
            ('CAB-miss.resS', b'\x00' + b'\xaa' * 19, 0),
        ])

        with tempfile.TemporaryDirectory() as d:
            data = Path(d) / 'Game_Data'
            sa = data / 'StreamingAssets'
            sa.mkdir(parents=True)
            (sa / 'missing_ress.bundle').write_bytes(b_miss)
            (sa / 'trunc_ress.bundle').write_bytes(b_trunc)

            with self.assertRaisesRegex(subst.SubstError, 'missing streamed data'):
                list(subst.iter_textures(data, files=[], bundles=['StreamingAssets/missing_ress.bundle']))
            with self.assertRaisesRegex(subst.SubstError, 'truncated'):
                list(subst.iter_textures(data, files=[], bundles=['StreamingAssets/trunc_ress.bundle']))

            # 3. Direct texture_source_bytes fallback to data_dir: missing file -> SubstError; truncated -> SubstError;
            #    exact bytes present -> returns exact bytes.
            fake_tex = types.SimpleNamespace(
                m_Name='fallback_tex',
                m_StreamData=types.SimpleNamespace(path='sharedassets0.assets.resS', offset=16, size=64),
                image_data=b'',
                get_image_data=lambda: (_ for _ in ()).throw(FileNotFoundError('not in bundle')),
            )
            with self.assertRaisesRegex(subst.SubstError, 'missing streamed data'):
                subst.texture_source_bytes(fake_tex, data_dir=data)

            ress = data / 'sharedassets0.assets.resS'
            ress.write_bytes(b'\x00' * 16 + b'\xab' * 30)  # only 30 of 64 bytes at offset 16
            with self.assertRaisesRegex(subst.SubstError, 'truncated'):
                subst.texture_source_bytes(fake_tex, data_dir=data)

            want = bytes(range(64))
            ress.write_bytes(b'\x00' * 16 + want)
            self.assertEqual(subst.texture_source_bytes(fake_tex, data_dir=data), want)

    def test_default_pack_rule_rejects_block_format_with_max_side_below_4(self):
        item = subst.LoadedTexture(
            file='CAB-deadbeef',
            path_id=1,
            asset=asset('tex', w=16, h=16, tf=4, kind=subst.INLINE, size=1024),
            texture=None,
            bundle='StreamingAssets/a.bundle',
        )
        with self.assertRaisesRegex(subst.SubstError, 'max_side'):
            subst._default_pack_rule(item, fmt=None, max_side=2)
        with self.assertRaisesRegex(subst.SubstError, 'max_side'):
            subst._default_pack_rule(item, fmt=subst.DXT1, max_side=3)
        # Non-block formats remain valid with max_side < 4.
        self.assertEqual(subst._default_pack_rule(item, fmt=subst.RGBA8, max_side=2), (subst.RGBA8, 2, 2, 1, False))


if __name__ == '__main__':
    unittest.main()
