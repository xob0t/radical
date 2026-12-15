"""Clean-room MIT PS Vita TRP v2 packager, validator, and VPK trophy injector.

Pyodide-safe (uses Python standard library + Pillow for PNG dimension checks).
Implements the public Sony TRP v2 container format (big-endian 64-byte header with whole-file
SHA-1, 64-byte entry table, 16-byte aligned payloads) and TROPCONF.SFM / TROP.SFM / TROP_XX.SFM
XML schemas for PS Vita native trophies (SceNpTrophy).
"""

import hashlib
import hmac
import io
import os
import re
import secrets
import stat
import struct
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path
from xml.sax.saxutils import escape as xml_escape

TRP_MAGIC = 0xDCA24D00
TRP_VERSION = 2
TRP_HEADER_SIZE = 64
TRP_ENTRY_SIZE = 64
TRP_ALIGN = 16
TRP_SHA1_OFFSET = 28
TRP_SHA1_SIZE = 20
TRP_HEADER_FMT = '>IIQIII20s16s'
TRP_ENTRY_FMT = '>32sQQI12s'

TRP_MAX_TROPHIES = 128
NP_COMM_ID_RE = re.compile(r'^[A-Z0-9]{9}_[0-9]{2}$')
TROPHIES_VERSION_RE = re.compile(r'^[0-9]{2}\.[0-9]{2}$')
ENTRY_NAME_RE = re.compile(r'^[A-Za-z0-9_.-]{1,31}$')

ICON0_SIZE = (320, 176)
TROPHY_ICON_SIZE = (240, 240)

# SceSystemParamLang 2-digit language codes supported on PS Vita (00=JP .. 19=TR).
VALID_LANG_CODES = frozenset(f'{i:02d}' for i in range(20))

TROPHY_POINTS = {'P': 0, 'G': 90, 'S': 30, 'B': 15}
POLICY_BUDGETS = {
    'large': (950, 1050),
    'small': (285, 315),
}

# Every SFM in a Vita trophy pack (TROPCONF.SFM, TROP.SFM, TROP_XX.SFM) starts with this comment: the firmware
# reads the signature out of it before anything else (NoTrpDrm only skips checking it). A TROP.SFM that starts with
# an `<?xml ...?>` declaration instead is rejected during setup with NP-8435-0 (0x805520F3) on a real console,
# even with NoTrpDrm; Vita3K doesn't check. The 320 placeholder characters stand for the 160-byte signature in hex.
SIGNATURE_PLACEHOLDER = '<!--Sce-Np-Trophy-Signature: ' + ('x' * 320) + '-->\n'
SFM_PLATFORM = 'psp2'

TITLE_MAX_BYTES = 127
TITLE_MAX_LINES = 3
DETAIL_MAX_BYTES = 1023
NAME_MAX_BYTES = 127
NAME_MAX_LINES = 1


class TrpError(ValueError):
    """Raised when a trophy configuration, image, TRP container, or VPK injection is invalid."""


def _align_up(value, alignment=TRP_ALIGN):
    return (value + alignment - 1) & ~(alignment - 1)


def _xml_text(value):
    # Escape only '&', '<', '>' in element text; Sony's SFM parser (psp2pubcmd) rejects
    # '&apos;' and '&quot;' with "Invalid XML text(&)", whereas literal quotes are valid XML text.
    return xml_escape(value)


def _check_text(value, field, *, max_bytes, max_lines=None, allow_empty=False):
    if not isinstance(value, str):
        raise TrpError(f'{field}: expected str, got {type(value).__name__}')
    if not allow_empty and not value:
        raise TrpError(f'{field}: must not be empty')
    for ch in value:
        code = ord(ch)
        if code == 0 or (code < 0x20 and ch != '\n'):
            raise TrpError(f'{field}: contains forbidden control character U+{code:04X}')
    encoded = value.encode('utf-8')
    if len(encoded) > max_bytes:
        raise TrpError(f'{field}: {len(encoded)} UTF-8 bytes exceeds Vita limit of {max_bytes}')
    if max_lines is not None:
        lines = value.split('\n')
        if len(lines) > max_lines:
            raise TrpError(f'{field}: {len(lines)} lines exceeds Vita limit of {max_lines}')
    return value


