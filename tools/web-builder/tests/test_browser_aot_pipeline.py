"""Tests for the generic browser AOT pipeline (aot_tar.js, aot_compile.js, aot_pool.js,
aot_worker.js, aot/package_toolchain.py, and Python -> JS PAX tar.gz interoperability).
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
WEB_BUILDER = HERE.parent
AOT_DIR = WEB_BUILDER / 'aot'

sys.path.insert(0, str(AOT_DIR))
import package_toolchain as pkg_mod  # noqa: E402

HAS_NODE = shutil.which('node') is not None
needs_node = unittest.skipUnless(HAS_NODE, 'Node.js is not installed')


def _run_node(args, timeout=120):
    r = subprocess.run(['node', *args], capture_output=True, text=True, timeout=timeout, check=False)
    if r.returncode != 0:
        raise AssertionError(f'node {args} failed ({r.returncode}):\n{r.stdout}\n{r.stderr}')
    return r.stdout


class BrowserAotPipelineTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='radical-aot-pipe-'))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    @needs_node
    def test_node_syntax_and_unit_suite(self):
        for name in ('aot_tar.js', 'aot_compile.js', 'aot_pool.js', 'aot_worker.js'):
            _run_node(['--check', str(WEB_BUILDER / name)])
        _run_node(['--check', str(AOT_DIR / 'dn2cpp_wasm' / 'dn2cpp_wasm.mjs')])
        _run_node(['--test', str(HERE / 'aot_compile_test.mjs')])

    def _make_fake_inputs(self, base: Path | None = None):
        root = base if base is not None else self.tmp
        root.mkdir(parents=True, exist_ok=True)
        llvm = root / 'llvm.wasm'
        llvm.write_bytes(b'\x00asm\x01\x00\x00\x00LLVM')
        vec = root / 'vita-elf-create.wasm'
        vec.write_bytes(b'\x00asm\x01\x00\x00\x00VEC')

        headers = root / 'headers'
        (headers / 'cxx' / '15.2.0').mkdir(parents=True, exist_ok=True)
        (headers / 'cxx' / '15.2.0' / 'vector').write_bytes(b'// vector\n')
        # Long path (> 100 chars) to exercise PAX_FORMAT -> aot_tar.js PAX decoding!
        deep = headers / 'dn2cpp' / 'isa' / 'arm' / ('a' * 40) / ('b' * 40)
        deep.mkdir(parents=True, exist_ok=True)
        (deep / 'long_isa_header_test.h').write_bytes(b'#pragma once\n')

        sdk = root / 'sdk'
        for rel in (
            'lib/radical_engine_prelowered.o',
            'lib/libdn2cpp_vita_runtime.a',
            'lib/libdn2cpp_vita_gc.a',
            'ld/vita_lld.ld',
            *(f'crt/{c}' for c in pkg_mod.VITA_CRT_OBJECTS),
            *(f'lib/{lib}' for lib in pkg_mod.VITA_SDK_REQUIRED_LIBS),
        ):
            p = sdk / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(f'fake:{rel}'.encode('utf-8'))

        cmake_manifest = root / 'sdk_manifest.cmake'
        cmake_manifest.write_text(
            'set(RADICAL_SDK_COMPILER_ID "Clang")\n'
            'set(RADICAL_SDK_COMPILER_VERSION "19.1.1")\n'
            'set(RADICAL_SDK_ABI_FINGERPRINT "deadbeef")\n'
            'set(RADICAL_SDK_PHYSICS3D "ON")\n'
            'set(RADICAL_SDK_NAVMESH "ON")\n'
            'set(RADICAL_SDK_GC_INCREMENTAL "ON")\n'
            'set(RADICAL_SDK_GC_TIME_SLICE_MS "3")\n'
            'set(RADICAL_SDK_KERNEL_WRAPS "-Wl,--wrap=sceKernelCreateSema;-Wl,--wrap=sem_init")\n',
            encoding='utf-8',
        )
        return llvm, vec, headers, sdk, cmake_manifest

    def test_package_and_verify_manifest(self):
        llvm, vec, headers, sdk, cmake_manifest = self._make_fake_inputs()
        out = self.tmp / 'staged'
        doc = pkg_mod.build_aot_manifest(
            out,
            llvm_wasm=llvm,
            vita_elf_create_wasm=vec,
            headers_dir=headers,
            sdk_dir=sdk,
            engine_sdk_manifest_cmake=cmake_manifest,
            version='test-1',
        )
        self.assertEqual(doc['version'], 'test-1')
        self.assertTrue(doc['sdk']['physics3d'])
        self.assertTrue(doc['sdk']['navmesh'])
        self.assertEqual(doc['sdk']['kernel_wraps'], ['sceKernelCreateSema', 'sem_init'])

        verified = pkg_mod.verify_aot_manifest(out)
        self.assertEqual(verified['artifacts']['headers.tar.gz']['files'], 2)

        # Deterministic tar.gz bytes across repeated builds
        out2 = self.tmp / 'staged2'
        doc2 = pkg_mod.build_aot_manifest(
            out2,
            llvm_wasm=llvm,
            vita_elf_create_wasm=vec,
            headers_dir=headers,
            sdk_dir=sdk,
            engine_sdk_manifest_cmake=cmake_manifest,
            version='test-1',
        )
        self.assertEqual(doc['artifacts']['headers.tar.gz']['sha256'], doc2['artifacts']['headers.tar.gz']['sha256'])
        self.assertEqual(doc['artifacts']['sdk.tar.gz']['sha256'], doc2['artifacts']['sdk.tar.gz']['sha256'])

        # Tampering fails closed
        (out / 'sdk.tar.gz').write_bytes(b'corrupted')
        with self.assertRaises(ValueError):
            pkg_mod.verify_aot_manifest(out)

    def test_missing_required_sdk_libs_rejected_individually(self):
        self.assertIn('libgcc.a', pkg_mod.VITA_SDK_REQUIRED_LIBS)
        for missing_lib in pkg_mod.VITA_SDK_REQUIRED_LIBS:
            with self.subTest(missing_lib=missing_lib):
                case_dir = self.tmp / f'case-{missing_lib}'
                llvm, vec, headers, sdk, cmake_manifest = self._make_fake_inputs(case_dir)
                (sdk / 'lib' / missing_lib).unlink()
                with self.assertRaisesRegex(ValueError, missing_lib.replace('+', r'\+')):
                    pkg_mod.build_aot_manifest(
                        case_dir / 'out',
                        llvm_wasm=llvm,
                        vita_elf_create_wasm=vec,
                        headers_dir=headers,
                        sdk_dir=sdk,
                        engine_sdk_manifest_cmake=cmake_manifest,
                    )

    def test_verify_manifest_rejects_traversal_and_path_mismatches(self):
        llvm, vec, headers, sdk, cmake_manifest = self._make_fake_inputs()
        out = self.tmp / 'staged'
        pkg_mod.build_aot_manifest(
            out,
            llvm_wasm=llvm,
            vita_elf_create_wasm=vec,
            headers_dir=headers,
            sdk_dir=sdk,
            engine_sdk_manifest_cmake=cmake_manifest,
        )
        manifest_path = out / 'aot-manifest.json'
        orig = json.loads(manifest_path.read_text(encoding='utf-8'))

        # Dot / parent traversal paths must be rejected
        for bad_path in ('../sdk.tar.gz', 'lib/../sdk.tar.gz', './sdk.tar.gz', '/abs/sdk.tar.gz'):
            self.assertFalse(pkg_mod.is_safe_rel_path(bad_path))
            doc = json.loads(json.dumps(orig))
            doc['artifacts']['extra'] = {
                'path': bad_path,
                'size': orig['artifacts']['sdk.tar.gz']['size'],
                'sha256': orig['artifacts']['sdk.tar.gz']['sha256'],
            }
            manifest_path.write_text(json.dumps(doc), encoding='utf-8')
            with self.assertRaises(ValueError):
                pkg_mod.verify_aot_manifest(out)

        # Fixed artifact pointing to a different filename must be rejected
        doc = json.loads(json.dumps(orig))
        (out / 'renamed.tar.gz').write_bytes((out / 'sdk.tar.gz').read_bytes())
        doc['artifacts']['sdk.tar.gz']['path'] = 'renamed.tar.gz'
        manifest_path.write_text(json.dumps(doc), encoding='utf-8')
        with self.assertRaisesRegex(ValueError, 'fixed artifact'):
            pkg_mod.verify_aot_manifest(out)

    @needs_node
    def test_python_pax_targz_unpacked_by_aot_tar_js(self):
        llvm, vec, headers, sdk, cmake_manifest = self._make_fake_inputs()
        out = self.tmp / 'staged'
        pkg_mod.build_aot_manifest(
            out,
            llvm_wasm=llvm,
            vita_elf_create_wasm=vec,
            headers_dir=headers,
            sdk_dir=sdk,
            engine_sdk_manifest_cmake=cmake_manifest,
        )
        script = self.tmp / 'check_interop.mjs'
        script.write_text(
            f"""
