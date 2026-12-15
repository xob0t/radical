"""Generic PS Vita LiveArea helpers (8-bit indexed PNG encoding, cover crop, drop shadow, a1 template.xml,
pure-Python PNG inspection, PS Vita promoter validation, directory collection, and atomic VPK packing).

Must remain Pyodide-safe: Python stdlib + optional Pillow only (pure-Python validation and VPK packing work
without Pillow).

Image encoding helpers adapted from t2d-no-fate-vita/tools/downgrade/livearea.py (MIT, (c) 2026 xob0t) and
katana-zero-vita/livearea/template.xml.
"""

import hashlib
import io
import os
import re
import secrets
import stat
import struct
import xml.etree.ElementTree as ET
import zipfile
import zlib
from pathlib import Path

try:
    from PIL import Image, ImageFilter
except ImportError:  # pragma: no cover - validation and VPK packing work without Pillow
    Image = None
    ImageFilter = None

PALETTE_COLORS = 256
PNG_SIGNATURE = b'\x89PNG\r\n\x1a\n'
LIVEAREA_CONTENTS_PREFIX = 'sce_sys/livearea/contents/'
ZIP_DATE_TIME = (1980, 1, 1, 0, 0, 0)

SAFE_BASENAME_RE = re.compile(r'^[A-Za-z0-9_][A-Za-z0-9_.-]*$')
FLAT_LIVEAREA_MAP = {
    'icon0.png': 'sce_sys/icon0.png',
    'pic0.png': 'sce_sys/pic0.png',
    'bg0.png': 'sce_sys/livearea/contents/bg0.png',
    'startup.png': 'sce_sys/livearea/contents/startup.png',
    'default_gate.png': 'sce_sys/livearea/contents/default_gate.png',
    'gate.png': 'sce_sys/livearea/contents/gate.png',
    'template.xml': 'sce_sys/livearea/contents/template.xml',
}
XML_DISALLOWED_RE = re.compile(r'<!\s*(DOCTYPE|ENTITY)\b', re.IGNORECASE)

TEMPLATE_XML = (
    '<?xml version="1.0" encoding="utf-8"?>\n\n'
    '<livearea style="a1" format-ver="01.00" content-rev="1">\n'
    '\t<livearea-background>\n'
    '\t\t<image>bg0.png</image>\n'
    '\t</livearea-background>\n\n'
    '\t<gate>\n'
    '\t\t<startup-image>startup.png</startup-image>\n'
    '\t</gate>\n'
    '</livearea>\n'
)


def _require_pillow():
    if Image is None or ImageFilter is None:
        raise ImportError('Pillow is required for LiveArea image processing')


def _is_link_or_reparse(path):
    try:
        st = os.lstat(path)
    except OSError:
        return False
    return stat.S_ISLNK(st.st_mode) or bool(getattr(st, 'st_file_attributes', 0) & 0x400)


def _is_safe_basename(name):
    return (
        isinstance(name, str)
        and bool(SAFE_BASENAME_RE.fullmatch(name))
        and not name.endswith('.')
    )


def _is_allowed_livearea_path(rel_path):
    if rel_path in ('sce_sys/icon0.png', 'sce_sys/pic0.png', 'sce_sys/livearea/contents/template.xml'):
        return True
    if rel_path.startswith(LIVEAREA_CONTENTS_PREFIX):
        rest = rel_path[len(LIVEAREA_CONTENTS_PREFIX):]
        return '/' not in rest and _is_safe_basename(rest) and rest.lower().endswith('.png')
    return False


def _is_livearea_vpk_entry(name):
    low = name.rstrip('/').lower()
    return low in ('sce_sys/icon0.png', 'sce_sys/pic0.png', 'sce_sys/livearea') or low.startswith('sce_sys/livearea/')


def indexed_png(image):
    """Converts an image to a 256-color 8-bit indexed Pillow Image (Vita LiveArea format)."""
    _require_pillow()
    return image.convert('RGB').quantize(PALETTE_COLORS, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)