def _normalize_hidden(raw, tid):
    if isinstance(raw, bool):
        return 'yes' if raw else 'no'
    if raw in ('yes', 'no'):
        return raw
    raise TrpError(f'trophy {tid:03d}: hidden must be bool or "yes"/"no", got {raw!r}')


def _order_and_validate_ids(trophies):
    if not isinstance(trophies, (list, tuple)) or not trophies:
        raise TrpError('trophies must be a non-empty sequence')
    if len(trophies) > TRP_MAX_TROPHIES:
        raise TrpError(f'trophies count {len(trophies)} exceeds maximum {TRP_MAX_TROPHIES}')
    by_id = {}
    for idx, entry in enumerate(trophies):
        if not isinstance(entry, dict):
            raise TrpError(f'trophy entry #{idx}: expected dict, got {type(entry).__name__}')
        if 'id' not in entry:
            raise TrpError(f'trophy entry #{idx}: missing "id"')
        tid = entry['id']
        if isinstance(tid, bool) or not isinstance(tid, int):
            raise TrpError(f'trophy entry #{idx}: id must be int, got {tid!r}')
        if tid in by_id:
            raise TrpError(f'duplicate trophy id {tid}')
        by_id[tid] = entry
    expected = list(range(len(trophies)))
    if sorted(by_id) != expected:
        raise TrpError(f'trophy IDs must be contiguous 0..{len(trophies) - 1}, got {sorted(by_id)}')
    return [by_id[i] for i in expected]


def validate_np_comm_id(comm_id: str) -> str:
    """Validates a 12-character PS Vita NP communication ID (9 uppercase alnum + _XX).

    Explicitly refuses NPWR* IDs to protect retail PlayStation trophy databases.
    """
    if not isinstance(comm_id, str) or not NP_COMM_ID_RE.fullmatch(comm_id):
        raise TrpError(
            f'invalid np_comm_id {comm_id!r}: expected 12 characters matching ^[A-Z0-9]{{9}}_[0-9]{{2}}$'
        )
    if comm_id.startswith('NPWR'):
        raise TrpError(f'refusing retail NPWR* np_comm_id {comm_id!r} to protect retail trophy databases')
    return comm_id


def _validate_set_meta(comm_id, policy, trophies_version, parental_level):
    validate_np_comm_id(comm_id)
    if policy not in POLICY_BUDGETS:
        raise TrpError(f'invalid policy {policy!r}: expected one of {sorted(POLICY_BUDGETS)}')
    if not isinstance(trophies_version, str) or not TROPHIES_VERSION_RE.fullmatch(trophies_version):
        raise TrpError(f'invalid trophies_version {trophies_version!r}: expected NN.NN (e.g. "01.00")')
    if isinstance(parental_level, bool) or not isinstance(parental_level, int) or not (0 <= parental_level <= 11):
        raise TrpError(f'invalid parental_level {parental_level!r}: expected integer 0..11')


def _sfm_head(comm_id, policy, trophies_version, parental_level):
    """The opening every SFM in the pack shares: signature comment, root element, and the set's metadata."""
    return (
        SIGNATURE_PLACEHOLDER
        + f'<trophyconf version="1.1" platform="{SFM_PLATFORM}" policy="{policy}">\n'
        + f'  <npcommid>{comm_id}</npcommid>\n'
        + f'  <trophyset-version>{trophies_version}</trophyset-version>\n'
        + f'  <parental-level license-area="default">{parental_level}</parental-level>\n'
    )