import assert from 'node:assert/strict';
import fs from 'node:fs';
import zlib from 'node:zlib';
import {{ unpackTarGz }} from {json.dumps((WEB_BUILDER / 'aot_tar.js').as_uri())};

const manifest = JSON.parse(fs.readFileSync({json.dumps(str(out / 'aot-manifest.json'))}, 'utf8'));
const gz = fs.readFileSync({json.dumps(str(out / 'headers.tar.gz'))});
const files = await unpackTarGz(gz, {{
  spec: manifest.artifacts['headers.tar.gz'],
  label: 'headers.tar.gz',
  gunzip: (b) => new Uint8Array(zlib.gunzipSync(b)),
}});
assert.equal(files.size, 2);
assert.equal(new TextDecoder().decode(files.get('cxx/15.2.0/vector')), '// vector\\n');
const longKey = 'dn2cpp/isa/arm/' + 'a'.repeat(40) + '/' + 'b'.repeat(40) + '/long_isa_header_test.h';
assert.equal(new TextDecoder().decode(files.get(longKey)), '#pragma once\\n');
console.log('INTEROP_OK');
""",
            encoding='utf-8',
        )
        stdout = _run_node([str(script)])
        self.assertIn('INTEROP_OK', stdout)


if __name__ == '__main__':
    unittest.main()
