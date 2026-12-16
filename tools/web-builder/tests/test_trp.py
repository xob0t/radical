"""Unit tests for Radical's clean-room MIT PS Vita TRP v2 packager (tools/web-builder/trp.py)
and build.py --vita-trophy / export_base non-leakage integration.
"""

import hashlib
import io
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path
from unittest import mock

from PIL import Image

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'tools' / 'web-builder'))
sys.path.insert(0, str(REPO / 'tools' / 'recovered'))

import build as build_mod  # noqa: E402
import export_base  # noqa: E402
import pack as pack_mod  # noqa: E402
import trp  # noqa: E402
import vita as vita_mod  # noqa: E402


def _png_bytes(size, color=(40, 80, 120, 255)):
    buf = io.BytesIO()
    Image.new('RGBA', size, color).save(buf, format='PNG')
    return buf.getvalue()


def _sha256(data):
    return hashlib.sha256(data).hexdigest()


def _make_sfo(entries):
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


def _large_trophies():
    """Valid 'large' trophy set: 1 Platinum + 11 Gold (990) + 1 Silver (30) = 1020 pts."""
    items = [{'id': 0, 'ttype': 'P', 'hidden': False, 'name': 'Master', 'detail': 'Unlock all trophies.'}]
    for i in range(1, 12):
        items.append({'id': i, 'ttype': 'G', 'hidden': (i == 11), 'name': f'Gold {i}', 'detail': f'Complete stage {i}.'})
    items.append({'id': 12, 'ttype': 'S', 'hidden': False, 'name': 'Silver Star', 'detail': 'Finish bonus stage.'})
    return items


def _small_trophies():
    """Valid 'small' trophy set: 3 Gold (270) + 1 Silver (30) = 300 pts, no platinum."""
    return [
        {'id': 0, 'ttype': 'G', 'hidden': False, 'name': 'Alpha', 'detail': 'First.'},
        {'id': 1, 'ttype': 'G', 'hidden': False, 'name': 'Beta', 'detail': 'Second.'},
        {'id': 2, 'ttype': 'G', 'hidden': True, 'name': 'Gamma', 'detail': 'Third.'},
        {'id': 3, 'ttype': 'S', 'hidden': False, 'name': 'Delta', 'detail': 'Fourth.'},
    ]


class TrpUnitTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='radical-trp-test-'))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_validate_np_comm_id(self):
        self.assertEqual(trp.validate_np_comm_id('DEMO00001_00'), 'DEMO00001_00')
        self.assertEqual(trp.validate_np_comm_id('A1B2C3D4E_99'), 'A1B2C3D4E_99')

        # Retail NPWR* IDs must always be refused to protect retail trophy databases.
        for retail in ('NPWR00001_00', 'NPWR12345_01'):
            with self.assertRaises(trp.TrpError) as ctx:
                trp.validate_np_comm_id(retail)
            self.assertIn('NPWR', str(ctx.exception))

        # Malformed IDs.
        for bad in (
            '',
            'DEMO00001',
            'DEMO00001_0',
            'DEMO00001_000',
            'demo00001_00',
            'DEMO00001-00',
            'DEMO00001_AA',
            'DEMO0000_00',
            None,
            12345,
        ):
            with self.assertRaises(trp.TrpError, msg=f'should reject {bad!r}'):
                trp.validate_np_comm_id(bad)

    def test_pack_unpack_roundtrip_alignment_and_determinism(self):
        entries = [
            ('Z_FILE.BIN', b'hello' * 3),          # 15 bytes -> padded to 16
            ('A_FILE.SFM', b'<xml/>'),             # 6 bytes -> padded to 16
            ('M_FILE.PNG', b'\x89PNG' + b'x' * 32),  # 36 bytes -> padded to 48
        ]
        blob1 = trp.pack_trp(entries)
        blob2 = trp.pack_trp(list(reversed(entries)))
        self.assertEqual(blob1, blob2)  # deterministic ordering

        # Inspect binary header directly.
        magic, version, file_size, count, entry_size, dev_flag, sha1, pad = struct.unpack_from(
            trp.TRP_HEADER_FMT, blob1, 0
        )
        self.assertEqual(magic, 0xDCA24D00)
        self.assertEqual(version, 2)
        self.assertEqual(file_size, len(blob1))
        self.assertEqual(count, 3)
        self.assertEqual(entry_size, 64)
        self.assertEqual(dev_flag, 0)
        self.assertEqual(pad, b'\x00' * 16)
        self.assertEqual(len(sha1), 20)
        self.assertEqual(file_size % 16, 0)

        # Verify every payload offset is 16-byte aligned and sorted by name.
        names_in_table = []
        for i in range(count):
            raw_name, offset, size, flag, epad = struct.unpack_from(trp.TRP_ENTRY_FMT, blob1, 64 + i * 64)
            name = raw_name.split(b'\x00', 1)[0].decode('ascii')
            names_in_table.append(name)
            self.assertEqual(offset % 16, 0, f'{name} offset {offset} not 16-byte aligned')
            self.assertEqual(flag, 0)
            self.assertEqual(epad, b'\x00' * 12)
            self.assertGreaterEqual(offset, 64 + count * 64)
            self.assertLessEqual(offset + size, file_size)
        self.assertEqual(names_in_table, ['A_FILE.SFM', 'M_FILE.PNG', 'Z_FILE.BIN'])

        unpacked = trp.unpack_trp(blob1)
        self.assertEqual(unpacked, dict(entries))

    def test_unpack_rejects_sha1_tamper_and_malformed_headers(self):
        blob = trp.pack_trp([('TROPCONF.SFM', b'<trophyconf/>'), ('ICON0.PNG', b'1234567890')])

        # Flip 1 bit in payload -> SHA-1 mismatch.
        tampered_payload = bytearray(blob)
        tampered_payload[-1] ^= 0x01
        with self.assertRaises(trp.TrpError) as ctx:
            trp.unpack_trp(bytes(tampered_payload))
        self.assertIn('SHA-1', str(ctx.exception))

        # Flip 1 bit in stored SHA-1 -> SHA-1 mismatch.
        tampered_hash = bytearray(blob)
        tampered_hash[trp.TRP_SHA1_OFFSET] ^= 0x80
        with self.assertRaises(trp.TrpError) as ctx:
            trp.unpack_trp(bytes(tampered_hash))
        self.assertIn('SHA-1', str(ctx.exception))

        # Truncated file.
        with self.assertRaises(trp.TrpError):
            trp.unpack_trp(blob[:32])

        # Wrong magic.
        bad_magic = b'BAD!' + blob[4:]
        with self.assertRaises(trp.TrpError):
            trp.unpack_trp(bad_magic)

        # Wrong version (v1 instead of v2).
        bad_ver = bytearray(blob)
        struct.pack_into('>I', bad_ver, 4, 1)
        with self.assertRaises(trp.TrpError):
            trp.unpack_trp(bytes(bad_ver))

        # Unaligned entry offset (re-sign SHA-1 so alignment check specifically triggers).
        unaligned = bytearray(blob)
        # Entry 0 offset is at header(64) + name(32) = 96.
        orig_off = struct.unpack_from('>Q', unaligned, 96)[0]
        struct.pack_into('>Q', unaligned, 96, orig_off + 1)
        unaligned[28:48] = b'\x00' * 20
        unaligned[28:48] = hashlib.sha1(unaligned).digest()
        with self.assertRaises(trp.TrpError) as ctx:
            trp.unpack_trp(bytes(unaligned))
        self.assertIn('aligned', str(ctx.exception))

        # Invalid entry names in pack_trp.
        with self.assertRaises(trp.TrpError):
            trp.pack_trp([('a' * 32, b'x')])  # > 31 chars
        with self.assertRaises(trp.TrpError):
            trp.pack_trp([('DUP.BIN', b'1'), ('DUP.BIN', b'2')])
        with self.assertRaises(trp.TrpError):
            trp.pack_trp([('sub/file.bin', b'1')])

    def test_tropconf_xml_schema_and_point_budgets(self):
        large = _large_trophies()
        raw = trp.build_tropconf_xml('DEMO00001_00', large, policy='large')
        text = raw.decode('utf-8')
        self.assertTrue(text.startswith('<!--Sce-Np-Trophy-Signature: ' + 'x' * 320 + '-->\n'))
        root = ET.fromstring(raw)
        self.assertEqual(root.tag, 'trophyconf')
        self.assertEqual(root.attrib['version'], '1.1')
        self.assertEqual(root.attrib['policy'], 'large')
        self.assertEqual(root.find('npcommid').text, 'DEMO00001_00')
        self.assertEqual(root.find('trophyset-version').text, '01.00')
        self.assertEqual(root.find('parental-level').text, '0')
        nodes = root.findall('trophy')
        self.assertEqual(len(nodes), len(large))
        self.assertEqual(nodes[0].attrib, {'id': '000', 'hidden': 'no', 'ttype': 'P', 'pid': '-1'})
        self.assertEqual(nodes[1].attrib, {'id': '001', 'hidden': 'no', 'ttype': 'G', 'pid': '000'})
        self.assertEqual(nodes[11].attrib, {'id': '011', 'hidden': 'yes', 'ttype': 'G', 'pid': '000'})

        # Small policy without platinum (300 pts -> within 285..315).
        small = _small_trophies()
        small_root = ET.fromstring(trp.build_tropconf_xml('DEMO00001_00', small, policy='small'))
        for node in small_root.findall('trophy'):
            self.assertEqual(node.attrib['pid'], '-1')

        # Budget violations rejected by default, allowed with check_budget=False.
        under_budget = [
            {'id': 0, 'ttype': 'P', 'name': 'P', 'detail': ''},
            {'id': 1, 'ttype': 'B', 'name': 'B', 'detail': ''},
        ]
        with self.assertRaises(trp.TrpError) as ctx:
            trp.build_tropconf_xml('DEMO00001_00', under_budget, policy='large')
        self.assertIn('budget', str(ctx.exception))
        trp.build_tropconf_xml('DEMO00001_00', under_budget, policy='large', check_budget=False)

        # Small policy rejects platinum when check_budget=True.
        small_with_plat = [{'id': 0, 'ttype': 'P'}] + [{'id': i, 'ttype': 'G'} for i in range(1, 4)] + [{'id': 4, 'ttype': 'S'}]
        with self.assertRaises(trp.TrpError):
            trp.build_tropconf_xml('DEMO00001_00', small_with_plat, policy='small')

        # Platinum not at id 0 rejected.
        bad_plat = [{'id': 0, 'ttype': 'G'}, {'id': 1, 'ttype': 'P'}]
        with self.assertRaises(trp.TrpError):
            trp.build_tropconf_xml('DEMO00001_00', bad_plat, check_budget=False)

        # Non-contiguous IDs rejected.
        gap_ids = [{'id': 0, 'ttype': 'B'}, {'id': 2, 'ttype': 'B'}]
        with self.assertRaises(trp.TrpError):
            trp.build_tropconf_xml('DEMO00001_00', gap_ids, check_budget=False)

    def test_trop_xml_escaping_and_vita_limits(self):
        trophies = [
            {'id': 0, 'ttype': 'G', 'name': 'Rock & Roll <1> "A" \'B\'', 'detail': 'Beat boss <1> & survive "phase 2".'},
        ]
        cid = {'comm_id': 'DEMO00001_00'}
        raw = trp.build_trop_xml('Title Line 1\nLine 2\nLine 3', 'A & B < C > D', trophies, **cid)
        text = raw.decode('utf-8')
        self.assertIn('&amp;', text)
        self.assertIn('&lt;', text)
        self.assertIn('&gt;', text)
        self.assertNotIn('&quot;', text)
        self.assertNotIn('&apos;', text)
        root = ET.fromstring(raw)
        self.assertEqual(root.find('title-name').text, 'Title Line 1\nLine 2\nLine 3')
        self.assertEqual(root.find('title-detail').text, 'A & B < C > D')
        t0 = root.find('trophy')
        self.assertEqual(t0.attrib, {'id': '000', 'hidden': 'no', 'ttype': 'G', 'pid': '-1'})
        self.assertEqual(t0.find('name').text, 'Rock & Roll <1> "A" \'B\'')
        self.assertEqual(t0.find('detail').text, 'Beat boss <1> & survive "phase 2".')

        # Title > 3 lines rejected.
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('L1\nL2\nL3\nL4', 'ok', trophies, **cid)

        # Title > 127 UTF-8 bytes rejected (multi-byte UTF-8 counts bytes, not chars).
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('あ' * 43, 'ok', trophies, **cid)  # 129 UTF-8 bytes
        trp.build_trop_xml('あ' * 42, 'ok', trophies, **cid)  # 126 UTF-8 bytes -> ok

        # Trophy name with newline rejected (must be 1 line).
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('Title', 'ok', [{'id': 0, 'ttype': 'G', 'name': 'Line1\nLine2', 'detail': ''}], **cid)

        # Trophy name > 127 bytes rejected.
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('Title', 'ok', [{'id': 0, 'ttype': 'G', 'name': 'A' * 128, 'detail': ''}], **cid)

        # Detail > 1023 bytes rejected.
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('Title', 'D' * 1024, trophies, **cid)
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('Title', 'ok', [{'id': 0, 'ttype': 'G', 'name': 'Ok', 'detail': 'D' * 1024}], **cid)

        # TROP.SFM needs the set's metadata and each trophy's grade now.
        with self.assertRaises(TypeError):
            trp.build_trop_xml('Title', 'ok', trophies)
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('Title', 'ok', [{'id': 0, 'name': 'No grade', 'detail': ''}], **cid)
        with self.assertRaises(trp.TrpError):
            trp.build_trop_xml('Title', 'ok', trophies, comm_id='NPWR00001_00')

    def test_psp2pubcmd_file_verify_accepts_xml_text_escaping(self):
        pubcmd = shutil.which('psp2pubcmd.exe') or shutil.which('psp2pubcmd')
        if not pubcmd:
            self.skipTest('psp2pubcmd.exe is not installed')

        trophies = _small_trophies()
        trophies[0]['name'] = 'Rock & Roll <1> "A" \'B\''
        trophies[0]['detail'] = 'Beat <boss> & survive "phase 2" \'now\'.'
        icon0 = _png_bytes((320, 176))
        icons = [_png_bytes((240, 240)) for _ in trophies]
        localized = {
            '01': {
                'title': 'Localized & <Title> "Q" \'S\'',
                'detail': 'Details <1> & "2" \'3\'',
                'trophies': [
                    {'id': t['id'], 'name': t['name'], 'detail': t['detail']} for t in trophies
                ],
            },
        }
        trp_bytes = trp.build_trp_pack(
            'TEST00001_00',
            'Title & <1> "Q" \'S\'',
            'Detail & <2> "D" \'E\'',
            trophies,
            icon0,
            icons,
            localized=localized,
            policy='small',
        )
        trp_path = self.tmp / 'TROPHY.TRP'
        trp_path.write_bytes(trp_bytes)

        proc = subprocess.run(
            [pubcmd, 'file_verify', '--iformat', 'psp2_trp', str(trp_path)],
            capture_output=True,
            text=True,
            timeout=30,
            check=False,
        )
        combined = (proc.stdout or '') + (proc.stderr or '')
        self.assertIn(proc.returncode, (0, 1), f'unexpected psp2pubcmd exit code {proc.returncode}:\n{combined}')
        self.assertIn('NP Comm ID = TEST00001_00.', combined)
        error_lines = [line.strip() for line in combined.splitlines() if '[Error]' in line]
        if proc.returncode == 1:
            self.assertTrue(error_lines, f'psp2pubcmd failed without [Error] output (rc={proc.returncode}):\n{combined}')
        unexpected_errors = [line for line in error_lines if 'TROPCONF.SFM: Not signed.' not in line]
        self.assertEqual(unexpected_errors, [], f'psp2pubcmd reported unexpected errors:\n{combined}')

    def test_every_sfm_has_signature_head_and_set_metadata(self):
        # Real-console regression: a TROP.SFM opening with `<?xml ...?>` (no signature comment, no platform/npcommid)
        # made the PS Vita's SceNpTrophySetupDialog fail with NP-8435-0 (0x805520F3), even with NoTrpDrm.
        trophies = _large_trophies()
        icon0 = _png_bytes((320, 176))
        icons = [_png_bytes((240, 240)) for _ in trophies]
        localized = {
            lang: {
                'title': title,
                'detail': 'All',
                'trophies': [{'id': t['id'], 'name': f'{prefix}{t["id"]}', 'detail': 'd'} for t in trophies],
            }
            for lang, title, prefix in (('01', 'Game', 'N'), ('08', 'Игра', 'Т'))
        }
        blob = trp.build_trp_pack('DEMO00001_00', 'Game', 'All', trophies, icon0, icons, localized=localized,
                                  trophies_version='01.02', parental_level=3)
        unpacked = trp.unpack_trp(blob)
        conf = ET.fromstring(unpacked['TROPCONF.SFM'])
        conf_attrs = {n.attrib['id']: n.attrib for n in conf.findall('trophy')}
        for name in ('TROPCONF.SFM', 'TROP.SFM', 'TROP_01.SFM', 'TROP_08.SFM'):
            raw = unpacked[name]
            self.assertTrue(raw.startswith(trp.SIGNATURE_PLACEHOLDER.encode('ascii')), name)
            self.assertNotIn(b'<?xml', raw, name)
            root = ET.fromstring(raw)
            self.assertEqual(root.tag, 'trophyconf', name)
            self.assertEqual(root.attrib, {'version': '1.1', 'platform': 'psp2', 'policy': 'large'}, name)
            self.assertEqual(root.find('npcommid').text, 'DEMO00001_00', name)
            self.assertEqual(root.find('trophyset-version').text, '01.02', name)
            pl = root.find('parental-level')
            self.assertEqual((pl.text, pl.attrib), ('3', {'license-area': 'default'}), name)
            nodes = root.findall('trophy')
            self.assertEqual(len(nodes), len(trophies), name)
            for node in nodes:
                # TROP*.SFM trophies carry TROPCONF.SFM's id/hidden/ttype/pid (localized ones included).
                self.assertEqual(node.attrib, conf_attrs[node.attrib['id']], name)
        self.assertIsNone(conf.find('title-name'))
        trop = ET.fromstring(unpacked['TROP_08.SFM'])
        self.assertEqual(trop.find('title-name').text, 'Игра')
        self.assertEqual(trop.find('trophy').find('name').text, 'Т0')

    def test_pack_trp_canonical_entry_order(self):
        names = ['TROP001.PNG', 'ICON0.PNG', 'TROP_08.SFM', 'EXTRA.BIN', 'TROP000.PNG', 'TROP.SFM', 'TROP_00.SFM',
                 'TROPCONF.SFM']
        blob = trp.pack_trp([(n, n.encode('ascii')) for n in names])
        self.assertEqual(blob, trp.pack_trp([(n, n.encode('ascii')) for n in reversed(names)]))
        count = struct.unpack_from(trp.TRP_HEADER_FMT, blob, 0)[3]
        rows = [struct.unpack_from(trp.TRP_ENTRY_FMT, blob, 64 + i * 64) for i in range(count)]
        order = [r[0].split(b'\x00', 1)[0].decode('ascii') for r in rows]
        self.assertEqual(order, ['TROPCONF.SFM', 'TROP.SFM', 'TROP_00.SFM', 'TROP_08.SFM', 'ICON0.PNG',
                                 'TROP000.PNG', 'TROP001.PNG', 'EXTRA.BIN'])
        offsets = [r[1] for r in rows]
        self.assertEqual(offsets, sorted(offsets))  # payloads laid out in table order

    def test_build_trp_pack_with_localized_and_png_validation(self):
        trophies = _small_trophies()
        icon0 = _png_bytes((320, 176), (10, 20, 30, 255))
        icons = {t['id']: _png_bytes((240, 240), (t['id'] * 40, 100, 200, 255)) for t in trophies}
        localized = {
            '00': {
                'title': 'テストタイトル',
                'detail': '日本語の詳細',
                'trophies': [{'id': t['id'], 'name': f'トロフィー{t["id"]}', 'detail': '説明'} for t in trophies],
            },
            '08': {
                'title': 'Тестовая игра',
                'detail': 'Описание',
                'trophies': [{'id': t['id'], 'name': f'Трофей {t["id"]}', 'detail': 'Детали'} for t in trophies],
            },
        }
        trp_bytes = trp.build_trp_pack(
            'TEST00001_00', 'Test Game', 'All trophies', trophies, icon0, icons,
            localized=localized, policy='small',
        )
        unpacked = trp.unpack_trp(trp_bytes)
        self.assertIn('TROPCONF.SFM', unpacked)
        self.assertIn('TROP.SFM', unpacked)
        self.assertIn('TROP_00.SFM', unpacked)
        self.assertIn('TROP_08.SFM', unpacked)
        self.assertEqual(unpacked['ICON0.PNG'], icon0)
        for tid in range(len(trophies)):
            self.assertEqual(unpacked[f'TROP{tid:03d}.PNG'], icons[tid])

        # Wrong ICON0 dimensions rejected.
        with self.assertRaises(trp.TrpError):
            trp.build_trp_pack(
                'TEST00001_00', 'Test Game', '', trophies, _png_bytes((128, 128)), icons, policy='small'
            )

        # Wrong trophy icon dimensions rejected.
        bad_icons = dict(icons)
        bad_icons[0] = _png_bytes((100, 100))
        with self.assertRaises(trp.TrpError):
            trp.build_trp_pack('TEST00001_00', 'Test Game', '', trophies, icon0, bad_icons, policy='small')

        # Invalid language code rejected.
        for bad_lang in ('20', '99', 'en', '0'):
            with self.assertRaises(trp.TrpError):
                trp.build_trp_pack(
                    'TEST00001_00', 'Test Game', '', trophies, icon0, icons,
                    localized={bad_lang: localized['00']}, policy='small',
                )

    def test_pack_vpk_trophy_and_export_web_base_non_leakage(self):
        trophies = _small_trophies()
        icon0 = _png_bytes((320, 176))
        icons = [_png_bytes((240, 240)) for _ in trophies]
        comm_id = 'TEST00001_00'
        trp_bytes = trp.build_trp_pack(comm_id, 'Synthetic Game', 'Trophies', trophies, icon0, icons, policy='small')
        trp_path = self.tmp / 'TROPHY.TRP'
        trp_path.write_bytes(trp_bytes)

        # Build synthetic pack + provenance + VPK matching export_base's strict verification.
        pack_dir = self.tmp / 'pack'
        pack_dir.mkdir()
        gp = {
            'format': 1,
            'name': 'synth',
            'game': {
                'binary': 'GameAssembly.dll',
                'metadata': 'Synth_Data/il2cpp_data/Metadata/global-metadata.dat',
                'builds': [{'name': 'Build 1', 'binary': 'a' * 64, 'metadata': 'b' * 64}],
            },
            'vita': {
                'title_id': 'TEST00001',
                'title': 'Synthetic Game',
                'data': 'ux0:radical-data/synth/Data',
                'platform': 'WindowsPlayer',
            },
            'assemblies': [{'name': 'Assembly-CSharp'}],
        }
        (pack_dir / 'game-pack.json').write_text(json.dumps(gp), encoding='utf-8')
        loaded = pack_mod.load(str(pack_dir))

        pkg_dir = self.tmp / 'work' / 'recovered-build' / 'armv7-dn2cpp'
        vpk_dir = pkg_dir / 'vpk'
        vpk_dir.mkdir(parents=True)

        bi = {
            'pack': loaded.name,
            'pack_digest': loaded.digest,
            'game_build': 'Build 1',
            'arch': 'armv7',
            'config': 'Release',
            'backend': 'dn2cpp',
            'vita': {'title_id': 'TEST00001', 'title': 'Synthetic Game', 'platform': 'WindowsPlayer'},
            'provenance': {'recover': 'c' * 64},
        }
        bi_bytes = json.dumps(bi).encode('utf-8')
        (pkg_dir / 'build-info.json').write_bytes(bi_bytes)

        pkg_rec = {
            'format': 1,
            'stage': 'package',
            'arch': 'armv7',
            'config': 'Release',
            'backend': 'dn2cpp',
            'pack': {'name': loaded.name, 'digest': loaded.digest},
            'outputs': {'build-info.json': _sha256(bi_bytes)},
        }
        pkg_rec_bytes = json.dumps(pkg_rec).encode('utf-8')
        (pkg_dir / 'provenance.json').write_bytes(pkg_rec_bytes)

        vpk_path = vpk_dir / 'radical_vita_game.vpk'
        with zipfile.ZipFile(vpk_path, 'w') as zf:
            zf.writestr('eboot.bin', b'ELF-EBOOT')
            zf.writestr('sce_sys/param.sfo', _make_sfo([('TITLE_ID', 'TEST00001'), ('TITLE', 'Synthetic Game')]))

        # Mismatched comm_id must be rejected without modifying the VPK.
        orig_vpk = vpk_path.read_bytes()
        with self.assertRaises(trp.TrpError) as ctx:
            trp.pack_vpk_trophy(vpk_path, 'OTHR99999_00', trp_path)
        self.assertIn('npcommid', str(ctx.exception))
        self.assertEqual(vpk_path.read_bytes(), orig_vpk)

        # Valid injection updates VPK atomically and returns its SHA-256.
        vpk_sha = trp.pack_vpk_trophy(vpk_path, comm_id, trp_path)
        self.assertEqual(vpk_sha, _sha256(vpk_path.read_bytes()))
        with zipfile.ZipFile(vpk_path, 'r') as zf:
            self.assertIsNone(zf.testzip())
            self.assertIn(f'sce_sys/trophy/{comm_id}/TROPHY.TRP', zf.namelist())
            self.assertEqual(zf.read(f'sce_sys/trophy/{comm_id}/TROPHY.TRP'), trp_bytes)

        # export_web_base must NOT leak sce_sys/trophy/ into exported base or manifest.
        vpk_rec = {
            'format': 1,
            'stage': 'vpk',
            'arch': 'armv7',
            'config': 'Release',
            'backend': 'dn2cpp',
            'pack': {'name': loaded.name, 'digest': loaded.digest},
            'after': _sha256(pkg_rec_bytes),
            'toolchain': {'radical_sources': 'd' * 64},
            'outputs': {'radical_vita_game.vpk': vpk_sha},
            'vita_build': {'title_id': 'TEST00001', 'trophy': {'comm_id': comm_id, 'trp_sha256': _sha256(trp_bytes)}},
        }
        (vpk_dir / 'provenance.json').write_text(json.dumps(vpk_rec), encoding='utf-8')

        schemas_dir = self.tmp / 'schemas'
        schemas_dir.mkdir()
        (schemas_dir / '6000.0.60f1.bin').write_bytes(b'SCHEMA60')

        out_base = self.tmp / 'web-base'
        manifest = export_base.export_web_base(
            pack_dir, vpk_path, 'Build 1', schemas_dir, ('6000.0.60f1',),
            out_base, version='v-trp', require_current_radical=False,
        )
        exported_paths = [f['path'] for f in manifest['files']]
        self.assertFalse(any('trophy' in p.lower() or p.lower().endswith('.trp') for p in exported_paths))
        disk_files = [p.relative_to(out_base).as_posix() for p in out_base.rglob('*') if p.is_file()]
        self.assertFalse(any('trophy' in p.lower() or p.lower().endswith('.trp') for p in disk_files))

    # The build host comes from the environment, so the test never depends on a machine's local config.
    @mock.patch.dict('os.environ', {'RADICAL_VITA_HOST': 'test-vita-host'})
    def test_build_py_stage_vpk_vita_trophy_hook(self):
        trophies = _small_trophies()
        icon0 = _png_bytes((320, 176))
        icons = [_png_bytes((240, 240)) for _ in trophies]
        comm_id = 'DEMO00001_00'
        trp_bytes = trp.build_trp_pack(comm_id, 'Demo', 'Trophies', trophies, icon0, icons, policy='small')
        trp_path = self.tmp / 'demo.trp'
        trp_path.write_bytes(trp_bytes)

        pack_dir = self.tmp / 'pack'
        pack_dir.mkdir()
        manifest = {
            'format': 1,
            'name': 'demo',
            'game': {
                'binary': 'GameAssembly.dll',
                'metadata': 'D_Data/il2cpp_data/Metadata/global-metadata.dat',
                'builds': [{'name': 'v1', 'binary': 'a' * 64, 'metadata': 'b' * 64}],
            },
            'vita': {
                'title_id': 'DEMO00001',
                'title': 'Demo',
                'data': 'ux0:radical-data/demo/Data',
                'platform': 'WindowsPlayer',
            },
            'assemblies': [{'name': 'Game'}],
        }
        (pack_dir / 'game-pack.json').write_text(json.dumps(manifest), encoding='utf-8')
        loaded = pack_mod.load(str(pack_dir))

        # The PS Vita builds with dn2cpp: a checkout vita.dn2cpp_files accepts.
        dn = self.tmp / 'dn2cpp'
        (dn / 'runtime' / 'core').mkdir(parents=True)
        (dn / 'runtime' / 'core' / 'dn2cpp.h').write_bytes(b'// h')
        (dn / 'third_party' / 'bdwgc-upstream' / 'extra').mkdir(parents=True)
        (dn / 'third_party' / 'bdwgc-upstream' / 'extra' / 'gc.c').write_bytes(b'/* c */')
        (dn / 'third_party' / 'zlib').mkdir(parents=True)
        (dn / 'third_party' / 'zlib' / 'inflate.c').write_bytes(b'/* c */')
        (dn / 'third_party' / 'zlib' / 'zlib.h').write_bytes(b'/* h */')

        tc = {
            'rewind': 'r', 'signatures': 's', 'engine': 'e', 'cecil': 'c', 'driver': 'd', 'csc': 'k',
            'unitylinker': 'u', 'linker_descriptors': 'ld', 'il2cpp': 'i', 'unity_libraries': 'l',
            'player': 'p', 'radical_sources': 'y', 'engine_managed': 'em', 'dn2cpp_transpiler': 'dt',
            'dn2cpp': 'dn',
        }
        a = build_mod.parser().parse_args([
            '--pack', str(pack_dir),
            '--arch', 'armv7',
            '--dn2cpp', str(dn),
            '--vita-trophy', f'{comm_id}={trp_path}',
            'vpk',
        ])
        with mock.patch.object(build_mod, 'WORK', self.tmp / 'work'), \
             mock.patch.object(build_mod, 'toolchain', lambda p, keys: {k: tc[k] for k in keys}):
            p = build_mod.Paths(a, loaded)
            # Write synthetic recover..package chain.
            (p.rewind_out / 'assemblies').mkdir(parents=True)
            (p.rewind_out / 'assemblies' / 'Game.dll').write_bytes(b'rewind')
            after = build_mod.write_record(
                p, a, 'recover', None, ['assemblies/Game.dll'],
                extra={'game': {'build': 'v1', 'binary': 'a' * 64, 'metadata': 'b' * 64}},
            )
            p.il.mkdir(parents=True)
            (p.il / 'Game.dll').write_bytes(b'repaired')
            after = build_mod.write_record(p, a, 'repair', after, ['Game.dll'])
            p.linked.mkdir(parents=True)
            (p.linked / 'Game.dll').write_bytes(b'linked')
            after = build_mod.write_record(p, a, 'link', after, ['linked/Game.dll'])
            outs = ['cpp/Game.cpp', 'cpp/generated.cpp']
            for rel in outs:
                (p.il2cpp_out / rel).parent.mkdir(parents=True, exist_ok=True)
                (p.il2cpp_out / rel).write_bytes(rel.encode())
            after = build_mod.write_record(p, a, 'il2cpp', after, outs)
            build_mod.stage_package(p, a)
            _, pkg_digest = vita_mod.package_files(p.package)
            pkg_rec_sha = build_mod.sha256(p.package / 'provenance.json')

            def fake_vita_build(package, dn2cpp_arg, out_dir, **kwargs):
                out_dir.mkdir(parents=True, exist_ok=True)
                with zipfile.ZipFile(out_dir / 'radical_vita_game.vpk', 'w') as zf:
                    zf.writestr('eboot.bin', b'ELF')
                    zf.writestr('sce_sys/param.sfo', _make_sfo([('TITLE_ID', 'DEMO00001'), ('TITLE', 'Demo')]))
                return {
                    'radical_sources': 'y',
                    'dn2cpp': 'dn',
                    'dn2cpp_source': {'pinned': True},
                    'package': pkg_digest,
                    'package_record': pkg_rec_sha,
                    'title_id': 'DEMO00001',
                    'heap_mb': 192,
                    'opt': '-O2',
                    'gc_time_slice_ms': 0,
                }

            # Bad --vita-trophy must fail BEFORE vita.build is invoked.
            bad_a = build_mod.parser().parse_args([
                '--pack', str(pack_dir), '--arch', 'armv7', '--dn2cpp', str(dn),
                '--vita-trophy', f'NPWR00001_00={trp_path}', 'vpk',
            ])
            with mock.patch.object(vita_mod, 'build', side_effect=AssertionError('should not build')) as mock_b:
                with self.assertRaises(SystemExit) as ctx:
                    build_mod.stage_vpk(p, bad_a)
                self.assertIn('NPWR', str(ctx.exception))
                mock_b.assert_not_called()

            # Mismatched comm_id (valid TRP for OTHR00001_01, but package effective host comm_id is DEMO00001_00)
            # must fail BEFORE vita.build is invoked.
            other_trp = self.tmp / 'OTHER.TRP'
            other_trp.write_bytes(trp.build_trp_pack('OTHR00001_01', 'Other', '', trophies, icon0, icons, policy='small'))
            mismatch_a = build_mod.parser().parse_args([
                '--pack', str(pack_dir), '--arch', 'armv7', '--dn2cpp', str(dn),
                '--vita-trophy', f'OTHR00001_01={other_trp}', 'vpk',
            ])
            with mock.patch.object(vita_mod, 'build', side_effect=AssertionError('should not build')) as mock_b:
                with self.assertRaises(SystemExit) as ctx:
                    build_mod.stage_vpk(p, mismatch_a)
                self.assertIn('effective host trophy_comm_id', str(ctx.exception))
                mock_b.assert_not_called()

            # Duplicate ZIP entries must be rejected cleanly by pack_vpk_trophy.
            dup_vpk = self.tmp / 'dup.vpk'
            with zipfile.ZipFile(dup_vpk, 'w') as zf:
                zf.writestr('eboot.bin', b'first')
                zf.writestr('eboot.bin', b'second')
            with self.assertRaisesRegex(trp.TrpError, 'duplicate'):
                trp.pack_vpk_trophy(dup_vpk, comm_id, trp_path)

            # Good --vita-trophy injects TROPHY.TRP and records it in provenance.json.
            with mock.patch.object(vita_mod, 'build', side_effect=fake_vita_build):
                build_mod.stage_vpk(p, a)

            vpk_file = p.vpk / 'radical_vita_game.vpk'
            rec = json.loads((p.vpk / 'provenance.json').read_text(encoding='utf-8'))
            self.assertEqual(rec['outputs']['radical_vita_game.vpk'], _sha256(vpk_file.read_bytes()))
            self.assertEqual(
                rec['vita_build']['trophy'],
                {'comm_id': comm_id, 'trp_sha256': _sha256(trp_bytes)},
            )
            with zipfile.ZipFile(vpk_file, 'r') as zf:
                self.assertEqual(zf.read(f'sce_sys/trophy/{comm_id}/TROPHY.TRP'), trp_bytes)

            # --vita-trophy on non-armv7 arch must be refused by main().
            with self.assertRaises(SystemExit) as ctx:
                build_mod.main(['--arch', 'x64', '--vita-trophy', f'{comm_id}={trp_path}', 'package'])
            self.assertIn('--vita-trophy is for --arch armv7', str(ctx.exception))

    def test_effective_trophy_comm_id_matches_host_parser(self):
        pkg = self.tmp / 'cfg_pkg'
        pkg.mkdir()
        cfg = pkg / 'radical-game.txt'
        cfg.write_text('title_id DEMO00001\n', encoding='utf-8')
        self.assertEqual(build_mod._effective_trophy_comm_id(pkg, 'DEMO00001'), 'DEMO00001_00')

        # Tab separator and last-occurrence wins.
        cfg.write_text('trophy_comm_id FIRST0001_00\ntrophy_comm_id\tSECOND001_01\n', encoding='utf-8')
        self.assertEqual(build_mod._effective_trophy_comm_id(pkg, 'DEMO00001'), 'SECOND001_01')

        # Trailing empty value clears back to default <title_id>_00 just like hosts/vita/game_main.cpp.
        cfg.write_text('trophy_comm_id\tCUSTOM001_01\ntrophy_comm_id\n', encoding='utf-8')
        self.assertEqual(build_mod._effective_trophy_comm_id(pkg, 'DEMO00001'), 'DEMO00001_00')

    def test_livearea_and_trophy_vpk_injection_compose(self):
        import livearea

        comm_id = 'DEMO00001_00'
        trophies = _small_trophies()
        icon0 = _png_bytes((320, 176), (10, 20, 30, 255))
        icons = [_png_bytes((240, 240), (40 + i, 50, 60, 255)) for i in range(len(trophies))]
        trp_bytes = trp.build_trp_pack(comm_id, 'Demo', 'Desc', trophies, icon0, icons, policy='small')
        trp_path = self.tmp / 'TROPHY.TRP'
        trp_path.write_bytes(trp_bytes)

        la_dir = self.tmp / 'livearea'
        la_dir.mkdir()
        (la_dir / 'icon0.png').write_bytes(livearea.encode_png(livearea.indexed_png(Image.new('RGB', (128, 128), (1, 2, 3)))))
        (la_dir / 'bg0.png').write_bytes(livearea.encode_png(livearea.indexed_png(Image.new('RGB', (840, 500), (4, 5, 6)))))
        (la_dir / 'startup.png').write_bytes(livearea.encode_png(livearea.indexed_png(Image.new('RGB', (280, 158), (7, 8, 9)))))
        (la_dir / 'pic0.png').write_bytes(livearea.encode_png(livearea.indexed_png(Image.new('RGB', (960, 544), (10, 11, 12)))))
        (la_dir / 'template.xml').write_text(
            '<livearea style="a1" format-ver="01.00"><livearea-background><image>bg0.png</image></livearea-background>'
            '<gate><startup-image>startup.png</startup-image></gate></livearea>\n',
            encoding='utf-8',
        )

        vpk = self.tmp / 'combo.vpk'
        with zipfile.ZipFile(vpk, 'w') as zf:
            zf.writestr('eboot.bin', b'EBOOT')
            zf.writestr('sce_sys/param.sfo', b'SFO')

        livearea.pack_vpk_livearea(vpk, la_dir)
        trp.pack_vpk_trophy(vpk, comm_id, trp_path)
        with zipfile.ZipFile(vpk, 'r') as zf:
            names = set(zf.namelist())
            self.assertIn('sce_sys/icon0.png', names)
            self.assertIn('sce_sys/pic0.png', names)
            self.assertIn('sce_sys/livearea/contents/bg0.png', names)
            self.assertIn('sce_sys/livearea/contents/startup.png', names)
            self.assertIn('sce_sys/livearea/contents/template.xml', names)
            self.assertEqual(zf.read(f'sce_sys/trophy/{comm_id}/TROPHY.TRP'), trp_bytes)


if __name__ == '__main__':
    unittest.main()
