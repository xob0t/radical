"""tools/texture-pack/manifest.py's reader refuses the page groups the engine refuses (texture_pack_manifest.cpp):
bad names, empty groups, groups with more pages than the pack, pages out of order or repeated, and pages that
aren't there. It reads format 5's codecs and refuses the page records the engine refuses (an unknown codec, an
uncompressed page stored at another size, an LZ4 size of 0 or past the bound, reserved bytes), and verify finds
damaged, cut and wrongly sized LZ4 pages.

    python -I -B -m unittest discover -s tools/tests
"""

import hashlib
import importlib.util
import struct
import unittest
from pathlib import Path

_spec = importlib.util.spec_from_file_location("tp_manifest",
                                               Path(__file__).resolve().parents[1] / "texture-pack" / "manifest.py")
manifest = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(manifest)


def pack(groups, npages=3, version=4, records=None):
    """A manifest with npages 16x16 RGBA8 pages, no sources or passes, and the groups given as (name bytes, pages).
    records (format 5): per page, (codec, stored, reserved, file bytes) instead of uncompressed pages."""
    out = bytearray(b'RDTXPACK' + struct.pack('<IIIII', version, 0, npages, 0, 0))
    if version >= 4:
        out += struct.pack('<I', len(groups))
    for i in range(npages):
        name = f'p{i}.bin'.encode()
        out += struct.pack('<H', len(name)) + name
        if version >= 5:
            codec, stored, zero, body = records[i] if records else (0, 1024, 0, b'')
            out += struct.pack('<HHBBHII', 16, 16, 2, codec, zero, 1024, stored) + hashlib.sha256(body).digest()
        else:
            out += struct.pack('<HHB3xI', 16, 16, 2, 1024) + hashlib.sha256(b'').digest()
    for name, members in groups:
        out += struct.pack('<H', len(name)) + name + struct.pack('<I', len(members))
        out += struct.pack(f'<{len(members)}H', *members)
    return bytes(out)


class GroupsTest(unittest.TestCase):
    def test_good(self):
        pages, _, _, groups = manifest.read_groups(pack([(b'set-0', [0, 1]), (b'lang-JP:a,b+c.d_e', [2])]))
        self.assertEqual(len(pages), 3)
        self.assertEqual(groups, [{'name': 'set-0', 'pages': [0, 1]}, {'name': 'lang-JP:a,b+c.d_e', 'pages': [2]}])
        self.assertEqual(manifest.read_groups(pack([], version=3))[3], [])

    def refused(self, data, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(data)
        self.assertIn(what, str(e.exception))

    def test_refused(self):
        self.refused(pack([(b'g', [0, 0])]), 'strictly increasing')
        self.refused(pack([(b'g', [1, 0])]), 'strictly increasing')
        self.refused(pack([(b'g', [])]), 'no pages')
        self.refused(pack([(b'g', [0, 1, 2, 2])]), 'more than the pack')
        self.refused(pack([(b'g', [3])]), "isn't there")
        self.refused(pack([(b'', [0])]), 'bad name')
        self.refused(pack([(b'a b', [0])]), 'bad name')
        self.refused(pack([(b'a/b', [0])]), 'bad name')
        self.refused(pack([(b'x' * 65, [0])]), 'bad name')
        self.refused(pack([(b'caf\xc3\xa9', [0])]), 'bad name')
        data = pack([(b'g', [0, 1])])
        self.refused(data[:-2], "don't fit")
        self.refused(data + b'\0', 'after the last record')


class CodecTest(unittest.TestCase):
    def test_format5(self):
        pages, _, _, _ = manifest.read_groups(pack([], npages=2, version=5, records=[(0, 1024, 0, b''), (1, 77, 0, b'')]))
        self.assertEqual([(p['codec'], p['bytes'], p['stored']) for p in pages], [(0, 1024, 1024), (1, 1024, 77)])
        pages, _, _, _ = manifest.read_groups(pack([], npages=1))
        self.assertEqual((pages[0]['codec'], pages[0]['stored']), (0, 1024))  # format 4: uncompressed

    def refused(self, records, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(pack([], npages=1, version=5, records=records))
        self.assertIn(what, str(e.exception))

    def test_refused(self):
        self.refused([(2, 100, 0, b'')], 'unknown codec')
        self.refused([(0, 1023, 0, b'')], 'uncompressed')
        self.refused([(1, 0, 0, b'')], 'LZ4 bytes')
        self.refused([(1, manifest.lz4_bound(1024) + 1, 0, b'')], 'LZ4 bytes')
        self.refused([(1, 100, 1, b'')], 'reserved')

    def test_verify(self):
        try:
            import lz4.block
        except ImportError:
            self.skipTest('no lz4 package')
        import tempfile
        texels = bytes(range(256)) * 4
        block = lz4.block.compress(texels, mode='high_compression', compression=12, store_size=False)
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'p0.bin').write_bytes(block)
            page = {'file': 'p0.bin', 'codec': 1, 'bytes': 1024, 'stored': len(block),
                    'sha256': hashlib.sha256(block).hexdigest()}
            dec = manifest.lz4_decoder()
            self.assertIsNone(manifest.verify_page(d, page, dec))
            self.assertIn('decode', manifest.verify_page(d, dict(page, bytes=1023), dec))
            self.assertIn('decode', manifest.verify_page(d, dict(page, bytes=1025), dec))
            (Path(d) / 'p0.bin').write_bytes(block[:-3])
            self.assertIn('bytes, not', manifest.verify_page(d, page, dec))
            cut = dict(page, stored=len(block) - 3, sha256=hashlib.sha256(block[:-3]).hexdigest())
            self.assertIn('decode', manifest.verify_page(d, cut, dec))
            flipped = bytearray(block)
            flipped[len(block) // 2] ^= 1
            (Path(d) / 'p0.bin').write_bytes(bytes(flipped))
            self.assertIn('SHA-256', manifest.verify_page(d, page, dec))


if __name__ == '__main__':
    unittest.main()
