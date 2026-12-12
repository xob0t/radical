// Decrypts a web base's encrypted files in the browser (WebCrypto), with the key the player's own game files give.
// The format, the key derivation and the staging side are in base_crypto.py (beside this file). Works in a page, a
// worker and Node (globalThis.crypto). Nothing game-specific: the base's manifest names the key files.
'use strict';

const FORMAT = 1;
const HEADER_SIZE = 36;
const TAG = 16;
const MAX_CHUNK = 64 << 20;
const enc = new TextEncoder();
const KEY_FILE_LABEL = enc.encode('radical web-base key file v1');
const SALT = enc.encode('radical web-base v1');
const INFO_MASTER = enc.encode('radical web-base aes-256-gcm master');
const INFO_CHECK = enc.encode('radical web-base key check');
const INFO_FILE = enc.encode('radical web-base file v1');

// kind: "wrong-key" (the game files aren't the ones the base was made from) or "damaged" (the key is right, the
// served file isn't what was encrypted). A port shows its own message for each.
export class BaseCryptoError extends Error {
  constructor(kind, message) {
    super(message);
    this.name = 'BaseCryptoError';
    this.kind = kind;
  }
}

const hex = (bytes) => [...bytes].map((b) => b.toString(16).padStart(2, '0')).join('');

function concat(parts) {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.byteLength, 0));
  let pos = 0;
  for (const p of parts) {
    out.set(p, pos);
    pos += p.byteLength;
  }
  return out;
}

async function hkdf(ikm, salt, info, bytes) {
  const key = await crypto.subtle.importKey('raw', ikm, 'HKDF', false, ['deriveBits']);
  return new Uint8Array(await crypto.subtle.deriveBits({ name: 'HKDF', hash: 'SHA-256', salt, info }, key, bytes * 8));
}

// HMAC-SHA-256 of a whole key file (not the plain SHA-256 a game pack publishes).
export async function keyFileDigest(bytes) {
  const key = await crypto.subtle.importKey('raw', KEY_FILE_LABEL, { name: 'HMAC', hash: 'SHA-256' }, false, ['sign']);
  return new Uint8Array(await crypto.subtle.sign('HMAC', key, bytes));
}

// encryption: base-manifest.json's "encryption". readKeyFile(rel) -> Uint8Array of the player's file (rel as the
// manifest names it), or null when it is missing. Returns the master key's 32 bytes; throws BaseCryptoError
// "wrong-key" when the files don't give the base's key.
export async function deriveBaseKey(encryption, readKeyFile) {
  if (!encryption || encryption.format !== FORMAT || !Array.isArray(encryption.key_files)
    || !encryption.key_files.length || typeof encryption.key_check !== 'string') {
    throw new BaseCryptoError('damaged', "the base's encryption section is not one this page reads");
  }
  const parts = [];
  for (const rel of encryption.key_files) {
    const bytes = await readKeyFile(rel);
    if (!bytes) throw new BaseCryptoError('wrong-key', `the game folder has no ${rel}`);
    parts.push(enc.encode(rel), new Uint8Array([0]), await keyFileDigest(bytes));
  }
  const ikm = concat(parts);
  const check = await hkdf(ikm, SALT, INFO_CHECK, 16);
  if (hex(check) !== encryption.key_check) {
    throw new BaseCryptoError('wrong-key', "the game files don't give this base's key: it was made from another build");
  }
  return hkdf(ikm, SALT, INFO_MASTER, 32);
}

// The plaintext of an encrypted base file `rel` (its path as the manifest lists it, without .enc).
export async function decryptBaseBytes(master, rel, blob) {
  const bytes = blob instanceof Uint8Array ? blob : new Uint8Array(blob);
  if (bytes.byteLength < HEADER_SIZE) throw new BaseCryptoError('damaged', `${rel}: truncated header`);
  const header = bytes.slice(0, HEADER_SIZE);
  const view = new DataView(header.buffer);
  const magic = String.fromCharCode(...header.subarray(0, 4));
  const chunk = view.getUint32(8, true);
  const size = Number(view.getBigUint64(12, true));
  if (magic !== 'RWEB' || header[4] !== FORMAT || chunk < 1 || chunk > MAX_CHUNK || !Number.isSafeInteger(size)) {
    throw new BaseCryptoError('damaged', `${rel}: not an encrypted base file (format ${FORMAT})`);
  }
  const count = Math.max(1, Math.ceil(size / chunk));
  if (bytes.byteLength !== HEADER_SIZE + size + count * TAG) {
    throw new BaseCryptoError('damaged', `${rel}: ${bytes.byteLength} bytes, not what its header says`);
  }
  const fileKey = await hkdf(master, header.subarray(20, 36), INFO_FILE, 32);
  const key = await crypto.subtle.importKey('raw', fileKey, 'AES-GCM', false, ['decrypt']);
  const name = enc.encode(rel);
  const out = new Uint8Array(size);
  let pos = HEADER_SIZE;
  for (let i = 0; i < count; i++) {
    const plain = Math.min(chunk, size - i * chunk);
    const iv = new Uint8Array(12);
    new DataView(iv.buffer).setUint32(8, i, false);
    const tail = new Uint8Array(5);
    new DataView(tail.buffer).setUint32(0, i, false);
    tail[4] = i === count - 1 ? 1 : 0;
    let res;
    try {
      res = await crypto.subtle.decrypt({ name: 'AES-GCM', iv, additionalData: concat([header, tail, name]), tagLength: 128 },
        key, bytes.subarray(pos, pos + plain + TAG));
    } catch {
      throw new BaseCryptoError('damaged', `${rel}: chunk ${i} failed authentication`);
    }
    out.set(new Uint8Array(res), i * chunk);
    pos += plain + TAG;
  }
  return out;
}

async function sha256Hex(bytes) {
  return hex(new Uint8Array(await crypto.subtle.digest('SHA-256', bytes)));
}

// A base file as the VPK gets it: fetchBase(served path) -> Uint8Array; entry: its base-manifest.json "files" entry;
// master: deriveBaseKey's result (unused for a plain file). Checks the served bytes, decrypts, checks the plaintext.
// A plain file that doesn't match throws BaseCryptoError "damaged" too.
export async function readBaseFile(fetchBase, entry, master) {
  const served = entry.encrypted || entry;
  const bytes = await fetchBase(served.path);
  if (bytes.byteLength !== served.size || (await sha256Hex(bytes)) !== served.sha256) {
    throw new BaseCryptoError('damaged', `${served.path} isn't the file the base lists`);
  }
  if (!entry.encrypted) return bytes;
  if (!master) throw new BaseCryptoError('wrong-key', `${entry.path} is encrypted and no key was given`);
  const plain = await decryptBaseBytes(master, entry.path, bytes);
  if (plain.byteLength !== entry.size || (await sha256Hex(plain)) !== entry.sha256) {
    throw new BaseCryptoError('damaged', `${entry.path} decrypted to other bytes than the base lists`);
  }
  return plain;
}
