"""Synthetic files with distinct table and physical order. No game data or UnityPy required."""
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scene-cuts"))
import scene_cuts  # noqa: E402
import serialized_order as so  # noqa: E402
from recovered import persistent_calls  # noqa: E402

NAME = "sample.assets"
BODIES = {71: b"first", 2: b"L" * 32769, -3: b"odd", 4: b"", 5: b"last!", 6: b"T" * 32768}


def fixture(bodies=BODIES, trees=False, alignment=8):
    meta = bytearray(b"6000.0.0f1\0" + struct.pack("<i?i", 19, trees, 2))
    for cls in (28, 114):
        meta += struct.pack("<iBh", cls, 0, -1) + bytes(32 if cls == 114 else 16)
        if trees:
            meta += struct.pack("<ii", 1, 2) + bytes(32) + b"x\0" + struct.pack("<ii", 1, 0)
    meta += struct.pack("<i", len(bodies))
    body = bytearray()
    starts = {}
    for pid, payload in bodies.items():
        body += bytes(-len(body) % alignment)
        starts[pid] = len(body)
        body += payload
    for pid in sorted(bodies):
        meta += bytes(-len(meta) % 4)
        meta += struct.pack("<qQIi", pid, starts[pid], len(bodies[pid]), pid % 2)
    meta += struct.pack("<ii", 0, 1) + bytes(21) + b"shared.assets\0" + bytes(4) + b"user\0"
    # As after scene cuts, metadata shrank but the original data offset stayed fixed.
    base = 4096
    header = bytes(8) + struct.pack(">I", 22) + bytes(8) + struct.pack(">IQQQ", len(meta), base + len(body), base, 0)
    return (header + meta).ljust(base, b"\0") + body


def payloads(data):
    return {o.path_id: data[o.start:o.start + o.size] for o in so.Layout(data).objects.values()}


