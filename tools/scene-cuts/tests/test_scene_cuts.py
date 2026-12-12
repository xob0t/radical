"""Unit tests of tools/scene-cuts/scene_cuts.py's pure parts: the PPtr search, the rules file and the scan check.
The cut and its read-back run on a game's own data only (docs/scene-cuts.md), which no test may hold."""

import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import scene_cuts as sc  # noqa: E402


def ids(*xs):
    import numpy as np

    return np.array(sorted(xs), dtype=np.int64)


class PPtrs(unittest.TestCase):
    def test_finds_aligned_local_and_external(self):
        raw = struct.pack("<iq", 0, 7) + struct.pack("<f", 1.5) + struct.pack("<iq", 2, 1 << 40) + b"\0" * 4
        self.assertEqual(sc.pptrs(raw, 0, {0: ids(7), 2: ids(1 << 40)}), {(0, 7), (2, 1 << 40)})

    def test_only_existing_targets(self):
        raw = struct.pack("<iq", 0, 8) + struct.pack("<iq", 0, 9)
        self.assertEqual(sc.pptrs(raw, 0, {0: ids(9)}), {(0, 9)})

    def test_unaligned_ignored_and_start_skips(self):
        raw = b"\0\0" + struct.pack("<iq", 0, 7) + b"\0\0"
        self.assertEqual(sc.pptrs(raw, 0, {0: ids(7)}), set())
        raw = struct.pack("<iq", 0, 7) + struct.pack("<iq", 0, 5)
        self.assertEqual(sc.pptrs(raw, 12, {0: ids(5, 7)}), {(0, 5)})


class Rules(unittest.TestCase):
    def write(self, obj):
        d = tempfile.mkdtemp()
        p = Path(d) / "rules.json"
        p.write_text(json.dumps(obj), encoding="utf-8")
        return p

    def test_defaults_and_check(self):
        r = sc.load_rules(self.write({"format": 1, "self_walkers": ["A"], "ref_walkers": {"B": 2},
                                      "reviewed": {"global C": "only reads"}}))
        self.assertTrue(r["adds_animators"])
        tsv = Path(tempfile.mkdtemp()) / "w.tsv"
        tsv.write_text("walk\tAsm\tA\tm\tTransform.GetChild\tself\n"
                       "walk\tAsm\tB\tm\tTransform.Find\tfield:x\n"
                       "global\tAsm\tC\tm\tResources.FindObjectsOfTypeAll\t-\n"
                       "sibling\tAsm\tA\tm\tTransform.GetSiblingIndex\tself\n", encoding="utf-8")
        missing = sc.check(r, tsv)
        self.assertEqual([(k, c) for k, c, _ in missing], [("sibling", "A")])

    def test_refuses_bad_files(self):
        for bad in ({"format": 2}, {"format": 1, "extra": 1}, {"format": 1, "ref_walkers": ["A"]},
                    {"format": 1, "ref_walkers": {"A": 0}}, {"format": 1, "reviewed": {"A": "why"}},
                    {"format": 1, "reviewed": {"walk A": ""}}, {"format": 1, "self_walkers": "A"}):
            with self.assertRaises(sc.CutError, msg=bad):
                sc.load_rules(self.write(bad))

    def test_bad_scan_line(self):
        r = sc.load_rules(self.write({"format": 1}))
        tsv = Path(tempfile.mkdtemp()) / "w.tsv"
        tsv.write_text("bogus\tA\n", encoding="utf-8")
        with self.assertRaises(sc.CutError):
            sc.check(r, tsv)


class Bindings(unittest.TestCase):
    def test_active_binding_pattern(self):
        path = 0x12345678
        b = struct.pack("<II", path, sc.ACTIVE_ATTR) + b"\0" * 12 + struct.pack("<i", 1) + b"\0\0\0\0"
        m = sc.ACTIVE_BINDING.search(b"xxxx" + b)
        self.assertIsNotNone(m)
        self.assertEqual(struct.unpack_from("<I", b"xxxx" + b, m.start() - 4)[0], path)


if __name__ == "__main__":
    unittest.main()
