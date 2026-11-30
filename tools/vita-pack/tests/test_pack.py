"""Tests for tools/vita-pack/pack.py on synthetic packs (random pixels, no game file): the texel encodings, the
packer's placement and padding, the manifest round trip and the read-back check, which must catch a changed texel.

    python -I -m unittest discover -s tools/vita-pack/tests -v

Everything is written under work/tests/vita-pack/.
"""

import shutil
import struct
import sys
import unittest
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import pack  # noqa: E402

OUT = pack.WORK / 'tests' / 'vita-pack'


def fresh(name):
    d = OUT / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    return d


def synthetic(seed=7, packs=2, rects=60):
    """Packs of 4096x4096 with random opaque rects (rows from the top, like decoded PNGs) and their rect lists (y from
    the bottom, like the frame table). One rect per pack is too big for a page, so it gets a page of its own."""
    rng = np.random.default_rng(seed)
    decoded, frames = {}, []
    for k in range(packs):
        arr = np.zeros((4096, 4096, 4), np.uint8)
        x = y = 0
        shelf = 0
        sizes = [(1500, 1100)] + [(int(rng.integers(3, 200)), int(rng.integers(3, 200))) for _ in range(rects)]
        for w, h in sizes:
            if x + w + 2 > 4096:
                x, y, shelf = 0, y + shelf + 2, 0
            top = y
            arr[top : top + h, x : x + w] = rng.integers(0, 256, (h, w, 4), dtype=np.uint8)
            frames.append({'pack': k, 'x': x, 'y': 4096 - top - h, 'w': w, 'h': h})
            x += w + 2
            shelf = max(shelf, h)
        decoded[k] = arr
    return decoded, frames


def items_for(decoded, frames):
    items, pack_rects = [], [dict() for _ in decoded]
    for i, f in enumerate(frames):
        it = {'w': f['w'], 'h': f['h'], 'key': (1, (i % 3,)), 'ident': (f['pack'], f['x'], f['y']), 'src': f}
        items.append(it)
        pack_rects[f['pack']][(f['x'], f['y'], f['w'], f['h'])] = it
    return items, pack_rects


def write(out, decoded, frames, fmt):
    items, pack_rects = items_for(decoded, frames)
    pages = pack.pack(items, 1024, 2)
    page_bytes = []
    for p, pg in enumerate(pages):
        canvas = np.zeros((pg['h'], pg['w'], 4), np.uint8)
        for it in pg['items']:
            canvas[it['py'] : it['py'] + it['h'], it['px'] : it['px'] + it['w']] = pack.png_rect(decoded[it['src']['pack']], it['src'])
        page_bytes.append(pack.encode(canvas, fmt))
        (out / pack.page_name(p)).write_bytes(page_bytes[-1])
    pngs = {k: bytes([k]) * 100 for k in decoded}  # stand-ins for the PNG bytes: only their size and CRC are written
    (out / 'atlas.bin').write_bytes(pack.manifest(pages, page_bytes, pack_rects, pngs, fmt))
    return pages


class Encoding(unittest.TestCase):
    def test_rgba4444_layout(self):
        # GXM U4U4U4U4_ABGR: R in bits 0-3, G 4-7, B 8-11, A 12-15; rows bottom first.
        canvas = np.array([[[0x11, 0x22, 0x33, 0x44]], [[0xFF, 0x00, 0x88, 0x77]]], np.uint8)  # 1 wide, 2 rows
        data = pack.encode(canvas, 'rgba4444')
        self.assertEqual(struct.unpack('<2H', data), (0x780F, 0x4321))
        self.assertTrue(np.array_equal(pack.decode_page(data, 1, 2, 'rgba4444'), pack.quantize4(canvas) * 17))

    def test_rgba8_round_trip(self):
        canvas = np.random.default_rng(1).integers(0, 256, (5, 3, 4), dtype=np.uint8)
        data = pack.encode(canvas, 'rgba8')
        self.assertEqual(data[:4], canvas[-1, 0].tobytes())  # the bottom row first
        self.assertTrue(np.array_equal(pack.decode_page(data, 3, 5, 'rgba8'), canvas))

    def test_quantize_matches_gxm(self):
        # The same rounding as gxm::pack_rgba4444 and the engine's draw check: (v * 15 + 127) / 255.
        v = np.arange(256, dtype=np.uint8)
        self.assertTrue(np.array_equal(pack.quantize4(v), (v.astype(int) * 15 + 127) // 255))


class Packing(unittest.TestCase):
    def test_pages_and_check(self):
        decoded, frames = synthetic()
        for fmt in ('rgba4444', 'rgba8'):
            out = fresh('check-' + fmt)
            pages = write(out, decoded, frames, fmt)
            self.assertTrue(any((pg['w'], pg['h']) != (1024, 1024) for pg in pages), 'an oversize page')
            for pg in pages:  # every side divides 4096, so uv - 1 wraps onto the same texel
                self.assertEqual(4096 % pg['w'], 0)
                self.assertEqual(4096 % pg['h'], 0)
            res = pack.check(out, decoded, 2, fmt)
            self.assertEqual(res['rects'], len(frames))
            self.assertEqual(res['mismatched'], [])
            self.assertEqual(res['border_problems'], [])

    def test_manifest_round_trip(self):
        decoded, frames = synthetic(seed=3, packs=1, rects=20)
        out = fresh('manifest')
        pages = write(out, decoded, frames, 'rgba4444')
        got_pages, got_packs = pack.read_manifest((out / 'atlas.bin').read_bytes())
        self.assertEqual([(w, h) for w, h, *_ in got_pages], [(pg['w'], pg['h']) for pg in pages])
        self.assertEqual(len(got_packs), 1)
        rects = got_packs[0][4]
        self.assertEqual(sorted((x, y, w, h) for x, y, w, h, *_ in rects), sorted((f['x'], f['y'], f['w'], f['h']) for f in frames))

    def test_check_catches_a_changed_texel(self):
        decoded, frames = synthetic(seed=5, packs=1, rects=10)
        out = fresh('changed')
        write(out, decoded, frames, 'rgba8')
        pages, packs = pack.read_manifest((out / 'atlas.bin').read_bytes())
        _x, _y, _w, _h, p, px, py = packs[0][4][0]
        path = out / pack.page_name(p)
        data = bytearray(path.read_bytes())
        data[(py * pages[p][0] + px) * 4] ^= 0xFF  # the rect's bottom-left texel, red
        path.write_bytes(bytes(data))
        with self.assertRaises(AssertionError):  # the page's CRC no longer matches the manifest's
            pack.check(out, decoded, 2, 'rgba8')


if __name__ == '__main__':
    unittest.main()