def _trophy_attrs(ordered):
    """{id: (hidden, ttype, pid)} with the platinum/pid rules checked (TROPCONF.SFM and TROP*.SFM agree)."""
    has_platinum = ordered[0].get('ttype') == 'P'
    attrs = {}
    for item in ordered:
        tid = item['id']
        ttype = item.get('ttype')
        if tid == 0 and has_platinum:
            pid = '-1'
        else:
            if ttype == 'P':
                raise TrpError(f'trophy {tid:03d}: only trophy id 0 may have ttype="P"')
            if ttype not in ('G', 'S', 'B'):
                raise TrpError(f'trophy {tid:03d}: invalid ttype {ttype!r} (expected "G", "S", or "B")')
            pid = '000' if has_platinum else '-1'
        if 'pid' in item and str(item['pid']) != pid:
            raise TrpError(f'trophy {tid:03d}: pid {item["pid"]!r} does not match expected {pid!r}')
        attrs[tid] = (_normalize_hidden(item.get('hidden', False), tid), ttype, pid)
    return attrs


def build_tropconf_xml(
    comm_id,
    trophies,
    *,
    policy='large',
    trophies_version='01.00',
    parental_level=0,
    check_budget=True,
) -> bytes:
    """Builds TROPCONF.SFM bytes with the Sony signature comment placeholder and trophy schema."""
    _validate_set_meta(comm_id, policy, trophies_version, parental_level)

    ordered = _order_and_validate_ids(trophies)
    has_platinum = ordered[0].get('ttype') == 'P'
    total_points = 0
    rows = []

    for item in ordered:
        tid = item['id']
        ttype = item.get('ttype')
        if tid == 0 and has_platinum:
            if ttype != 'P':
                raise TrpError('trophy 000 must have ttype="P" when platinum is present')
            pid = '-1'
        else:
            if ttype == 'P':
                raise TrpError(f'trophy {tid:03d}: only trophy id 0 may have ttype="P"')
            if ttype not in ('G', 'S', 'B'):
                raise TrpError(f'trophy {tid:03d}: invalid ttype {ttype!r} (expected "G", "S", or "B")')
            pid = '000' if has_platinum else '-1'

        if 'pid' in item and str(item['pid']) != pid:
            raise TrpError(f'trophy {tid:03d}: pid {item["pid"]!r} does not match expected {pid!r}')

        hidden = _normalize_hidden(item.get('hidden', False), tid)
        total_points += TROPHY_POINTS[ttype]
        rows.append(f'  <trophy id="{tid:03d}" hidden="{hidden}" ttype="{ttype}" pid="{pid}"/>')

    if check_budget:
        if policy == 'small' and has_platinum:
            raise TrpError('policy="small" trophy sets must not include a platinum trophy')
        lo, hi = POLICY_BUDGETS[policy]
        if not (lo <= total_points <= hi):
            raise TrpError(
                f'trophy point total {total_points} is outside {policy!r} budget [{lo}, {hi}] '
                f'(G=90, S=30, B=15)'
            )

    xml = (
        _sfm_head(comm_id, policy, trophies_version, parental_level)
        + '\n'.join(rows)
        + '\n</trophyconf>\n'
    )
    return xml.encode('utf-8')


def build_trop_xml(
    title,
    detail,
    trophies,
    *,
    comm_id,
    policy='large',
    trophies_version='01.00',
    parental_level=0,
) -> bytes:
    """Builds TROP.SFM / TROP_XX.SFM UTF-8 bytes with Sony PS Vita length/line validation.

    Same opening as TROPCONF.SFM (signature comment, `platform="psp2"`, npcommid, trophyset-version,
    parental-level), then the title and each trophy's attributes, name, and detail. No `<?xml ...?>` declaration:
    the firmware wants the signature comment first.
    """
    _validate_set_meta(comm_id, policy, trophies_version, parental_level)
    _check_text(title, 'title', max_bytes=TITLE_MAX_BYTES, max_lines=TITLE_MAX_LINES, allow_empty=False)
    _check_text(detail, 'detail', max_bytes=DETAIL_MAX_BYTES, allow_empty=True)
    ordered = _order_and_validate_ids(trophies)
    attrs = _trophy_attrs(ordered)

    lines = [
        _sfm_head(comm_id, policy, trophies_version, parental_level).rstrip('\n'),
        f'  <title-name>{_xml_text(title)}</title-name>',
        f'  <title-detail>{_xml_text(detail)}</title-detail>',
    ]
    for item in ordered:
        tid = item['id']
        hidden, ttype, pid = attrs[tid]
        name = _check_text(
            item.get('name'),
            f'trophy {tid:03d} name',
            max_bytes=NAME_MAX_BYTES,
            max_lines=NAME_MAX_LINES,
            allow_empty=False,
        )
        tdetail = _check_text(
            item.get('detail', ''),
            f'trophy {tid:03d} detail',
            max_bytes=DETAIL_MAX_BYTES,
            allow_empty=True,
        )
        lines.append(f'  <trophy id="{tid:03d}" hidden="{hidden}" ttype="{ttype}" pid="{pid}">')
        lines.append(f'    <name>{_xml_text(name)}</name>')
        lines.append(f'    <detail>{_xml_text(tdetail)}</detail>')
        lines.append('  </trophy>')
    lines.append('</trophyconf>')
    return ('\n'.join(lines) + '\n').encode('utf-8')


