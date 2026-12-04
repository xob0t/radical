"""Format 8 manifest parsing, source proofs and container verification.

    python -I -B -m unittest discover -s tools/tests -p test_manifest.py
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


def pack(groups, npages=3, records=None, size=(16, 16, 2, 1024), passes=(), sources=()):
    """Builds a manifest with uniform page dimensions and optional (codec, stored, body) overrides."""
    pages = []
    offset = 0
    for i in range(npages):
        codec, stored, body = records[i] if records else (0, size[3], b'')
        pages.append((codec, size[3], stored, 0, offset, body))
        offset += stored
    # Leave invalid zero-size records in a nonempty container so the page checks are reached.
    boxes = [(b'pages.bin', max(offset, 1))] if pages else []
    return container_pack(pages, boxes, sources, [(name, members, 0) for name, members in groups], passes, size[:3])


class VersionTest(unittest.TestCase):
    def test_unsupported(self):
        for version in (0, 1, 2, 3, 4, 5, 6, 7, 9):
            with self.subTest(version=version):
                header = b'RDTXPACK' + struct.pack('<I', version)
                error = rf'unsupported texture pack format {version} \(expected 8\)'
                for read in (manifest.version_of, manifest.read_all):
                    with self.assertRaisesRegex(ValueError, error):
                        read(header)

    def test_cli_rejects_legacy(self):
        import subprocess
        import sys
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'manifest.bin'
            path.write_bytes(b'RDTXPACK' + struct.pack('<I', 7))
            result = subprocess.run([sys.executable, '-I', '-B', manifest.__file__, str(path), 'summary'],
                                    capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn('unsupported texture pack format 7 (expected 8)', result.stderr)
        self.assertNotIn('Traceback', result.stderr)


class GroupsTest(unittest.TestCase):
    def test_good(self):
        pages, _, _, groups = manifest.read_groups(pack([(b'set-0', [0, 1]), (b'lang-JP:a,b+c.d_e', [2])]))
        self.assertEqual(len(pages), 3)
        self.assertEqual(groups, [{'name': 'set-0', 'pages': [0, 1], 'named': False},
                                  {'name': 'lang-JP:a,b+c.d_e', 'pages': [2], 'named': False}])
        self.assertEqual(manifest.read_groups(pack([]))[3], [])

    def refused(self, data, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(data)
        self.assertIn(what, str(e.exception))

    def test_refused(self):
        self.refused(pack([(b'g', [0, 0])]), 'strictly increasing')
        self.refused(pack([(b'g', [1, 0])]), 'strictly increasing')
        self.refused(pack([(b'empty', [])]), 'no pages')  # a record of at least 13 bytes, as the engine's count check wants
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


def source(w=64, h=64, frames=((0, 0, 8, 8, 0, 1),), digest=b'\x11' * 32, edge=2, xxh3=b'\x11' * 16):
    """A source record: its size and both digests, w x h, and frames (x, y, w, h, page, border)."""
    out = struct.pack('<Q', 100) + digest + xxh3 + struct.pack('<HHB3xI', w, h, edge, len(frames))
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
            pack([], npages=1, passes=[pass_record(), pass_record(3, 1, b'_Color', vs=b'\x03' * 32)],
                 sources=[source()]))
        self.assertEqual((pages[0]['width'], len(passes), passes[1]['property'], len(sources[0]['frames'])),
                         (16, 2, '_Color', 1))

    def test_pages(self):
        for size in ((3, 1, 2, 12), (16, 12, 2, 768)):
            self.refused(pack([], npages=1, size=size), "isn't a power of two")
        self.refused(pack([], npages=1, size=(8192, 1, 2, 32768)), 'over the 4096')
        self.refused(pack([], npages=1, size=(0, 16, 2, 0)), 'bad size')
        self.refused(pack([], npages=1, size=(16, 16, 3, 1024)), 'unknown texel format')
        self.refused(pack([], npages=1, size=(16, 16, 1, 1024)), 'byte count')
        self.refused(pack([], npages=1)[:-1], "pages don't fit")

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
    """The manifest carries both source digests and rejects duplicates."""

    def refused(self, data, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(data)
        self.assertIn(what, str(e.exception))

    def test_source_digests(self):
        x = bytes(range(16))
        _, _, sources, _ = manifest.read_groups(pack([], npages=1, sources=[source(xxh3=x)]))
        self.assertEqual((sources[0]['xxh3'], sources[0]['sha256'], sources[0]['width']), (x.hex(), '11' * 32, 64))
        self.refused(pack([], npages=1, sources=[source(xxh3=x), source(digest=b'\x22' * 32, xxh3=x)]),
                     'same digest (XXH3-128)')
        self.refused(pack([], npages=1, sources=[source(xxh3=x), source(xxh3=b'\x07' * 16)]),
                     'same digest (SHA-256)')


class SourceProofTest(unittest.TestCase):
    """source_proof and check_source_proof (radical#37's review): a pack whose source records' size and
    XXH3-128 were swapped must be caught before it is staged, since the engine then checks nothing else."""

    @staticmethod
    def record(data):
        x = bytes.fromhex(manifest.xxh3_128_hex(data))
        out = struct.pack('<Q', len(data)) + hashlib.sha256(data).digest() + x
        return out + struct.pack('<HHB3xI', 64, 64, 2, 1) + struct.pack('<HHHHHBx', 0, 0, 8, 8, 0, 1)

    def setUp(self):
        self.a, self.b = b'A' * 100 + b'png', b'B' * 120 + b'png'

    def test_proof(self):
        data = pack([], npages=1, sources=[self.record(self.a), self.record(self.b)])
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
        good = pack([], npages=1, sources=[ra, rb])
        swapped = pack([], npages=1, sources=[sa, sb])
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
        data = pack([], npages=1, sources=[self.record(self.a)])
        proof = manifest.source_proof(data, [self.a])
        self.assertIn('no record', manifest.check_source_proof(data, None))
        self.assertIn('version', manifest.check_source_proof(data, dict(proof, version=0)))
        self.assertIn('names 0 sources', manifest.check_source_proof(data, dict(proof, sources=[])))
        self.assertIn('xxh3', manifest.check_source_proof(data, dict(proof, sources=[dict(proof['sources'][0], xxh3=None)])))


class CodecTest(unittest.TestCase):
    def test_codecs(self):
        pages, _, _, _ = manifest.read_groups(pack([], npages=2, records=[(0, 1024, b''), (1, 77, b'')]))
        self.assertEqual([(p['codec'], p['bytes'], p['stored']) for p in pages], [(0, 1024, 1024), (1, 1024, 77)])
        pages, _, _, _ = manifest.read_groups(pack([], npages=1))
        self.assertEqual((pages[0]['codec'], pages[0]['stored']), (0, 1024))

    def refused(self, records, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(pack([], npages=1, records=records))
        self.assertIn(what, str(e.exception))

    def test_refused(self):
        self.refused([(2, 100, b'')], 'unknown codec')
        self.refused([(0, 1023, b'')], 'uncompressed')
        self.refused([(1, 0, b'')], 'LZ4 bytes')
        self.refused([(1, manifest.lz4_bound(1024) + 1, b'')], 'LZ4 bytes')

    def test_verify(self):
        try:
            import lz4.block
        except ImportError:
            self.skipTest('no lz4 package')
        import tempfile
        texels = bytes(range(256)) * 4
        block = lz4.block.compress(texels, mode='high_compression', compression=12, store_size=False)
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'pages.bin'
            path.write_bytes(block)
            dec = manifest.lz4_decoder()
            good = pack([], npages=1, records=[(1, len(block), block)])
            self.assertEqual(manifest.verify_pack(d, good, dec), [])
            for size, what in [((16, 32, 2, 2048), 'decodes to 1024 bytes, not 2048'),
                               ((16, 8, 2, 512), 'does not decode to 512 bytes')]:
                data = pack([], npages=1, size=size, records=[(1, len(block), block)])
                self.assertIn(what, manifest.verify_pack(d, data, dec)[0][1])
            cut = block[:-3]
            path.write_bytes(cut)
            self.assertIn('bytes, not', manifest.verify_pack(d, good, dec)[0][1])
            malformed = pack([], npages=1, records=[(1, len(cut), cut)])
            self.assertIn('decode', manifest.verify_pack(d, malformed, dec)[0][1])


def container_pack(pages, boxes=None, sources=None, groups=(), passes=(), dimensions=(16, 16, 2)):
    """Writes format 8. Pages are (codec, bytes, stored, container, offset, stored bytes)."""
    if boxes is None:
        boxes = [(b'pages.bin', sum(pg[2] for pg in pages))]
    if sources is None:
        sources = [source(frames=((0, 0, 8, 8, 0, 1),), xxh3=b'\x09' * 16)]
    out = bytearray(b'RDTXPACK' + struct.pack('<IIIIIII', 8, len(sources), len(pages), len(passes), 0, len(groups), len(boxes)))
    for name, size in boxes:
        out += struct.pack('<H', len(name)) + name + struct.pack('<Q', size)
    for codec, nbytes, stored, box, offset, body in pages:
        out += struct.pack('<HHBBHIIQ', *dimensions, codec, box, nbytes, stored, offset) + hashlib.sha256(body).digest()
    for ps in passes:
        out += ps
    for src in sources:
        out += src
    for name, members, flags in groups:
        out += struct.pack('<H', len(name)) + name + struct.pack('<II', flags, len(members))
        out += struct.pack(f'<{len(members)}H', *members)
    return bytes(out)


class NamedGroupsTest(unittest.TestCase):
    """Format 8: each group has flags, a named group's pages are in its read order, and names are unique
    (texture_pack_manifest.cpp)."""

    PAGES = [(1, 1024, 100, 0, 0, b'a'), (1, 1024, 40, 0, 100, b'b')]

    def refused(self, data, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(data)
        self.assertIn(what, str(e.exception))

    def test_good(self):
        data = container_pack(self.PAGES, groups=[(b'set-0', [0, 1], 0), (b'app:Title', [1, 0], manifest.GROUP_NAMED)])
        groups = manifest.read_groups(data)[3]
        self.assertEqual(groups, [{'name': 'set-0', 'pages': [0, 1], 'named': False},
                                  {'name': 'app:Title', 'pages': [1, 0], 'named': True}])
        self.assertEqual(manifest.version_of(data), 8)
        self.assertEqual(manifest.pack_files(data), [('pages.bin', 140)])

    def test_refused(self):
        named = manifest.GROUP_NAMED
        self.refused(container_pack(self.PAGES, groups=[(b'g', [1, 0], 0)]), 'strictly increasing')
        self.refused(container_pack(self.PAGES, groups=[(b'g', [1, 1], named)]), 'a page twice')
        self.refused(container_pack(self.PAGES, groups=[(b'g', [0], 2)]), 'unknown flags')
        self.refused(container_pack(self.PAGES, groups=[(b'g', [0], 0), (b'g', [1], named)]), 'the same name as group 0')
        self.refused(container_pack(self.PAGES, groups=[(b'g', [], named)]), "don't fit")  # shorter than any record, as the engine finds
        self.refused(container_pack(self.PAGES, groups=[(b'g', [2], named)]), "isn't there")


class ContainerTest(unittest.TestCase):
    """Pages tile each container exactly."""

    def refused(self, data, what):
        with self.assertRaises(ValueError) as e:
            manifest.read_groups(data)
        self.assertIn(what, str(e.exception))

    @staticmethod
    def two(size=None, off1=100, box1=0, boxes=None):
        pages = [(1, 1024, 100, 0, 0, b'a'), (1, 1024, 40, box1, off1, b'b')]
        return container_pack(pages, boxes if boxes is not None else [(b'pages.bin', 140 if size is None else size)])

    def test_good(self):
        pages, _, _, _, boxes = manifest.read_all(self.two())
        self.assertEqual(boxes, [{'file': 'pages.bin', 'size': 140}])
        self.assertEqual([(p['file'], p['container'], p['offset'], p['stored']) for p in pages],
                         [(None, 0, 0, 100), (None, 0, 100, 40)])
        self.assertEqual(manifest.pack_files(self.two()), [('pages.bin', 140)])
        # Laid out in another order than the pages' indices.
        other = container_pack([(1, 1024, 100, 0, 40, b'a'), (1, 1024, 40, 0, 0, b'b')])
        self.assertEqual([p['offset'] for p in manifest.read_groups(other)[0]], [40, 0])
        two = self.two(off1=0, box1=1, boxes=[(b'a.bin', 100), (b'b.bin', 40)])
        self.assertEqual(manifest.pack_files(two), [('a.bin', 100), ('b.bin', 40)])
        self.assertEqual(manifest.containers(two), [{'file': 'a.bin', 'size': 100}, {'file': 'b.bin', 'size': 40}])

    def test_refused(self):
        self.refused(self.two(141), 'pages hold')
        self.refused(self.two(141, 101), 'pages hold')
        self.refused(self.two(139), 'past its container')
        self.refused(self.two(140, 99), 'overlap')
        self.refused(self.two(100, 0), 'overlap')
        self.refused(self.two(140, 2**63), 'past its container')
        self.refused(self.two(0), 'no bytes')
        self.refused(self.two(box1=1), 'no container')
        self.refused(self.two(off1=0, box1=1, boxes=[(b'a.bin', 100), (b'a.bin', 40)]), 'same name')
        # One file on NTFS (opened case-insensitively) and the Vita's exFAT.
        self.refused(self.two(off1=0, box1=1, boxes=[(b'pages.bin', 100), (b'PAGES.BIN', 40)]), 'same name')
        self.refused(self.two(off1=0, box1=1, boxes=[(b'a.bin', 100), (b'A.bin', 40)]), 'same name')
        self.refused(self.two(off1=0, box1=1, boxes=[(b'a.bin', 100), (b'b.bin', 40), (b'c.bin', 10)]), 'pages hold')
        for name in (b'../c.bin', b'a/b.bin', b'.hidden', b'a:b'):
            self.refused(self.two(boxes=[(name, 140)]), 'name')
        self.refused(container_pack([(1, 1024, 100, 0, 0, b'a')], boxes=[]), 'no container')
        many = bytearray(self.two())
        many[32] = 0xff
        self.refused(bytes(many), "don't fit")
        many[33] = 1
        self.refused(bytes(many), 'more than')

    def test_verify(self):
        try:
            import lz4.block
        except ImportError:
            self.skipTest('no lz4 package')
        import tempfile
        texels = [bytes(range(256)) * 4, bytes(reversed(range(256))) * 4, b'\0' * 1024]
        blocks = [lz4.block.compress(t, mode='high_compression', compression=12, store_size=False) for t in texels]
        # Laid out last page first.
        offsets, box = {}, b''
        for i in (2, 1, 0):
            offsets[i] = len(box)
            box += blocks[i]
        data = container_pack([(1, 1024, len(blocks[i]), 0, offsets[i], blocks[i]) for i in range(3)])
        dec = manifest.lz4_decoder()
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'pages.bin').write_bytes(box)
            digests = {}
            self.assertEqual(manifest.verify_pack(d, data, dec, digests), [])
            self.assertEqual(digests, {'pages.bin': hashlib.sha256(box).hexdigest()})
            flipped = bytearray(box)
            flipped[offsets[1] + 3] ^= 1
            (Path(d) / 'pages.bin').write_bytes(bytes(flipped))
            digests = {}
            bad = manifest.verify_pack(d, data, dec, digests)
            self.assertEqual([i for i, _ in bad], [1])
            self.assertIn('SHA-256', bad[0][1])
            self.assertEqual(digests, {})  # no digest for a file a page failed in
            (Path(d) / 'pages.bin').write_bytes(box + b'\0')
            bad = manifest.verify_pack(d, data, dec)
            self.assertEqual(len(bad), 3)
            self.assertIn('bytes, not', bad[0][1])
            (Path(d) / 'pages.bin').unlink()
            self.assertEqual(len(manifest.verify_pack(d, data, dec)), 3)

    def test_verify_streams(self):
        """radical#39's review, finding 4: a container is read a page at a time, never whole, and read through once."""
        import tempfile
        bodies = [bytes([i]) * 1024 for i in range(6)]
        box = b''.join(bodies)
        data = container_pack([(0, 1024, 1024, 0, 1024 * i, bodies[i]) for i in range(6)])
        reads = []
        real = manifest.open_pack_file

        class Recording:
            def __init__(self, fh):
                self.fh = fh

            def read(self, n=-1):
                reads.append(n)
                return self.fh.read(n)

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                self.fh.close()

        def recording(folder, name, size):
            fh, why = real(folder, name, size)
            return (Recording(fh) if fh else None), why

        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'pages.bin').write_bytes(box)
            manifest.open_pack_file = recording
            try:
                digests = {}
                self.assertEqual(manifest.verify_pack(d, data, None, digests), [])
            finally:
                manifest.open_pack_file = real
            self.assertEqual(reads, [1024] * 6 + [1])  # a page at a time, then the end
            self.assertEqual(digests['pages.bin'], hashlib.sha256(box).hexdigest())
            # The CLI too.
            (Path(d) / 'manifest.bin').write_bytes(data)
            import subprocess
            import sys
            script = Path(__file__).resolve().parents[1] / 'texture-pack' / 'manifest.py'
            r = subprocess.run([sys.executable, '-I', '-B', str(script), str(Path(d) / 'manifest.bin'), 'verify'],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('6 of 6 pages verified in 1 container', r.stdout)

    def test_verify_trailing_bytes_reported_as_failure(self):
        """If a container grows after open_pack_file's fstat, trailing bytes after the last page must fail verify_pack."""
        import tempfile
        bodies = [bytes([i]) * 1024 for i in range(2)]
        box = b''.join(bodies)
        data = container_pack([(0, 1024, 1024, 0, 1024 * i, bodies[i]) for i in range(2)])
        real = manifest.open_pack_file

        class Growing:
            def __init__(self, fh):
                self.fh = fh

            def read(self, n=-1):
                chunk = self.fh.read(n)
                return b'X' if n == 1 and chunk == b'' else chunk

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                self.fh.close()

        def growing(folder, name, size):
            fh, why = real(folder, name, size)
            return (Growing(fh) if fh else None), why

        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'pages.bin').write_bytes(box)
            manifest.open_pack_file = growing
            try:
                digests = {}
                bad = manifest.verify_pack(d, data, None, digests)
            finally:
                manifest.open_pack_file = real
            self.assertEqual(len(bad), 1)
            self.assertIn('more than its 2048 bytes', bad[0][1])
            self.assertEqual(digests, {})

    def test_probe_files(self):
        """radical#39's review, finding 2: the engine opens every container when it opens the pack, so the probe's
        staging lists them all, not only the one source 0's pages are in."""
        data = container_pack([(0, 1024, 1024, 0, 0, b'a'), (0, 1024, 1024, 1, 0, b'b')],
                     boxes=[(b'pages.bin', 1024), (b'more.bin', 1024)])
        self.assertEqual(manifest.probe_files(data), ['pages.bin', 'more.bin'])


if __name__ == '__main__':
    unittest.main()
