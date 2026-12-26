"""Packages and verifies Radical's 100% open-source browser AOT toolchain artifacts.

Produces a versioned `aot-manifest.json` pinning exact byte sizes and SHA-256 digests for:
  - `llvm.wasm`            (slim ARM-only Clang + ld.lld + llvm-ar WASI multicall driver)
  - `vita-elf-create.wasm` (MIT vita-toolchain + MIT libyaml + BSD elftoolchain libelf)
  - `headers.tar.gz`       (minimal VitaSDK C/C++/PSP2 + Clang + dn2cpp + bdwgc + Radical headers)
  - `sdk.tar.gz`           (Prebuilt Clang Engine SDK with pre-lowered engine object + VitaSDK CRT/stubs + vita_lld.ld)
  - optional `dn2cpp-wasm` (`.NET 11` Browser WebAssembly `RadicalDn2Cpp` bundle + `.NET` BCL refs)

Zero proprietary or game-specific bytes are ever placed in these artifacts.
"""

import argparse
import gzip
import hashlib
import io
import json
import os
import posixpath
import re
import stat
import tarfile
from pathlib import Path

AOT_MANIFEST_FORMAT = 1
REL_PATH_RE = re.compile(r'^[A-Za-z0-9_.+-]+(/[A-Za-z0-9_.+-]+)*$')
SHA256_RE = re.compile(r'^[0-9a-f]{64}$')
FIXED_ARTIFACT_NAMES = frozenset((
    'llvm.wasm',
    'vita-elf-create.wasm',
    'headers.tar.gz',
    'sdk.tar.gz',
    'dn2cpp-wasm.tar.gz',
))

# VitaSDK static libraries required by hosts/vita/game.cmake + hosts/vita/vita.clang.toolchain.cmake.
VITA_SDK_REQUIRED_LIBS = (
    'libgcc.a',
    'libstdc++.a',
    'libm.a',
    'libc.a',
    'libpthread.a',
    'libSceRtc_stub.a',
    'libSceSysmem_stub.a',
    'libSceKernelThreadMgr_stub.a',
    'libSceKernelModulemgr_stub.a',
    'libSceIofilemgr_stub.a',
    'libSceProcessmgr_stub.a',
    'libSceLibKernel_stub.a',
    'libSceNet_stub.a',
    'libSceNetCtl_stub.a',
    'libSceSysmodule_stub.a',
    'libSceGxm_stub.a',
    'libSceDisplay_stub.a',
    'libSceCtrl_stub.a',
    'libSceTouch_stub.a',
    'libSceAudio_stub.a',
    'libScePower_stub.a',
    'libSceAppMgr_stub.a',
    'libSceAppUtil_stub.a',
    'libSceCommonDialog_stub.a',
    'libSceShaccCg_stub.a',
    'libSceNpTrophy_stub_weak.a',
    'libSceNpManager_stub_weak.a',
    'libSceKernelDmacMgr_stub.a',
)

VITA_CRT_OBJECTS = ('crti.o', 'crtbegin.o', 'crt0.o', 'crtend.o', 'crtn.o')


def is_safe_rel_path(rel: str) -> bool:
    """Returns True only for canonical relative POSIX paths without dot segments or unsafe chars."""
    if not isinstance(rel, str) or not rel or rel.startswith('/') or rel.endswith('/') or '\\' in rel:
        return False
    if any(ord(ch) < 32 for ch in rel):
        return False
    parts = rel.split('/')
    if any(p in ('', '.', '..') for p in parts):
        return False
    if posixpath.normpath(rel) != rel:
        return False
    return bool(REL_PATH_RE.fullmatch(rel))


def _is_link_or_reparse(path: Path) -> bool:
    try:
        st = os.lstat(path)
    except OSError:
        return False
    return stat.S_ISLNK(st.st_mode) or bool(getattr(st, 'st_file_attributes', 0) & 0x400)