_LOCALIZED_SFM_RE = re.compile(r'^TROP_[0-9]{2}\.SFM$')
_TROPHY_PNG_RE = re.compile(r'^TROP[0-9]{3}\.PNG$')


def _entry_rank(name):
    if name == 'TROPCONF.SFM':
        return (0, name)
    if name == 'TROP.SFM':
        return (1, name)
    if _LOCALIZED_SFM_RE.fullmatch(name):
        return (2, name)
    if name == 'ICON0.PNG':
        return (3, name)
    if _TROPHY_PNG_RE.fullmatch(name):
        return (4, name)
    return (5, name)


def pack_trp(entries: list[tuple[str, bytes]]) -> bytes:
    """Packs `(filename, payload)` entries into a deterministic big-endian TRP v2 container."""
    if not isinstance(entries, (list, tuple)) or not entries:
        raise TrpError('pack_trp requires a non-empty list of (name, bytes) entries')

    seen = set()
    validated = []
    for idx, pair in enumerate(entries):
        if not isinstance(pair, (tuple, list)) or len(pair) != 2:
            raise TrpError(f'entry #{idx}: expected (name, data) pair')
        name, raw = pair
        if not isinstance(name, str) or not ENTRY_NAME_RE.fullmatch(name):
            raise TrpError(f'invalid TRP entry name {name!r}: expected 1..31 safe ASCII chars')
        if name in seen:
            raise TrpError(f'duplicate TRP entry name {name!r}')
        if not isinstance(raw, (bytes, bytearray, memoryview)):
            raise TrpError(f'entry {name!r}: payload must be bytes-like')
        seen.add(name)
        validated.append((name, bytes(raw)))

    # Deterministic canonical order regardless of caller input ordering: the configuration first, as in the packs
    # the firmware accepts (TROPCONF.SFM, TROP.SFM, TROP_XX.SFM, ICON0.PNG, TROPnnn.PNG, then anything else).
    validated.sort(key=lambda pair: _entry_rank(pair[0]))

    entry_count = len(validated)
    cursor = TRP_HEADER_SIZE + entry_count * TRP_ENTRY_SIZE
    cursor = _align_up(cursor, TRP_ALIGN)

    table = bytearray()
    payloads = bytearray()
    for name, payload in validated:
        offset = cursor
        size = len(payload)
        name_bytes = name.encode('ascii').ljust(32, b'\x00')
        table += struct.pack(TRP_ENTRY_FMT, name_bytes, offset, size, 0, b'\x00' * 12)
        payloads += payload
        padded_len = _align_up(size, TRP_ALIGN)
        if padded_len > size:
            payloads += b'\x00' * (padded_len - size)
        cursor += padded_len

    file_size = TRP_HEADER_SIZE + len(table) + len(payloads)
    header = struct.pack(
        TRP_HEADER_FMT,
        TRP_MAGIC,
        TRP_VERSION,
        file_size,
        entry_count,
        TRP_ENTRY_SIZE,
        0,
        b'\x00' * TRP_SHA1_SIZE,
        b'\x00' * 16,
    )

    out = bytearray(header)
    out += table
    out += payloads
    digest = hashlib.sha1(out).digest()
    out[TRP_SHA1_OFFSET : TRP_SHA1_OFFSET + TRP_SHA1_SIZE] = digest
    return bytes(out)


