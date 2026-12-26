"""Tests for the browser-side Vita AOT packaging and WASI VFS modules in tools/web-builder/:
  - relpack.js: bit-for-bit parity against tools/vita/relpack/relpack.py + verify.py PASS (kernel + vita3k)
  - fself.js:   SCE FSELF binary layout, safe/unsafe PAIDs, module_nid, SHA-256 digest, zlib segments
  - wasi_vfs.js: WASI Preview 1 path normalization, O(1) large writes, zero-copy SharedArrayBuffer RO views
"""

import contextlib
import hashlib
import io
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
WEB_BUILDER = HERE.parent
REPO = HERE.parents[2]
RELPACK_DIR = REPO / 'tools' / 'vita' / 'relpack'
RELPACK_TESTS = RELPACK_DIR / 'tests'

sys.path.insert(0, str(RELPACK_DIR))
sys.path.insert(0, str(RELPACK_TESTS))

import relpack as py_relpack  # noqa: E402
import verify as py_verify  # noqa: E402
import test_relpack as py_relpack_fixtures  # noqa: E402

HAS_NODE = shutil.which('node') is not None
needs_node = unittest.skipUnless(HAS_NODE, 'Node.js is not installed')


def _run_node(args, timeout=120):
    r = subprocess.run(['node', *args], capture_output=True, text=True, timeout=timeout, check=False)
    if r.returncode != 0:
        raise AssertionError(f'node {args} failed ({r.returncode}):\n{r.stdout}\n{r.stderr}')
    return r.stdout


def _build_fself_fixture_velf():
    """Creates a minimal ET_SCE_RELEXEC .velf with valid sce_module_info_raw at seg 0 offset 0x20."""
    seg0 = bytearray(0x240)
    for i in range(len(seg0)):
        seg0[i] = (i * 19 + 5) & 0xFF
    mod_off = 0x20
    seg0[mod_off:mod_off + 0x5C] = bytes(0x5C)
    seg0[mod_off + 2:mod_off + 4] = b'\x01\x01'
    seg0[mod_off + 4:mod_off + 16] = b'RadicalPyTst'

    seg1 = bytes((i % 7) for i in range(0x317))
    seg2 = bytes([0x22] * 36)

    o0 = 0x100
    o1 = o0 + len(seg0)
    o2 = (o1 + len(seg1) + 15) & ~15
    buf = bytearray(o2 + len(seg2))
    struct.pack_into(
        '<16sHHIIIIIHHHHHH',
        buf,
        0,
        b'\x7fELF\x01\x01\x01' + bytes(9),
        0xFE04,
        0x28,
        1,
        (0 << 30) | mod_off,
        0x34,
        0,
        0x05000000,
        0x34,
        0x20,
        3,
        0,
        0,
        0,
    )
    struct.pack_into('<8I', buf, 0x34 + 0x00, 1, o0, 0x81000000, 0x81000000, len(seg0), len(seg0), 5, 0x10000)
    struct.pack_into('<8I', buf, 0x34 + 0x20, 1, o1, 0x81010000, 0x81010000, len(seg1), len(seg1) + 0x1000, 6, 0x1000)
    struct.pack_into('<8I', buf, 0x34 + 0x40, 0x60000000, o2, 0, 0, len(seg2), 0, 0, 0x10)
    buf[o0:o0 + len(seg0)] = seg0
    buf[o1:o1 + len(seg1)] = seg1
    buf[o2:o2 + len(seg2)] = seg2
    return bytes(buf), o0 + mod_off, bytes(seg0), seg1, seg2