def _ensure_no_link_components(root: Path, rel: str) -> Path:
    cur = root
    for part in rel.split('/'):
        cur = cur / part
        if _is_link_or_reparse(cur):
            raise ValueError(f'symlink or reparse point not allowed in staged artifact path: {cur}')
    return cur


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def parse_sdk_manifest_cmake(text: str) -> dict:
    """Parses `set(KEY "VALUE")` entries emitted by hosts/vita/engine_sdk.cmake."""
    out = {}
    for m in re.finditer(r'^set\(([A-Z0-9_]+)\s+"([^"]*)"\)\s*$', text, re.MULTILINE):
        out[m.group(1)] = m.group(2)
    return out


def parse_kernel_wraps(raw_wraps: str) -> list:
    """Extracts wrapped symbol names from `-Wl,--wrap=sym;...`."""
    syms = []
    for item in raw_wraps.split(';'):
        item = item.strip()
        if not item:
            continue
        if item.startswith('-Wl,--wrap='):
            syms.append(item[len('-Wl,--wrap='):])
        elif item.startswith('--wrap='):
            syms.append(item[len('--wrap='):])
    return syms


def make_deterministic_tar_gz(entries: dict, out_path: Path) -> dict:
    """Writes a reproducible gzipped POSIX PAX tar archive from `{rel_path: bytes}`."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w', format=tarfile.PAX_FORMAT) as tf:
        for rel in sorted(entries):
            if not is_safe_rel_path(rel):
                raise ValueError(f'unsafe tar entry path: {rel!r}')
            payload = entries[rel]
            if not isinstance(payload, (bytes, bytearray)):
                raise TypeError(f'tar entry {rel!r} must be bytes')
            ti = tarfile.TarInfo(name=rel)
            ti.size = len(payload)
            ti.mtime = 0
            ti.mode = 0o644
            ti.uid = 0
            ti.gid = 0
            ti.uname = ''
            ti.gname = ''
            tf.addfile(ti, io.BytesIO(payload))
    gz_bytes = gzip.compress(buf.getvalue(), compresslevel=9, mtime=0)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(gz_bytes)
    return {
        'path': out_path.name,
        'size': len(gz_bytes),
        'sha256': sha256_bytes(gz_bytes),
        'files': len(entries),
    }


def collect_tree(root: Path, prefix: str = '') -> dict:
    """Recursively collects regular files under `root` into `{rel_path: bytes}`."""
    root = Path(root)
    if _is_link_or_reparse(root) or not root.is_dir():
        raise FileNotFoundError(f'directory not found: {root}')
    if prefix and not is_safe_rel_path(prefix):
        raise ValueError(f'unsafe prefix path: {prefix!r}')
    out = {}
    for p in sorted(root.rglob('*')):
        if _is_link_or_reparse(p):
            continue
        if not p.is_file():
            continue
        rel = p.relative_to(root).as_posix()
        full_rel = f'{prefix}/{rel}' if prefix else rel
        if not is_safe_rel_path(full_rel):
            raise ValueError(f'disallowed path in tree: {full_rel!r}')
        out[full_rel] = p.read_bytes()
    return out


def build_aot_manifest(
    out_dir: Path,
    *,
    llvm_wasm: Path,
    vita_elf_create_wasm: Path,
    headers_dir: Path,
    sdk_dir: Path,
    engine_sdk_manifest_cmake: Path | None = None,
    dn2cpp_wasm_dir: Path | None = None,
    version: str = 'dev',
) -> dict:
    """Stages hashed browser AOT toolchain artifacts and writes `aot-manifest.json`."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    artifacts = {}

    for key, src in (('llvm.wasm', Path(llvm_wasm)), ('vita-elf-create.wasm', Path(vita_elf_create_wasm))):
        if not src.is_file():
            raise FileNotFoundError(f'missing required WASM tool: {src}')
        data = src.read_bytes()
        dst = out_dir / key
        dst.write_bytes(data)
        artifacts[key] = {'path': key, 'size': len(data), 'sha256': sha256_bytes(data)}

    headers_entries = collect_tree(headers_dir)
    artifacts['headers.tar.gz'] = make_deterministic_tar_gz(headers_entries, out_dir / 'headers.tar.gz')

    sdk_entries = collect_tree(sdk_dir)
    required_sdk_paths = (
        'lib/radical_engine_prelowered.o',
        'lib/libdn2cpp_vita_runtime.a',
        'lib/libdn2cpp_vita_gc.a',
        'ld/vita_lld.ld',
        *(f'crt/{c}' for c in VITA_CRT_OBJECTS),
        *(f'lib/{lib}' for lib in VITA_SDK_REQUIRED_LIBS),
    )
    missing_sdk = [p for p in required_sdk_paths if p not in sdk_entries]
    if missing_sdk:
        raise ValueError(f'sdk_dir is missing required files: {", ".join(missing_sdk)}')
    artifacts['sdk.tar.gz'] = make_deterministic_tar_gz(sdk_entries, out_dir / 'sdk.tar.gz')

    sdk_meta = {}
    if engine_sdk_manifest_cmake is not None:
        parsed = parse_sdk_manifest_cmake(Path(engine_sdk_manifest_cmake).read_text(encoding='utf-8'))
        sdk_meta = {
            'compiler_id': parsed.get('RADICAL_SDK_COMPILER_ID', ''),
            'compiler_version': parsed.get('RADICAL_SDK_COMPILER_VERSION', ''),
            'abi_fingerprint': parsed.get('RADICAL_SDK_ABI_FINGERPRINT', ''),
            'physics3d': parsed.get('RADICAL_SDK_PHYSICS3D', 'OFF') == 'ON',
            'navmesh': parsed.get('RADICAL_SDK_NAVMESH', 'OFF') == 'ON',
            'gc_incremental': parsed.get('RADICAL_SDK_GC_INCREMENTAL', 'ON') == 'ON',
            'gc_time_slice_ms': int(parsed.get('RADICAL_SDK_GC_TIME_SLICE_MS', '3')),
            'kernel_wraps': parse_kernel_wraps(parsed.get('RADICAL_SDK_KERNEL_WRAPS', '')),
        }

    if dn2cpp_wasm_dir is not None:
        dn_entries = collect_tree(dn2cpp_wasm_dir)
        artifacts['dn2cpp-wasm.tar.gz'] = make_deterministic_tar_gz(dn_entries, out_dir / 'dn2cpp-wasm.tar.gz')

    manifest = {
        'format': AOT_MANIFEST_FORMAT,
        'version': version,
        'sdk': sdk_meta,
        'artifacts': artifacts,
    }
    (out_dir / 'aot-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    return manifest


def verify_aot_manifest(out_dir: Path) -> dict:
    """Verifies every artifact declared in `aot-manifest.json` exists within `out_dir`
    (rejecting traversal, symlinks/junctions, and path mismatches) with matching size & SHA-256."""
    out_dir = Path(out_dir)
    if _is_link_or_reparse(out_dir) or not out_dir.is_dir():
        raise ValueError(f'staging directory must be a real directory: {out_dir}')
    root_resolved = out_dir.resolve()
    manifest_path = out_dir / 'aot-manifest.json'
    if _is_link_or_reparse(manifest_path):
        raise ValueError(f'manifest must not be a symlink or reparse point: {manifest_path}')
    if not manifest_path.is_file():
        raise FileNotFoundError(f'missing {manifest_path}')
    doc = json.loads(manifest_path.read_text(encoding='utf-8'))
    if not isinstance(doc, dict) or doc.get('format') != AOT_MANIFEST_FORMAT:
        raise ValueError(f'unsupported aot-manifest format: {doc.get("format") if isinstance(doc, dict) else doc!r}')
    artifacts = doc.get('artifacts')
    if not isinstance(artifacts, dict):
        raise ValueError('aot-manifest.json missing artifacts dict')
    for req in ('llvm.wasm', 'vita-elf-create.wasm', 'headers.tar.gz', 'sdk.tar.gz'):
        if req not in artifacts:
            raise ValueError(f'aot-manifest.json missing required artifact {req!r}')
    for name, spec in artifacts.items():
        if not isinstance(spec, dict):
            raise ValueError(f'invalid artifact spec for {name!r}')
        rel = spec.get('path')
        if not is_safe_rel_path(rel):
            raise ValueError(f'invalid artifact path for {name!r}: {rel!r}')
        if name in FIXED_ARTIFACT_NAMES and rel != name:
            raise ValueError(f'fixed artifact {name!r} must have path {name!r}, got {rel!r}')
        p = _ensure_no_link_components(out_dir, rel)
        resolved = p.resolve()
        if not resolved.is_relative_to(root_resolved):
            raise ValueError(f'artifact path escapes staging directory: {rel!r}')
        if not p.is_file():
            raise FileNotFoundError(f'missing staged artifact {p}')
        want_size = spec.get('size')
        if not isinstance(want_size, int) or isinstance(want_size, bool) or want_size < 0:
            raise ValueError(f'{rel}: invalid manifest size {want_size!r}')
        sz = p.stat().st_size
        if sz != want_size:
            raise ValueError(f'{rel}: size mismatch ({sz} != {want_size})')
        digest = sha256_file(p)
        expected = spec.get('sha256')
        if not isinstance(expected, str) or not SHA256_RE.fullmatch(expected) or digest != expected:
            raise ValueError(f'{rel}: SHA-256 mismatch ({digest} != {expected})')
    return doc


def main(argv=None):
    ap = argparse.ArgumentParser(description='Package and verify Radical browser AOT toolchain artifacts.')
    ap.add_argument('--out', required=True, type=Path, help='Output directory for staged artifacts & aot-manifest.json')
    ap.add_argument('--llvm-wasm', type=Path, help='Path to slim ARM-only llvm.wasm')
    ap.add_argument('--vita-elf-create-wasm', type=Path, help='Path to vita-elf-create.wasm')
    ap.add_argument('--headers-dir', type=Path, help='Directory containing minimal VitaSDK/Clang/dn2cpp/Radical headers')
    ap.add_argument('--sdk-dir', type=Path, help='Directory containing lib/, crt/, ld/ for Prebuilt Engine SDK')
    ap.add_argument('--engine-sdk-manifest', type=Path, default=None, help='Optional sdk_manifest.cmake from engine-sdk')
    ap.add_argument('--dn2cpp-wasm-dir', type=Path, default=None, help='Optional published dn2cpp-wasm wwwroot directory')
    ap.add_argument('--version', default='dev', help='Toolchain version tag')
    ap.add_argument('--verify', action='store_true', help='Verify an existing staged --out directory')
    args = ap.parse_args(argv)

    if args.verify:
        doc = verify_aot_manifest(args.out)
        print(f'verified aot-manifest.json ({len(doc["artifacts"])} artifacts, version={doc.get("version")})')
        return 0

    for flag, val in (
        ('--llvm-wasm', args.llvm_wasm),
        ('--vita-elf-create-wasm', args.vita_elf_create_wasm),
        ('--headers-dir', args.headers_dir),
        ('--sdk-dir', args.sdk_dir),
    ):
        if val is None:
            ap.error(f'{flag} is required when not using --verify')

    doc = build_aot_manifest(
        args.out,
        llvm_wasm=args.llvm_wasm,
        vita_elf_create_wasm=args.vita_elf_create_wasm,
        headers_dir=args.headers_dir,
        sdk_dir=args.sdk_dir,
        engine_sdk_manifest_cmake=args.engine_sdk_manifest,
        dn2cpp_wasm_dir=args.dn2cpp_wasm_dir,
        version=args.version,
    )
    print(f'staged {len(doc["artifacts"])} AOT toolchain artifacts into {args.out}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