def unpack_trp(data: bytes) -> dict[str, bytes]:
    """Validates a TRP v2 container (header, alignment, bounds, SHA-1) and returns `{name: bytes}`."""
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise TrpError('unpack_trp expects bytes-like input')
    raw = bytes(data)
    if len(raw) < TRP_HEADER_SIZE:
        raise TrpError(f'TRP truncated: {len(raw)} bytes < {TRP_HEADER_SIZE}-byte header')

    magic, version, file_size, entry_count, entry_size, _dev_flag, stored_sha1, _pad = struct.unpack_from(
        TRP_HEADER_FMT, raw, 0
    )
    if magic != TRP_MAGIC:
        raise TrpError(f'invalid TRP magic 0x{magic:08X} (expected 0x{TRP_MAGIC:08X})')
    if version != TRP_VERSION:
        raise TrpError(f'unsupported TRP version {version} (expected {TRP_VERSION})')
    if file_size != len(raw):
        raise TrpError(f'TRP file_size {file_size} does not match buffer length {len(raw)}')
    if entry_size != TRP_ENTRY_SIZE:
        raise TrpError(f'unsupported TRP entry_size {entry_size} (expected {TRP_ENTRY_SIZE})')
    if entry_count == 0:
        raise TrpError('TRP contains zero entries')

    table_end = TRP_HEADER_SIZE + entry_count * TRP_ENTRY_SIZE
    if table_end > file_size:
        raise TrpError(f'TRP entry table end {table_end} exceeds file_size {file_size}')

    h = hashlib.sha1()
    h.update(raw[:TRP_SHA1_OFFSET])
    h.update(b'\x00' * TRP_SHA1_SIZE)
    h.update(raw[TRP_SHA1_OFFSET + TRP_SHA1_SIZE :])
    computed_sha1 = h.digest()
    if not hmac.compare_digest(computed_sha1, stored_sha1):
        raise TrpError(
            f'TRP SHA-1 mismatch: header has {stored_sha1.hex()}, computed {computed_sha1.hex()}'
        )

    result = {}
    spans = []
    for i in range(entry_count):
        raw_name, offset, size, _flag, _ep = struct.unpack_from(TRP_ENTRY_FMT, raw, TRP_HEADER_SIZE + i * TRP_ENTRY_SIZE)
        nul = raw_name.find(b'\x00')
        if nul <= 0:
            raise TrpError(f'TRP entry #{i}: missing or empty NUL-terminated ASCII name')
        try:
            name = raw_name[:nul].decode('ascii')
        except UnicodeDecodeError:
            raise TrpError(f'TRP entry #{i}: non-ASCII entry name') from None
        if not ENTRY_NAME_RE.fullmatch(name):
            raise TrpError(f'TRP entry #{i}: invalid entry name {name!r}')
        if name in result:
            raise TrpError(f'TRP entry #{i}: duplicate entry name {name!r}')
        if offset < table_end:
            raise TrpError(f'TRP entry {name!r}: offset {offset} overlaps header/table (end {table_end})')
        if offset % TRP_ALIGN != 0:
            raise TrpError(f'TRP entry {name!r}: offset {offset} is not {TRP_ALIGN}-byte aligned')
        if offset + size > file_size:
            raise TrpError(f'TRP entry {name!r}: range [{offset}, {offset + size}) exceeds file_size {file_size}')
        spans.append((offset, offset + size, name))
        result[name] = raw[offset : offset + size]

    spans.sort()
    for (s0, e0, n0), (s1, _e1, n1) in zip(spans, spans[1:]):
        if s1 < e0:
            raise TrpError(f'TRP entries {n0!r} and {n1!r} overlap')

    return result


