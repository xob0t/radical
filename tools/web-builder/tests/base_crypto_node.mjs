// Node side of test_base_crypto.py: decrypts the fixtures base_crypto.py wrote with base_crypto.js (WebCrypto).
//   node base_crypto_node.mjs <fixture dir>
// The dir holds cases.json ({encryption, key_root, wrong_root, files: [{path, plain, entry}], tampered: [...]}).
// Prints one JSON line of results; exits 1 on the first mismatch.
import { readFile } from 'node:fs/promises';
import { join, resolve, dirname } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const { BaseCryptoError, deriveBaseKey, decryptBaseBytes, readBaseFile } = await import(
  pathToFileURL(join(here, '..', 'base_crypto.js')).href);

const dir = resolve(process.argv[2]);
const cases = JSON.parse(await readFile(join(dir, 'cases.json'), 'utf8'));
const reader = (root) => async (rel) => {
  try { return new Uint8Array(await readFile(join(dir, root, rel))); } catch { return null; }
};
const fail = (msg) => { console.log(JSON.stringify({ ok: false, error: msg })); process.exit(1); };
const same = (a, b) => a.byteLength === b.byteLength && a.every((v, i) => v === b[i]);

const master = await deriveBaseKey(cases.encryption, reader(cases.key_root));
if (Buffer.from(master).toString('hex') !== cases.master_hex) fail('master key differs from Python\'s');
const result = { ok: true, decrypted: 0, wrong_key: null, missing_file: null, tampered: {} };
for (const f of cases.files) {
  const plain = new Uint8Array(await readFile(join(dir, f.plain)));
  const got = await readBaseFile(async (p) => new Uint8Array(await readFile(join(dir, 'base', p))), f.entry, master);
  if (!same(got, plain)) fail(`${f.path}: decrypted bytes differ`);
  result.decrypted++;
}
try {
  await deriveBaseKey(cases.encryption, reader(cases.wrong_root));
  fail('a wrong key file was accepted');
} catch (e) {
  if (!(e instanceof BaseCryptoError) || e.kind !== 'wrong-key') fail(`wrong key: ${e}`);
  result.wrong_key = e.kind;
}
try {
  await deriveBaseKey(cases.encryption, async () => null);
  fail('missing key files were accepted');
} catch (e) {
  if (!(e instanceof BaseCryptoError) || e.kind !== 'wrong-key') fail(`missing file: ${e}`);
  result.missing_file = e.kind;
}
for (const t of cases.tampered) {
  try {
    await decryptBaseBytes(master, t.path, new Uint8Array(await readFile(join(dir, t.blob))));
    fail(`tampered ${t.name} was accepted`);
  } catch (e) {
    if (!(e instanceof BaseCryptoError) || e.kind !== 'damaged') fail(`tampered ${t.name}: ${e}`);
    result.tampered[t.name] = e.kind;
  }
}
console.log(JSON.stringify(result));