@needs_node
class BrowserAotToolsTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='radical-browser-aot-'))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_node_syntax_check(self):
        for name in ('relpack.js', 'fself.js', 'wasi_vfs.js'):
            _run_node(['--check', str(WEB_BUILDER / name)])

    def test_relpack_js_standalone_suite(self):
        out = _run_node([str(HERE / 'relpack_test.mjs')])
        res = json.loads(out.strip().splitlines()[-1])
        self.assertTrue(res['ok'], res)
        self.assertGreaterEqual(res['tests'], 7)
        self.assertEqual(set(int(k) for k in res['formats']), {0, 1, 2, 3, 6, 7, 8, 9})

    def test_relpack_js_bit_for_bit_parity_and_verify(self):
        """Run relpack.js on synthetic .velf fixtures from test_relpack.py and require:
        1. Bit-for-bit identical .velf output vs tools/vita/relpack/relpack.py
        2. Identical stats counters & format counts
        3. PASS under tools/vita/relpack/verify.py (kernel + vita3k models)
        """
        fixtures = []
        for seed in (1, 2):
            seg0, seg1, mem1, entries = py_relpack_fixtures.mixed_case(seed=seed)
            fixtures.append((f'mixed_seed{seed}', py_relpack_fixtures.build_velf(seg0, seg1, mem1, entries)))

        # Kept PC-relative case (word modified after linking so it cannot be dropped)
        s0 = bytearray(64)
        struct.pack_into('<I', s0, 8, py_relpack_fixtures.BL)
        v_kept = bytearray(py_relpack_fixtures.build_velf(bytes(s0), bytes(16), 16, [
            (0, 8, py_relpack.R_ARM_THM_CALL, 0, 0x20),
        ]))
        struct.pack_into('<I', v_kept, 0x100 + 8, py_relpack_fixtures.BL)
        fixtures.append(('kept_pcrel', bytes(v_kept)))

        # ARM MOVW/MOVT + NONE/V4BX + overlapping crowded sites
        s0_arm = bytearray(0x2000)
        struct.pack_into('<I', s0_arm, 0x100, 0xE3000000)
        struct.pack_into('<I', s0_arm, 0x104, 0xE3400000)
        v_arm = py_relpack_fixtures.build_velf(bytes(s0_arm), bytes(0x100), 0x1000, [
            (0, 0x40, py_relpack.R_ARM_ABS32, 1, 0x10),
            (0, 0x100, py_relpack.R_ARM_MOVW_ABS_NC, 1, 0x80),
            (0, 0x104, py_relpack.R_ARM_MOVT_ABS, 1, 0x80),
            (0, 0x200, py_relpack.R_ARM_NONE, 0, 0),
            (0, 0x204, py_relpack.R_ARM_V4BX, 0, 0),
            (0, 0x300, py_relpack.R_ARM_ABS32, 0, 0x10),
            (0, 0x302, py_relpack.R_ARM_ABS32, 0, 0x20),  # overlapping 4-byte word -> crowded
        ])
        fixtures.append(('arm_mov_and_overlap', v_arm))

        for name, orig_bytes in fixtures:
            with self.subTest(fixture=name):
                py_stats = {}
                py_out = py_relpack.pack_velf(orig_bytes, py_stats)

                in_path = self.tmp / f'{name}.in.velf'
                js_out_path = self.tmp / f'{name}.js.velf'
                js_stats_path = self.tmp / f'{name}.js.json'
                in_path.write_bytes(orig_bytes)

                _run_node([str(HERE / 'relpack_test.mjs'), '--pack', str(in_path), str(js_out_path),
                           '--stats', str(js_stats_path)])

                js_out = js_out_path.read_bytes()
                js_stats = json.loads(js_stats_path.read_text(encoding='utf-8'))

                # 1. Bit-for-bit identical output
                self.assertEqual(len(js_out), len(py_out), f'{name}: length mismatch')
                self.assertEqual(js_out, py_out, f'{name}: relpack.js output differs from relpack.py')

                # 2. Identical stats (except wall-clock seconds)
                py_cmp = {k: v for k, v in py_stats.items() if k != 'seconds'}
                py_cmp['formats'] = {str(k): v for k, v in py_cmp['formats'].items()}
                js_cmp = {k: v for k, v in js_stats.items() if k != 'seconds'}
                self.assertEqual(js_cmp, py_cmp, f'{name}: stats mismatch')

                # 3. Oracle verify.py PASS (both kernel and vita3k models)
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    rc = py_verify.main([str(in_path), str(js_out_path), '--layouts', '2', '--seed', '7'])
                self.assertEqual(rc, 0, f'{name}: verify.py failed:\n{buf.getvalue()}')
                self.assertIn('verify: PASS', buf.getvalue())

    def test_fself_js_standalone_suite(self):
        out = _run_node([str(HERE / 'fself_test.mjs')])
        res = json.loads(out.strip().splitlines()[-1])
        self.assertTrue(res['ok'], res)
        self.assertGreaterEqual(res['tests'], 8)

    def test_relpack_js_rejects_malformed_velf(self):
        """Regression test (Finding 5): relpack.js rejects out-of-bounds relocation sites cleanly."""
        velf = bytearray(py_relpack_fixtures.build_velf(bytes(64), bytes(64), 128, [
            (0, 0, py_relpack.R_ARM_ABS32, 1, 0),
        ]))
        # Locate PT_SCE_RELA table and point entry 0 to seg 1 offset 64 (past filesz=64, inside memsz=128)
        e_phoff = struct.unpack_from('<I', velf, 0x1C)[0]
        rel_off = struct.unpack_from('<I', velf, e_phoff + 2 * 32 + 4)[0]
        struct.pack_into('<III', velf, rel_off, (0 << 4) | (py_relpack.R_ARM_ABS32 << 8) | (1 << 16), 0, 64)
        in_path = self.tmp / 'oob_reloc.velf'
        out_path = self.tmp / 'oob_reloc.out.velf'
        in_path.write_bytes(velf)
        r = subprocess.run(
            ['node', str(HERE / 'relpack_test.mjs'), '--pack', str(in_path), str(out_path)],
            capture_output=True, text=True, timeout=30, check=False,
        )
        self.assertNotEqual(r.returncode, 0, 'relpack.js should reject out-of-bounds relocation site')
        self.assertIn('RelpackError', r.stderr)

    def test_relpack_js_bss_only_pt_load_and_fself_roundtrip(self):
        """Regression test: BSS-only PT_LOAD (p_filesz=0) at EOF shifts cleanly through relpack.js -> fself.js."""
        v0, v1, v2 = 0x81000000, 0x81800000, 0x81900000
        seg0 = bytearray(0x200)
        seg0[0x22:0x24] = b'\x01\x01'
        seg0[0x24:0x30] = b'BssPyTestMod'
        seg1 = bytearray(0x100)
        entries = [(0, 0x100 + i * 4, py_relpack.R_ARM_ABS32, 1, i * 4) for i in range(20)]
        table = bytearray()
        for seg, roff, code, sym, add in entries:
            table += struct.pack('<III', (sym << 4) | (code << 8) | (seg << 16), add, roff)
        loads = {0: (v0, len(seg0), len(seg0), 0), 1: (v1, len(seg1), 0x200, 0)}
        imgs = {0: seg0, 1: bytearray(0x200)}
        py_relpack.apply_table(bytes(table), imgs, py_relpack.Layout(loads, {0: v0, 1: v1}), 'kernel')

        o0 = 0x100
        o1 = (o0 + len(seg0) + 15) & ~15
        orel = (o1 + len(seg1) + 15) & ~15
        old_end = orel + len(table)
        velf = bytearray(old_end)
        struct.pack_into(
            '<16sHHIIIIIHHHHHH', velf, 0,
            b'\x7fELF\x01\x01\x01' + bytes(9), 0xFE04, 0x28, 1, (0 << 30) | 0x20,
            0x34, 0, 0x05000000, 0x34, 0x20, 4, 0, 0, 0,
        )
        struct.pack_into('<8I', velf, 0x34 + 0x00, 1, o0, v0, v0, len(seg0), len(seg0), 5, 0x1000)
        struct.pack_into('<8I', velf, 0x34 + 0x20, 1, o1, v1, v1, len(seg1), 0x200, 6, 0x1000)
        struct.pack_into('<8I', velf, 0x34 + 0x40, 0x60000000, orel, 0, 0, len(table), 0, 0, 0x10)
        struct.pack_into('<8I', velf, 0x34 + 0x60, 1, old_end, v2, v2, 0, 0x1000, 6, 0x1000)
        velf[o0:o0 + len(seg0)] = seg0
        velf[o1:o1 + len(seg1)] = seg1
        velf[orel:orel + len(table)] = table

        in_path = self.tmp / 'bss.in.velf'
        packed_path = self.tmp / 'bss.packed.velf'
        self_path = self.tmp / 'bss.eboot.bin'
        in_path.write_bytes(velf)

        _run_node([str(HERE / 'relpack_test.mjs'), '--pack', str(in_path), str(packed_path)])
        packed = packed_path.read_bytes()
        self.assertLess(len(packed), len(velf))
        bss_phdr = struct.unpack_from('<8I', packed, 0x34 + 0x60)
        self.assertEqual(bss_phdr[0], 1)
        self.assertEqual(bss_phdr[4], 0)
        self.assertEqual(bss_phdr[5], 0x1000)
        self.assertEqual(bss_phdr[1], len(packed))

        # Full round-trip into FSELF and inflate BSS segment to empty bytes
        _run_node([str(HERE / 'fself_test.mjs'), '--make', str(packed_path), str(self_path)])
        self_data = self_path.read_bytes()
        secinfo_off = struct.unpack_from('<Q', self_data, 0x58)[0]
        s_off, s_len, s_comp, _s_enc = struct.unpack_from('<4Q', self_data, secinfo_off + 3 * 32)
        self.assertEqual(s_comp, 2)
        self.assertEqual(zlib.decompress(self_data[s_off:s_off + s_len]), b'')

    def test_relpack_js_post_reltab_phdr_table(self):
        """Regression test: VELF with e_phoff >= relOff + relSize packs cleanly without RangeError."""
        v0, v1 = 0x81000000, 0x81800000
        seg0 = bytearray(0x200)
        seg1 = bytearray(0x100)
        entries = [(0, 0x100 + i * 4, py_relpack.R_ARM_ABS32, 1, i * 4) for i in range(20)]
        table = bytearray()
        for seg, roff, code, sym, add in entries:
            table += struct.pack('<III', (sym << 4) | (code << 8) | (seg << 16), add, roff)
        loads = {0: (v0, len(seg0), len(seg0), 0), 1: (v1, len(seg1), 0x200, 0)}
        imgs = {0: seg0, 1: bytearray(0x200)}
        py_relpack.apply_table(bytes(table), imgs, py_relpack.Layout(loads, {0: v0, 1: v1}), 'kernel')

        o0 = 0x40
        o1 = o0 + len(seg0)
        orel = (o1 + len(seg1) + 15) & ~15
        old_end = orel + len(table)
        old_phoff = (old_end + 15) & ~15
        velf = bytearray(old_phoff + 3 * 32)
        struct.pack_into(
            '<16sHHIIIIIHHHHHH', velf, 0,
            b'\x7fELF\x01\x01\x01' + bytes(9), 0xFE04, 0x28, 1, 0,
            old_phoff, 0, 0x05000000, 0x34, 0x20, 3, 0, 0, 0,
        )
        struct.pack_into('<8I', velf, old_phoff + 0x00, 1, o0, v0, v0, len(seg0), len(seg0), 5, 0x10)
        struct.pack_into('<8I', velf, old_phoff + 0x20, 1, o1, v1, v1, len(seg1), 0x200, 6, 0x10)
        struct.pack_into('<8I', velf, old_phoff + 0x40, 0x60000000, orel, 0, 0, len(table), 0, 0, 0x10)
        velf[o0:o0 + len(seg0)] = seg0
        velf[o1:o1 + len(seg1)] = seg1
        velf[orel:orel + len(table)] = table

        in_path = self.tmp / 'post_phoff.in.velf'
        out_path = self.tmp / 'post_phoff.out.velf'
        in_path.write_bytes(velf)

        _run_node([str(HERE / 'relpack_test.mjs'), '--pack', str(in_path), str(out_path)])
        packed = out_path.read_bytes()
        new_phoff = struct.unpack_from('<I', packed, 0x1C)[0]
        self.assertLess(len(packed), old_phoff + 3 * 32)
        self.assertEqual(new_phoff, old_phoff + (len(packed) - len(velf)))
        # ELF header differs only in e_phoff (0x1C..0x20)
        self.assertEqual(packed[:0x1C], bytes(velf[:0x1C]))
        self.assertEqual(packed[0x20:0x34], bytes(velf[0x20:0x34]))

        # Parse with Python Velf and verify identical relocated images under both loader models
        orig_v = py_relpack.Velf(bytes(velf))
        pack_v = py_relpack.Velf(packed)
        self.assertEqual(pack_v.e_phoff, new_phoff)
        self.assertEqual(len(pack_v.phdrs), 3)
        alt_bases = {0: 0x91000000, 1: 0x95000000}
        for model in py_relpack.MODELS:
            lay = py_relpack.Layout(orig_v.loads(), alt_bases)
            img_orig = {0: orig_v.image(0), 1: orig_v.image(1)}
            img_pack = {0: pack_v.image(0), 1: pack_v.image(1)}
            py_relpack.apply_table(orig_v.rel_table(2), img_orig, lay, model)
            py_relpack.apply_table(pack_v.rel_table(2), img_pack, lay, model)
            self.assertEqual(img_pack[0], img_orig[0], f'seg 0 mismatch ({model})')
            self.assertEqual(img_pack[1], img_orig[1], f'seg 1 mismatch ({model})')

    def test_fself_js_rejects_oob_module_info_entry(self):
        """Regression test (Finding 4): fself.js rejects e_entry whose sce_module_info spills past seg0.p_filesz."""
        velf, _mod_off, seg0, _seg1, _seg2 = _build_fself_fixture_velf()
        bad = bytearray(velf)
        struct.pack_into('<I', bad, 0x18, (0 << 30) | (len(seg0) - 0x20))
        in_path = self.tmp / 'spill_entry.velf'
        out_path = self.tmp / 'spill_entry.self'
        in_path.write_bytes(bad)
        r = subprocess.run(
            ['node', str(HERE / 'fself_test.mjs'), '--make', str(in_path), str(out_path)],
            capture_output=True, text=True, timeout=30, check=False,
        )
        self.assertNotEqual(r.returncode, 0, 'fself.js should reject out-of-bounds sce_module_info')
        self.assertIn('FselfError', r.stderr)

    def test_fself_js_python_independent_verification(self):
        velf, mod_off, _seg0, seg1, seg2 = _build_fself_fixture_velf()
        in_path = self.tmp / 'tiny.velf'
        out_path = self.tmp / 'eboot.bin'
        in_path.write_bytes(velf)

        _run_node([str(HERE / 'fself_test.mjs'), '--make', str(in_path), str(out_path)])
        data = out_path.read_bytes()

        # Verify SCE_header fields with Python struct
        (magic, version, sdk_type, header_type, meta_off, header_len, elf_sz, self_sz,
         _unk, self_off, appinfo_off, elf_off, phdr_off, shdr_off, secinfo_off,
         scever_off, cinfo_off, cinfo_sz, _pad) = struct.unpack_from('<IIHHI14Q', data, 0)
        self.assertEqual(magic, 0x00454353)
        self.assertEqual(version, 3)
        self.assertEqual(sdk_type, 0xC0)
        self.assertEqual(header_type, 1)
        self.assertEqual(meta_off, 0x600)
        self.assertEqual(header_len, 0x1000)
        self.assertEqual(elf_sz, len(velf))
        self.assertEqual(self_sz, len(data))
        self.assertEqual(self_off, 4)
        self.assertEqual(appinfo_off, 0x80)
        self.assertEqual(elf_off, 0xA0)
        self.assertEqual(phdr_off, 0xE0)
        self.assertEqual(shdr_off, 0)

        # Verify SCE_appinfo (safe mode = 0x2F00000000000002)
        authid, vendor_id, self_type, app_ver, _ap = struct.unpack_from('<QIIQQ', data, appinfo_off)
        self.assertEqual(authid, 0x2F00000000000002)
        self.assertEqual(vendor_id, 0)
        self.assertEqual(self_type, 8)
        self.assertEqual(app_ver, 0x1000000000000)

        # Verify double-SHA256 module_nid + SHA-256 elf_digest in controlinfo_4
        h1 = hashlib.sha256(velf).digest()
        h2 = hashlib.sha256(h1).digest()
        expected_nid = (h2[0] << 24) | (h2[1] << 16) | (h2[2] << 8) | h2[3]
        patched_velf = bytearray(velf)
        struct.pack_into('<I', patched_velf, mod_off + 0x34, expected_nid)
        expected_digest = hashlib.sha256(patched_velf).digest()

        c4_type, c4_size, c4_unk, _c4_pad = struct.unpack_from('<IIII', data, cinfo_off)
        self.assertEqual((c4_type, c4_size, c4_unk), (4, 0x50, 1))
        self.assertEqual(data[cinfo_off + 0x24:cinfo_off + 0x44], expected_digest)

        # Verify each compressed segment inflates cleanly with Python's zlib to exact bytes
        expected_segs = [bytes(patched_velf[0x100:0x100 + 0x240]), seg1, seg2]
        for i, want in enumerate(expected_segs):
            s_off, s_len, s_comp, s_enc = struct.unpack_from('<4Q', data, secinfo_off + i * 32)
            self.assertEqual(s_comp, 2)
            self.assertEqual(s_enc, 2)
            self.assertEqual(s_off % 16, 0)
            self.assertEqual(s_len % 4, 0)
            got = zlib.decompress(data[s_off:s_off + s_len])
            self.assertEqual(got, want, f'segment {i} round-trip mismatch')

    def test_wasi_vfs_js_suite(self):
        out = _run_node([str(HERE / 'wasi_vfs_test.mjs')])
        res = json.loads(out.strip().splitlines()[-1])
        self.assertTrue(res['ok'], res)
        self.assertEqual(res['tests'], 12)
        self.assertGreater(res['writeBench']['mibPerSec'], 10.0)


if __name__ == '__main__':
    unittest.main()