class SerializedOrder(unittest.TestCase):
    def test_trace_then_first_use(self):
        layout = so.Layout(fixture())
        at = layout.objects[-3].start
        trace = [f"range\t0\t{NAME}\t{at + 1}\t2"] * 2 + [
            f"io\t0\t{NAME}\t4096\t4", "range\t0\tother\t4096\t4",
            f"range\t0\t{NAME}\t4099\t3",  # extends past object
            f"range\t0\t{NAME}\t4102\t1",  # padding
            f"range\t0\t{NAME}\t4104\t1",  # contained, but large object
            f"range\t0\t{NAME}\t4096\t0",
            f"range\t0\t{NAME}\t{layout.objects[6].start}\t1"]
        first = [f"{scene}\t{kind}\t{NAME}\t{pid}\tS\t114\t5\tname" for scene, kind, pid in (
            ("other", "obj", 71), ("menu", "var", 71), ("menu", "bank", 71), ("menu", "tex", 71),
            ("menu", "obj", 5), ("menu", "obj", 5), ("menu", "obj", 71))]
        first.insert(0, f"menu\tobj\t{NAME}\t-3\t-\t114\t3\tdup")
        order = list(so.make_order(layout, NAME, trace, first, ["menu"]))
        self.assertEqual(order[1:], [f"{NAME}\t{pid}\t{cls}\t{size}\n" for pid, cls, size in (
            (-3, 114, 3), (6, 28, 32768), (5, 114, 5), (71, 114, 5))])
        self.assertEqual(list(so.make_order(layout, NAME, trace, max_size=2))[1:], [])
        self.assertEqual(list(so.make_order(layout, NAME, first=first))[1], f"{NAME}\t-3\t114\t3\n")

    def test_table_bytes_order_and_limits(self):
        src = fixture(trees=True)
        order = [f"{NAME}\t{pid}" for pid in (404, 2, 4, 5, 5, -3, 6)]
        packed = so.repack(NAME, src, order)
        self.assertEqual(packed, so.repack(NAME, src, order))
        self.assertEqual(packed, so.repack(NAME, packed, order))
        self.assertEqual(payloads(packed), BODIES)
        before, after = so.Layout(src), so.Layout(packed)
        self.assertEqual([o.path_id for o in after.physical], [5, -3, 6, 71, 2, 4])
        self.assertEqual(list(after.objects), sorted(BODIES))
        self.assertEqual(after.base, 4096)
        for pid, obj in after.objects.items():
            self.assertEqual(obj.start % 8, 0)
            self.assertEqual(obj.type_index, before.objects[pid].type_index)
            self.assertEqual(obj.record, before.objects[pid].record)
        limited = so.repack(NAME, src, order, max_size=3)
        self.assertEqual([o.path_id for o in so.Layout(limited).physical if o.size], [-3, 71, 2, 5, 6])
        self.assertEqual(struct.unpack_from(">Q", limited, 24)[0], len(limited))

    def test_staged_alignment_and_no_op(self):
        for alignment in (1, 2, 4, 8, 16):
            with self.subTest(alignment=alignment):
                bodies = {1: b"a", 2: b"b", 3: b""}
                data = fixture(bodies, alignment=alignment)
                self.assertEqual(so.Layout(data).alignment, alignment)
                self.assertEqual(so.repack(NAME, data, []), data)
                packed = so.repack(NAME, data, [f"{NAME}\t2"])
                self.assertEqual(so.Layout(packed).objects[1].start, 4096 + alignment)
                self.assertEqual(payloads(packed), bodies)

    def test_empty_record_does_not_constrain_alignment(self):
        data = bytearray(fixture({1: b"a", 2: b"", 3: b"c"}, alignment=16))
        empty = so.Layout(data).objects[2]
        struct.pack_into("<Q", data, empty.record + 8, 1)
        self.assertEqual(so.Layout(data).alignment, 16)
        self.assertEqual(so.repack(NAME, data, []), data)

    def test_first_use_non_utf8_name(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "first-use.txt"
            path.write_bytes(f"menu\tobj\t{NAME}\t5\tS\t114\t5\t".encode() + b"name\xff\n")
            order = list(so.make_order(so.Layout(fixture()), NAME, first=so.lines([path])))
            self.assertEqual(order[1:], [f"{NAME}\t5\t114\t5\n"])

    def test_empty_stale_and_wrong_file(self):
        for src in (fixture(), fixture({}), fixture({9: b""})):
            self.assertEqual(so.repack(NAME, src, [f"{NAME}\t999", f"{NAME}\t5\t28",
                                                  f"{NAME}\t5\t114\t6", "other\t5"]), src)
        src = fixture()
        out = so.repack(NAME, src, [f"{NAME}\t5\t28", f"{NAME}\t5\t114\t5"])
        self.assertEqual(so.Layout(out).physical[0].path_id, 5)

    def test_pack_after_scene_cut_with_16_byte_alignment(self):
        bodies = {1: b"a" * 11, 2: b"b" * 14, 3: b"c" * 9}
        data = fixture(bodies)
        layout = so.Layout(data)
        # A top-level cut needs no Transform edits. Supply the table fields UnityPy normally reads.
        objs = {pid: SimpleNamespace(path_id=pid, byte_start=o.start, byte_size=o.size, type_id=o.type_index)
                for pid, o in layout.objects.items()}
        level = SimpleNamespace(version=22, data=data, raw=bodies, objs=objs,
                                sf=SimpleNamespace(header=SimpleNamespace(data_offset=layout.base)),
                                subtree=lambda go: [go], objects_of=lambda gos: gos, transform_of={2: 2}, father={})
        cut, dropped = scene_cuts.cut(level, [2])
        self.assertEqual(dropped, {2})
        packed = so.repack("level0", cut, ["level0\t2", "level0\t3"])
        self.assertEqual(payloads(packed), {1: bodies[1], 3: bodies[3]})
        self.assertEqual([(o.path_id, o.start) for o in so.Layout(packed).physical], [(3, 4096), (1, 4112)])

    def test_verify_detects_corruption(self):
        layout = so.Layout(fixture())
        packed = layout.pack([5])
        o = so.Layout(packed).objects[5]
        for pos in (o.start, o.record, o.record + 16, o.record + 20, 42, layout.base - 1):
            with self.subTest(pos=pos), self.assertRaises(ValueError):
                bad = bytearray(packed)
                bad[pos] ^= 1
                layout.verify(bad)
        bad = bytearray(packed)
        a, b = [obj.record for obj in list(layout.objects.values())[:2]]
        bad[a:b], bad[b:b + 24] = bad[b:b + 24], bad[a:b]
        with self.assertRaisesRegex(ValueError, "object table"):
            layout.verify(bad)

    def test_reject_unsupported_and_invalid(self):
        for pos, value in [(8, 21), (8, 23), (16, 1 << 24), (20, 0xffffffff), (28, 1), (36, 1)]:
            data = bytearray(fixture())
            struct.pack_into(">I", data, pos, value)
            with self.subTest(pos=pos), self.assertRaises(ValueError):
                so.repack(NAME, data, [])
        data = bytearray(fixture())
        struct.pack_into("<Q", data, so.Layout(data).objects[2].record + 8, 0)
        with self.assertRaisesRegex(ValueError, "overlap"):
            so.Layout(data)

    def test_staged_cli_and_browser_match(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            source, order = root / NAME, root / "order.tsv"
            overlay = root / "overlay"
            overlay.mkdir()
            out = overlay / NAME
            # A stripped inline texture, a stream descriptor, a removed object, and the original metadata gap.
            bodies = {1: b"object", 2: b"inline" + bytes(20), 8: struct.pack("<QI", 900, 12) + b"tex.resS"}
            data = fixture(bodies)
            source.write_bytes(data)
            stream = root / "tex.resS"
            stream.write_bytes(b"untouched")
            first = root / "first.txt"
            first.write_text(f"menu\tobj\t{NAME}\t3\t-\t114\t7\tcut\n"
                             f"menu\ttex\t{NAME}\t2\tL\t28\t200\tstale\n"
                             f"menu\tobj\t{NAME}\t8\t-\t28\t20\tstreamed\n", encoding="utf-8")
            cmd = [sys.executable, "-I", so.__file__]
            subprocess.run([*cmd, "make", source, "--first-use", first, "-o", order], check=True)
            pack = [*cmd, "pack", source, "--order", order, "--expect-sha256"]
            for digest, dest in [("0" * 64, out), (hashlib.sha256(data).hexdigest(), source)]:
                self.assertNotEqual(subprocess.run([*pack, digest, "-o", dest], capture_output=True).returncode, 0)
            self.assertFalse(out.exists())
            subprocess.run([*pack, hashlib.sha256(data).hexdigest(), "-o", out], check=True)
            browser = so.repack(NAME, data, order.read_text(encoding="utf-8").splitlines())
            self.assertEqual(browser, out.read_bytes())
            self.assertNotEqual(browser, data)
            self.assertEqual(payloads(browser), bodies)
            self.assertEqual(persistent_calls.SerializedFile(out).externals, ["shared.assets"])
            self.assertEqual(source.read_bytes(), data)
            self.assertEqual(stream.read_bytes(), b"untouched")
            self.assertEqual(list(overlay.iterdir()), [out])