def _validate_png_bytes(data, expected_size, label):
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise TrpError(f'{label}: expected PNG bytes, got {type(data).__name__}')
    raw = bytes(data)
    if not raw.startswith(b'\x89PNG\r\n\x1a\n'):
        raise TrpError(f'{label}: not a PNG image (invalid signature)')
    from PIL import Image

    try:
        with Image.open(io.BytesIO(raw)) as img:
            if img.format != 'PNG':
                raise TrpError(f'{label}: expected PNG, got {img.format!r}')
            size = img.size
            img.verify()
    except TrpError:
        raise
    except Exception as exc:
        raise TrpError(f'{label}: invalid PNG ({exc})') from None
    if size != expected_size:
        raise TrpError(f'{label}: PNG dimensions {size[0]}x{size[1]} != required {expected_size[0]}x{expected_size[1]}')
    return raw


def build_trp_pack(
    comm_id,
    title,
    detail,
    trophies,
    icon0_png,
    trophy_pngs,
    *,
    localized=None,
    policy='large',
    trophies_version='01.00',
    parental_level=0,
    check_budget=True,
) -> bytes:
    """Validates all XML, PNG, and localized metadata and packs a deterministic TROPHY.TRP."""
    validate_np_comm_id(comm_id)
    ordered = _order_and_validate_ids(trophies)

    tropconf = build_tropconf_xml(
        comm_id,
        ordered,
        policy=policy,
        trophies_version=trophies_version,
        parental_level=parental_level,
        check_budget=check_budget,
    )
    meta = dict(comm_id=comm_id, policy=policy, trophies_version=trophies_version, parental_level=parental_level)
    trop = build_trop_xml(title, detail, ordered, **meta)

    entries = [
        ('TROPCONF.SFM', tropconf),
        ('TROP.SFM', trop),
        ('ICON0.PNG', _validate_png_bytes(icon0_png, ICON0_SIZE, 'ICON0.PNG')),
    ]

    if isinstance(trophy_pngs, dict):
        expected_ids = set(range(len(ordered)))
        got_ids = set(trophy_pngs.keys())
        if got_ids != expected_ids or any(isinstance(k, bool) for k in got_ids):
            raise TrpError(
                f'trophy_pngs keys {sorted(got_ids, key=str)} do not match trophy IDs 0..{len(ordered) - 1}'
            )
        png_by_id = trophy_pngs
    elif isinstance(trophy_pngs, (list, tuple)):
        if len(trophy_pngs) != len(ordered):
            raise TrpError(f'trophy_pngs length {len(trophy_pngs)} != trophy count {len(ordered)}')
        png_by_id = {i: trophy_pngs[i] for i in range(len(ordered))}
    else:
        raise TrpError(f'trophy_pngs must be a dict or sequence, got {type(trophy_pngs).__name__}')

    for tid in range(len(ordered)):
        fname = f'TROP{tid:03d}.PNG'
        entries.append((fname, _validate_png_bytes(png_by_id[tid], TROPHY_ICON_SIZE, fname)))

    if localized is not None:
        if not isinstance(localized, dict):
            raise TrpError(f'localized must be a dict of {{lang_code: spec}}, got {type(localized).__name__}')
        for lang_code, spec in sorted(localized.items()):
            if not isinstance(lang_code, str) or lang_code not in VALID_LANG_CODES:
                raise TrpError(f'invalid Sony Vita language code {lang_code!r} (expected "00".."19")')
            if not isinstance(spec, dict):
                raise TrpError(f'localized[{lang_code!r}]: expected dict with title, detail, trophies')
            loc_trophies = spec.get('trophies')
            loc_ordered = _order_and_validate_ids(loc_trophies)
            if len(loc_ordered) != len(ordered):
                raise TrpError(
                    f'localized[{lang_code!r}]: trophy count {len(loc_ordered)} != base count {len(ordered)}'
                )
            # The localized file carries the base set's grades; only its text is translated.
            loc_merged = [
                {**{k: base[k] for k in ('ttype', 'hidden') if k in base}, **{k: v for k, v in loc.items()
                                                                              if k not in ('ttype', 'hidden', 'pid')}}
                for base, loc in zip(ordered, loc_ordered)
            ]
            loc_xml = build_trop_xml(spec.get('title'), spec.get('detail', ''), loc_merged, **meta)
            entries.append((f'TROP_{lang_code}.SFM', loc_xml))

    return pack_trp(entries)


