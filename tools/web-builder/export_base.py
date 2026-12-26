"""Generic verified Vita web-base exporter for Radical browser VPK builders.

A Radical game port's browser builder needs the prebuilt Vita executable and metadata (`eboot.bin`, `param.sfo`,
`il2cpp_data/`), Unity type-tree schemas, and a self-contained `app0:/` `radical-game.txt`. This module verifies
the VPK's full provenance chain (`vpk` -> `package` -> `build-info.json`, VPK SHA-256, game pack digest, build
identity, Radical source digest, and `param.sfo` `TITLE_ID`) before extracting anything, and exports a versioned
`base-manifest.json` with `{path, size, sha256}` for every base file.

Nothing game-specific lives here: ports supply their own game pack, browser UI, asset transforms and LiveArea art.
"""

import hashlib
import importlib.util
import io
import json
import os
import re
import secrets
import shutil
import stat
import struct
import sys
import zipfile
from pathlib import Path

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
RECOVERED_TOOLS = REPO / 'tools' / 'recovered'


def _load_private_module(alias, path):
    mod = sys.modules.get(alias)
    if mod is not None:
        return mod
    spec = importlib.util.spec_from_file_location(alias, path)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[alias] = mod
    spec.loader.exec_module(mod)
    return mod


pack_mod = _load_private_module('_radical_web_recovered_pack', RECOVERED_TOOLS / 'pack.py')
vita_mod = _load_private_module('_radical_web_recovered_vita', RECOVERED_TOOLS / 'vita.py')

API_JSON = REPO / 'tools' / 'api.json'
BASE_MANIFEST_FORMAT = 1
AOT_BACKENDS = frozenset(('il2cpp', 'dn2cpp'))
REL_PATH_RE = re.compile(r'^[A-Za-z0-9_.-]+(/[A-Za-z0-9_.-]+)*$')
SCHEMA_NAME_RE = re.compile(r'^[A-Za-z0-9_.-]+$')
SFO_MAGIC = b'\x00PSF'
# The pre-compiled GXP shader cache a vpk stage packs (tools/recovered/vita.py): one file, or a folder of .gxp files.
SHADER_CACHES = ('shader-cache.bin', 'shader-cache')


class ExportError(Exception):
    pass


def _sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, 'rb') as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def _is_link_or_reparse(path):
    try:
        st = os.lstat(path)
    except OSError:
        return False
    return stat.S_ISLNK(st.st_mode) or bool(getattr(st, 'st_file_attributes', 0) & 0x400)


def _read_regular_bytes(path):
    """Reads a regular file once (refusing symlinks, reparse points, directories, and concurrent replacement)."""
    p = Path(path)
    try:
        before = os.lstat(p)
    except OSError as exc:
        raise ExportError(f'{p}: {exc.strerror or exc}') from None
    if not stat.S_ISREG(before.st_mode) or _is_link_or_reparse(p):
        raise ExportError(f'{p}: not a regular file (a link, reparse point, or directory)')
    data = p.read_bytes()
    after = os.lstat(p)
    if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns) or len(data) != before.st_size:
        raise ExportError(f'{p}: changed while it was read')
    return data


def _paths_overlap(a, b):
    a_norm = Path(os.path.normcase(str(Path(a).resolve())))
    b_norm = Path(os.path.normcase(str(Path(b).resolve())))
    return a_norm == b_norm or a_norm in b_norm.parents or b_norm in a_norm.parents


def strict_inside_work(out_path, work_root, forbidden_roots=()):
    """Resolves `out_path` and requires it to be a strict descendant of `work_root` (never `work_root` itself)
    and disjoint from every path in `forbidden_roots` (so staging can never delete `work/` or its own inputs)."""
    work = Path(work_root).resolve()
    out = Path(out_path).resolve()
    work_norm = Path(os.path.normcase(str(work)))
    out_norm = Path(os.path.normcase(str(out)))
    if out_norm == work_norm:
        raise ExportError(f'refusing to write directly to {work}: choose a subfolder inside it (e.g. work/web-site)')
    if work_norm not in out_norm.parents:
        raise ExportError(f'refusing to write {out}: outside {work}')
    for forbidden in forbidden_roots:
        if forbidden is None:
            continue
        f_resolved = Path(forbidden).resolve()
        if _paths_overlap(out, f_resolved):
            raise ExportError(f'refusing to write {out}: overlaps input path {f_resolved}')
    return out


