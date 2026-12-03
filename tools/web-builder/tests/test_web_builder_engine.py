"""Unit tests for Radical's generic Vita browser-builder tools (tools/web-builder)."""

import hashlib
import io
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

from PIL import Image

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tools' / 'web-builder'))
sys.path.insert(0, str(REPO / 'tools' / 'recovered'))

import export_base  # noqa: E402
import livearea  # noqa: E402
import pack as pack_mod  # noqa: E402


def _make_sfo(entries):
    """Builds a minimal valid PS Vita param.sfo binary from [(key, str_value)]."""
    keys = bytearray()
    datas = bytearray()
    index = bytearray()
    for key, val in entries:
        k_off = len(keys)
        keys += key.encode('ascii') + b'\x00'
        raw = val.encode('utf-8') + b'\x00'
        max_len = (len(raw) + 3) & ~3
        d_off = len(datas)
        datas += raw.ljust(max_len, b'\x00')
        index += struct.pack('<HHIII', k_off, 0x0204, len(raw), max_len, d_off)
    while len(keys) & 3:
        keys += b'\x00'
    key_table_off = 20 + len(index)
    data_table_off = key_table_off + len(keys)
    header = struct.pack('<4sIIII', b'\x00PSF', 0x00000101, key_table_off, data_table_off, len(entries))
    return bytes(header + index + keys + datas)


def _sha(data):
    return hashlib.sha256(data).hexdigest()


class WebBuilderEngineTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='radical-web-test-'))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _make_synthetic_pack_and_vpk(self, title_id='TEST00001', sfo_title_id=None, build_name='Build 1',
                                     backend='il2cpp', include_il2cpp_data=None, vpk_backend_override=None):
        pack_dir = self.tmp / 'pack'
        pack_dir.mkdir(exist_ok=True)
        gp = {
            'format': 1,
            'name': 'synth',
            'game': {
                'binary': 'GameAssembly.dll',
                'metadata': 'Synth_Data/il2cpp_data/Metadata/global-metadata.dat',
                'builds': [{'name': build_name, 'binary': 'a' * 64, 'metadata': 'b' * 64}],
            },
            'vita': {
                'title_id': title_id,
                'title': 'Synthetic Game',
                'data': 'ux0:radical-data/synth/Data',
                'platform': 'WindowsPlayer',
                'texture_pack': 'ux0:radical-data/synth/texture-pack-f8/manifest.bin',
            },
            'assemblies': [{'name': 'Assembly-CSharp'}],
        }
        (pack_dir / 'game-pack.json').write_text(json.dumps(gp), encoding='utf-8')
        loaded = pack_mod.load(str(pack_dir))

        pkg_name = 'armv7-dn2cpp' if backend == 'dn2cpp' else 'armv7'
        pkg_dir = self.tmp / 'work' / 'recovered-build' / pkg_name
        vpk_dir = pkg_dir / 'vpk'
        vpk_dir.mkdir(parents=True, exist_ok=True)

        bi = {
            'pack': loaded.name,
            'pack_digest': loaded.digest,
            'game_build': build_name,
            'arch': 'armv7',
            'config': 'Release',
            'backend': backend,
            'vita': {'title_id': title_id, 'title': 'Synthetic Game', 'platform': 'WindowsPlayer'},
            'provenance': {'recover': 'c' * 64},
        }
        bi_bytes = json.dumps(bi).encode('utf-8')
        (pkg_dir / 'build-info.json').write_bytes(bi_bytes)

        pkg_rec = {
            'format': 1,
            'stage': 'package',
            'arch': 'armv7',
            'config': 'Release',
            'backend': backend,
            'pack': {'name': loaded.name, 'digest': loaded.digest},
            'outputs': {'build-info.json': _sha(bi_bytes)},
        }
        pkg_rec_bytes = json.dumps(pkg_rec).encode('utf-8')
        (pkg_dir / 'provenance.json').write_bytes(pkg_rec_bytes)

        vpk_path = vpk_dir / 'radical_vita_game.vpk'
        sfo_bytes = _make_sfo([('TITLE_ID', sfo_title_id or title_id), ('TITLE', 'Synthetic Game')])
        want_il2cpp_data = (backend == 'il2cpp') if include_il2cpp_data is None else include_il2cpp_data
        with zipfile.ZipFile(vpk_path, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/param.sfo', sfo_bytes)
            if want_il2cpp_data:
                zf.writestr('il2cpp_data/Metadata/global-metadata.dat', b'META')
                zf.writestr('il2cpp_data/Resources/mscorlib.dll-resources.dat', b'RES')
        vpk_sha = _sha(vpk_path.read_bytes())

        vpk_rec = {
            'format': 1,
            'stage': 'vpk',
            'arch': 'armv7',
            'config': 'Release',
            'backend': vpk_backend_override or backend,
            'pack': {'name': loaded.name, 'digest': loaded.digest},
            'after': _sha(pkg_rec_bytes),
            'toolchain': {'radical_sources': 'd' * 64},
            'outputs': {'radical_vita_game.vpk': vpk_sha},
            'vita_build': {'title_id': title_id},
        }
        (vpk_dir / 'provenance.json').write_text(json.dumps(vpk_rec), encoding='utf-8')

        schemas_dir = self.tmp / 'schemas'
        schemas_dir.mkdir(exist_ok=True)
        (schemas_dir / '6000.0.60f1.bin').write_bytes(b'SCHEMA60')
        (schemas_dir / '6000.0.51f1.bin').write_bytes(b'SCHEMA51')
        return pack_dir, loaded, vpk_path, schemas_dir

    def test_sfo_title_id_parsing(self):
        sfo = _make_sfo([('CATEGORY', 'gd'), ('TITLE_ID', 'TNFR00001'), ('TITLE', 'T2D')])
        self.assertEqual(export_base.read_sfo_title_id(sfo), 'TNFR00001')
        with self.assertRaises(export_base.ExportError):
            export_base.read_sfo_title_id(b'BAD!')
        with self.assertRaises(export_base.ExportError):
            export_base.read_sfo_title_id(_make_sfo([('TITLE', 'NoId')]))

    def test_strict_inside_work_and_overlap_checks(self):
        work = self.tmp / 'work'
        work.mkdir()
        inp = work / 'recovered-build' / 'armv7'
        inp.mkdir(parents=True)

        # WORK itself must be refused (Codex finding #2).
        with self.assertRaises(export_base.ExportError):
            export_base.strict_inside_work(work, work)
        # Outside work must be refused.
        with self.assertRaises(export_base.ExportError):
            export_base.strict_inside_work(self.tmp / 'other', work)
        # Ancestor or descendant of an input must be refused.
        with self.assertRaises(export_base.ExportError):
            export_base.strict_inside_work(work / 'recovered-build', work, forbidden_roots=[inp])
        with self.assertRaises(export_base.ExportError):
            export_base.strict_inside_work(inp / 'sub', work, forbidden_roots=[inp])
        # Strict sibling inside work is allowed.
        ok = export_base.strict_inside_work(work / 'web-site', work, forbidden_roots=[inp])
        self.assertEqual(ok, (work / 'web-site').resolve())

    def test_stage_into_temp_and_swap_preserves_existing_on_error(self):
        out = self.tmp / 'site'
        out.mkdir()
        (out / 'keep.txt').write_text('old', encoding='utf-8')

        def boom(tmp_dir):
            (tmp_dir / 'partial.txt').write_text('new', encoding='utf-8')
            raise RuntimeError('fail mid-stage')

        with self.assertRaises(RuntimeError):
            export_base.stage_into_temp_and_swap(out, boom)
        self.assertEqual((out / 'keep.txt').read_text(encoding='utf-8'), 'old')
        self.assertFalse((out / 'partial.txt').exists())

        export_base.stage_into_temp_and_swap(out, lambda d: (d / 'fresh.txt').write_text('ok', encoding='utf-8'))
        self.assertEqual((out / 'fresh.txt').read_text(encoding='utf-8'), 'ok')
        self.assertFalse((out / 'keep.txt').exists())

    def test_export_web_base_verifies_provenance_and_sfo(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk()
        out_base = self.tmp / 'out' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1', '6000.0.51f1'),
            out_base, texture_pack_rel='texture-pack-f8/manifest.bin', version='v1',
            require_current_radical=False,
        )
        self.assertEqual(manifest['title_id'], 'TEST00001')
        self.assertEqual(manifest['layout'], 'app0')
        self.assertEqual(manifest['provenance']['recover_provenance_sha256'], 'c' * 64)
        cfg = (out_base / 'radical-game.txt').read_text(encoding='utf-8')
        self.assertIn('data app0:/data', cfg)
        self.assertIn('schemas app0:/typetrees', cfg)
        self.assertIn('texture_pack app0:/texture-pack-f8/manifest.bin', cfg)
        self.assertTrue((out_base / 'base-manifest.json').is_file())
        for entry in manifest['files']:
            p = out_base / entry['path']
            self.assertEqual(p.stat().st_size, entry['size'])
            self.assertEqual(_sha(p.read_bytes()), entry['sha256'])

        # Tamper VPK bytes -> refused
        vpk_path.write_bytes(vpk_path.read_bytes() + b'X')
        with self.assertRaises(export_base.ExportError):
            export_base.export_web_base(
                pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',),
                self.tmp / 'out2', require_current_radical=False,
            )

    def test_export_web_base_rejects_mismatched_sfo_title_id(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(
            title_id='TEST00001', sfo_title_id='OTHR99999'
        )
        with self.assertRaises(export_base.ExportError) as ctx:
            export_base.export_web_base(
                pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',),
                self.tmp / 'out-sfo', require_current_radical=False,
            )
        self.assertIn('TITLE_ID', str(ctx.exception))

    def test_export_web_base_dn2cpp_zero_unity(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(backend='dn2cpp')
        out_base = self.tmp / 'out-dn2cpp' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1', '6000.0.51f1'),
            out_base, texture_pack_rel='texture-pack-f8/manifest.bin', version='v-dn2cpp',
            require_current_radical=False,
        )
        self.assertEqual(manifest['aot_backend'], 'dn2cpp')
        self.assertEqual(manifest['provenance']['aot_backend'], 'dn2cpp')
        paths = [entry['path'] for entry in manifest['files']]
        self.assertIn('eboot.bin', paths)
        self.assertIn('param.sfo', paths)
        self.assertFalse(any(p.startswith('il2cpp_data/') for p in paths))
        self.assertFalse((out_base / 'il2cpp_data').exists())

    def test_export_web_base_replaces_existing_dir_without_stale_il2cpp_data(self):
        pack_dir, _loaded, il2cpp_vpk, schemas_dir = self._make_synthetic_pack_and_vpk(backend='il2cpp')
        out_base = self.tmp / 'out-shared' / 'base'
        export_base.export_web_base(
            pack_dir, il2cpp_vpk, 'Build 1', schemas_dir, ('6000.0.60f1',),
            out_base, version='v-il2cpp', require_current_radical=False,
        )
        self.assertTrue((out_base / 'il2cpp_data' / 'Metadata' / 'global-metadata.dat').is_file())

        pack_dir, _loaded, dn2cpp_vpk, schemas_dir = self._make_synthetic_pack_and_vpk(backend='dn2cpp')
        manifest = export_base.export_web_base(
            pack_dir, dn2cpp_vpk, 'Build 1', schemas_dir, ('6000.0.60f1',),
            out_base, version='v-dn2cpp', require_current_radical=False,
        )
        self.assertEqual(manifest['aot_backend'], 'dn2cpp')
        self.assertFalse((out_base / 'il2cpp_data').exists())
        self.assertEqual((out_base / 'version.txt').read_text(encoding='utf-8').strip(), 'v-dn2cpp')

    def test_export_web_base_dn2cpp_rejects_il2cpp_data_and_backend_mismatch(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(
            backend='dn2cpp', include_il2cpp_data=True
        )
        with self.assertRaises(export_base.ExportError) as ctx:
            export_base.export_web_base(
                pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',),
                self.tmp / 'out-bad-dn2cpp', require_current_radical=False,
            )
        self.assertIn('il2cpp_data', str(ctx.exception))

        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(
            backend='dn2cpp', vpk_backend_override='il2cpp'
        )
        with self.assertRaises(export_base.ExportError) as ctx:
            export_base.export_web_base(
                pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',),
                self.tmp / 'out-mismatch', require_current_radical=False,
            )
        self.assertIn('backend mismatch', str(ctx.exception))

    def test_make_packaged_game_txt_rejects_unsafe_texture_pack_rel(self):
        _pack_dir, loaded, _vpk_path, _schemas_dir = self._make_synthetic_pack_and_vpk()
        for bad in ('../escape', '/abs/path', 'a\\b', 'a//b', ''):
            if bad == '':
                continue
            with self.assertRaises(export_base.ExportError):
                export_base.make_packaged_game_txt(loaded, layout='app0', texture_pack_rel=bad)

    def test_livearea_helpers(self):
        img = Image.new('RGBA', (64, 32), (200, 40, 40, 255))
        idx = livearea.indexed_png(img)
        self.assertEqual(idx.mode, 'P')
        raw = livearea.encode_png(idx)
        self.assertTrue(raw.startswith(b'\x89PNG\r\n\x1a\n'))

        trans = Image.new('RGBA', (64, 32), (0, 0, 0, 0))
        trans.paste(Image.new('RGBA', (20, 10), (255, 255, 255, 255)), (10, 10))
        t_idx = livearea.indexed_transparent_png(trans)
        self.assertEqual(t_idx.mode, 'P')
        self.assertIn('transparency', t_idx.info)

    def test_zip_stream_js_validation_and_limits(self):
        node = shutil.which('node')
        if not node:
            self.skipTest('node not available')
        out_zip = self.tmp / 'out.vpk'
        script = f"""
import fs from 'node:fs';
const {{ ZipStreamWriter, validateEntryName }} = await import({json.dumps((REPO / 'tools' / 'web-builder' / 'zip_stream.js').as_uri())});

// 1. Filename validation: reject >65535 bytes, backslashes, NUL, '..', leading slash, colons
for (const bad of ['', 'a\\\\b', 'a\\0b', '/abs', 'a/../b', 'a/./b', 'a//b', 'ux0:foo', 'a'.repeat(65536)]) {{
  let threw = false;
  try {{ validateEntryName(bad); }} catch {{ threw = true; }}
  if (!threw) throw new Error('expected rejection for ' + bad.slice(0, 32));
}}
// Exactly 65535 bytes is valid.
validateEntryName('a'.repeat(65535));

// 2. Oversized Blob must fail BEFORE reading/hashing its bytes.
let readAttempted = false;
const fakeBigBlob = {{
  size: 0xffffffff,
  slice() {{ readAttempted = true; throw new Error('should not slice oversized blob'); }},
}};
const dummyWriter = new ZipStreamWriter({{ async write() {{}}, async close() {{}} }});
let bigThrew = false;
try {{ await dummyWriter.addBlob('huge.bin', fakeBigBlob); }} catch {{ bigThrew = true; }}
if (!bigThrew || readAttempted) throw new Error('oversized blob was not rejected before hashing');

// 3. Exactly 65535 entries must be allowed to finish() cleanly (count check separated from byte limit).
const exactWriter = new ZipStreamWriter({{ async write() {{}}, async close() {{}} }});
const nameBytes = new TextEncoder().encode('x');
for (let i = 0; i < 65535; i++) {{
  exactWriter.entries.push({{ nameBytes, flags: 0, crc: 0, size: 0, offset: i * 31 }});
}}
exactWriter.offset = 65535 * 31;
// Adding a 65536th entry must fail:
let overflowThrew = false;
try {{ await exactWriter.addBytes('overflow', new Uint8Array(0)); }} catch {{ overflowThrew = true; }}
if (!overflowThrew) throw new Error('65536th entry should be rejected');
// Finishing at exactly 65535 entries must succeed:
await exactWriter.finish();

// 4. Normal archive round-trip.
const chunks = [];
const writable = {{
  async write(data) {{ chunks.push(Buffer.from(data)); }},
  async close() {{ fs.writeFileSync({json.dumps(str(out_zip))}, Buffer.concat(chunks)); }},
}};
const zip = new ZipStreamWriter(writable);
await zip.addBytes('eboot.bin', new Uint8Array([1, 2, 3, 4]));
await zip.addBlob('data/resources.resource', new Blob([new Uint8Array([9, 8, 7])]));
const total = await zip.finish();
if (total !== fs.statSync({json.dumps(str(out_zip))}).size) throw new Error('size mismatch');
"""
        r = subprocess.run([node, '--input-type=module', '-e', script], capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, r.stderr)
        with zipfile.ZipFile(out_zip, 'r') as zf:
            self.assertIsNone(zf.testzip())
            self.assertEqual(zf.namelist(), ['eboot.bin', 'data/resources.resource'])
            self.assertEqual(zf.read('eboot.bin'), b'\x01\x02\x03\x04')
            self.assertEqual(zf.read('data/resources.resource'), b'\x09\x08\x07')


if __name__ == '__main__':
    unittest.main()