def _read_regular_file(path: Path, label: str) -> bytes:
    p = Path(path)
    try:
        st = os.lstat(p)
    except OSError as exc:
        raise TrpError(f'{label} ({p}): {exc.strerror or exc}') from None
    if not stat.S_ISREG(st.st_mode) or bool(getattr(st, 'st_file_attributes', 0) & 0x400):
        raise TrpError(f'{label} ({p}): must be a regular file (not a link, reparse point, or directory)')
    return p.read_bytes()


def verify_trp_comm_id(trp_bytes: bytes, comm_id: str) -> dict[str, bytes]:
    """Unpacks and verifies a TRP v2 blob and confirms TROPCONF.SFM's `<npcommid>` matches `comm_id`."""
    validate_np_comm_id(comm_id)
    entries = unpack_trp(trp_bytes)
    if 'TROPCONF.SFM' not in entries:
        raise TrpError('TRP is missing required TROPCONF.SFM')
    try:
        root = ET.fromstring(entries['TROPCONF.SFM'])
    except ET.ParseError as exc:
        raise TrpError(f'TRP TROPCONF.SFM is not valid XML: {exc}') from None
    node = root.find('npcommid')
    if node is None or not (node.text or '').strip():
        raise TrpError('TRP TROPCONF.SFM is missing <npcommid>')
    got = node.text.strip()
    if got != comm_id:
        raise TrpError(f'TRP TROPCONF.SFM <npcommid> is {got!r}, expected {comm_id!r}')
    return entries


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def pack_vpk_trophy(vpk_path: Path, comm_id: str, trp_path: Path, out_vpk: Path | None = None) -> str:
    """Verifies `trp_path` against `comm_id` and atomically injects `sce_sys/trophy/<comm_id>/TROPHY.TRP` into VPK.

    Returns the SHA-256 hex digest of the written VPK.
    """
    validate_np_comm_id(comm_id)
    vpk_src = Path(vpk_path)
    dst = Path(out_vpk) if out_vpk is not None else vpk_src
    trp_bytes = _read_regular_file(Path(trp_path), 'TROPHY.TRP')
    verify_trp_comm_id(trp_bytes, comm_id)

    member_name = f'sce_sys/trophy/{comm_id}/TROPHY.TRP'
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = dst.parent / f'.{dst.name}.trp-tmp-{secrets.token_hex(6)}'

    try:
        with zipfile.ZipFile(vpk_src, 'r') as zin:
            with zipfile.ZipFile(tmp_path, 'w') as zout:
                seen_names: set[str] = set()
                for info in zin.infolist():
                    if info.filename in seen_names:
                        raise TrpError(f'{vpk_src}: duplicate archive member {info.filename!r}')
                    seen_names.add(info.filename)
                    if info.filename == member_name:
                        continue
                    data = b'' if info.is_dir() else zin.read(info)
                    out_info = zipfile.ZipInfo(filename=info.filename, date_time=info.date_time)
                    out_info.compress_type = info.compress_type
                    out_info.external_attr = info.external_attr
                    out_info.flag_bits = info.flag_bits & ~0x8  # data descriptor handled by zipfile
                    zout.writestr(out_info, data, compress_type=info.compress_type)
                trp_info = zipfile.ZipInfo(filename=member_name, date_time=(2026, 1, 1, 0, 0, 0))
                trp_info.compress_type = zipfile.ZIP_STORED
                zout.writestr(trp_info, trp_bytes, compress_type=zipfile.ZIP_STORED)
        os.replace(tmp_path, dst)
        tmp_path = None
    except zipfile.BadZipFile as exc:
        raise TrpError(f'{vpk_src}: not a valid VPK zip ({exc})') from None
    finally:
        if tmp_path is not None and tmp_path.exists():
            try:
                tmp_path.unlink()
            except OSError:
                pass

    return _sha256_file(dst)