def stage_into_temp_and_swap(out_dir, build_fn):
    """Builds into a unique sibling temp folder and replaces `out_dir` only after `build_fn(tmp)` succeeds.

    If `build_fn` raises, any previous directory at `out_dir` is left untouched and the temp folder is removed.
    """
    out = Path(out_dir)
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.parent / f'.{out.name}.tmp-{secrets.token_hex(6)}'
    backup = None
    try:
        tmp.mkdir(parents=False, exist_ok=False)
        result = build_fn(tmp)
        if out.exists():
            backup = out.parent / f'.{out.name}.old-{secrets.token_hex(6)}'
            os.replace(out, backup)
        os.replace(tmp, out)
        tmp = None
    except BaseException:
        if backup is not None and backup.exists() and not out.exists():
            try:
                os.replace(backup, out)
            except OSError:
                pass
        if tmp is not None and tmp.exists():
            shutil.rmtree(tmp, ignore_errors=True)
        raise
    else:
        if backup is not None and backup.exists():
            shutil.rmtree(backup, ignore_errors=True)
        return result


def read_sfo_title_id(sfo_bytes):
    """Extracts TITLE_ID from a PS Vita param.sfo binary (`\\x00PSF`). Raises ExportError if malformed or missing."""
    if len(sfo_bytes) < 20 or sfo_bytes[:4] != SFO_MAGIC:
        raise ExportError('param.sfo: invalid PSF magic or truncated header')
    _ver, key_off, data_off, count = struct.unpack_from('<IIII', sfo_bytes, 4)
    if key_off > len(sfo_bytes) or data_off > len(sfo_bytes) or 20 + count * 16 > len(sfo_bytes):
        raise ExportError('param.sfo: table offsets past end of file')
    for i in range(count):
        k_rel, fmt, used_len, max_len, d_rel = struct.unpack_from('<HHIII', sfo_bytes, 20 + i * 16)
        k_start = key_off + k_rel
        k_end = sfo_bytes.find(b'\x00', k_start)
        if k_start >= len(sfo_bytes) or k_end < 0:
            raise ExportError(f'param.sfo: unterminated key at entry {i}')
        key = sfo_bytes[k_start:k_end].decode('ascii', errors='replace')
        if key != 'TITLE_ID':
            continue
        # 0x0204 = UTF-8 null-terminated string, 0x0004 = UTF-8 special
        if fmt not in (0x0204, 0x0004):
            raise ExportError(f'param.sfo: TITLE_ID has unexpected format 0x{fmt:04x}')
        d_start = data_off + d_rel
        d_end = d_start + min(used_len, max_len)
        if d_start > len(sfo_bytes) or d_end > len(sfo_bytes):
            raise ExportError('param.sfo: TITLE_ID value past end of file')
        val = sfo_bytes[d_start:d_end].split(b'\x00', 1)[0].decode('ascii', errors='replace')
        if not pack_mod.TITLE_ID.fullmatch(val):
            raise ExportError(f'param.sfo: invalid TITLE_ID {val!r}')
        return val
    raise ExportError('param.sfo: missing TITLE_ID entry')


# Exact VitaSDK vita-mksfoex default schema (keys sorted in ASCII order, fixed max field sizes).
_SFO_SCHEMA = (
    ('APP_VER', 0x0204, 8),
    ('ATTRIBUTE', 0x0404, 4),
    ('ATTRIBUTE2', 0x0404, 4),
    ('ATTRIBUTE_MINOR', 0x0404, 4),
    ('BOOT_FILE', 0x0204, 32),
    ('CATEGORY', 0x0204, 4),
    ('CONTENT_ID', 0x0204, 48),
    ('EBOOT_APP_MEMSIZE', 0x0404, 4),
    ('EBOOT_ATTRIBUTE', 0x0404, 4),
    ('EBOOT_PHY_MEMSIZE', 0x0404, 4),
    ('LAREA_TYPE', 0x0404, 4),
    ('NP_COMMUNICATION_ID', 0x0204, 16),
    ('PARENTAL_LEVEL', 0x0404, 4),
    ('PSP2_DISP_VER', 0x0204, 8),
    ('PSP2_SYSTEM_VER', 0x0404, 4),
    ('STITLE', 0x0204, 52),
    ('TITLE', 0x0204, 128),
    ('TITLE_ID', 0x0204, 12),
    ('VERSION', 0x0204, 8),
)


