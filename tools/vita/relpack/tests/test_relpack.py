"""relpack and its oracle on small synthetic .velf files.

    python -I -m unittest discover -s tools/vita/relpack/tests

- Packing keeps every relocation's effect: the oracle (verify.py) passes on a table with every case the packer
  handles (pointer runs with each gap size, pointers into .bss, pointers it must not take from memory, MOVW/MOVT
  pairs with small and large addends, heads past 4 MiB, crowded sites, cross-segment PC-relative ones).
- The oracle fails a packed table with one word changed.
- Formats are encoded as psp2rela's kernel model and Vita3K read them; the file's headers follow the new table.
- hosts/vita/relpack.cmake runs vita-elf-create, relpack and vita-make-fself in that order (fake vitasdk tools).
"""

import contextlib
import io
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import relpack  # noqa: E402
import verify  # noqa: E402
from relpack import (R_ARM_ABS32, R_ARM_JUMP24, R_ARM_PREL31, R_ARM_TARGET1, R_ARM_THM_CALL,  # noqa: E402
                     R_ARM_THM_MOVT_ABS, R_ARM_THM_MOVW_ABS_NC)

REPO = HERE.parents[3]
WORK = REPO / "work" / "tests" / "relpack"

V0, V1 = 0x81000000, 0x81800000  # link addresses of the two segments


def fresh(name):
    d = WORK / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    return d


def build_velf(seg0, seg1, memsz1, entries):
    """A .velf with segment 0 (text, vaddr V0), segment 1 (data, V1, memsz1 with .bss) and a format-0 table of
    `entries` ((seg, off, code, symseg, addend)). The segments' words are what the linker leaves: the table applied
    at the link address (the kernel's model) over the instruction patterns in the input."""
    images = {0: bytearray(seg0), 1: bytearray(seg1) + bytearray(memsz1 - len(seg1))}
    loads = {0: (V0, len(seg0), len(seg0), 0), 1: (V1, len(seg1), memsz1, 0)}
    lay = relpack.Layout(loads, {0: V0, 1: V1})
    table = b"".join(struct.pack("<III", (sym << 4) | (code << 8) | (seg << 16), add, off)
                     for seg, off, code, sym, add in entries)
    relpack.apply_table(table, images, lay, "kernel")
    seg0, seg1 = bytes(images[0]), bytes(images[1][:len(seg1)])

    def al(x, a=16):
        return (x + a - 1) & ~(a - 1)

    o0 = 0x100
    o1 = al(o0 + len(seg0))
    orel = al(o1 + len(seg1))
    shstr = b"\0.text\0.data\0.bss\0.sce.rel\0.shstrtab\0"
    ostr = orel + len(table)
    oshdr = al(ostr + len(shstr), 4)
    nsh = 6
    out = bytearray(oshdr + nsh * 40)
    struct.pack_into("<16sHHIIIIIHHHHHH", out, 0, b"\x7fELF\x01\x01\x01" + bytes(9), 0xFE04, 40, 1, V0, 52, oshdr,
                     0x05000000, 52, 32, 3, 40, nsh, 5)
    struct.pack_into("<8I", out, 52, 1, o0, V0, V0, len(seg0), len(seg0), 5, 0x10)
    struct.pack_into("<8I", out, 84, 1, o1, V1, V1, len(seg1), memsz1, 6, 0x10)
    struct.pack_into("<8I", out, 116, relpack.PT_SCE_RELA, orel, 0, 0, len(table), 0, 0, 0x10)
    out[o0:o0 + len(seg0)] = seg0
    out[o1:o1 + len(seg1)] = seg1
    out[orel:orel + len(table)] = table
    out[ostr:ostr + len(shstr)] = shstr
    shdrs = [
        (0,) * 10,
        (1, 1, 6, V0, o0, len(seg0), 0, 0, 4, 0),
        (7, 1, 3, V1, o1, len(seg1), 0, 0, 4, 0),
        (13, 8, 3, V1 + len(seg1), o1 + len(seg1), memsz1 - len(seg1), 0, 0, 4, 0),
        (18, relpack.SHT_SCE_RELA, 0, 0, orel, len(table), 0, 0, 4, 0),
        (27, 3, 0, 0, ostr, len(shstr), 0, 0, 1, 0),
    ]
    for i, sh in enumerate(shdrs):
        struct.pack_into("<10I", out, oshdr + i * 40, *sh)
    return bytes(out)


