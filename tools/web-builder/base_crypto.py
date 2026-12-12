"""Encrypts a web base's game-derived files with a key only the player's own game files give (base_crypto.js decrypts).

A browser VPK builder's site serves a prebuilt base (export_base.py). Some of its files are made from the game: the
eboot has the game's code compiled in, and a port may add lists of the game's assets. This module lets a port ship
those files encrypted, with a key derived from the game files the player picks, so the site holds nothing a visitor
without the game can use. The player's browser derives the same key locally; nothing is uploaded.

Key (version 1):
    d_i    = HMAC-SHA-256(key=KEY_FILE_LABEL, msg=<the whole file i>)    for each key file, in the manifest's order
    ikm    = concat(utf8(path_i) || 0x00 || d_i)
    master = HKDF-SHA-256(ikm, salt=SALT, info=INFO_MASTER, 32 bytes)
    check  = HKDF-SHA-256(ikm, salt=SALT, info=INFO_CHECK, 16 bytes)     published, to tell a wrong key from damage
A port pins its game files by plain SHA-256 of the whole file (the game pack's builds). The key uses a keyed hash of
the same bytes instead, so it can't be computed from anything published: only from the files themselves.

File (version 1), stored as <path>.enc:
    header = "RWEB" | u8 version 1 | 3 zero bytes | u32 LE chunk size | u64 LE plaintext size | 16-byte random salt
    key    = HKDF-SHA-256(master, salt=<the file's salt>, info=INFO_FILE, 32 bytes)
    then the plaintext in chunks of `chunk size` (the last one shorter, or empty for an empty file), each
    AES-256-GCM(key, nonce=u96 BE chunk index, aad=header || u32 BE index || u8 last || utf8(path)) with its 16-byte
    tag. The path in the AAD stops one file standing in for another; `last` and the sizes stop truncation and
    reordering.

Nothing game-specific lives here: the port chooses the key files and which base files to encrypt.
"""

import hashlib
import hmac
import json
import os
import struct
from pathlib import Path

FORMAT = 1
MAGIC = b'RWEB'
HEADER = struct.Struct('<4sB3xIQ16s')
TAG = 16
DEFAULT_CHUNK = 1 << 20
MAX_CHUNK = 64 << 20
ENC_SUFFIX = '.enc'
KEY_FILE_LABEL = b'radical web-base key file v1'
SALT = b'radical web-base v1'
INFO_MASTER = b'radical web-base aes-256-gcm master'
INFO_CHECK = b'radical web-base key check'
INFO_FILE = b'radical web-base file v1'


class CryptoError(Exception):
    """The base can't be decrypted. `kind` is "wrong-key" (the game files aren't the ones the base was made from) or
    "damaged" (the key is right, the file isn't what was encrypted)."""

    def __init__(self, kind, message):
        super().__init__(message)
        self.kind = kind


def _aesgcm(key):
    try:
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError:
        raise SystemExit('encrypting a web base needs the Python package "cryptography" (pip install cryptography)') \
            from None
    return AESGCM(key)


def hkdf_sha256(ikm, salt, info, length):
    """RFC 5869 HKDF-SHA-256 (WebCrypto's "HKDF" with hash SHA-256)."""
    prk = hmac.new(salt, ikm, hashlib.sha256).digest()
    out = b''
    block = b''
    i = 1
    while len(out) < length:
        block = hmac.new(prk, block + info + bytes([i]), hashlib.sha256).digest()
        out += block
        i += 1
    return out[:length]


def key_file_digest(path_or_bytes):
    """HMAC-SHA-256 of a whole key file under KEY_FILE_LABEL (not the SHA-256 the game pack publishes)."""
    h = hmac.new(KEY_FILE_LABEL, digestmod=hashlib.sha256)
    if isinstance(path_or_bytes, (bytes, bytearray, memoryview)):
        h.update(path_or_bytes)
    else:
        with open(path_or_bytes, 'rb') as f:
            for block in iter(lambda: f.read(4 << 20), b''):
                h.update(block)
    return h.digest()


def _ikm(digests):
    out = bytearray()
    for rel, digest in digests:
        if not isinstance(rel, str) or not rel or '\x00' in rel or len(digest) != 32:
            raise ValueError(f'bad key file entry {rel!r}')
        out += rel.encode('utf-8') + b'\x00' + digest
    return bytes(out)


def derive_key(digests):
    """(master key, key check) from [(relative path, key_file_digest)] in the manifest's order."""
    ikm = _ikm(digests)
    return hkdf_sha256(ikm, SALT, INFO_MASTER, 32), hkdf_sha256(ikm, SALT, INFO_CHECK, 16)


def derive_key_from_files(root, key_files):
    """(master key, key check) from the files `key_files` (relative POSIX paths) under `root`."""
    root = Path(root)
    return derive_key([(rel, key_file_digest(root / rel)) for rel in key_files])


def _file_key(master, salt):
    return hkdf_sha256(master, salt, INFO_FILE, 32)


def _aad(header, index, last, rel):
    return header + struct.pack('>IB', index, 1 if last else 0) + rel.encode('utf-8')


def _nonce(index):
    return index.to_bytes(12, 'big')