def make_param_sfo(
    title,
    title_id,
    *,
    short_title=None,
    app_ver='01.00',
    extended_memory=True,
    attribute=0x00008000,
    attribute_minor=0x00000010,
    category='gd',
):
    """Generates a deterministic PS Vita `param.sfo` matching `vita-mksfoex` byte-for-byte.

    Matches `hosts/vita/game.cmake`:
      `vita-mksfoex [-d ATTRIBUTE2=12] -s APP_VER=01.00 -s TITLE_ID=<id> [-s STITLE=<short>] <title>`
    so open-source browser builders can stage `param.sfo` without requiring a VitaSDK installation.
    """
    if not isinstance(title_id, str) or not pack_mod.TITLE_ID.fullmatch(title_id):
        raise ExportError(f'param.sfo: invalid title_id {title_id!r}')
    if not isinstance(title, str) or not title or '\x00' in title:
        raise ExportError('param.sfo: title must be a non-empty string without NUL bytes')
    explicit_short = short_title is not None and short_title != ''
    if short_title is not None and not isinstance(short_title, str):
        raise ExportError('param.sfo: short_title must be a string or None')
    stitle = short_title if explicit_short else title
    if not isinstance(stitle, str) or not stitle or '\x00' in stitle:
        raise ExportError('param.sfo: short_title must be a string without NUL bytes')
    if not isinstance(extended_memory, bool):
        raise ExportError(f'param.sfo: extended_memory must be a bool, got {extended_memory!r}')
    if not isinstance(app_ver, str) or not app_ver or '\x00' in app_ver:
        raise ExportError(f'param.sfo: invalid app_ver {app_ver!r}')
    if not isinstance(category, str) or not category or '\x00' in category:
        raise ExportError(f'param.sfo: invalid category {category!r}')
    for name, val in (('attribute', attribute), ('attribute_minor', attribute_minor)):
        if not isinstance(val, int) or isinstance(val, bool) or not 0 <= val <= 0xFFFFFFFF:
            raise ExportError(f'param.sfo: invalid {name} {val!r}')

    values = {
        'APP_VER': app_ver,
        'ATTRIBUTE': attribute,
        'ATTRIBUTE2': 12 if extended_memory else 0,
        'ATTRIBUTE_MINOR': attribute_minor,
        'BOOT_FILE': '',
        'CATEGORY': category,
        'CONTENT_ID': '',
        'EBOOT_APP_MEMSIZE': 0,
        'EBOOT_ATTRIBUTE': 0,
        'EBOOT_PHY_MEMSIZE': 0,
        'LAREA_TYPE': 0,
        'NP_COMMUNICATION_ID': '',
        'PARENTAL_LEVEL': 0,
        'PSP2_DISP_VER': '00.000',
        'PSP2_SYSTEM_VER': 0,
        'STITLE': stitle,
        'TITLE': title,
        'TITLE_ID': title_id,
        'VERSION': '00.00',
    }

    keys_buf = bytearray()
    data_buf = bytearray()
    index_buf = bytearray()
    for key, fmt, schema_max_len in _SFO_SCHEMA:
        val = values[key]
        k_off = len(keys_buf)
        keys_buf += key.encode('ascii') + b'\x00'
        d_off = len(data_buf)
        if fmt == 0x0404:
            raw = struct.pack('<I', val)
            used_len = 4
            max_len = schema_max_len
            data_buf += raw
        else:
            raw = val.encode('utf-8') + b'\x00'
            if len(raw) > schema_max_len:
                raise ExportError(
                    f'param.sfo: {key} is {len(raw) - 1} UTF-8 bytes; at most {schema_max_len - 1} fit'
                )
            used_len = len(raw)
            # vita-mksfoex -s STITLE=... sets max_len to the 4-byte-aligned used length,
            # whereas default STITLE (copied from positional <title>) keeps the 52-byte slot.
            max_len = (used_len + 3) & ~3 if (key == 'STITLE' and explicit_short) else schema_max_len
            data_buf += raw.ljust(max_len, b'\x00')
        index_buf += struct.pack('<HHIII', k_off, fmt, used_len, max_len, d_off)

    while len(keys_buf) & 3:
        keys_buf += b'\x00'
    key_table_off = 20 + len(index_buf)
    data_table_off = key_table_off + len(keys_buf)
    header = struct.pack('<4sIIII', SFO_MAGIC, 0x00000101, key_table_off, data_table_off, len(_SFO_SCHEMA))
    return bytes(header + index_buf + keys_buf + data_buf)


