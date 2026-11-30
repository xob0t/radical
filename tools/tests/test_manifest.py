"""tools/texture-pack/manifest.py's reader refuses the page groups the engine refuses (texture_pack_manifest.cpp):
bad names, empty groups, groups with more pages than the pack, pages out of order or repeated, and pages that
aren't there. It reads format 5's codecs and refuses the page records the engine refuses (an unknown codec, an
uncompressed page stored at another size, an LZ4 size of 0 or past the bound, reserved bytes), and verify finds
damaged, cut and wrongly sized LZ4 pages. It refuses the page sizes, formats and names the engine refuses (a 3x1
page, a side over 4096, an unknown format, a name with a slash), and the sources and passes it refuses; and a page
whose LZ4 block decodes to fewer bytes than the page has, or whose size on disk isn't its stored size, isn't
verified. Format 6's sources carry their XXH3-128 (two sources with one are refused), and format 5's don't.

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


def pack(groups, npages=3, version=4, records=None, size=(16, 16, 2, 1024), names=None, passes=(), sources=()):
    """A manifest with npages pages of `size` (width, height, format, bytes; 16x16 RGBA8 by default), and the groups
    given as (name bytes, pages). records (format 5): per page, (codec, stored, reserved, file bytes) instead of
    uncompressed pages. names: the pages' file names (bytes). passes: raw pass records; sources: raw source records."""
    out = bytearray(b'RDTXPACK' + struct.pack('<IIIII', version, len(sources), npages, len(passes), 0))
    if version >= 4:
        out += struct.pack('<I', len(groups))
    w, h, fmt, nbytes = size
    for i in range(npages):
        name = names[i] if names else f'p{i}.bin'.encode()
        out += struct.pack('<H', len(name)) + name
        if version >= 5:
            codec, stored, zero, body = records[i] if records else (0, nbytes, 0, b'')
            out += struct.pack('<HHBBHII', w, h, fmt, codec, zero, nbytes, stored) + hashlib.sha256(body).digest()
        else:
            out += struct.pack('<HHB3xI', w, h, fmt, nbytes) + hashlib.sha256(b'').digest()
    for p in passes:
        out += p
    for s in sources:
        out += s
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
        self.refused(pack([(b'empty', [])]), 'no pages')  # a record of at least 9 bytes, as the engine's count check wants
        self.refused(pack([(b'g', [0, 1, 2, 2])]), 'more than the pack')
        self.refused(pack([(b'g', [3])]), "isn't there")
        self.refused(pack([(b'', [0])]), "don't fit")  # shorter than the smallest group record, as the engine finds
        self.refused(pack([(b'a b', [0])]), 'bad name')
        self.refused(pack([(b'a/b', [0])]), 'bad name')
        self.refused(pack([(b'x' * 65, [0])]), 'bad name')
        self.refused(pack([(b'caf\xc3\xa9', [0])]), 'bad name')
        data = pack([(b'g', [0, 1])])
        self.refused(data[:-2], "don't fit")
        self.refused(data + b'\0', 'after the last record')


def source(w=64, h=64, frames=((0, 0, 8, 8, 0, 1),), digest=b'\x11' * 32, edge=2, xxh3=None):
    """A source record: its size and digest (and XXH3-128, format 6), w x h, and frames (x, y, w, h, page, border)."""
    out = struct.pack('<Q', 100) + digest + (xxh3 or b'') + struct.pack('<HHB3xI', w, h, edge, len(frames))
    for x, y, fw, fh, page, border in frames:
        out += struct.pack('<HHHHHBx', x, y, fw, fh, page, border)
    return out


def pass_record(kind=1, mask=0, prop=b'', vs=b'\x01' * 32):
    return vs + b'\x02' * 32 + b'\0' * 64 + struct.pack('<BBH', kind, mask, len(prop)) + prop