def encrypt_bytes(master, rel, data, chunk_size=DEFAULT_CHUNK, salt=None):
    """`data` (a base file named `rel`) encrypted with `master`; `salt` (16 bytes) is random unless given (tests)."""
    if not 1 <= chunk_size <= MAX_CHUNK:
        raise ValueError(f'chunk size {chunk_size} out of range')
    salt = os.urandom(16) if salt is None else bytes(salt)
    if len(salt) != 16:
        raise ValueError('salt must be 16 bytes')
    header = HEADER.pack(MAGIC, FORMAT, chunk_size, len(data), salt)
    aead = _aesgcm(_file_key(master, salt))
    out = bytearray(header)
    count = max(1, -(-len(data) // chunk_size))
    for i in range(count):
        chunk = bytes(data[i * chunk_size:(i + 1) * chunk_size])
        out += aead.encrypt(_nonce(i), chunk, _aad(header, i, i == count - 1, rel))
    return bytes(out)


def decrypt_bytes(master, rel, blob):
    """The plaintext of an encrypted base file `rel`; CryptoError("damaged") if it isn't what was encrypted."""
    from cryptography.exceptions import InvalidTag

    if len(blob) < HEADER.size:
        raise CryptoError('damaged', f'{rel}: truncated header')
    header = bytes(blob[:HEADER.size])
    magic, version, chunk_size, size, salt = HEADER.unpack(header)
    if magic != MAGIC or version != FORMAT or not 1 <= chunk_size <= MAX_CHUNK:
        raise CryptoError('damaged', f'{rel}: not an encrypted base file (format {FORMAT})')
    count = max(1, -(-size // chunk_size))
    want = HEADER.size + size + count * TAG
    if len(blob) != want:
        raise CryptoError('damaged', f'{rel}: {len(blob)} bytes, the header says {want}')
    aead = _aesgcm(_file_key(master, salt))
    out = bytearray()
    pos = HEADER.size
    for i in range(count):
        n = min(chunk_size, size - i * chunk_size) + TAG
        try:
            out += aead.decrypt(_nonce(i), bytes(blob[pos:pos + n]), _aad(header, i, i == count - 1, rel))
        except InvalidTag:
            raise CryptoError('damaged', f'{rel}: chunk {i} failed authentication') from None
        pos += n
    return bytes(out)


def check_key(key_check, expected_hex):
    if not hmac.compare_digest(key_check.hex(), str(expected_hex)):
        raise CryptoError('wrong-key', "the game files don't give this base's key: it was made from another build")


def encrypt_base(base_dir, manifest, encrypt, master, key_check, key_files, chunk_size=DEFAULT_CHUNK):
    """Encrypts the base files `encrypt` (paths in manifest["files"]) in `base_dir` in place: each becomes
    <path>.enc and its plaintext is removed. Their manifest entries keep the plaintext's path, size and SHA-256 (what
    the VPK gets) and gain "encrypted": {"path", "size", "sha256"} of what the site serves. Adds
    manifest["encryption"] and sets manifest["format"] to 2, so a page that can't decrypt refuses the base.
    Returns the manifest."""
    base = Path(base_dir)
    by_path = {e['path']: e for e in manifest['files']}
    missing = sorted(set(encrypt) - set(by_path))
    if missing:
        raise ValueError(f'the base has no {missing[0]} to encrypt')
    if not key_files:
        raise ValueError('no key files')
    for rel in sorted(set(encrypt)):
        e = by_path[rel]
        src = base / rel
        data = src.read_bytes()
        if len(data) != e['size'] or hashlib.sha256(data).hexdigest() != e['sha256']:
            raise ValueError(f'{rel}: not the bytes the manifest lists')
        blob = encrypt_bytes(master, rel, data, chunk_size)
        if decrypt_bytes(master, rel, blob) != data:
            raise ValueError(f'{rel}: the encrypted copy does not decrypt to the file')
        enc_rel = rel + ENC_SUFFIX
        if enc_rel in by_path:
            raise ValueError(f'{enc_rel}: already in the base')
        (base / enc_rel).write_bytes(blob)
        src.unlink()
        e['encrypted'] = {'path': enc_rel, 'size': len(blob), 'sha256': hashlib.sha256(blob).hexdigest()}
    manifest['format'] = 2
    manifest['encryption'] = {
        'format': FORMAT,
        'cipher': 'AES-256-GCM',
        'kdf': 'HKDF-SHA-256',
        'key_files': list(key_files),
        'key_check': key_check.hex(),
    }
    return manifest


def decrypt_base_file(base_dir, manifest, rel, master):
    """A base file's plaintext as the page gets it: the served bytes checked, decrypted, and checked against the
    manifest's plaintext SHA-256. For tests and command-line checks."""
    e = next(x for x in manifest['files'] if x['path'] == rel)
    enc = e.get('encrypted')
    data = (Path(base_dir) / (enc['path'] if enc else rel)).read_bytes()
    if enc:
        if len(data) != enc['size'] or hashlib.sha256(data).hexdigest() != enc['sha256']:
            raise CryptoError('damaged', f'{enc["path"]}: not the bytes the manifest lists')
        data = decrypt_bytes(master, rel, data)
    if len(data) != e['size'] or hashlib.sha256(data).hexdigest() != e['sha256']:
        raise CryptoError('damaged', f'{rel}: not the bytes the manifest lists')
    return data


if __name__ == '__main__':
    import argparse

    ap = argparse.ArgumentParser(description='Decrypts one file of an encrypted web base with the given game folder.')
    ap.add_argument('base', help='the base folder (holding base-manifest.json)')
    ap.add_argument('game', help='the game folder the key files are relative to')
    ap.add_argument('path', help="the base file's path, as base-manifest.json lists it")
    ap.add_argument('out')
    a = ap.parse_args()
    m = json.loads((Path(a.base) / 'base-manifest.json').read_text(encoding='utf-8'))
    master, check = derive_key_from_files(a.game, m['encryption']['key_files'])
    check_key(check, m['encryption']['key_check'])
    Path(a.out).write_bytes(decrypt_base_file(a.base, m, a.path, master))