def make_packaged_game_txt(game_pack, layout='app0', texture_pack_rel=None, shader_cache=None):
    """Generates `radical-game.txt` for a self-contained VPK (`layout="app0"`).

    `texture_pack_rel`, if given, must be a plain relative POSIX path inside the VPK (e.g.
    `"texture-pack-f8/manifest.bin"`), which becomes `texture_pack app0:/<texture_pack_rel>`.
    A pack that names Cg programs (`vita.cg_programs`) gets `cg_programs app0:/cg/cg-programs.txt`: the VPK's own
    copy, which the package stage put there (docs/vita-shaders.md).
    `shader_cache`, if given, is the VPK's pre-compiled GXP cache (`shader-cache.bin`, or the `shader-cache` folder),
    which becomes `shader_cache app0:/<shader_cache>`, as the vpk stage's own configuration names it.
    """
    if layout != 'app0':
        raise ExportError(f'unsupported packaged layout {layout!r} (expected "app0")')
    if not game_pack.vita:
        raise ExportError(f'game pack {game_pack.name!r} has no vita section')
    v = game_pack.vita
    if not pack_mod.TITLE_ID.fullmatch(v.title_id or ''):
        raise ExportError(f'invalid title_id {v.title_id!r}')
    if v.platform not in pack_mod.VITA_PLATFORMS:
        raise ExportError(f'invalid platform {v.platform!r}')
    lines = [
        '# Self-contained VPK configuration (generated by Radical tools/web-builder).',
        f'title_id {v.title_id}',
        f'title {v.title}',
    ]
    if v.short_title:
        lines.append(f'short_title {v.short_title}')
    lines.extend([
        'data app0:/data',
        'schemas app0:/typetrees',
        f'platform {v.platform}',
    ])
    if texture_pack_rel:
        if (not isinstance(texture_pack_rel, str)
                or not REL_PATH_RE.fullmatch(texture_pack_rel)
                or '..' in texture_pack_rel.split('/')
                or '.' in texture_pack_rel.split('/')):
            raise ExportError(f'invalid texture_pack_rel {texture_pack_rel!r}')
        lines.append(f'texture_pack app0:/{texture_pack_rel}')
    if getattr(v, 'cg_programs', None):
        lines.append(f'cg_programs app0:/cg/{pack_mod.CG_MANIFEST}')
    if shader_cache:
        if shader_cache not in SHADER_CACHES:
            raise ExportError(f'invalid shader_cache {shader_cache!r}')
        lines.append(f'shader_cache app0:/{shader_cache}')
    if getattr(v, 'env', None):
        try:
            lines.extend(pack_mod.vita_env_lines(v.env))
        except pack_mod.PackError as exc:
            raise ExportError(str(exc)) from None
    lines.append('')
    return '\n'.join(lines).encode('utf-8')


def _radical_sources_digest(radical_root):
    """Recomputes vita.py's radical_sources content digest for `radical_root`."""
    old_repo = vita_mod.REPO
    vita_mod.REPO = Path(radical_root).resolve()
    try:
        return vita_mod.content_digest(vita_mod.source_files())
    except vita_mod.Failed as exc:
        raise ExportError(f'cannot hash Radical sources at {radical_root}: {exc}') from None
    finally:
        vita_mod.REPO = old_repo