def indexed_transparent_png(rgba):
    """Converts an RGBA image to 8-bit indexed with one transparent palette entry (tRNS)."""
    _require_pillow()
    size = rgba.size
    rgb = Image.new('RGB', size, (0, 0, 0))
    rgb.paste(rgba, mask=rgba.getchannel('A'))
    image = rgb.quantize(PALETTE_COLORS - 1, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    clear = PALETTE_COLORS - 1
    raw_pal = list(image.getpalette() or [])[: 3 * clear]
    if len(raw_pal) < 3 * clear:
        raw_pal.extend([0] * (3 * clear - len(raw_pal)))
    palette = [*raw_pal, 0, 0, 0]
    alpha = rgba.getchannel('A').point(lambda a: 255 if a >= 128 else 0)
    image.paste(clear, mask=alpha.point(lambda a: 255 - a))
    image.putpalette(palette)
    image.info['transparency'] = clear
    return image


def cover_crop(image, size):
    """Scales `image` proportionally to cover `size` and centre-crops to exact `size`."""
    _require_pillow()
    tw, th = size
    iw, ih = image.size
    scale = max(tw / iw, th / ih)
    nw, nh = max(tw, round(iw * scale)), max(th, round(ih * scale))
    resized = image.resize((nw, nh), Image.LANCZOS)
    x0 = (nw - tw) // 2
    y0 = (nh - th) // 2
    return resized.crop((x0, y0, x0 + tw, y0 + th))


def shadowed_logo(logo, width, blur):
    """Crops `logo` to opaque bounds, resizes cleanly to `width`, and composites a soft black shadow behind it."""
    _require_pillow()
    bbox = logo.getbbox()
    if bbox:
        logo = logo.crop(bbox)
    h = max(1, round(logo.height * width / logo.width))
    # 2x nearest then LANCZOS preserves sharp pixel-art edges.
    logo = logo.resize((logo.width * 2, logo.height * 2), Image.NEAREST).resize((width, h), Image.LANCZOS)
    pad = blur * 3
    out = Image.new('RGBA', (logo.width + 2 * pad, logo.height + 2 * pad), (0, 0, 0, 0))
    shadow = Image.new('RGBA', logo.size, (0, 0, 0, 255))
    shadow.putalpha(logo.getchannel('A'))
    out.alpha_composite(shadow, (pad, pad))
    out = out.filter(ImageFilter.GaussianBlur(blur))
    out.putalpha(out.getchannel('A').point(lambda a: min(255, a * 3)))
    out.alpha_composite(logo, (pad, pad))
    return out


def encode_png(image):
    """Encodes a Pillow Image (preserving tRNS transparency if present) to PNG bytes.

    Indexed (`mode == "P"`) images are always written as 8-bit indexed (`bit_depth=8, color_type=3`) even when
    the image uses <= 16 unique palette colors, matching PS Vita LiveArea promoter requirements.
    """
    _require_pillow()
    out_img = image
    save_kwargs = {'format': 'PNG', 'optimize': False, 'compress_level': 9}
    if image.mode == 'P':
        pal = list(image.getpalette() or [])
        if len(pal) < PALETTE_COLORS * 3:
            out_img = image.copy()
            pal.extend([0] * (PALETTE_COLORS * 3 - len(pal)))
            out_img.putpalette(pal)
        save_kwargs['bits'] = 8
    if 'transparency' in image.info:
        save_kwargs['transparency'] = image.info['transparency']
    buf = io.BytesIO()
    out_img.save(buf, **save_kwargs)
    raw = buf.getvalue()
    if image.mode == 'P':
        info = inspect_png(raw)
        if info['bit_depth'] != 8 or info['color_type'] != 3:
            raise ValueError(
                f'encoded indexed PNG has unexpected format (bit_depth={info["bit_depth"]}, '
                f'color_type={info["color_type"]}; expected 8-bit indexed)'
            )
    return raw


_PNG_CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
_PNG_VALID_DEPTHS = {
    0: (1, 2, 4, 8, 16),
    2: (8, 16),
    3: (1, 2, 4, 8),
    4: (8, 16),
    6: (8, 16),
}
_ADAM7_PASSES = (
    (0, 0, 8, 8),
    (4, 0, 8, 8),
    (0, 4, 4, 8),
    (2, 0, 4, 4),
    (0, 2, 2, 4),
    (1, 0, 2, 2),
    (0, 1, 1, 2),
)
_MAX_PNG_DECOMPRESSED_BYTES = 64 * 1024 * 1024


def _png_expected_scanlines(width: int, height: int, bit_depth: int, color_type: int, interlace: int):
    """Returns a list of (num_rows, row_bytes_excluding_filter) for each pass."""
    channels = _PNG_CHANNELS[color_type]
    bits_per_pixel = channels * bit_depth
    if interlace == 0:
        return [(height, (width * bits_per_pixel + 7) // 8)]
    passes = []
    for x0, y0, dx, dy in _ADAM7_PASSES:
        pw = (width - x0 + dx - 1) // dx if width > x0 else 0
        ph = (height - y0 + dy - 1) // dy if height > y0 else 0
        if pw > 0 and ph > 0:
            passes.append((ph, (pw * bits_per_pixel + 7) // 8))
    return passes


def inspect_png(data: bytes) -> dict:
    """Pure-Python PNG parser: verifies signature, chunk framing/CRCs/order, PLTE/tRNS constraints,
    and bounded zlib IDAT decompression with valid scanline filter bytes.

    Returns {'width', 'height', 'bit_depth', 'color_type', 'interlace', 'has_trns'}.
    Raises ValueError if `data` is not a valid decodable PNG.
    """
    if not isinstance(data, (bytes, bytearray, memoryview)):
        raise ValueError('PNG data must be bytes')
    raw = bytes(data)
    if len(raw) < 33 or raw[:8] != PNG_SIGNATURE:
        raise ValueError('invalid PNG signature or truncated header')

    offset = 8
    width = height = bit_depth = color_type = interlace = None
    has_trns = False
    has_plte = False
    plte_entries = 0
    saw_idat = False
    idat_closed = False
    idat_chunks = []
    saw_iend = False

    while offset < len(raw):
        if offset + 12 > len(raw):
            raise ValueError('truncated PNG chunk header')
        length, chunk_type = struct.unpack_from('>I4s', raw, offset)
        data_start = offset + 8
        data_end = data_start + length
        crc_end = data_end + 4
        if crc_end > len(raw):
            raise ValueError(f'truncated PNG chunk {chunk_type!r}')
        expected_crc = struct.unpack_from('>I', raw, data_end)[0]
        actual_crc = zlib.crc32(raw[offset + 4:data_end]) & 0xFFFFFFFF
        if actual_crc != expected_crc:
            raise ValueError(f'corrupt PNG CRC in chunk {chunk_type!r}')

        if offset == 8:
            if chunk_type != b'IHDR' or length != 13:
                raise ValueError('PNG must begin with a 13-byte IHDR chunk')
            width, height, bit_depth, color_type, compression, filter_method, interlace = struct.unpack_from(
                '>IIBBBBB', raw, data_start
            )
            if width <= 0 or height <= 0:
                raise ValueError(f'PNG has invalid dimensions {width}x{height}')
            if color_type not in _PNG_VALID_DEPTHS or bit_depth not in _PNG_VALID_DEPTHS[color_type]:
                raise ValueError(f'PNG has invalid color_type={color_type} bit_depth={bit_depth}')
            if compression != 0 or filter_method != 0 or interlace not in (0, 1):
                raise ValueError('PNG has unsupported IHDR fields')
        else:
            if chunk_type == b'IHDR':
                raise ValueError('duplicate IHDR chunk in PNG')
            if chunk_type == b'IDAT':
                if idat_closed:
                    raise ValueError('non-contiguous IDAT chunks in PNG')
                saw_idat = True
                idat_chunks.append(raw[data_start:data_end])
            else:
                if saw_idat:
                    idat_closed = True
                if chunk_type == b'PLTE':
                    if has_plte:
                        raise ValueError('duplicate PLTE chunk in PNG')
                    if saw_idat:
                        raise ValueError('PLTE chunk appears after IDAT in PNG')
                    if has_trns:
                        raise ValueError('PLTE chunk appears after tRNS in PNG')
                    if length == 0 or length % 3 != 0 or length > 768:
                        raise ValueError(f'invalid PLTE chunk length {length} in PNG')
                    plte_entries = length // 3
                    if color_type == 3 and plte_entries > (1 << bit_depth):
                        raise ValueError(f'PLTE has {plte_entries} entries, exceeding 2^{bit_depth}')
                    has_plte = True
                elif chunk_type == b'tRNS':
                    if has_trns:
                        raise ValueError('duplicate tRNS chunk in PNG')
                    if saw_idat:
                        raise ValueError('tRNS chunk appears after IDAT in PNG')
                    if color_type in (4, 6):
                        raise ValueError(f'tRNS chunk is forbidden for color_type={color_type}')
                    if color_type == 3:
                        if not has_plte:
                            raise ValueError('tRNS chunk appears before PLTE in indexed PNG')
                        if length == 0 or length > plte_entries:
                            raise ValueError(f'invalid tRNS chunk length {length} for {plte_entries}-entry PLTE')
                    elif color_type == 0 and length != 2:
                        raise ValueError(f'invalid tRNS chunk length {length} for grayscale PNG')
                    elif color_type == 2 and length != 6:
                        raise ValueError(f'invalid tRNS chunk length {length} for RGB PNG')
                    has_trns = True
                elif chunk_type == b'IEND':
                    if length != 0:
                        raise ValueError('non-empty IEND chunk in PNG')
                    saw_iend = True
                    offset = crc_end
                    break
        offset = crc_end

    if not saw_iend:
        raise ValueError('PNG is missing IEND chunk')
    if offset != len(raw):
        raise ValueError('PNG has trailing bytes after IEND')
    if not saw_idat:
        raise ValueError('PNG is missing IDAT chunk')
    if color_type == 3 and not has_plte:
        raise ValueError('indexed PNG is missing PLTE chunk')

    passes = _png_expected_scanlines(width, height, bit_depth, color_type, interlace)
    expected_bytes = sum(rows * (1 + row_bytes) for rows, row_bytes in passes)
    if expected_bytes <= 0 or expected_bytes > _MAX_PNG_DECOMPRESSED_BYTES:
        raise ValueError(f'PNG decompressed size {expected_bytes} exceeds validation limit')

    decomp = zlib.decompressobj()
    out_parts = []
    out_len = 0
    try:
        for chunk in idat_chunks:
            if not chunk:
                continue
            part = decomp.decompress(chunk, expected_bytes + 1 - out_len)
            out_len += len(part)
            if out_len > expected_bytes:
                raise ValueError('PNG IDAT stream exceeds expected decompressed image size')
            if part:
                out_parts.append(part)
            if decomp.unconsumed_tail:
                raise ValueError('PNG IDAT stream exceeds expected decompressed image size')
        tail = decomp.flush(expected_bytes + 1 - out_len)
        out_len += len(tail)
        if tail:
            out_parts.append(tail)
    except zlib.error as exc:
        raise ValueError(f'corrupt PNG IDAT zlib stream: {exc}') from exc

    if not decomp.eof or decomp.unused_data:
        raise ValueError('incomplete or trailing data in PNG IDAT zlib stream')
    if out_len != expected_bytes:
        raise ValueError(f'PNG IDAT decoded {out_len} bytes, expected {expected_bytes}')

    decoded = b''.join(out_parts)
    pos = 0
    for rows, row_bytes in passes:
        stride = 1 + row_bytes
        for _ in range(rows):
            if decoded[pos] > 4:
                raise ValueError(f'invalid PNG scanline filter type {decoded[pos]}')
            pos += stride

    return {
        'width': width,
        'height': height,
        'bit_depth': bit_depth,
        'color_type': color_type,
        'interlace': interlace,
        'has_trns': has_trns,
    }


def _check_png_constraints(rel_path, data, expected_size, allow_trns):
    try:
        info = inspect_png(data)
    except ValueError as exc:
        raise ValueError(f'{rel_path}: {exc}') from None
    if info['color_type'] != 3:
        raise ValueError(
            f'{rel_path}: expected indexed PNG (color_type=3), got color_type={info["color_type"]}'
        )
    if info['bit_depth'] != 8:
        raise ValueError(
            f'{rel_path}: expected 8-bit indexed PNG (bit_depth=8), got bit_depth={info["bit_depth"]}'
        )
    if info['interlace'] != 0:
        raise ValueError(f'{rel_path}: interlaced PNG is not supported by PS Vita LiveArea')
    if expected_size is not None and (info['width'], info['height']) != expected_size:
        w, h = expected_size
        raise ValueError(
            f'{rel_path}: expected {w}x{h}, got {info["width"]}x{info["height"]}'
        )
    if not allow_trns and info['has_trns']:
        raise ValueError(f'{rel_path}: tRNS transparency chunk is not allowed for PS Vita LiveArea')
    return info


def _validate_vpk_rel_path(path):
    if not isinstance(path, str) or not path:
        raise ValueError(f'invalid LiveArea path {path!r}: expected non-empty string')
    if path.startswith('/') or '\\' in path or ':' in path or '\x00' in path or '//' in path:
        raise ValueError(f'unsafe LiveArea path {path!r}')
    parts = path.split('/')
    if any(part in ('', '.', '..') for part in parts):
        raise ValueError(f'path traversal in LiveArea path {path!r}')
    if not path.startswith('sce_sys/'):
        raise ValueError(f'LiveArea path {path!r} must live under sce_sys/')
    if not _is_allowed_livearea_path(path):
        raise ValueError(f'unexpected LiveArea entry {path!r}')


def _parse_template_xml(xml_bytes):
    try:
        xml_text = xml_bytes.decode('utf-8')
    except UnicodeDecodeError as exc:
        raise ValueError(f'sce_sys/livearea/contents/template.xml: invalid UTF-8 ({exc})') from None
    if XML_DISALLOWED_RE.search(xml_text):
        raise ValueError('sce_sys/livearea/contents/template.xml: DOCTYPE/ENTITY declarations are not allowed')
    try:
        root = ET.fromstring(xml_text)
    except ET.ParseError as exc:
        raise ValueError(f'sce_sys/livearea/contents/template.xml: invalid XML ({exc})') from None
    if root.tag != 'livearea':
        raise ValueError(
            f'sce_sys/livearea/contents/template.xml: expected <livearea> root element, got <{root.tag}>'
        )

    bg_targets = []
    startup_targets = []
    other_image_targets = []

    def walk(elem, parent_tag, depth):
        tag = elem.tag
        if tag == 'livearea-background':
            if depth != 1 or parent_tag != 'livearea':
                raise ValueError(
                    'sce_sys/livearea/contents/template.xml: <livearea-background> must be a direct child of <livearea>'
                )
        elif tag == 'gate':
            if depth != 1 or parent_tag != 'livearea':
                raise ValueError(
                    'sce_sys/livearea/contents/template.xml: <gate> must be a direct child of <livearea>'
                )
        elif tag == 'image':
            target = (elem.text or '').strip()
            if depth == 2 and parent_tag == 'livearea-background':
                bg_targets.append(target)
            else:
                other_image_targets.append(target)
        elif tag == 'startup-image':
            if depth != 2 or parent_tag != 'gate':
                raise ValueError(
                    'sce_sys/livearea/contents/template.xml: <startup-image> must be a direct child of <gate>'
                )
            startup_targets.append((elem.text or '').strip())
        for child in elem:
            walk(child, tag, depth + 1)

    for child in root:
        walk(child, root.tag, 1)
    return bg_targets, startup_targets, other_image_targets


def validate_livearea(files: dict[str, bytes]) -> list[str]:
    """Validates PS Vita promoter constraints on a `{vpk_rel_path: bytes}` LiveArea map.

    Raises ValueError with a diagnostic message on any violation; returns the sorted list of validated VPK paths.
    """
    if not isinstance(files, dict):
        raise ValueError('LiveArea files must be a dict mapping VPK paths to bytes')

    seen_lower = {}
    for rel_path, data in files.items():
        _validate_vpk_rel_path(rel_path)
        if not isinstance(data, (bytes, bytearray)):
            raise ValueError(f'{rel_path}: file content must be bytes')
        low = rel_path.lower()
        if low in seen_lower:
            raise ValueError(f'duplicate LiveArea entry differing only by case: {seen_lower[low]!r} and {rel_path!r}')
        seen_lower[low] = rel_path

    if 'sce_sys/icon0.png' not in files:
        raise ValueError('missing required sce_sys/icon0.png')
    _check_png_constraints('sce_sys/icon0.png', files['sce_sys/icon0.png'], (128, 128), allow_trns=False)

    if 'sce_sys/pic0.png' in files:
        _check_png_constraints('sce_sys/pic0.png', files['sce_sys/pic0.png'], (960, 544), allow_trns=False)

    if 'sce_sys/livearea/contents/bg0.png' in files:
        _check_png_constraints(
            'sce_sys/livearea/contents/bg0.png', files['sce_sys/livearea/contents/bg0.png'], (840, 500), allow_trns=False
        )

    contents_entries = {
        p[len(LIVEAREA_CONTENTS_PREFIX):]: p
        for p in files
        if p.startswith(LIVEAREA_CONTENTS_PREFIX)
    }

    template_path = 'sce_sys/livearea/contents/template.xml'
    if template_path in files:
        bg_targets, startup_targets, other_targets = _parse_template_xml(files[template_path])
        referenced = {'template.xml'}

        def check_ref(target, kind, expected_size, allow_trns):
            if not _is_safe_basename(target) or not target.lower().endswith('.png'):
                raise ValueError(
                    f'{template_path}: unsafe or non-PNG {kind} target {target!r} '
                    f'(expected a plain .png filename under {LIVEAREA_CONTENTS_PREFIX})'
                )
            full_path = f'{LIVEAREA_CONTENTS_PREFIX}{target}'
            if full_path not in files:
                raise ValueError(f'{template_path}: {kind} references missing file {full_path!r}')
            _check_png_constraints(full_path, files[full_path], expected_size, allow_trns=allow_trns)
            referenced.add(target)

        if not bg_targets:
            raise ValueError(f'{template_path}: missing <livearea-background><image> entry')
        if not startup_targets:
            raise ValueError(f'{template_path}: missing <gate><startup-image> entry')

        for target in bg_targets:
            check_ref(target, '<image>', (840, 500), allow_trns=False)
        for target in startup_targets:
            check_ref(target, '<startup-image>', (280, 158), allow_trns=True)
        for target in other_targets:
            check_ref(target, '<image>', None, allow_trns=True)

        for name, full_path in sorted(contents_entries.items()):
            if name not in referenced:
                raise ValueError(f'unexpected unreferenced LiveArea file {full_path!r} (not named in template.xml)')
    elif contents_entries:
        names_list = ', '.join(sorted(contents_entries.values()))
        raise ValueError(f'LiveArea contents ({names_list}) require {template_path}')

    return sorted(files.keys())


def _read_regular_file(path):
    if _is_link_or_reparse(path):
        raise ValueError(f'{path}: symlinks and reparse points are not allowed in LiveArea directory')
    try:
        st = os.lstat(path)
    except OSError as exc:
        raise ValueError(f'{path}: {exc.strerror or exc}') from None
    if not stat.S_ISREG(st.st_mode):
        raise ValueError(f'{path}: not a regular file')
    return path.read_bytes()


def _collect_structured_tree(root_dir):
    """Walks a structured `sce_sys` root (`icon0.png`, `pic0.png`, `livearea/contents/...`), refusing symlinks and
    any unexpected directories or files."""
    collected = {}

    def walk_dir(cur_dir, rel_parts):
        if _is_link_or_reparse(cur_dir):
            raise ValueError(f'{cur_dir}: symlinks and reparse points are not allowed in LiveArea directory')
        try:
            entries = sorted(cur_dir.iterdir(), key=lambda p: p.name)
        except OSError as exc:
            raise ValueError(f'{cur_dir}: {exc.strerror or exc}') from None

        for entry in entries:
            if _is_link_or_reparse(entry):
                raise ValueError(f'{entry}: symlinks and reparse points are not allowed in LiveArea directory')
            st = os.lstat(entry)
            child_parts = (*rel_parts, entry.name)
            if stat.S_ISDIR(st.st_mode):
                if child_parts not in (('livearea',), ('livearea', 'contents')):
                    raise ValueError(f'{entry}: unexpected directory in structured LiveArea layout')
                walk_dir(entry, child_parts)
            elif stat.S_ISREG(st.st_mode):
                vpk_path = 'sce_sys/' + '/'.join(child_parts)
                if not _is_allowed_livearea_path(vpk_path):
                    raise ValueError(f'{entry}: unexpected file in structured LiveArea layout ({vpk_path!r})')
                collected[vpk_path] = _read_regular_file(entry)
            else:
                raise ValueError(f'{entry}: unsupported file type in LiveArea directory')

    walk_dir(root_dir, ())
    return collected


def collect_livearea_dir(livearea_dir: Path) -> dict[str, bytes]:
    """Collects PS Vita LiveArea files from `livearea_dir` into `{vpk_rel_path: bytes}`.

    Accepts either:
      - structured `sce_sys/...` layout (either containing `sce_sys/...` or rooted directly at
        `icon0.png`, `pic0.png`, `livearea/contents/...`), OR
      - flat directory layout (`icon0.png`, `pic0.png`, `bg0.png`, `startup.png`/`default_gate.png`, `template.xml`)
        mapped to their canonical `sce_sys/` VPK paths.

    Refuses symlinks/reparse points and unexpected files or directories.
    """
    root = Path(livearea_dir)
    if _is_link_or_reparse(root):
        raise ValueError(f'{root}: symlinks and reparse points are not allowed for LiveArea directory')
    try:
        st = os.lstat(root)
    except OSError as exc:
        raise ValueError(f'{root}: {exc.strerror or exc}') from None
    if not stat.S_ISDIR(st.st_mode):
        raise ValueError(f'{root}: not a directory')

    entries = sorted(root.iterdir(), key=lambda p: p.name)
    for entry in entries:
        if _is_link_or_reparse(entry):
            raise ValueError(f'{entry}: symlinks and reparse points are not allowed in LiveArea directory')

    names = {e.name: e for e in entries}

    # Layout 1: wrapper directory holding only `sce_sys/`
    if 'sce_sys' in names:
        if len(names) != 1:
            extra = sorted(n for n in names if n != 'sce_sys')
            raise ValueError(f'{root}: unexpected entries alongside sce_sys/: {", ".join(extra)}')
        sce_sys_dir = names['sce_sys']
        if not stat.S_ISDIR(os.lstat(sce_sys_dir).st_mode):
            raise ValueError(f'{sce_sys_dir}: expected a directory')
        return _collect_structured_tree(sce_sys_dir)

    # Layout 2: structured `sce_sys`-rooted directory containing `livearea/...`
    if 'livearea' in names:
        if not stat.S_ISDIR(os.lstat(names['livearea']).st_mode):
            raise ValueError(f'{names["livearea"]}: expected a directory')
        return _collect_structured_tree(root)

    # Layout 3: flat directory layout
    collected = {}
    for entry in entries:
        est = os.lstat(entry)
        if not stat.S_ISREG(est.st_mode):
            raise ValueError(f'{entry}: unexpected directory or non-regular file in flat LiveArea directory')
        vpk_path = FLAT_LIVEAREA_MAP.get(entry.name)
        if vpk_path is None:
            raise ValueError(f'{entry}: unexpected file in flat LiveArea directory')
        collected[vpk_path] = _read_regular_file(entry)
    return collected


def pack_vpk_livearea(vpk_path: Path, livearea_dir: Path, out_vpk: Path | None = None) -> dict[str, str]:
    """Validates LiveArea files from `livearea_dir` and packs them atomically into a PS Vita VPK.

    Preserves all existing non-LiveArea VPK entries (bytes, compression method, and ZipInfo metadata) and writes
    validated LiveArea entries deterministically (`date_time=(1980, 1, 1, 0, 0, 0)`, `ZIP_DEFLATED`).
    Returns `{vpk_rel_path: sha256_hex}` for the injected LiveArea entries.
    """
    src_vpk = Path(vpk_path)
    dst_vpk = Path(out_vpk) if out_vpk is not None else src_vpk
    if _is_link_or_reparse(src_vpk):
        raise ValueError(f'{src_vpk}: refusing symlink or reparse point VPK')
    if dst_vpk.exists() and _is_link_or_reparse(dst_vpk):
        raise ValueError(f'{dst_vpk}: refusing symlink or reparse point output VPK')

    livearea_files = collect_livearea_dir(livearea_dir)
    validated_paths = validate_livearea(livearea_files)
    override_lower = {p.lower() for p in validated_paths}
    has_override_template = 'sce_sys/livearea/contents/template.xml' in override_lower

    dst_vpk.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = dst_vpk.parent / f'.{dst_vpk.name}.tmp-{secrets.token_hex(6)}'
    digests = {}
    try:
        with zipfile.ZipFile(src_vpk, 'r') as src_zf, zipfile.ZipFile(tmp_path, 'w') as dst_zf:
            src_infos = src_zf.infolist()
            seen_names = set()
            seen_livearea_lower = {}
            for info in src_infos:
                if info.filename in seen_names:
                    raise ValueError(f'{src_vpk}: duplicate archive member {info.filename!r}')
                seen_names.add(info.filename)
                if not info.is_dir() and _is_livearea_vpk_entry(info.filename):
                    low = info.filename.lower()
                    if low in seen_livearea_lower:
                        raise ValueError(
                            f'{src_vpk}: duplicate LiveArea archive member differing only by case: '
                            f'{seen_livearea_lower[low]!r} and {info.filename!r}'
                        )
                    seen_livearea_lower[low] = info.filename

            preserve_livearea_tree = False
            preserve_pic0 = False
            if not has_override_template:
                src_la_tree = {}
                src_pic0 = None
                for info in src_infos:
                    if info.is_dir() or not _is_livearea_vpk_entry(info.filename):
                        continue
                    low = info.filename.lower()
                    if low == 'sce_sys/icon0.png':
                        continue
                    if low == 'sce_sys/pic0.png':
                        if 'sce_sys/pic0.png' not in override_lower:
                            src_pic0 = (info.filename, src_zf.read(info))
                    else:
                        src_la_tree[info.filename] = src_zf.read(info)

                if src_la_tree:
                    try:
                        validate_livearea({'sce_sys/icon0.png': livearea_files['sce_sys/icon0.png'], **src_la_tree})
                    except ValueError:
                        preserve_livearea_tree = False
                    else:
                        preserve_livearea_tree = True

                if src_pic0 is not None:
                    try:
                        validate_livearea({
                            'sce_sys/icon0.png': livearea_files['sce_sys/icon0.png'],
                            src_pic0[0]: src_pic0[1],
                        })
                    except ValueError:
                        preserve_pic0 = False
                    else:
                        preserve_pic0 = True

                merged = dict(livearea_files)
                if preserve_livearea_tree:
                    merged.update(src_la_tree)
                if preserve_pic0 and src_pic0 is not None:
                    merged[src_pic0[0]] = src_pic0[1]
                validate_livearea(merged)

            for info in src_infos:
                low = info.filename.rstrip('/').lower()
                if _is_livearea_vpk_entry(info.filename):
                    if low in override_lower:
                        continue
                    if low == 'sce_sys/pic0.png':
                        if info.is_dir() or not preserve_pic0:
                            continue
                    elif low == 'sce_sys/livearea' or low.startswith('sce_sys/livearea/'):
                        if not preserve_livearea_tree:
                            continue
                    else:
                        continue
                new_info = zipfile.ZipInfo(filename=info.filename, date_time=info.date_time)
                new_info.compress_type = info.compress_type
                new_info.comment = info.comment
                new_info.extra = info.extra
                new_info.create_system = info.create_system
                new_info.external_attr = info.external_attr
                new_info.internal_attr = info.internal_attr
                new_info.flag_bits = info.flag_bits & ~0x08
                data = b'' if info.is_dir() else src_zf.read(info)
                dst_zf.writestr(new_info, data, compress_type=info.compress_type)

            for rel_path in validated_paths:
                data = livearea_files[rel_path]
                zi = zipfile.ZipInfo(filename=rel_path, date_time=ZIP_DATE_TIME)
                zi.create_system = 3
                zi.compress_type = zipfile.ZIP_DEFLATED
                zi.external_attr = (stat.S_IFREG | 0o644) << 16
                dst_zf.writestr(zi, data, compress_type=zipfile.ZIP_DEFLATED)
                digests[rel_path] = hashlib.sha256(data).hexdigest()

        os.replace(tmp_path, dst_vpk)
        tmp_path = None
    finally:
        if tmp_path is not None and tmp_path.exists():
            try:
                tmp_path.unlink()
            except OSError:
                pass

    return digests