MOVW, MOVT = 0x0000F240, 0x0000F2C0  # thumb movw/movt r0, #0 as one little-endian word
BL = 0xF800F000                      # thumb bl
B_ARM = 0xEA000000                   # arm b


def mixed_case(seed=1):
    """Segment 0: 4.5 MiB of code and constants; segment 1: 64 KiB of data and 8 MiB of .bss."""
    rng = random.Random(seed)
    size0, size1, mem1 = 4608 * 1024, 64 * 1024, 8 << 20
    seg0, seg1 = bytearray(size0), bytearray(size1)
    entries = []
    used = set()

    def site(seg, off, word=None):
        assert all((seg, off + k) not in used for k in range(-3, 4)), (seg, off)
        used.add((seg, off))
        if word is not None:
            struct.pack_into("<I", seg0 if seg == 0 else seg1, off, word)

    # Code at 0..64K: calls in one segment (dropped), across segments (kept), movw/movt pairs.
    off = 0x40
    for k in range(300):
        site(0, off, BL)
        entries.append((0, off, R_ARM_THM_CALL, 0, rng.randrange(0, 0x10000) & ~1))
        off += 8
    for k in range(20):
        site(0, off, B_ARM)
        entries.append((0, off, R_ARM_JUMP24, 0, rng.randrange(0, 0x10000) & ~3))
        off += 8
    for k in range(5):
        site(0, off, BL)
        entries.append((0, off, R_ARM_THM_CALL, 1, 0x100 + 4 * k))  # into the other segment: kept
        off += 8
    for k in range(200):
        gap = rng.choice([4, 6, 8, 12, 30])
        big = k % 3 == 0
        sym, add = (1, (5 << 20) + 16 * k) if big else (0, 0x2000 + 4 * k)  # 5 MiB: past format 3's 22 bits
        site(0, off, MOVW)
        site(0, off + gap, MOVT)
        entries.append((0, off, R_ARM_THM_MOVW_ABS_NC, sym, add))
        entries.append((0, off + gap, R_ARM_THM_MOVT_ABS, sym, add))
        off += gap + 8
    # A MOVT before its MOVW, and a lone MOVW.
    site(0, off + 8, MOVW)
    site(0, off, MOVT)
    entries.append((0, off + 8, R_ARM_THM_MOVW_ABS_NC, 0, 0x30))
    entries.append((0, off, R_ARM_THM_MOVT_ABS, 0, 0x30))
    off += 16
    site(0, off, MOVW)
    entries.append((0, off, R_ARM_THM_MOVW_ABS_NC, 0, 0x34))
    # Unwind entries: PREL31 into the same segment.
    off = 0x18000
    for k in range(64):
        site(0, off)
        entries.append((0, off, R_ARM_PREL31, 0, 0x100 + 32 * k))
        off += 8
    # Pointer tables at 0x20000: every gap the formats take, unaligned sites, pointers into .bss.
    off = 0x20000
    for k in range(4000):
        gap = rng.choice([4] * 20 + [8, 12, 16, 20, 60, 64, 68, 500, 508, 512, 516, 4096, 70000])
        if k % 97 == 0:
            gap += 2  # an unaligned site
        off += gap
        if off + 8 > 0x400000:
            break
        sym = rng.choice([0, 0, 1])
        add = rng.randrange(0, size0 // 4) * 4 + rng.choice([0, 1]) if sym == 0 else rng.randrange(0, mem1 // 4) * 4
        site(0, off)
        entries.append((0, off, rng.choice([R_ARM_ABS32] * 9 + [R_ARM_TARGET1]), sym, add))
    # Pointers the loader can't take from memory: one past the end of segment 0 (the address of nothing, or of
    # another segment), one at the end of .bss.
    off = 0x401000
    site(0, off)
    entries.append((0, off, R_ARM_ABS32, 0, size0))
    site(0, off + 8)
    entries.append((0, off + 8, R_ARM_ABS32, 1, mem1))
    # Past 4 MiB: format 0 heads.
    off = 0x440000
    for k in range(50):
        site(0, off)
        entries.append((0, off, R_ARM_ABS32, 0, 0x100 * k))
        off += 4
    site(0, off + 0x20000, MOVW)
    site(0, off + 0x20004, MOVT)
    entries.append((0, off + 0x20000, R_ARM_THM_MOVW_ABS_NC, 1, 0x10))
    entries.append((0, off + 0x20004, R_ARM_THM_MOVT_ABS, 1, 0x10))
    # A crowded site: two entries on one word.
    off = 0x460000
    site(0, off)
    entries.append((0, off, R_ARM_ABS32, 0, 0x40))
    entries.append((0, off, R_ARM_ABS32, 0, 0x40))
    # A relocation the table must carry, past 4 MiB and 64 KiB after the last: a format 0 head.
    site(0, 0x470000, BL)
    entries.append((0, 0x470000, R_ARM_THM_CALL, 1, 0x200))
    # Segment 1: pointers into both segments.
    off = 0
    for k in range(500):
        off += rng.choice([4, 4, 4, 8, 16, 100])
        site(1, off)
        entries.append((1, off, R_ARM_ABS32, rng.choice([0, 1]), 4 * rng.randrange(0, 1000)))
    rng.shuffle(entries)
    return bytes(seg0), bytes(seg1), mem1, entries


def run_verify(orig, packed, layouts=2):
    d = fresh("verify")
    (d / "orig.velf").write_bytes(orig)
    (d / "packed.velf").write_bytes(packed)
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        rc = verify.main([str(d / "orig.velf"), str(d / "packed.velf"), "--layouts", str(layouts), "--seed", "3"])
    return rc, buf.getvalue()


class PackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        seg0, seg1, mem1, entries = mixed_case()
        cls.entries = entries
        cls.orig = build_velf(seg0, seg1, mem1, entries)
        cls.stats = {}
        cls.packed = relpack.pack_velf(cls.orig, cls.stats)

    def test_oracle_passes(self):
        rc, out = run_verify(self.orig, self.packed)
        self.assertEqual(rc, 0, out)
        self.assertIn("verify: PASS", out)

    def test_every_format_and_figures(self):
        st = self.stats
        self.assertEqual(set(st["formats"]), {0, 1, 2, 3, 6, 7, 8, 9}, st)
        self.assertEqual(st["dropped_pcrel"], 300 + 20 + 64)        # same-segment calls, branches, PREL31
        self.assertEqual(st["kept_pcrel"], 0)
        self.assertEqual(st["crowded"], 1)
        self.assertGreaterEqual(st["abs_explicit"], 2)              # the two that point at nothing loadable
        self.assertLess(st["bytes_out"], st["bytes_in"] / 3)
        self.assertEqual(st["mov_pairs"], 200 - 67 + 1)  # the 67 with addends past 22 bits aren't format 3

    def test_end_pointers_not_from_memory(self):
        """A pointer one past segment 0's end reads as segment 1 (or nothing): the table must carry its addend."""
        made = []
        p = relpack.Velf(self.packed)
        loads = p.loads()
        relpack.apply_table(p.rel_table(p.rel_phdrs()[0]), {s: p.image(s) for s in loads},
                            relpack.Layout(loads, {s: v[0] for s, v in loads.items()}), "kernel", made)
        self.assertIn((0, 0x401000, R_ARM_ABS32, 0, 4608 * 1024), made)
        self.assertIn((0, 0x401008, R_ARM_ABS32, 1, 8 << 20), made)

    def test_oracle_fails_a_changed_word(self):
        p = relpack.Velf(self.packed)
        ph = p.phdrs[p.rel_phdrs()[0]]
        table = p.rel_table(p.rel_phdrs()[0])
        for f, e, pos in relpack.walk(table, "kernel"):
            if f == 8:
                break
        bad = bytearray(self.packed)
        w, = struct.unpack_from("<I", bad, ph[1] + pos)
        struct.pack_into("<I", bad, ph[1] + pos, w ^ (1 << 4))  # the first delta, one word more or less
        rc, out = run_verify(self.orig, bytes(bad), layouts=1)
        self.assertEqual(rc, 1, out)
        self.assertIn("verify: FAIL", out)

    def test_oracle_fails_a_dropped_relocation(self):
        p = relpack.Velf(self.packed)
        ri = p.rel_phdrs()[0]
        table = p.rel_table(ri)
        cut = None
        for f, e, pos in relpack.walk(table, "kernel"):
            if f == 3:
                cut = pos
        bad = relpack.replace_rel_table(p, table[:cut] + table[cut + 8:])
        rc, out = run_verify(self.orig, bad, layouts=1)
        self.assertEqual(rc, 1, out)

    def test_headers_follow_the_table(self):
        o, p = relpack.Velf(self.orig), relpack.Velf(self.packed)
        ri = p.rel_phdrs()[0]
        self.assertEqual(p.phdrs[ri][4], self.stats["bytes_out"])
        rel_sec = [s for s in p.shdrs if s[1] == relpack.SHT_SCE_RELA]
        self.assertEqual(len(rel_sec), 1)
        self.assertEqual((rel_sec[0][4], rel_sec[0][5]), (p.phdrs[ri][1], p.phdrs[ri][4]))
        self.assertLess(len(self.packed), len(self.orig))
        self.assertEqual((p.e_shoff - o.e_shoff) % 16, 0)
        names = lambda v: [v.data[v.shdrs[5][4] + s[0]:].split(b"\0")[0] for s in v.shdrs]
        self.assertEqual(names(o), names(p))


class FormatTest(unittest.TestCase):
    def test_encodings(self):
        """Bit layouts as psp2rela writes them (module_relocation_types.h)."""
        self.assertEqual(relpack._head(1, 0x123456 & 0x3FFFFF, R_ARM_ABS32, 0, 0x2ABCDE),
                         (1, struct.pack("<II", 1 | (0 << 4) | (2 << 8) | (1 << 16) | (0x456 << 20),
                                         (0x123456 >> 12) | (0x2ABCDE << 10))))
        self.assertEqual(relpack._head(0, 0x500000, R_ARM_ABS32, 1, 4)[0], 0)
        # Format 9 with word deltas 1, 2, 3; format 7 with 127; format 8 with 15, 1.
        t = (struct.pack("<II", 1 | (2 << 8), 0) + struct.pack("<I", 9 | ((1 | 2 << 2 | 3 << 4) << 4))
             + struct.pack("<I", 7 | (127 << 4)) + struct.pack("<I", 8 | ((15 | 1 << 4) << 4))
             + struct.pack("<I", 6 | (6 << 4)))
        offs = []
        for model in relpack.MODELS:
            seg = bytearray(4096)
            for o in (0, 4, 12, 24, 24 + 508, 24 + 508 + 60, 24 + 508 + 64, 24 + 508 + 64 + 6):
                struct.pack_into("<I", seg, o, V0 + 0x10)
            made = []
            relpack.apply_table(t, {0: seg}, relpack.Layout({0: (V0, 4096, 4096, 0)}, {0: 0x90000000}), model,
                                made)
            offs.append([m[1] for m in made])
            self.assertTrue(all(m[3:] == (0, 0x10) for m in made[1:]), made)
        self.assertEqual(offs[0], [0, 4, 12, 24, 532, 592, 596, 602])
        self.assertEqual(offs[0], offs[1])

    def test_format3_addend_models(self):
        """Vita3K reads 22 bits of format 3's addend, the kernel 32: the packer only writes small ones."""
        t = struct.pack("<II", 1 | (2 << 8), 0) + struct.pack("<II", 3 | (1 << 8) | (8 << 9) | (4 << 27), 1 << 22)
        got = {}
        for model in relpack.MODELS:
            seg = bytearray(64)
            struct.pack_into("<II", seg, 8, MOVW, MOVT)
            made = []
            relpack.apply_table(t, {0: seg}, relpack.Layout({0: (V0, 64, 64, 0)}, {0: V0}), model, made)
            got[model] = made[-1][4]
        self.assertEqual(got, {"kernel": 1 << 22, "vita3k": 0})

    def test_table_must_start_with_a_head(self):
        with self.assertRaises(relpack.RelpackError):
            relpack.apply_table(struct.pack("<I", 6 | (4 << 4)), {0: bytearray(16)},
                                relpack.Layout({0: (V0, 16, 16, 0)}, {0: V0}), "kernel")

    def test_kept_when_the_word_isnt_as_linked(self):
        """A same-segment call whose word the linker left different from what the loader writes stays."""
        seg0 = bytearray(64)
        struct.pack_into("<I", seg0, 8, BL)
        orig = build_velf(bytes(seg0), bytes(16), 16, [(0, 8, R_ARM_THM_CALL, 0, 0x20)])
        v = bytearray(orig)
        struct.pack_into("<I", v, 0x100 + 8, BL)  # undo the link: the word no longer matches
        st = {}
        packed = relpack.pack_velf(bytes(v), st)
        self.assertEqual((st["dropped_pcrel"], st["kept_pcrel"]), (0, 1))
        rc, out = run_verify(bytes(v), packed, layouts=1)
        self.assertEqual(rc, 0, out)


class CMakeTest(unittest.TestCase):
    def test_packed_self_chain(self):
        """radical_vita_packed_self: vita-elf-create, relpack, vita-make-fself -c -s, the eboot copied."""
        for tool in ("cmake", "ninja"):
            if not shutil.which(tool):
                self.skipTest(f"no {tool} on PATH")
        d = fresh("cmake")
        seg0, seg1, mem1, entries = mixed_case(seed=2)
        velf = d / "input.velf"
        velf.write_bytes(build_velf(seg0, seg1, mem1, entries))
        log = d / "calls.jsonl"
        fake = d / "fake.py"
        fake.write_text(
            "import json, shutil, sys\n"
            "kind, log, src = sys.argv[1:4]\n"
            "args = sys.argv[4:]\n"
            "open(log, 'a').write(json.dumps([kind] + args) + '\\n')\n"
            "shutil.copyfile(src if kind == 'elf-create' else args[-2], args[-1])\n",
            encoding="utf-8")
        tools = {}
        for kind in ("elf-create", "make-fself"):
            if os.name == "nt":
                p = d / f"{kind}.cmd"
                p.write_text(f'@"{sys.executable}" -I "{fake}" {kind} "{log}" "{velf}" %*\r\n', encoding="utf-8")
            else:
                p = d / f"{kind}.sh"
                p.write_text(f'#!/bin/sh\nexec "{sys.executable}" -I "{fake}" {kind} "{log}" "{velf}" "$@"\n',
                             encoding="utf-8")
                p.chmod(0o755)
            tools[kind] = p.as_posix()
        src = d / "src"
        src.mkdir()
        (src / "main.c").write_text("int main(void) { return 0; }\n", encoding="utf-8")
        (src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\n"
            "project(relpack_chain C)\n"
            f'set(VITA_ELF_CREATE "{tools["elf-create"]}")\n'
            f'set(VITA_MAKE_FSELF "{tools["make-fself"]}")\n'
            f'set(Python3_EXECUTABLE "{Path(sys.executable).as_posix()}")\n'
            f'include("{(REPO / "hosts" / "vita" / "relpack.cmake").as_posix()}")\n'
            "add_executable(game main.c)\n"
            "radical_vita_packed_self(eboot.bin game)\n",
            encoding="utf-8")
        b = d / "build"
        r = subprocess.run(["cmake", "-S", str(src), "-B", str(b), "-G", "Ninja"], capture_output=True, text=True,
                           timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = subprocess.run(["ninja", "-C", str(b)], capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("relpack:", r.stdout)
        calls = [json.loads(line) for line in log.read_text().splitlines()]
        self.assertEqual([c[0] for c in calls], ["elf-create", "make-fself"])
        self.assertTrue(calls[0][-1].endswith("game.velf"), calls)
        self.assertEqual(calls[1][1:3], ["-c", "-s"])
        self.assertTrue(calls[1][-2].endswith("game.packed.velf"), calls)
        eboot = (b / "eboot.bin").read_bytes()
        self.assertEqual(eboot, (b / "game.packed.velf").read_bytes())
        st = json.loads((b / "game.relpack.json").read_text())
        self.assertLess(st["bytes_out"], st["bytes_in"])
        rc, out = run_verify(velf.read_bytes(), eboot, layouts=1)
        self.assertEqual(rc, 0, out)
        # Nothing to do the second time.
        r = subprocess.run(["ninja", "-C", str(b), "-n", "-d", "explain"], capture_output=True, text=True, timeout=60)
        self.assertNotIn("relpack.py", r.stdout + r.stderr)
        self.assertNotIn("vita-elf-create", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