def verify_vpk_provenance(vpk_path, game_pack, build_name, radical_root=REPO, require_current_radical=True):
    """Verifies a `vpk` stage's `radical_vita_game.vpk` against its full provenance chain and game pack.

    Checks:
      1. Regular file (no symlinks/reparse points) read once, SHA-256 matches `vpk/provenance.json`.
      2. `vpk/provenance.json`: format 1, stage `vpk`, arch `armv7`, config `Release`, pack name & digest,
         `vita_build.title_id == game_pack.vita.title_id`, and (if `require_current_radical`) `radical_sources`
         matches `radical_root`.
      3. Predecessor `package/provenance.json`: SHA-256 matches `vpk.after`, stage `package`, arch `armv7`,
         pack name & digest.
      4. `package/build-info.json`: SHA-256 matches `package.outputs["build-info.json"]`, `game_build == build_name`,
         `vita.title_id == game_pack.vita.title_id`.
      5. `sce_sys/param.sfo` inside the verified VPK bytes has `TITLE_ID == game_pack.vita.title_id`.

    Returns `(vpk_bytes, provenance_summary)`.
    """
    if not game_pack.vita:
        raise ExportError(f'game pack {game_pack.name!r} has no vita section')
    vpk = Path(vpk_path)
    if vpk.name != 'radical_vita_game.vpk':
        raise ExportError(f'{vpk}: expected radical_vita_game.vpk from build.py --arch armv7 vpk')
    vpk_dir = vpk.parent
    pkg_dir = vpk_dir.parent
    for d in (vpk_dir, pkg_dir):
        if _is_link_or_reparse(d):
            raise ExportError(f'{d}: a link or reparse point')

    vpk_rec_path = vpk_dir / 'provenance.json'
    vpk_rec_bytes = _read_regular_bytes(vpk_rec_path)
    try:
        vpk_rec = json.loads(vpk_rec_bytes.decode('utf-8'))
    except ValueError as exc:
        raise ExportError(f'{vpk_rec_path}: unreadable JSON ({exc})') from None

    for key, want in (('format', 1), ('stage', 'vpk'), ('arch', 'armv7'), ('config', 'Release')):
        if vpk_rec.get(key) != want:
            raise ExportError(f'{vpk_rec_path}: {key} is {vpk_rec.get(key)!r}, expected {want!r}')
    rec_pack = vpk_rec.get('pack') or {}
    if rec_pack.get('name') != game_pack.name or rec_pack.get('digest') != game_pack.digest:
        raise ExportError(
            f'{vpk_rec_path}: built for pack {rec_pack.get("name")!r} ({rec_pack.get("digest")!r}), '
            f'not {game_pack.name!r} ({game_pack.digest})'
        )
    vb = vpk_rec.get('vita_build') or {}
    if vb.get('title_id') != game_pack.vita.title_id:
        raise ExportError(
            f'{vpk_rec_path}: title_id {vb.get("title_id")!r} != pack {game_pack.vita.title_id!r}'
        )

    dn_source = vb.get('dn2cpp_source')
    if isinstance(dn_source, dict) and not dn_source.get('pinned', True):
        raise ExportError(
            f'{vpk_rec_path}: built with an unpinned dn2cpp checkout (RADICAL_DN2CPP_UNPINNED=1); '
            'a published base must come from the pinned dn2cpp (docs/aot-runtime.md)'
        )

    vpk_sources = (vpk_rec.get('toolchain') or {}).get('radical_sources')
    if not isinstance(vpk_sources, str) or len(vpk_sources) != 64:
        raise ExportError(f'{vpk_rec_path}: missing toolchain.radical_sources digest')
    if require_current_radical:
        cur_sources = _radical_sources_digest(radical_root)
        if vpk_sources != cur_sources:
            raise ExportError(
                f'{vpk_rec_path}: built from Radical sources {vpk_sources[:12]}..., '
                f'but {radical_root} has {cur_sources[:12]}...; rebuild the VPK first'
            )

    listed_vpk_sha = (vpk_rec.get('outputs') or {}).get('radical_vita_game.vpk')
    if not listed_vpk_sha:
        raise ExportError(f'{vpk_rec_path}: lists no outputs["radical_vita_game.vpk"]')
    vpk_bytes = _read_regular_bytes(vpk)
    vpk_sha = _sha256_bytes(vpk_bytes)
    if vpk_sha != listed_vpk_sha:
        raise ExportError(f'{vpk}: SHA-256 {vpk_sha} does not match provenance {listed_vpk_sha}')

    # Predecessor link: package stage provenance.json
    pkg_rec_path = pkg_dir / 'provenance.json'
    pkg_rec_bytes = _read_regular_bytes(pkg_rec_path)
    pkg_rec_sha = _sha256_bytes(pkg_rec_bytes)
    if pkg_rec_sha != vpk_rec.get('after'):
        raise ExportError(
            f'{vpk_rec_path}: after={vpk_rec.get("after")!r} does not match {pkg_rec_path} ({pkg_rec_sha})'
        )
    try:
        pkg_rec = json.loads(pkg_rec_bytes.decode('utf-8'))
    except ValueError as exc:
        raise ExportError(f'{pkg_rec_path}: unreadable JSON ({exc})') from None
    for key, want in (('format', 1), ('stage', 'package'), ('arch', 'armv7'), ('config', 'Release')):
        if pkg_rec.get(key) != want:
            raise ExportError(f'{pkg_rec_path}: {key} is {pkg_rec.get(key)!r}, expected {want!r}')
    pkg_pack = pkg_rec.get('pack') or {}
    if pkg_pack.get('name') != game_pack.name or pkg_pack.get('digest') != game_pack.digest:
        raise ExportError(f'{pkg_rec_path}: pack mismatch with {game_pack.name!r}')
    # The game's Cg programs aren't in the pack's digest: the package's fingerprint of them must be the pack's files'
    # as they are now (pack.py cg_digest), and so must the VPK's cg/ (checked below).
    want_cg = None
    if game_pack.vita.cg_programs:
        try:
            want_cg = pack_mod.cg_programs_digest(game_pack.vita.cg_programs)
        except pack_mod.PackError as exc:
            raise ExportError(str(exc)) from None
    if pkg_rec.get('cg_programs') != want_cg:
        raise ExportError(
            f'{pkg_rec_path}: made with other Cg programs than {game_pack.vita.cg_programs or "none"} '
            '(a .cg file or the manifest changed since); run the package and vpk stages again'
        )

    # Verify build-info.json recorded by the package stage
    bi_path = pkg_dir / 'build-info.json'
    bi_bytes = _read_regular_bytes(bi_path)
    bi_sha = _sha256_bytes(bi_bytes)
    listed_bi = (pkg_rec.get('outputs') or {}).get('build-info.json')
    if bi_sha != listed_bi:
        raise ExportError(f'{bi_path}: SHA-256 {bi_sha} does not match package provenance {listed_bi!r}')
    try:
        build_info = json.loads(bi_bytes.decode('utf-8'))
    except ValueError as exc:
        raise ExportError(f'{bi_path}: unreadable JSON ({exc})') from None
    if build_info.get('game_build') != build_name:
        raise ExportError(
            f'{bi_path}: game_build is {build_info.get("game_build")!r}, not checked build {build_name!r}'
        )
    if (build_info.get('vita') or {}).get('title_id') != game_pack.vita.title_id:
        raise ExportError(f'{bi_path}: vita.title_id does not match {game_pack.vita.title_id!r}')

    vpk_backend = vpk_rec.get('backend') or 'il2cpp'
    pkg_backend = pkg_rec.get('backend') or 'il2cpp'
    bi_backend = build_info.get('backend') or 'il2cpp'
    for src_name, val in (('vpk provenance', vpk_backend), ('package provenance', pkg_backend), ('build-info.json', bi_backend)):
        if val not in AOT_BACKENDS:
            raise ExportError(f'{src_name}: unsupported AOT backend {val!r}')
    if len({vpk_backend, pkg_backend, bi_backend}) != 1:
        raise ExportError(
            f'AOT backend mismatch across provenance records '
            f'(vpk={vpk_backend!r}, package={pkg_backend!r}, build-info={bi_backend!r})'
        )
    aot_backend = vpk_backend

    # Verify param.sfo inside the verified VPK bytes matches title_id and backend layout
    try:
        with zipfile.ZipFile(io.BytesIO(vpk_bytes), 'r') as zf:
            names = set(zf.namelist())
            required_members = ['eboot.bin', 'sce_sys/param.sfo']
            if aot_backend == 'il2cpp':
                required_members.append('il2cpp_data/Metadata/global-metadata.dat')
            for req in required_members:
                if req not in names:
                    raise ExportError(f'{vpk}: missing required VPK member {req}')
            if aot_backend == 'dn2cpp' and any(n.startswith('il2cpp_data/') for n in names):
                raise ExportError(f'{vpk}: dn2cpp VPK must not contain Unity il2cpp_data/ members')
            if game_pack.vita.cg_programs and f'cg/{pack_mod.CG_MANIFEST}' not in names:
                raise ExportError(f'{vpk}: the pack names Cg programs, but the VPK has no cg/{pack_mod.CG_MANIFEST}; '
                                  'run the package and vpk stages again')
            vpk_cg = [(n[len('cg/'):], zf.read(n)) for n in sorted(names) if n.startswith('cg/') and not n.endswith('/')]
            if (pack_mod.cg_digest(vpk_cg) if vpk_cg else None) != want_cg:
                raise ExportError(f"{vpk}: its cg/ is not the pack's Cg programs as they are now; run the package and "
                                  'vpk stages again')
            sfo_tid = read_sfo_title_id(zf.read('sce_sys/param.sfo'))
    except zipfile.BadZipFile as exc:
        raise ExportError(f'{vpk}: not a valid VPK zip ({exc})') from None
    if sfo_tid != game_pack.vita.title_id:
        raise ExportError(f'{vpk}: sce_sys/param.sfo TITLE_ID is {sfo_tid!r}, not {game_pack.vita.title_id!r}')

    summary = {
        'aot_backend': aot_backend,
        'vpk_sha256': vpk_sha,
        'vpk_provenance_sha256': _sha256_bytes(vpk_rec_bytes),
        'package_provenance_sha256': pkg_rec_sha,
        'recover_provenance_sha256': (build_info.get('provenance') or {}).get('recover'),
        'radical_sources': vpk_sources,
        'dn2cpp_source': dn_source if isinstance(dn_source, dict) else None,
        'pack_name': game_pack.name,
        'pack_digest': game_pack.digest,
        'game_build': build_name,
        'title_id': game_pack.vita.title_id,
    }
    return vpk_bytes, summary


