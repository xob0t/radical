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
import zlib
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
                                     backend='il2cpp', include_il2cpp_data=None, vpk_backend_override=None,
                                     cg=False, cg_in_vpk=True, vita_env=None, shader_cache=None):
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
        if cg:
            (pack_dir / 'cg').mkdir(exist_ok=True)
            (pack_dir / 'cg' / 'cg-programs.txt').write_text(
                'radical-cg-programs 1\nprogram\tGame/A\t0\t-\ta.vert.cg\ta.frag.cg\n', encoding='utf-8')
            (pack_dir / 'cg' / 'a.vert.cg').write_bytes(b'void main() {}\n')
            (pack_dir / 'cg' / 'a.frag.cg').write_bytes(b'float4 main() : COLOR { return 1; }\n')
            gp['vita']['cg_programs'] = 'cg/cg-programs.txt'
        if vita_env is not None:
            gp['vita']['env'] = vita_env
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
            'cg_programs': pack_mod.cg_programs_digest(loaded.vita.cg_programs) if cg else None,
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
            if cg and cg_in_vpk:
                for n in ('cg-programs.txt', 'a.vert.cg', 'a.frag.cg'):
                    zf.writestr(f'cg/{n}', (pack_dir / 'cg' / n).read_bytes())
            for name, data in (shader_cache or {}).items():
                zf.writestr(name, data)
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

    def test_make_param_sfo_roundtrip_layout_and_validation(self):
        def decode_sfo(blob):
            magic, ver, key_off, data_off, count = struct.unpack_from('<4sIIII', blob, 0)
            self.assertEqual((magic, ver, count), (b'\x00PSF', 0x00000101, 19))
            self.assertEqual(key_off, 20 + 19 * 16)
            self.assertEqual(data_off % 4, 0)
            out = {}
            order = []
            for i in range(count):
                k_rel, fmt, used, maxl, d_rel = struct.unpack_from('<HHIII', blob, 20 + i * 16)
                k_end = blob.index(b'\x00', key_off + k_rel)
                key = blob[key_off + k_rel:k_end].decode('ascii')
                order.append(key)
                self.assertEqual(d_rel % 4, 0)
                self.assertEqual(maxl % 4, 0)
                raw = blob[data_off + d_rel:data_off + d_rel + used]
                val = struct.unpack('<I', raw)[0] if fmt == 0x0404 else raw.rstrip(b'\x00').decode('utf-8')
                out[key] = (fmt, used, maxl, val)
            self.assertEqual(order, sorted(order))
            return out

        sfo = export_base.make_param_sfo('Synthetic Game', 'TEST00001')
        self.assertEqual(len(sfo), 912)
        self.assertEqual(export_base.read_sfo_title_id(sfo), 'TEST00001')
        entries = decode_sfo(sfo)
        self.assertEqual(entries['TITLE'], (0x0204, 15, 128, 'Synthetic Game'))
        self.assertEqual(entries['STITLE'], (0x0204, 15, 52, 'Synthetic Game'))
        self.assertEqual(entries['TITLE_ID'], (0x0204, 10, 12, 'TEST00001'))
        self.assertEqual(entries['APP_VER'], (0x0204, 6, 8, '01.00'))
        self.assertEqual(entries['CATEGORY'], (0x0204, 3, 4, 'gd'))
        self.assertEqual(entries['ATTRIBUTE'], (0x0404, 4, 4, 0x8000))
        self.assertEqual(entries['ATTRIBUTE2'], (0x0404, 4, 4, 12))
        self.assertEqual(entries['ATTRIBUTE_MINOR'], (0x0404, 4, 4, 0x10))

        # Explicit short_title uses 4-byte-aligned max_len (matching vita-mksfoex -s STITLE=...)
        # and extended_memory=False sets ATTRIBUTE2=0.
        long_title = 'A Very Long Title Exceeding Fifty-One Bytes Easily Here!'
        sfo2 = export_base.make_param_sfo(long_title, 'TEST00002', short_title='Short Name', extended_memory=False)
        self.assertEqual(len(sfo2), 872)  # 912 - (52 - 12)
        self.assertEqual(export_base.read_sfo_title_id(sfo2), 'TEST00002')
        entries2 = decode_sfo(sfo2)
        self.assertEqual(entries2['TITLE'], (0x0204, len(long_title) + 1, 128, long_title))
        self.assertEqual(entries2['STITLE'], (0x0204, 11, 12, 'Short Name'))
        self.assertEqual(entries2['ATTRIBUTE2'], (0x0404, 4, 4, 0))

        # Validation failures
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game', 'BAD')
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('A' * 52, 'TEST00001')  # exceeds STITLE without short_title
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game', 'TEST00001', short_title='B' * 52)
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game', 'TEST00001', short_title=123)
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game\x00Bad', 'TEST00001')
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game', 'TEST00001', attribute=True)
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game', 'TEST00001', extended_memory='false')
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game', 'TEST00001', extended_memory=0)
        with self.assertRaises(export_base.ExportError):
            export_base.make_param_sfo('Game', 'TEST00001', app_ver='12345678')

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

    def test_export_web_base_carries_cg_programs(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(cg=True)
        out_base = self.tmp / 'out-cg' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), out_base, require_current_radical=False,
        )
        cfg = (out_base / 'radical-game.txt').read_text(encoding='utf-8')
        self.assertIn('cg_programs app0:/cg/cg-programs.txt\n', cfg)
        paths = sorted(e['path'] for e in manifest['files'] if e['path'].startswith('cg/'))
        self.assertEqual(paths, ['cg/a.frag.cg', 'cg/a.vert.cg', 'cg/cg-programs.txt'])
        self.assertEqual((out_base / 'cg' / 'a.vert.cg').read_bytes(), b'void main() {}\n')

    def test_export_web_base_keeps_first_launch_shaders(self):
        pack_dir, _, vpk, schemas = self._make_synthetic_pack_and_vpk(
            backend='dn2cpp', shader_cache={'cg-jobs.bin': b'RCGJ'})
        base = self.tmp / 'first-launch' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk, 'Build 1', schemas, ('6000.0.60f1',), base, require_current_radical=False)
        self.assertIn({'path': 'cg-jobs.bin', 'size': 4, 'sha256': _sha(b'RCGJ')}, manifest['files'])
        self.assertEqual((base / 'cg-jobs.bin').read_bytes(), b'RCGJ')
        self.assertNotIn('shader_cache ', (base / 'radical-game.txt').read_text(encoding='utf-8'))

    def test_export_web_base_carries_shader_cache(self):
        """The VPK's pre-compiled GXP cache goes into the base and its radical-game.txt, as the vpk stage names it."""
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(
            backend='dn2cpp', shader_cache={'shader-cache.bin': b'GXPCACHE'})
        out_base = self.tmp / 'out-sc' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), out_base, require_current_radical=False,
        )
        cfg = (out_base / 'radical-game.txt').read_text(encoding='utf-8')
        self.assertIn('shader_cache app0:/shader-cache.bin\n', cfg)
        self.assertIn({'path': 'shader-cache.bin', 'size': 8, 'sha256': _sha(b'GXPCACHE')}, manifest['files'])
        self.assertEqual((out_base / 'shader-cache.bin').read_bytes(), b'GXPCACHE')

        # The folder form (shader-cache/<key>.gxp) is carried file by file and named as the folder.
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(
            backend='dn2cpp', shader_cache={'shader-cache/00ff.gxp': b'GXP'})
        out_base = self.tmp / 'out-scd' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), out_base, require_current_radical=False,
        )
        cfg = (out_base / 'radical-game.txt').read_text(encoding='utf-8')
        self.assertIn('shader_cache app0:/shader-cache\n', cfg)
        self.assertIn('shader-cache/00ff.gxp', [e['path'] for e in manifest['files']])

        # Without one, no line and no file.
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(backend='dn2cpp')
        out_base = self.tmp / 'out-nosc' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), out_base, require_current_radical=False,
        )
        self.assertNotIn('shader_cache', (out_base / 'radical-game.txt').read_text(encoding='utf-8'))
        self.assertFalse(any(e['path'].startswith('shader-cache') for e in manifest['files']))
        with self.assertRaises(export_base.ExportError):
            export_base.make_packaged_game_txt(_loaded, shader_cache='../x.bin')

    def test_export_web_base_carries_vita_env_sorted(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(
            backend='dn2cpp',
            vita_env={
                'Z_GAME_FLAG': '1',
                'RADICAL_VITA_GXM_PREWARM_LPDDR_MIB': '16',
            },
        )
        out_base = self.tmp / 'out-env' / 'base'
        export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), out_base, require_current_radical=False,
        )
        cfg = (out_base / 'radical-game.txt').read_text(encoding='utf-8')
        env_lines = [line for line in cfg.splitlines() if line.startswith('env ')]
        self.assertEqual(env_lines, [
            'env RADICAL_VITA_GXM_PREWARM_LPDDR_MIB=16',
            'env Z_GAME_FLAG=1',
        ])

    def test_export_web_base_refuses_vpk_without_cg(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(cg=True, cg_in_vpk=False)
        with self.assertRaises(export_base.ExportError) as ctx:
            export_base.export_web_base(
                pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), self.tmp / 'out-nocg',
                require_current_radical=False,
            )
        self.assertIn('cg/cg-programs.txt', str(ctx.exception))

    def test_export_web_base_refuses_stale_cg(self):
        """A .cg file edited after the package stage: the package's fingerprint and the VPK's cg/ are stale."""
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(cg=True)
        (pack_dir / 'cg' / 'a.frag.cg').write_bytes(b'float4 main() : COLOR { return 0.5; }\n')
        with self.assertRaises(export_base.ExportError) as ctx:
            export_base.export_web_base(
                pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), self.tmp / 'out-stale',
                require_current_radical=False,
            )
        self.assertIn('other Cg programs', str(ctx.exception))

    def test_export_web_base_refuses_vpk_with_other_cg(self):
        """The package's fingerprint is current, but the VPK's cg/ is another (a VPK not built from that package)."""
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk(cg=True)
        rec_path = vpk_path.parent / 'provenance.json'
        with zipfile.ZipFile(vpk_path, 'a') as zf:
            zf.writestr('cg/extra.cg', b'float4 main() : COLOR { return 0; }\n')
        rec = json.loads(rec_path.read_text(encoding='utf-8'))
        rec['outputs']['radical_vita_game.vpk'] = _sha(vpk_path.read_bytes())
        rec_path.write_text(json.dumps(rec), encoding='utf-8')
        with self.assertRaises(export_base.ExportError) as ctx:
            export_base.export_web_base(
                pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',), self.tmp / 'out-other',
                require_current_radical=False,
            )
        self.assertIn("cg/ is not the pack's Cg programs", str(ctx.exception))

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
        # 1-color solid icon0 (128x128) MUST still encode as 8-bit indexed (bd=8, ct=3, no tRNS).
        solid_icon = Image.new('RGBA', (128, 128), (200, 40, 40, 255))
        idx = livearea.indexed_png(solid_icon)
        self.assertEqual(idx.mode, 'P')
        raw = livearea.encode_png(idx)
        self.assertTrue(raw.startswith(b'\x89PNG\r\n\x1a\n'))
        info = livearea.inspect_png(raw)
        self.assertEqual(
            (info['width'], info['height'], info['bit_depth'], info['color_type'], info['has_trns']),
            (128, 128, 8, 3, False),
        )

        # 2-color transparent startup (280x158) MUST still encode as 8-bit indexed with tRNS.
        trans = Image.new('RGBA', (280, 158), (0, 0, 0, 0))
        trans.paste(Image.new('RGBA', (40, 20), (255, 255, 255, 255)), (10, 10))
        t_idx = livearea.indexed_transparent_png(trans)
        self.assertEqual(t_idx.mode, 'P')
        self.assertIn('transparency', t_idx.info)
        t_raw = livearea.encode_png(t_idx)
        t_info = livearea.inspect_png(t_raw)
        self.assertEqual(
            (t_info['width'], t_info['height'], t_info['bit_depth'], t_info['color_type'], t_info['has_trns']),
            (280, 158, 8, 3, True),
        )
        # Round-trip pixel accuracy for sparse palette transparent startup image.
        reloaded = Image.open(io.BytesIO(t_raw)).convert('RGBA')
        self.assertEqual(reloaded.tobytes(), trans.tobytes())

    def _make_valid_livearea_blobs(self):
        icon = livearea.encode_png(livearea.indexed_png(Image.new('RGB', (128, 128), (10, 20, 30))))
        pic = livearea.encode_png(livearea.indexed_png(Image.new('RGB', (960, 544), (40, 50, 60))))
        bg = livearea.encode_png(livearea.indexed_png(Image.new('RGB', (840, 500), (70, 80, 90))))
        gate_img = Image.new('RGBA', (280, 158), (0, 0, 0, 0))
        gate_img.paste((255, 255, 255, 255), (20, 20, 100, 80))
        startup = livearea.encode_png(livearea.indexed_transparent_png(gate_img))
        return {
            'sce_sys/icon0.png': icon,
            'sce_sys/pic0.png': pic,
            'sce_sys/livearea/contents/bg0.png': bg,
            'sce_sys/livearea/contents/startup.png': startup,
            'sce_sys/livearea/contents/template.xml': livearea.TEMPLATE_XML.encode('utf-8'),
        }

    def test_inspect_png_rejects_corrupt_inputs(self):
        valid = livearea.encode_png(livearea.indexed_png(Image.new('RGB', (16, 16), (1, 2, 3))))
        with self.assertRaises(ValueError):
            livearea.inspect_png(b'not a png')
        with self.assertRaises(ValueError):
            livearea.inspect_png(valid[:20])
        with self.assertRaises(ValueError):
            livearea.inspect_png(valid + b'\x00')
        # Flip a byte in IHDR payload to trigger CRC mismatch.
        bad_crc = bytearray(valid)
        bad_crc[20] ^= 0xFF
        with self.assertRaisesRegex(ValueError, 'CRC'):
            livearea.inspect_png(bytes(bad_crc))

        def make_chunk(ctype: bytes, payload: bytes) -> bytes:
            import struct, zlib
            return struct.pack('>I4s', len(payload), ctype) + payload + struct.pack('>I', zlib.crc32(ctype + payload) & 0xFFFFFFFF)

        import struct, zlib
        ihdr = make_chunk(b'IHDR', struct.pack('>IIBBBBB', 128, 128, 8, 3, 0, 0, 0))
        iend = make_chunk(b'IEND', b'')
        valid_idat = make_chunk(b'IDAT', zlib.compress(b'\x00' * (128 * 129)))

        # Empty PLTE + empty IDAT (CRC-valid) must be rejected.
        empty_plte = livearea.PNG_SIGNATURE + ihdr + make_chunk(b'PLTE', b'') + make_chunk(b'IDAT', b'') + iend
        with self.assertRaisesRegex(ValueError, 'PLTE'):
            livearea.inspect_png(empty_plte)

        # Valid PLTE + empty IDAT must be rejected.
        empty_idat = livearea.PNG_SIGNATURE + ihdr + make_chunk(b'PLTE', b'\x00\x00\x00') + make_chunk(b'IDAT', b'') + iend
        with self.assertRaisesRegex(ValueError, 'IDAT'):
            livearea.inspect_png(empty_idat)

        # PLTE after IDAT must be rejected.
        late_plte = livearea.PNG_SIGNATURE + ihdr + valid_idat + make_chunk(b'PLTE', b'\x00\x00\x00') + iend
        with self.assertRaisesRegex(ValueError, 'after IDAT'):
            livearea.inspect_png(late_plte)

        # Invalid scanline filter byte (>4) must be rejected.
        bad_filter = livearea.PNG_SIGNATURE + ihdr + make_chunk(b'PLTE', b'\x00\x00\x00') + make_chunk(
            b'IDAT', zlib.compress(b'\x09' + b'\x00' * (128 * 129 - 1))
        ) + iend
        with self.assertRaisesRegex(ValueError, 'filter'):
            livearea.inspect_png(bad_filter)

        # Duplicate ZIP entries in pack_vpk_livearea must be rejected cleanly.
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            dup_vpk = td / 'dup.vpk'
            with zipfile.ZipFile(dup_vpk, 'w') as zf:
                zf.writestr('eboot.bin', b'first')
                zf.writestr('eboot.bin', b'second')
            la_dir = td / 'la'
            la_dir.mkdir()
            (la_dir / 'icon0.png').write_bytes(self._make_valid_livearea_blobs()['sce_sys/icon0.png'])
            with self.assertRaisesRegex(ValueError, 'duplicate'):
                livearea.pack_vpk_livearea(dup_vpk, la_dir)

    def test_validate_livearea_constraints(self):
        blobs = self._make_valid_livearea_blobs()
        self.assertEqual(livearea.validate_livearea(blobs), sorted(blobs.keys()))
        # Minimal valid LiveArea (icon0.png only).
        self.assertEqual(
            livearea.validate_livearea({'sce_sys/icon0.png': blobs['sce_sys/icon0.png']}),
            ['sce_sys/icon0.png'],
        )

        # Non-palettised PNGs rejected across every LiveArea slot (RGB color_type=2, RGBA color_type=6, L color_type=0).
        for slot, mode, size in (
            ('sce_sys/icon0.png', 'RGB', (128, 128)),
            ('sce_sys/icon0.png', 'L', (128, 128)),
            ('sce_sys/pic0.png', 'RGBA', (960, 544)),
            ('sce_sys/livearea/contents/bg0.png', 'RGB', (840, 500)),
            ('sce_sys/livearea/contents/startup.png', 'RGBA', (280, 158)),
        ):
            buf = io.BytesIO()
            Image.new(mode, size, 128 if mode == 'L' else ((1, 2, 3) if mode == 'RGB' else (1, 2, 3, 255))).save(
                buf, format='PNG'
            )
            bad = dict(blobs)
            bad[slot] = buf.getvalue()
            with self.subTest(non_indexed=slot, mode=mode), self.assertRaisesRegex(ValueError, 'color_type'):
                livearea.validate_livearea(bad)

        # tRNS transparency on opaque slots (icon0, bg0, pic0) rejected.
        for slot, size in (
            ('sce_sys/icon0.png', (128, 128)),
            ('sce_sys/livearea/contents/bg0.png', (840, 500)),
            ('sce_sys/pic0.png', (960, 544)),
        ):
            t_img = Image.new('RGBA', size, (0, 0, 0, 0))
            t_img.paste((255, 0, 0, 255), (0, 0, 64, 64))
            bad = dict(blobs)
            bad[slot] = livearea.encode_png(livearea.indexed_transparent_png(t_img))
            with self.subTest(trns_slot=slot), self.assertRaisesRegex(ValueError, 'tRNS'):
                livearea.validate_livearea(bad)

        # Wrong dimensions rejected for every LiveArea slot (icon0, pic0, bg0, startup).
        for slot, wrong_size, want_label in (
            ('sce_sys/icon0.png', (64, 64), '128x128'),
            ('sce_sys/pic0.png', (800, 450), '960x544'),
            ('sce_sys/livearea/contents/bg0.png', (800, 480), '840x500'),
            ('sce_sys/livearea/contents/startup.png', (100, 100), '280x158'),
        ):
            bad = dict(blobs)
            bad[slot] = livearea.encode_png(livearea.indexed_png(Image.new('RGB', wrong_size, (1, 2, 3))))
            with self.subTest(wrong_size_slot=slot), self.assertRaisesRegex(ValueError, want_label):
                livearea.validate_livearea(bad)

        # bit_depth != 8 rejected (1-bit and 4-bit indexed PNGs).
        for colors in (2, 16):
            buf = io.BytesIO()
            im = Image.new('RGB', (128, 128), (10, 20, 30))
            for i in range(colors):
                im.putpixel((i, 0), (i * 15, (i * 31) % 256, (i * 47) % 256))
            low_bd = im.quantize(colors, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
            low_bd.save(buf, format='PNG', optimize=True)
            self.assertNotEqual(livearea.inspect_png(buf.getvalue())['bit_depth'], 8)
            bad = dict(blobs)
            bad['sce_sys/icon0.png'] = buf.getvalue()
            with self.subTest(colors=colors), self.assertRaisesRegex(ValueError, 'bit_depth'):
                livearea.validate_livearea(bad)

        # Interlaced indexed PNG rejected (construct a valid Adam7 128x128 8-bit indexed PNG).
        def _chunk(ctype, payload):
            return struct.pack('>I4s', len(payload), ctype) + payload + struct.pack('>I', zlib.crc32(ctype + payload) & 0xFFFFFFFF)

        adam7_passes = livearea._png_expected_scanlines(128, 128, 8, 3, 1)
        adam7_raw = b''.join(b'\x00' * (rows * (1 + row_bytes)) for rows, row_bytes in adam7_passes)
        interlaced_png = (
            livearea.PNG_SIGNATURE
            + _chunk(b'IHDR', struct.pack('>IIBBBBB', 128, 128, 8, 3, 0, 0, 1))
            + _chunk(b'PLTE', b'\x00' * 768)
            + _chunk(b'IDAT', zlib.compress(adam7_raw))
            + _chunk(b'IEND', b'')
        )
        self.assertEqual(livearea.inspect_png(interlaced_png)['interlace'], 1)
        bad = dict(blobs)
        bad['sce_sys/icon0.png'] = interlaced_png
        with self.assertRaisesRegex(ValueError, 'interlaced'):
            livearea.validate_livearea(bad)

        # Missing template.xml target, missing template.xml with contents, and empty <livearea/> rejected.
        bad = dict(blobs)
        del bad['sce_sys/livearea/contents/startup.png']
        with self.assertRaisesRegex(ValueError, 'missing file'):
            livearea.validate_livearea(bad)

        bad = dict(blobs)
        del bad['sce_sys/livearea/contents/template.xml']
        with self.assertRaisesRegex(ValueError, 'template.xml'):
            livearea.validate_livearea(bad)

        bad = dict(blobs)
        bad['sce_sys/livearea/contents/template.xml'] = b'<?xml version="1.0" encoding="utf-8"?><livearea style="a1"/>'
        with self.assertRaisesRegex(ValueError, 'livearea-background'):
            livearea.validate_livearea(bad)

        # Misplaced <startup-image>, <livearea-background>, or <gate> under <frame> rejected.
        for label, xml_text, err_pat in (
            (
                'startup-image under frame without gate',
                '<livearea style="a1"><livearea-background><image>bg0.png</image></livearea-background>'
                '<frame id="frame1"><startup-image>startup.png</startup-image></frame></livearea>',
                'direct child of <gate>',
            ),
            (
                'livearea-background nested under frame',
                '<livearea style="a1"><frame id="frame1"><livearea-background><image>bg0.png</image>'
                '</livearea-background></frame><gate><startup-image>startup.png</startup-image></gate></livearea>',
                'direct child of <livearea>',
            ),
            (
                'gate nested under frame',
                '<livearea style="a1"><livearea-background><image>bg0.png</image></livearea-background>'
                '<frame id="frame1"><gate><startup-image>startup.png</startup-image></gate></frame></livearea>',
                'direct child of <livearea>',
            ),
        ):
            bad = dict(blobs)
            bad['sce_sys/livearea/contents/template.xml'] = (
                f'<?xml version="1.0" encoding="utf-8"?>{xml_text}'.encode('utf-8')
            )
            with self.subTest(misplaced_template=label), self.assertRaisesRegex(ValueError, err_pat):
                livearea.validate_livearea(bad)

        # Traversal / non-sce_sys / unexpected paths rejected.
        for bad_path in ('../evil.png', '/sce_sys/icon0.png', 'eboot.bin', 'sce_sys/param.sfo',
                         'sce_sys/livearea/contents/extra.png'):
            bad = dict(blobs)
            bad[bad_path] = blobs['sce_sys/icon0.png']
            with self.subTest(bad_path=bad_path), self.assertRaises(ValueError):
                livearea.validate_livearea(bad)

    def test_collect_livearea_dir_layouts_and_refusals(self):
        blobs = self._make_valid_livearea_blobs()

        # Flat layout.
        flat_dir = self.tmp / 'la-flat'
        flat_dir.mkdir()
        (flat_dir / 'icon0.png').write_bytes(blobs['sce_sys/icon0.png'])
        (flat_dir / 'pic0.png').write_bytes(blobs['sce_sys/pic0.png'])
        (flat_dir / 'bg0.png').write_bytes(blobs['sce_sys/livearea/contents/bg0.png'])
        (flat_dir / 'startup.png').write_bytes(blobs['sce_sys/livearea/contents/startup.png'])
        (flat_dir / 'template.xml').write_bytes(blobs['sce_sys/livearea/contents/template.xml'])
        self.assertEqual(livearea.collect_livearea_dir(flat_dir), blobs)

        # Structured sce_sys/... wrapper layout.
        struct_dir = self.tmp / 'la-struct'
        for rel, data in blobs.items():
            dst = struct_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(data)
        self.assertEqual(livearea.collect_livearea_dir(struct_dir), blobs)

        # Structured sce_sys-rooted layout (icon0.png + livearea/contents/...).
        rooted_dir = self.tmp / 'la-rooted'
        for rel, data in blobs.items():
            dst = rooted_dir / rel[len('sce_sys/'):]
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(data)
        self.assertEqual(livearea.collect_livearea_dir(rooted_dir), blobs)

        # Unexpected file refused.
        (flat_dir / 'README.txt').write_text('stray', encoding='utf-8')
        with self.assertRaisesRegex(ValueError, 'unexpected'):
            livearea.collect_livearea_dir(flat_dir)

        # Symlink / Windows junction refused.
        link_dir = self.tmp / 'la-link'
        if sys.platform == 'win32':
            r = subprocess.run(['cmd', '/c', 'mklink', '/J', str(link_dir), str(struct_dir)],
                               capture_output=True, text=True, check=False)
            if r.returncode == 0:
                try:
                    with self.assertRaisesRegex(ValueError, 'symlink|reparse'):
                        livearea.collect_livearea_dir(link_dir)
                finally:
                    link_dir.rmdir()
        else:
            link_dir.symlink_to(struct_dir, target_is_directory=True)
            with self.assertRaisesRegex(ValueError, 'symlink|reparse'):
                livearea.collect_livearea_dir(link_dir)

    def test_pack_vpk_livearea_and_export_web_base_roundtrip(self):
        pack_dir, _loaded, vpk_path, schemas_dir = self._make_synthetic_pack_and_vpk()
        # Add a stored entry + a stale LiveArea file to confirm preservation vs replacement.
        with zipfile.ZipFile(vpk_path, 'a') as zf:
            zi_stored = zipfile.ZipInfo('sce_sys/trophy/NPWR00001_00/TROPHY.TRP', date_time=(2025, 6, 1, 12, 0, 0))
            zi_stored.compress_type = zipfile.ZIP_STORED
            zf.writestr(zi_stored, b'TROPHYDATA', compress_type=zipfile.ZIP_STORED)
            zf.writestr('sce_sys/livearea/contents/stale.png', b'STALE')

        blobs = self._make_valid_livearea_blobs()
        la_dir = self.tmp / 'la-inject'
        la_dir.mkdir()
        (la_dir / 'icon0.png').write_bytes(blobs['sce_sys/icon0.png'])
        (la_dir / 'pic0.png').write_bytes(blobs['sce_sys/pic0.png'])
        (la_dir / 'bg0.png').write_bytes(blobs['sce_sys/livearea/contents/bg0.png'])
        (la_dir / 'startup.png').write_bytes(blobs['sce_sys/livearea/contents/startup.png'])
        (la_dir / 'template.xml').write_bytes(blobs['sce_sys/livearea/contents/template.xml'])

        digests = livearea.pack_vpk_livearea(vpk_path, la_dir)
        self.assertEqual(digests, {k: _sha(v) for k, v in sorted(blobs.items())})

        with zipfile.ZipFile(vpk_path, 'r') as zf:
            names = set(zf.namelist())
            self.assertNotIn('sce_sys/livearea/contents/stale.png', names)
            self.assertEqual(zf.read('eboot.bin'), b'ELF-EBOOT')
            self.assertEqual(zf.read('sce_sys/trophy/NPWR00001_00/TROPHY.TRP'), b'TROPHYDATA')
            trp_info = zf.getinfo('sce_sys/trophy/NPWR00001_00/TROPHY.TRP')
            self.assertEqual(trp_info.compress_type, zipfile.ZIP_STORED)
            self.assertEqual(trp_info.date_time, (2025, 6, 1, 12, 0, 0))
            for rel, expected in blobs.items():
                self.assertEqual(zf.read(rel), expected)
                li = zf.getinfo(rel)
                self.assertEqual(li.date_time, (1980, 1, 1, 0, 0, 0))
                self.assertEqual(li.create_system, 3)
                self.assertEqual(li.external_attr, 0o100644 << 16)
                self.assertEqual(li.compress_type, zipfile.ZIP_DEFLATED)

        # Update vpk/provenance.json (as build.py stage_vpk does right after pack_vpk_livearea) and confirm
        # export_web_base verifies full provenance and emits ZERO LiveArea files into web/base/.
        vpk_rec_path = vpk_path.parent / 'provenance.json'
        vpk_rec = json.loads(vpk_rec_path.read_text(encoding='utf-8'))
        vpk_rec['outputs']['radical_vita_game.vpk'] = _sha(vpk_path.read_bytes())
        vpk_rec['vita_build']['livearea'] = digests
        vpk_rec_path.write_text(json.dumps(vpk_rec), encoding='utf-8')

        out_base = self.tmp / 'out-with-livearea' / 'base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',),
            out_base, version='v-la', require_current_radical=False,
        )
        exported_paths = [entry['path'] for entry in manifest['files']]
        self.assertIn('eboot.bin', exported_paths)
        self.assertIn('param.sfo', exported_paths)
        self.assertFalse(any('icon0' in p or 'pic0' in p or 'livearea' in p or p.endswith('.png') for p in exported_paths))
        self.assertEqual(list(out_base.rglob('*.png')), [])
        self.assertFalse((out_base / 'sce_sys').exists())

    def test_pack_vpk_livearea_icon_only_preserves_existing_livearea_template(self):
        blobs = self._make_valid_livearea_blobs()
        vpk_path = self.tmp / 'with-default-la.vpk'
        with zipfile.ZipFile(vpk_path, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/param.sfo', b'\x00PSF')
            for rel, data in blobs.items():
                zf.writestr(rel, data)

        # Icon-only override replaces icon0.png while preserving existing valid livearea/contents/* and pic0.png.
        alt_icon = livearea.encode_png(livearea.indexed_png(Image.new('RGB', (128, 128), (200, 10, 10))))
        icon_only_dir = self.tmp / 'la-icon-only'
        icon_only_dir.mkdir()
        (icon_only_dir / 'icon0.png').write_bytes(alt_icon)

        digests = livearea.pack_vpk_livearea(vpk_path, icon_only_dir)
        self.assertEqual(digests, {'sce_sys/icon0.png': _sha(alt_icon)})
        with zipfile.ZipFile(vpk_path, 'r') as zf:
            self.assertEqual(zf.read('sce_sys/icon0.png'), alt_icon)
            self.assertEqual(zf.read('sce_sys/pic0.png'), blobs['sce_sys/pic0.png'])
            self.assertEqual(zf.read('sce_sys/livearea/contents/bg0.png'), blobs['sce_sys/livearea/contents/bg0.png'])
            self.assertEqual(zf.read('sce_sys/livearea/contents/startup.png'), blobs['sce_sys/livearea/contents/startup.png'])
            self.assertEqual(zf.read('sce_sys/livearea/contents/template.xml'), blobs['sce_sys/livearea/contents/template.xml'])

        # Icon+pic0 override replaces both while still preserving sce_sys/livearea/contents/*.
        alt_pic0 = livearea.encode_png(livearea.indexed_png(Image.new('RGB', (960, 544), (10, 200, 10))))
        icon_pic0_dir = self.tmp / 'la-icon-pic0'
        icon_pic0_dir.mkdir()
        (icon_pic0_dir / 'icon0.png').write_bytes(alt_icon)
        (icon_pic0_dir / 'pic0.png').write_bytes(alt_pic0)

        digests2 = livearea.pack_vpk_livearea(vpk_path, icon_pic0_dir)
        self.assertEqual(digests2, {'sce_sys/icon0.png': _sha(alt_icon), 'sce_sys/pic0.png': _sha(alt_pic0)})
        with zipfile.ZipFile(vpk_path, 'r') as zf:
            self.assertEqual(zf.read('sce_sys/icon0.png'), alt_icon)
            self.assertEqual(zf.read('sce_sys/pic0.png'), alt_pic0)
            self.assertEqual(zf.read('sce_sys/livearea/contents/template.xml'), blobs['sce_sys/livearea/contents/template.xml'])

        # Orphan livearea files without template.xml in the source VPK are still stripped on icon-only override.
        orphan_vpk = self.tmp / 'orphan-la.vpk'
        with zipfile.ZipFile(orphan_vpk, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/livearea/contents/stale.png', b'STALE')
        livearea.pack_vpk_livearea(orphan_vpk, icon_only_dir)
        with zipfile.ZipFile(orphan_vpk, 'r') as zf:
            self.assertEqual(sorted(zf.namelist()), ['eboot.bin', 'sce_sys/icon0.png'])

        # Malformed template.xml in source VPK is stripped (not preserved) on partial override, while valid pic0.png stays.
        bad_xml_vpk = self.tmp / 'bad-xml-la.vpk'
        with zipfile.ZipFile(bad_xml_vpk, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/pic0.png', blobs['sce_sys/pic0.png'])
            zf.writestr('sce_sys/livearea/contents/bg0.png', blobs['sce_sys/livearea/contents/bg0.png'])
            zf.writestr('sce_sys/livearea/contents/startup.png', blobs['sce_sys/livearea/contents/startup.png'])
            zf.writestr('sce_sys/livearea/contents/template.xml', b'<livearea><broken')
        livearea.pack_vpk_livearea(bad_xml_vpk, icon_only_dir)
        with zipfile.ZipFile(bad_xml_vpk, 'r') as zf:
            self.assertEqual(sorted(zf.namelist()), ['eboot.bin', 'sce_sys/icon0.png', 'sce_sys/pic0.png'])

        # Source VPK whose template.xml references a missing PNG is stripped (not preserved) on partial override.
        missing_png_vpk = self.tmp / 'missing-png-la.vpk'
        with zipfile.ZipFile(missing_png_vpk, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/livearea/contents/bg0.png', blobs['sce_sys/livearea/contents/bg0.png'])
            zf.writestr('sce_sys/livearea/contents/template.xml', blobs['sce_sys/livearea/contents/template.xml'])
        livearea.pack_vpk_livearea(missing_png_vpk, icon_only_dir)
        with zipfile.ZipFile(missing_png_vpk, 'r') as zf:
            self.assertEqual(sorted(zf.namelist()), ['eboot.bin', 'sce_sys/icon0.png'])

        # Invalid pic0.png in source VPK is stripped on partial override while valid sce_sys/livearea/* is preserved.
        bad_pic0_vpk = self.tmp / 'bad-pic0-la.vpk'
        with zipfile.ZipFile(bad_pic0_vpk, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/pic0.png', b'NOT-A-VALID-PNG')
            zf.writestr('sce_sys/livearea/contents/bg0.png', blobs['sce_sys/livearea/contents/bg0.png'])
            zf.writestr('sce_sys/livearea/contents/startup.png', blobs['sce_sys/livearea/contents/startup.png'])
            zf.writestr('sce_sys/livearea/contents/template.xml', blobs['sce_sys/livearea/contents/template.xml'])
        livearea.pack_vpk_livearea(bad_pic0_vpk, icon_only_dir)
        with zipfile.ZipFile(bad_pic0_vpk, 'r') as zf:
            self.assertEqual(sorted(zf.namelist()), [
                'eboot.bin',
                'sce_sys/icon0.png',
                'sce_sys/livearea/contents/bg0.png',
                'sce_sys/livearea/contents/startup.png',
                'sce_sys/livearea/contents/template.xml',
            ])

        # Case-insensitive duplicate LiveArea entries in source VPK (bg0.png + BG0.png) must be rejected cleanly.
        case_dup_vpk = self.tmp / 'case-dup-la.vpk'
        with zipfile.ZipFile(case_dup_vpk, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/livearea/contents/bg0.png', blobs['sce_sys/livearea/contents/bg0.png'])
            zf.writestr('sce_sys/livearea/contents/BG0.png', blobs['sce_sys/livearea/contents/bg0.png'])
            zf.writestr('sce_sys/livearea/contents/startup.png', blobs['sce_sys/livearea/contents/startup.png'])
            zf.writestr('sce_sys/livearea/contents/template.xml', blobs['sce_sys/livearea/contents/template.xml'])
        with self.assertRaisesRegex(ValueError, 'differing only by case'):
            livearea.pack_vpk_livearea(case_dup_vpk, icon_only_dir)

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