class EngineChecksTest(unittest.TestCase):
    """The engine's checks of pages, passes and sources (texture_pack_manifest.cpp), which the stager relies on."""

    def refused(self, data, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(data)
        self.assertIn(what, str(e.exception))

    def test_good(self):
        pages, passes, sources, _ = manifest.read_groups(
            pack([], npages=1, version=5, passes=[pass_record(), pass_record(3, 1, b'_Color', vs=b'\x03' * 32)],
                 sources=[source()]))
        self.assertEqual((pages[0]['width'], len(passes), passes[1]['property'], len(sources[0]['frames'])),
                         (16, 2, '_Color', 1))

    def test_pages(self):
        for version in (4, 5):
            # A 3x1 page: its byte count is right (3 x 1 x 4), but a side isn't a power of two.
            self.refused(pack([], npages=1, version=version, size=(3, 1, 2, 12)), "isn't a power of two")
            self.refused(pack([], npages=1, version=version, size=(16, 12, 2, 768)), "isn't a power of two")
            self.refused(pack([], npages=1, version=version, size=(8192, 1, 2, 32768)), 'over the 4096')
            self.refused(pack([], npages=1, version=version, size=(0, 16, 2, 0)), 'bad size')
            self.refused(pack([], npages=1, version=version, size=(16, 16, 3, 1024)), 'unknown texel format')
            self.refused(pack([], npages=1, version=version, size=(16, 16, 1, 1024)), 'byte count')
            self.refused(pack([], npages=1, version=version, names=[b'']), "don't fit")  # shorter than any page record
            for name in (b'a/b.bin', b'..', b'.hidden', b'a b', b'x' * 65, b'p\\0'):
                self.refused(pack([], npages=1, version=version, names=[name]), 'name')
        self.refused(pack([], npages=1, version=5, records=[(0, 1024, 0, b'')])[:-1], 'truncated')

    def test_passes_and_sources(self):
        self.refused(pack([], npages=1, passes=[pass_record(kind=4)]), 'unknown kind')
        self.refused(pack([], npages=1, passes=[pass_record(2, 0, b'_Color')]), 'component mask')
        self.refused(pack([], npages=1, passes=[pass_record(2, 1, b'_Co lor')]), 'property name')
        self.refused(pack([], npages=1, passes=[pass_record(1, 1)]), 'without kZeroIndependent')
        self.refused(pack([], npages=1, passes=[pass_record(), pass_record()]), 'same programs')
        self.refused(pack([], npages=1, sources=[source(w=48)]), "isn't a power of two")
        self.refused(pack([], npages=1, sources=[source(w=32768)]), 'over 16384')
        self.refused(pack([], npages=1, sources=[source(edge=3)]), 'unknown edge')
        self.refused(pack([], npages=1, sources=[source(frames=((60, 0, 8, 8, 0, 0),))]), 'outside the source')
        self.refused(pack([], npages=1, sources=[source(frames=((0, 0, 8, 8, 0, 17),))]), 'border over')
        self.refused(pack([], npages=1, sources=[source(frames=((0, 0, 8, 8, 1, 0),))]), 'no page')
        self.refused(pack([], npages=1, sources=[source(frames=((0, 0, 32, 8, 0, 0),))]), 'bigger than its page')
        self.refused(pack([], npages=1, sources=[source(w=8, h=8, frames=((0, 0, 8, 8, 0, 0),))]),
                     'bigger than the source')
        self.refused(pack([], npages=1, sources=[source(frames=((0, 0, 0, 8, 0, 0),))]), 'empty')
        self.refused(pack([], npages=1, sources=[source(), source()]), 'same digest')


class SourceIdTest(unittest.TestCase):
    """Format 6: each source's XXH3-128, which the engine identifies sources by."""

    def refused(self, data, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(data)
        self.assertIn(what, str(e.exception))

    def test_format6(self):
        x = bytes(range(16))
        _, _, sources, _ = manifest.read_groups(pack([], npages=1, version=6, sources=[source(xxh3=x)]))
        self.assertEqual((sources[0]['xxh3'], sources[0]['sha256'], sources[0]['width']), (x.hex(), '11' * 32, 64))
        _, _, sources, _ = manifest.read_groups(pack([], npages=1, version=5, sources=[source()]))
        self.assertIsNone(sources[0]['xxh3'])
        self.refused(pack([], npages=1, version=6, sources=[source(xxh3=x), source(digest=b'\x22' * 32, xxh3=x)]),
                     'same digest (XXH3-128)')
        self.refused(pack([], npages=1, version=6, sources=[source(xxh3=x), source(xxh3=b'\x07' * 16)]),
                     'same digest (SHA-256)')
        # The version decides the record's layout: a format 5 source read as format 6 isn't one.
        self.refused(pack([], npages=1, version=6, sources=[source()]), '')
        self.refused(pack([], npages=1, version=7, sources=[source(xxh3=x)]), 'version 7')


class SourceProofTest(unittest.TestCase):
    """source_proof and check_source_proof (radical#37's review): a format 6 pack whose source records' size and
    XXH3-128 were swapped must be caught before it is staged, since the engine then checks nothing else."""

    @staticmethod
    def record(data, version=6):
        x = bytes.fromhex(manifest.xxh3_128_hex(data)) if version >= 6 else b''
        out = struct.pack('<Q', len(data)) + hashlib.sha256(data).digest() + x
        return out + struct.pack('<HHB3xI', 64, 64, 2, 1) + struct.pack('<HHHHHBx', 0, 0, 8, 8, 0, 1)

    def setUp(self):
        self.a, self.b = b'A' * 100 + b'png', b'B' * 120 + b'png'

    def test_proof(self):
        data = pack([], npages=1, version=6, sources=[self.record(self.a), self.record(self.b)])
        proof = manifest.source_proof(data, [self.a, self.b])
        self.assertEqual([s['size'] for s in proof['sources']], [103, 123])
        self.assertEqual(proof['sources'][1]['xxh3'], manifest.xxh3_128_hex(self.b))
        self.assertIsNone(manifest.check_source_proof(data, proof))
        # The game's bytes in another order: the records aren't theirs.
        with self.assertRaises(ValueError) as e:
            manifest.source_proof(data, [self.b, self.a])
        self.assertIn('source 0', str(e.exception))
        with self.assertRaises(ValueError):
            manifest.source_proof(data, [self.a])

    def test_swapped_size_and_xxh3(self):
        ra, rb = self.record(self.a), self.record(self.b)
        # Source records with their size and XXH3-128 swapped, their SHA-256 and frames left: the engine would take
        # A's bytes for source 1 and B's for source 0.
        sa = rb[:8] + ra[8:40] + rb[40:56] + ra[56:]
        sb = ra[:8] + rb[8:40] + ra[40:56] + rb[56:]
        good = pack([], npages=1, version=6, sources=[ra, rb])
        swapped = pack([], npages=1, version=6, sources=[sa, sb])
        with self.assertRaises(ValueError) as e:
            manifest.source_proof(swapped, [self.a, self.b])
        self.assertIn("source 0: the manifest's size", str(e.exception))
        # A proof made of the good manifest isn't one of the swapped manifest, even with its manifest SHA-256 changed
        # to the swapped one's.
        proof = manifest.source_proof(good, [self.a, self.b])
        self.assertIn('not this one', manifest.check_source_proof(swapped, proof))
        forged = dict(proof, manifest_sha256=hashlib.sha256(swapped).hexdigest())
        self.assertIn('source 0', manifest.check_source_proof(swapped, forged))

    def test_refused(self):
        data = pack([], npages=1, version=6, sources=[self.record(self.a)])
        proof = manifest.source_proof(data, [self.a])
        self.assertIn('no record', manifest.check_source_proof(data, None))
        self.assertIn('version', manifest.check_source_proof(data, dict(proof, version=0)))
        self.assertIn('names 0 sources', manifest.check_source_proof(data, dict(proof, sources=[])))
        self.assertIn('xxh3', manifest.check_source_proof(data, dict(proof, sources=[dict(proof['sources'][0], xxh3=None)])))
        # Format 5 records have no XXH3-128; the proof still names the bytes' own.
        five = pack([], npages=1, version=5, records=[(0, 1024, 0, b'')], sources=[self.record(self.a, 5)])
        self.assertIsNone(manifest.check_source_proof(five, manifest.source_proof(five, [self.a])))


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
            # A block whose digest the manifest declares, of a page declared 16 bytes bigger than it decodes to: the
            # package's decompress gives the shorter output without an error, and verify refuses it.
            (Path(d) / 'p0.bin').write_bytes(block)
            self.assertIn('decodes to 1024 bytes, not 1040', manifest.verify_page(d, dict(page, bytes=1040), dec))
            (Path(d) / 'p0.bin').write_bytes(block + b'\0')
            self.assertIn('bytes, not', manifest.verify_page(d, page, dec))  # the size on the open file
            (Path(d) / 'p0.bin').write_bytes(block)
            self.assertEqual(manifest.read_page_file(d, 'p0.bin', len(block)), (block, None))
            self.assertIn('regular file', manifest.read_page_file(d, '../p0.bin', len(block))[1])
            flipped = bytearray(block)
            flipped[len(block) // 2] ^= 1
            (Path(d) / 'p0.bin').write_bytes(bytes(flipped))
            self.assertIn('SHA-256', manifest.verify_page(d, page, dec))


if __name__ == '__main__':
    unittest.main()
