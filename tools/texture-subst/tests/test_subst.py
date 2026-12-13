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


if __name__ == '__main__':
    unittest.main()
