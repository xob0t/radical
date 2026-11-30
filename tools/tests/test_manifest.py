"""tools/texture-pack/manifest.py's reader refuses the page groups the engine refuses (texture_pack_manifest.cpp):
bad names, empty groups, groups with more pages than the pack, pages out of order or repeated, and pages that
aren't there.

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


def pack(groups, npages=3, version=4):
    """A manifest with npages 16x16 RGBA8 pages, no sources or passes, and the groups given as (name bytes, pages)."""
    out = bytearray(b'RDTXPACK' + struct.pack('<IIIII', version, 0, npages, 0, 0))
    if version >= 4:
        out += struct.pack('<I', len(groups))
    for i in range(npages):
        name = f'p{i}.bin'.encode()
        out += struct.pack('<H', len(name)) + name + struct.pack('<HHB3xI', 16, 16, 2, 1024) + hashlib.sha256(b'').digest()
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


if __name__ == '__main__':
    unittest.main()
