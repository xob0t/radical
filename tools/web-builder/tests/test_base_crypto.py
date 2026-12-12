"""Tests for tools/web-builder/base_crypto.py and base_crypto.js (the latter under Node)."""

import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(REPO / 'tools' / 'web-builder'))

import base_crypto as bc  # noqa: E402

try:  # AES-GCM comes from the optional "cryptography" package; key derivation is standard library only.
    import cryptography.hazmat.primitives.ciphers.aead  # noqa: F401
    HAVE_AESGCM = True
except ImportError:  # a port's CI that doesn't encrypt its base (T2D's) needn't install it
    HAVE_AESGCM = False
needs_aesgcm = unittest.skipUnless(HAVE_AESGCM, 'the Python package "cryptography" is not installed')

KEY_FILES = ['Game_Data/Managed/Assembly-CSharp.dll', 'Game_Data/Managed/Other.dll']


def _sha(data):
    return hashlib.sha256(data).hexdigest()


class BaseCryptoTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='radical-base-crypto-'))
        self.game = self.tmp / 'game'
        for i, rel in enumerate(KEY_FILES):
            p = self.game / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(bytes(range(256)) * (50 + i) + rel.encode())
        self.master, self.check = bc.derive_key_from_files(self.game, KEY_FILES)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_hkdf_rfc5869_case1(self):
        okm = bc.hkdf_sha256(bytes([0x0b] * 22), bytes(range(13)), bytes(range(0xf0, 0xfa)), 42)
        self.assertEqual(okm.hex(), '3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf'
                                    '34007208d5b887185865')

    def test_key_is_not_the_published_hash(self):
        data = (self.game / KEY_FILES[0]).read_bytes()
        self.assertNotEqual(bc.key_file_digest(data), hashlib.sha256(data).digest())
        published = [(rel, hashlib.sha256((self.game / rel).read_bytes()).digest()) for rel in KEY_FILES]
        self.assertNotEqual(bc.derive_key(published)[0], self.master)

    @needs_aesgcm
    def test_round_trip_at_chunk_boundaries(self):
        chunk = 64
        for size in (0, 1, chunk - 1, chunk, chunk + 1, 2 * chunk, 3 * chunk + 5):
            data = bytes((i * 7 + size) & 0xff for i in range(size))
            blob = bc.encrypt_bytes(self.master, 'eboot.bin', data, chunk_size=chunk)
            count = max(1, -(-size // chunk))
            self.assertEqual(len(blob), bc.HEADER.size + size + count * bc.TAG)
            self.assertEqual(bc.decrypt_bytes(self.master, 'eboot.bin', blob), data, size)

    @needs_aesgcm
    def test_random_salt_per_encryption(self):
        a = bc.encrypt_bytes(self.master, 'x', b'same')
        b = bc.encrypt_bytes(self.master, 'x', b'same')
        self.assertNotEqual(a, b)

    @needs_aesgcm
    def test_wrong_key(self):
        (self.game / KEY_FILES[1]).write_bytes(b'another build')
        master, check = bc.derive_key_from_files(self.game, KEY_FILES)
        with self.assertRaises(bc.CryptoError) as cm:
            bc.check_key(check, self.check.hex())
        self.assertEqual(cm.exception.kind, 'wrong-key')
        blob = bc.encrypt_bytes(self.master, 'eboot.bin', b'code' * 100)
        with self.assertRaises(bc.CryptoError) as cm:
            bc.decrypt_bytes(master, 'eboot.bin', blob)
        self.assertEqual(cm.exception.kind, 'damaged')
        bc.check_key(self.check, self.check.hex())

    @needs_aesgcm
    def test_key_file_order_and_names_matter(self):
        self.assertNotEqual(bc.derive_key_from_files(self.game, list(reversed(KEY_FILES)))[0], self.master)

    def tampered(self, chunk=32):
        data = bytes(range(200))
        blob = bc.encrypt_bytes(self.master, 'plan.json', data, chunk_size=chunk)
        h = bc.HEADER.size
        out = {}

        def flip(at):
            b = bytearray(blob)
            b[at] ^= 1
            return bytes(b)

        out['header_size'] = flip(12)
        out['header_salt'] = flip(25)
        out['ciphertext'] = flip(h + 3)
        out['tag'] = flip(h + chunk + bc.TAG - 1)
        out['last_chunk'] = flip(len(blob) - 1)
        out['truncated'] = blob[:-1]
        out['last_chunk_dropped'] = blob[:-(200 % chunk + bc.TAG)]
        c0 = blob[h:h + chunk + bc.TAG]
        c1 = blob[h + chunk + bc.TAG:h + 2 * (chunk + bc.TAG)]
        out['chunks_swapped'] = blob[:h] + c1 + c0 + blob[h + 2 * (chunk + bc.TAG):]
        return data, blob, out

    @needs_aesgcm
    def test_tampering(self):
        data, blob, cases = self.tampered()
        self.assertEqual(bc.decrypt_bytes(self.master, 'plan.json', blob), data)
        for name, bad in cases.items():
            with self.assertRaises(bc.CryptoError, msg=name) as cm:
                bc.decrypt_bytes(self.master, 'plan.json', bad)
            self.assertEqual(cm.exception.kind, 'damaged', name)
        with self.assertRaises(bc.CryptoError):
            bc.decrypt_bytes(self.master, 'first-use.txt', blob)  # one file standing in for another

    def make_base(self):
        base = self.tmp / 'base'
        base.mkdir()
        files = {'eboot.bin': bytes(range(256)) * 9000, 'plan.json': b'{"build":"x"}\n', 'param.sfo': b'\x00PSF',
                 'empty.txt': b''}
        manifest = {'format': 1, 'files': []}
        for rel, data in files.items():
            (base / rel).write_bytes(data)
            manifest['files'].append({'path': rel, 'size': len(data), 'sha256': _sha(data)})
        bc.encrypt_base(base, manifest, ['eboot.bin', 'plan.json', 'empty.txt'], self.master, self.check, KEY_FILES,
                        chunk_size=1 << 16)
        (base / 'base-manifest.json').write_text(json.dumps(manifest), encoding='utf-8')
        return base, files, manifest

    @needs_aesgcm
    def test_encrypt_base(self):
        base, files, manifest = self.make_base()
        self.assertEqual(manifest['format'], 2)
        self.assertEqual(manifest['encryption']['key_files'], KEY_FILES)
        self.assertFalse((base / 'eboot.bin').exists())
        self.assertTrue((base / 'eboot.bin.enc').is_file())
        self.assertTrue((base / 'param.sfo').is_file())
        self.assertNotIn(bytes(range(256)), (base / 'eboot.bin.enc').read_bytes())
        for rel, data in files.items():
            self.assertEqual(bc.decrypt_base_file(base, manifest, rel, self.master), data, rel)
        e = next(x for x in manifest['files'] if x['path'] == 'eboot.bin')
        self.assertEqual(e['sha256'], _sha(files['eboot.bin']))
        self.assertEqual(e['encrypted']['path'], 'eboot.bin.enc')

    @needs_aesgcm
    @unittest.skipUnless(shutil.which('node'), 'Node.js is not installed')
    def test_node_decrypts_what_python_encrypts(self):
        base, files, manifest = self.make_base()
        (self.tmp / 'plain').mkdir()
        cases = {'encryption': manifest['encryption'], 'master_hex': self.master.hex(), 'key_root': 'game',
                 'wrong_root': 'wrong', 'files': [], 'tampered': []}
        for e in manifest['files']:
            (self.tmp / 'plain' / e['path']).write_bytes(files[e['path']])
            cases['files'].append({'path': e['path'], 'plain': f'plain/{e["path"]}', 'entry': e})
        # Chunk boundaries under Node too: a file of several 64-byte chunks.
        data = bytes(range(256)) * 3 + b'tail'
        blob = bc.encrypt_bytes(self.master, 'multi.bin', data, chunk_size=64)
        (self.tmp / 'base' / 'multi.bin.enc').write_bytes(blob)
        (self.tmp / 'plain' / 'multi.bin').write_bytes(data)
        cases['files'].append({'path': 'multi.bin', 'plain': 'plain/multi.bin', 'entry': {
            'path': 'multi.bin', 'size': len(data), 'sha256': _sha(data),
            'encrypted': {'path': 'multi.bin.enc', 'size': len(blob), 'sha256': _sha(blob)}}})
        _, _, tampered = self.tampered()
        (self.tmp / 'tampered').mkdir()
        for name, bad in tampered.items():
            (self.tmp / 'tampered' / name).write_bytes(bad)
            cases['tampered'].append({'name': name, 'path': 'plan.json', 'blob': f'tampered/{name}'})
        shutil.copytree(self.game, self.tmp / 'wrong')
        (self.tmp / 'wrong' / KEY_FILES[0]).write_bytes(b'not the game')
        (self.tmp / 'cases.json').write_text(json.dumps(cases), encoding='utf-8')
        r = subprocess.run(['node', str(HERE / 'base_crypto_node.mjs'), str(self.tmp)], capture_output=True, text=True,
                           timeout=120, check=False)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        res = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertTrue(res['ok'])
        self.assertEqual(res['decrypted'], len(cases['files']))
        self.assertEqual(res['wrong_key'], 'wrong-key')
        self.assertEqual(res['missing_file'], 'wrong-key')
        self.assertEqual(set(res['tampered']), set(t['name'] for t in cases['tampered']))


if __name__ == '__main__':
    unittest.main()