def _load_api():
    return json.loads(API_JSON.read_text(encoding='utf-8'))


def export_web_base(pack_path, vpk_path, build_name, schemas_dir, schema_versions, out_base_dir,
                    radical_root=REPO, texture_pack_rel=None, version='dev',
                    require_current_radical=True, layout='app0', env=None, client_cg_jobs=False):
    """Verifies `vpk_path` and exports the generic Vita web-builder base into `out_base_dir`.

    Writes:
      eboot.bin
      param.sfo
      il2cpp_data/...
      cg/... (the game's Cg programs, when the VPK has them)
      cg-jobs.bin (first-launch Cg shader jobs, when present and `client_cg_jobs` is False)
      builtin-cg.json (Radical's plain built-in Cg manifest, when `client_cg_jobs` is True)
      shader-cache.bin or shader-cache/... (the pre-compiled GXP shader cache, when the VPK has it and
        `client_cg_jobs` is False; refused when `client_cg_jobs` is True)
      typetrees/<ver>.bin (for each ver in schema_versions)
      radical-game.txt (self-contained app0:/ config)
      version.txt
      base-manifest.json (versioned descriptor with {path, size, sha256} for every file above)

    Returns the base-manifest dict.
    """
    try:
        game_pack = pack_mod.load(str(pack_path), env=env)
    except pack_mod.PackError as exc:
        raise ExportError(f'invalid game pack {pack_path}: {exc}') from None

    vpk_bytes, prov = verify_vpk_provenance(
        vpk_path, game_pack, build_name, radical_root=radical_root, require_current_radical=require_current_radical
    )
    with zipfile.ZipFile(io.BytesIO(vpk_bytes), 'r') as zf:
        names = set(zf.namelist())
    has_cache_bin = 'shader-cache.bin' in names
    has_cache_dir = any(n == 'shader-cache' or n.startswith('shader-cache/') for n in names)
    shader_cache = 'shader-cache.bin' if has_cache_bin else ('shader-cache' if has_cache_dir else None)
    if client_cg_jobs and shader_cache is not None:
        raise ExportError(
            f'{vpk_path}: client_cg_jobs=True refuses VPKs containing a pre-compiled GXP shader cache '
            f'({shader_cache}); rebuild the VPK without --precompile-shaders / --vita-shader-cache'
        )
    cfg_bytes = make_packaged_game_txt(
        game_pack, layout=layout, texture_pack_rel=texture_pack_rel,
        shader_cache=None if client_cg_jobs else shader_cache,
    )

    builtin_cg_bytes = None
    if client_cg_jobs:
        export_builtin_mod = _load_private_module(
            '_radical_web_export_builtin_cg', HERE / 'export_builtin_cg.py'
        )
        try:
            builtin_cg_bytes = export_builtin_mod.export_builtin_cg_bytes(radical_root)
        except export_builtin_mod.ExportBuiltinCgError as exc:
            raise ExportError(f'cannot export builtin-cg.json: {exc}') from None

    schemas_root = Path(schemas_dir)
    schema_blobs = []
    for ver in schema_versions:
        name = ver if ver.endswith('.bin') else f'{ver}.bin'
        if not SCHEMA_NAME_RE.fullmatch(name):
            raise ExportError(f'invalid schema name {ver!r}')
        schema_blobs.append((f'typetrees/{name}', _read_regular_bytes(schemas_root / name)))

    api = _load_api()

    def _populate(stage_dir):
        exported = []

        def write_entry(rel_path, data):
            dst = stage_dir / rel_path
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(data)
            exported.append({'path': rel_path, 'size': len(data), 'sha256': _sha256_bytes(data)})

        with zipfile.ZipFile(io.BytesIO(vpk_bytes), 'r') as zf:
            write_entry('eboot.bin', zf.read('eboot.bin'))
            write_entry('param.sfo', zf.read('sce_sys/param.sfo'))
            for info in sorted(zf.infolist(), key=lambda x: x.filename):
                if info.is_dir():
                    continue
                if client_cg_jobs and (
                    info.filename == 'cg-jobs.bin'
                    or info.filename == 'shader-cache.bin'
                    or info.filename == 'shader-cache'
                    or info.filename.startswith('shader-cache/')
                ):
                    continue
                if not (info.filename.startswith(('il2cpp_data/', 'cg/', 'shader-cache/'))
                        or info.filename in ('shader-cache.bin', 'cg-jobs.bin')):
                    continue
                if '..' in info.filename.split('/') or not REL_PATH_RE.fullmatch(info.filename):
                    raise ExportError(f'{vpk_path}: unsafe member path {info.filename!r}')
                write_entry(info.filename, zf.read(info.filename))

        if builtin_cg_bytes is not None:
            write_entry('builtin-cg.json', builtin_cg_bytes)

        for rel_path, blob in schema_blobs:
            write_entry(rel_path, blob)

        write_entry('radical-game.txt', cfg_bytes)
        write_entry('version.txt', (str(version).strip() + '\n').encode('utf-8'))

        manifest = {
            'format': BASE_MANIFEST_FORMAT,
            'api': {k: api[k] for k in ('pipeline', 'vita_target', 'texture_pack', 'web_builder') if k in api},
            'aot_backend': prov['aot_backend'],
            'layout': layout,
            'title_id': game_pack.vita.title_id,
            'title': game_pack.vita.title,
            'platform': game_pack.vita.platform,
            'build': build_name,
            'provenance': prov,
            'files': exported,
        }
        (stage_dir / 'base-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
        return manifest

    return stage_into_temp_and_swap(Path(out_base_dir), _populate)
