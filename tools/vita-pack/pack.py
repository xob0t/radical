# ruff: noqa: N806, UP031
"""Repacks Terminator 2D: NO FATE's twelve 4096x4096 texture packs into small pages for Radical's repacked
atlases (runtime/render/atlas.h, docs/atlas.md).

The scheme, the packer and the check are the T2D Vita port's (t2d-no-fate-vita, tools/downgrade/atlas/repack.py
at 5a6af17, MIT, (c) 2026 xob0t; docs/textures.md there). What changed for Radical:
  - The output is the engine's: raw pages in the layout the device uploads as they are, and one manifest that maps
    every frame rect of every pack to its place in a page. The game's code is not changed: the engine recognises
    a pack when the game decodes it (ImageConversion.LoadImage) and moves each draw from that pack to its page.
  - Pages are RGBA 4444 in GXM's U4U4U4U4_ABGR layout (R in bits 0-3, A in 12-15), or RGBA8 (--format rgba8,
    exact, for render checks). Rows run bottom first, as Radical keeps Texture2D rows.
  - The game's files are read only after tools/recovered/build.py's ownership check (check_game: a Valve-signed
    steam_api64.dll, through radical.exe --check-steam-api, and the known game build).

Every frame gets one place in one page for the whole game. Frames are grouped by the set of scenes that use
them (the port's scenes.json, read in place from the port), so a scene draws from few pages. Pages are 1024x1024;
a frame too big for one gets a power-of-two texture of its own, shared with big frames of the same scene set.
Each rect has `--pad` transparent texels on every side. Pages wrap with Repeat: two of the four meshes the game
bakes per frame sample at uv - 1, and every page side divides 4096, so they read the same texels.

After writing, every frame is read back through the manifest and the written pages and compared with its pack
(rounded to 4 bits per channel for RGBA 4444) byte for byte, with its transparent border; a difference stops the
run.

Outputs, in --out (default work/vita-pack/<format>):
  atlas.bin      the manifest (format below, and runtime/render/atlas.cpp)
  pNNN.bin       pages, raw texels
  report.json, memory.md   pages and bytes per scene

atlas.bin, little-endian, format 1:
  'RATL' u32 format, u32 packs, u32 pages
  per page: u16 width, u16 height, u8 texel format (1 RGBA4444 GXM, 2 RGBA8), u8[3] 0, u32 bytes, u32 CRC-32 of
            the page file
  per pack: u32 PNG size, u32 CRC-32 of the PNG bytes, u16 width, u16 height, u32 rects;
            per rect: u16 x, y (from the bottom), w, h, u16 page, u16 x, y in the page (from the bottom)

Usage: python -I tools/vita-pack/pack.py [--game <T2D folder>] [--asm <Rewind>/Assembly-CSharp.dll]
                                         [--format rgba4444|rgba8] [--out <dir under work/>]
"""

import argparse
import collections
import hashlib
import io
import json
import os
import struct
import sys
import time
import zlib
from pathlib import Path

import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import frametable  # noqa: E402
import packs as packs_mod  # noqa: E402

REPO = HERE.parents[1]
WORK = REPO / 'work'
# The ownership check, the game's folder and the port's checkout are tools/recovered/build.py's.
sys.path.insert(0, str(REPO / 'tools' / 'recovered'))
import build as recovered  # noqa: E402

MB = 1024 * 1024
LANGS = ('CNS', 'CNT', 'JP', 'KR')
MAGIC, FORMAT = b'RATL', 1
TEXEL_FORMATS = {'rgba4444': 1, 'rgba8': 2}
MAX_TEXTURE = 4096


def log(msg, t0=[time.time()]):  # noqa: B006
    print(f'[{time.time() - t0[0]:5.1f}s] {msg}', flush=True)


# ---- packing (the port's) ---------------------------------------------------------------------------------


def pow2(n):
    p = 1
    while p < n:
        p *= 2
    return p


class Skyline:
    """Bottom-left skyline packer (the port's, from its tools/assess/atlas-usage/memory_model.py)."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.sky = [(0, 0, w)]
        self.used = 0
        self.top = 0

    def find(self, rw, rh):
        best = None
        for i, (x, y, _w) in enumerate(self.sky):
            if x + rw > self.w:
                break
            top, need, j = y, rw, i
            while need > 0:
                _sx, sy, sw = self.sky[j]
                top = max(top, sy)
                need -= sw
                j += 1
            if top + rh > self.h:
                continue
            if best is None or (top + rh, x) < (best[0], best[1]):
                best = (top + rh, x, top)
        return best

    def place(self, rw, rh):
        b = self.find(rw, rh)
        if b is None:
            return None
        _, x, top = b
        new = []
        for sx, sy, sw in self.sky:
            ex = sx + sw
            if ex <= x or sx >= x + rw:
                new.append((sx, sy, sw))
                continue
            if sx < x:
                new.append((sx, sy, x - sx))
            if ex > x + rw:
                new.append((x + rw, sy, ex - x - rw))
        new.append((x, top + rh, rw))
        new.sort()
        merged = []
        for s in new:
            if merged and merged[-1][1] == s[1] and merged[-1][0] + merged[-1][2] == s[0]:
                merged[-1] = (merged[-1][0], s[1], merged[-1][2] + s[2])
            else:
                merged.append(s)
        self.sky = merged
        self.used += rw * rh
        self.top = max(self.top, top + rh)
        return x, top


def decode(png):
    im = Image.open(io.BytesIO(png))
    im = im.convert('RGBA') if im.mode != 'RGBA' else im
    return np.asarray(im)


def png_rect(arr, f):
    """A frame's pixels in its pack: rows from the top (the frame table's y is from the bottom)."""
    H = arr.shape[0]
    top = H - f['y'] - f['h']
    return arr[top : top + f['h'], f['x'] : f['x'] + f['w']]


def scene_use(table, scenes_json):
    """Per image row: the scene indices that draw it."""
    n = len(scenes_json['scenes'])
    consts = table['constants']
    row_of = {}
    for im in table['images']:
        row_of.setdefault(im['id'], im['row'])  # AssetsEmbed.loadImage finds the first row with the id
    use, unknown = {}, []
    for name, v in scenes_json['images'].items():
        row = row_of.get(consts.get(name))
        if name not in consts or row is None:
            unknown.append(name)
            continue
        use[row] = frozenset(range(n)) if v == '*' else frozenset(v)
    return use, unknown


def group_key(scenes, row_name, n, global_frac):
    if scenes:
        if len(scenes) >= global_frac * n:
            return (0, ())
        return (1, tuple(sorted(scenes)))
    suf = row_name.rsplit('_', 1)[-1]
    if 'FONT' in row_name and suf in LANGS:
        return (2, ('lang:' + suf,))
    return (3, ('unreached',))


def pack(items, page, pad):
    """items: dicts with w, h, key. Sets item['page'], item['px'], item['py'] (coordinates from the top).
    Returns the pages: dicts with w, h, items."""
    pages = []
    small = [it for it in items if it['w'] + 2 * pad <= page and it['h'] + 2 * pad <= page]
    big = [it for it in items if not (it['w'] + 2 * pad <= page and it['h'] + 2 * pad <= page)]

    cur = None
    for it in sorted(small, key=lambda it: (it['key'], -it['h'], -it['w'], it['ident'])):
        rw, rh = it['w'] + pad, it['h'] + pad
        # A new page when frames no scene reaches start (language fonts, then the rest: they get pages of their
        # own), or when the scene set changes and the page is nine tenths full.
        if cur is not None and (
            (cur['key'][0] != it['key'][0] and it['key'][0] >= 2)
            or (cur['key'] != it['key'] and cur['sky'].used > 0.9 * (page - pad) ** 2)
        ):
            cur = None
        pos = cur['sky'].place(rw, rh) if cur is not None else None
        if pos is None:
            cur = {'sky': Skyline(page - pad, page - pad), 'w': page, 'h': page, 'items': [], 'key': it['key']}
            pages.append(cur)
            pos = cur['sky'].place(rw, rh)
            assert pos is not None
        cur['key'] = it['key']
        it['page'], it['px'], it['py'] = len(pages) - 1, pos[0] + pad, pos[1] + pad
        cur['items'].append(it)
    # Oversize frames: textures of their own, power-of-two sized, shared by frames of the same key that fit.
    by_key = collections.OrderedDict()
    for it in sorted(big, key=lambda it: (it['key'], -it['w'], -it['h'], it['ident'])):
        by_key.setdefault(it['key'], []).append(it)
    for key, group in by_key.items():
        open_pages = []
        for it in group:
            rw, rh = it['w'] + pad, it['h'] + pad
            placed = None
            for pg in open_pages:
                pos = pg['sky'].place(rw, rh)
                if pos is not None:
                    placed = (pg, pos)
                    break
            if placed is None:
                if it['w'] + 2 * pad > MAX_TEXTURE or it['h'] + 2 * pad > MAX_TEXTURE:
                    raise SystemExit('frame %dx%d does not fit a %d texture with its padding' % (it['w'], it['h'], MAX_TEXTURE))
                W = min(MAX_TEXTURE, pow2(it['w'] + 2 * pad))
                pg = {'sky': Skyline(W - pad, MAX_TEXTURE - pad), 'w': W, 'h': None, 'items': [], 'key': key}
                pages.append(pg)
                open_pages.append(pg)
                placed = (pg, pg['sky'].place(rw, rh))
            pg, pos = placed
            it['page'], it['px'], it['py'] = pages.index(pg), pos[0] + pad, pos[1] + pad
            pg['items'].append(it)
        for pg in open_pages:
            pg['h'] = pow2(pg['sky'].top + pad)
    return pages


# ---- outputs ----------------------------------------------------------------------------------------------


def crc32(data):
    """CRC-32 (zlib's, the PNG one), as runtime/render/atlas.cpp computes it."""
    return zlib.crc32(data) & 0xFFFFFFFF


def quantize4(arr):
    """8-bit channels to 4 bits, rounded to nearest (as gxm::pack_rgba4444)."""
    return ((arr.astype(np.uint16) * 15 + 127) // 255).astype(np.uint8)


def encode(canvas, fmt):
    """Page texels, rows bottom first. canvas: rows from the top, RGBA8."""
    rows = canvas[::-1]
    if fmt == 'rgba8':
        return np.ascontiguousarray(rows).tobytes()
    q = quantize4(rows).astype(np.uint16)
    return (q[..., 0] | (q[..., 1] << 4) | (q[..., 2] << 8) | (q[..., 3] << 12)).astype('<u2').tobytes()


def decode_page(data, w, h, fmt):
    """encode() back to RGBA8 rows from the top (each nibble times 17, as the GPU reads 4-bit UNORM)."""
    if fmt == 'rgba8':
        return np.frombuffer(data, np.uint8).reshape(h, w, 4)[::-1]
    v = np.frombuffer(data, '<u2').reshape(h, w)[::-1]
    return (np.stack([v & 15, (v >> 4) & 15, (v >> 8) & 15, (v >> 12) & 15], axis=-1) * 17).astype(np.uint8)


def page_name(i):
    return 'p%03d.bin' % i


def write_if_changed(path, data):
    if path.exists() and path.read_bytes() == data:
        return
    part = path.with_name(path.name + '.part')
    part.write_bytes(data)
    os.replace(part, path)


def manifest(pages, page_bytes, pack_rects, pngs, fmt):
    out = bytearray(MAGIC + struct.pack('<III', FORMAT, len(pngs), len(pages)))
    for p, pg in enumerate(pages):
        data = page_bytes[p]
        out += struct.pack('<HHB3xII', pg['w'], pg['h'], TEXEL_FORMATS[fmt], len(data), crc32(data))
    for k in range(len(pngs)):
        rects = pack_rects[k]
        out += struct.pack('<IIHHI', len(pngs[k]), crc32(pngs[k]), 4096, 4096, len(rects))
        for (x, y, w, h), it in sorted(rects.items()):
            pg = pages[it['page']]
            out += struct.pack('<HHHHHHH', x, y, w, h, it['page'], it['px'], pg['h'] - it['py'] - h)
    return bytes(out)


def read_manifest(data):
    assert data[:4] == MAGIC
    fmt, npacks, npages = struct.unpack_from('<III', data, 4)
    assert fmt == FORMAT
    pos = 16
    pages = []
    for _ in range(npages):
        w, h, tf, size, hsh = struct.unpack_from('<HHB3xII', data, pos)
        pages.append((w, h, tf, size, hsh))
        pos += 16
    packs = []
    for _ in range(npacks):
        size, hsh, pw, ph, n = struct.unpack_from('<IIHHI', data, pos)
        pos += 16
        rects = [struct.unpack_from('<HHHHHHH', data, pos + 14 * i) for i in range(n)]
        pos += 14 * n
        packs.append((size, hsh, pw, ph, rects))
    assert pos == len(data)
    return pages, packs


def check(out, decoded, pad, fmt):
    """Every rect of every pack through atlas.bin and the written pages, against its pack: the same texels
    (rounded for RGBA 4444), and `pad` transparent texels around it unless another rect is there."""
    pages, packs = read_manifest((out / 'atlas.bin').read_bytes())
    arrs = []
    for p, (w, h, _tf, size, hsh) in enumerate(pages):
        data = (out / page_name(p)).read_bytes()
        assert len(data) == size and crc32(data) == hsh, page_name(p)
        arrs.append(decode_page(data, w, h, fmt))
    bad, border_bad, rects_on = [], [], collections.defaultdict(set)
    count = 0
    for k, (_size, _hsh, _pw, _ph, rects) in enumerate(packs):
        for x, y, w, h, p, px, py in rects:
            arr = arrs[p]
            H = arr.shape[0]
            top = H - py - h
            got = arr[top : top + h, px : px + w]
            want = png_rect(decoded[k], {'x': x, 'y': y, 'w': w, 'h': h})
            if fmt == 'rgba4444':
                want = quantize4(want) * 17
            count += 1
            if got.shape != want.shape or not np.array_equal(got, want):
                bad.append((k, x, y, w, h))
            rects_on[p].add((px, top, w, h))
    for p, rects in rects_on.items():
        arr = arrs[p]
        H, W = arr.shape[:2]
        cover = np.zeros((H, W), bool)
        for x, top, w, h in rects:
            cover[top : top + h, x : x + w] = True
        for x, top, w, h in rects:
            y0, y1, x0, x1 = top - pad, top + h + pad, x - pad, x + w + pad
            if y0 < 0 or x0 < 0 or y1 > H or x1 > W:
                border_bad.append((p, x, top, 'too close to the page edge'))
                continue
            if np.any(arr[y0:y1, x0:x1][~cover[y0:y1, x0:x1]] != 0):
                border_bad.append((p, x, top, 'border not transparent'))
            if cover[y0:y1, x0:x1].sum() != w * h:
                border_bad.append((p, x, top, 'another rect within the padding'))
    return {'rects': count, 'mismatched': bad, 'border_problems': border_bad}


def overlaps(pack_rects):
    """Distinct rects of one pack that overlap without being the same rect (the engine then takes the smallest
    that holds a draw's UVs)."""
    n = 0
    for rects in pack_rects:
        rs = sorted(rects)
        for i, (x, y, w, h) in enumerate(rs):
            for x2, y2, w2, h2 in rs[i + 1 :]:
                if x2 >= x + w:
                    break
                if x2 < x + w and x < x2 + w2 and y2 < y + h and y < y2 + h2:
                    n += 1
    return n


# ---- main -------------------------------------------------------------------------------------------------


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--game', default=str(recovered.STEAM_GAME), help='T2D install (read only, after the ownership check)')
    ap.add_argument(
        '--asm',
        default=str(WORK / 'recovered' / 'rewind' / 'assemblies' / 'Assembly-CSharp.dll'),
        help="Rewind's Assembly-CSharp.dll (tools/recovered/build.py's recover stage; or the port's "
        'work/recover/assemblies), for the frame table',
    )
    ap.add_argument('--scenes', help="the port's scenes.json (default: read in place from the port)")
    ap.add_argument('--format', choices=sorted(TEXEL_FORMATS), default='rgba4444')
    ap.add_argument('--out', help='output folder under work/ (default work/vita-pack/<format>)')
    ap.add_argument('--page', type=int, default=1024)
    ap.add_argument('--pad', type=int, default=2)
    ap.add_argument('--global-frac', type=float, default=0.5, help='frames in at least this share of scenes share pages')
    ap.add_argument('--no-check', action='store_true')
    a = ap.parse_args()

    # Before anything reads the game: Valve's steam_api64.dll and the build the frame table was read for.
    try:
        build, _, _ = recovered.check_game(a.game)
    except recovered.Refused as e:
        sys.exit(f'refusing to read the game: {e}')
    log(f"{a.game} is {build}, with Valve's steam_api64.dll")
    out = recovered.inside_work(a.out or WORK / 'vita-pack' / a.format)
    out.mkdir(parents=True, exist_ok=True)
    scenes_path = Path(a.scenes) if a.scenes else recovered.default_port() / 'tools/downgrade/atlas/scenes.json'
    if not Path(a.asm).is_file():
        sys.exit(f'no {a.asm}: run tools/recovered/build.py (its recover stage), or pass --asm')

    table = frametable.read(a.asm, log=log)
    if table['problems']:
        sys.exit('frame table: %d problems, e.g. %s' % (len(table['problems']), table['problems'][:5]))
    log('frame table: %d rows, %d frames' % (table['rows'], sum(len(i['frames']) for i in table['images'])))
    pngs = packs_mod.load(a.game)
    decoded = {k: decode(v) for k, v in sorted(pngs.items())}
    for k, arr in decoded.items():
        if arr.shape[:2] != (table['pack_size'], table['pack_size']):
            sys.exit('pack %d is %s, not %d square' % (k, arr.shape, table['pack_size']))
    log('%d packs decoded' % len(decoded))
    scenes_json = json.loads(scenes_path.read_text(encoding='utf-8'))
    n = len(scenes_json['scenes'])
    use, unknown = scene_use(table, scenes_json)
    if unknown:
        log('%s: %d images no row loads: %s' % (scenes_path.name, len(unknown), unknown[:5]))

    # One item per distinct (size, pixels); every distinct pack rect points at one.
    items, by_hash, pack_rects = [], {}, [dict() for _ in range(len(pngs))]
    for im in table['images']:
        for f in im['frames']:
            if f['pack'] not in decoded:
                sys.exit('row %d: pack %d missing' % (im['row'], f['pack']))
            if f['w'] == 0 or f['h'] == 0:
                continue
            px = png_rect(decoded[f['pack']], f)
            hsh = hashlib.sha1(struct.pack('<HH', f['w'], f['h']) + px.tobytes()).digest()
            it = by_hash.get(hsh)
            if it is None:
                it = {'w': f['w'], 'h': f['h'], 'scenes': set(), 'names': set(), 'ident': (f['pack'], f['x'], f['y']),
                      'src': f}
                by_hash[hsh] = it
                items.append(it)
            it['scenes'] |= use.get(im['row'], frozenset())
            it['names'].add(im['name'])
            pack_rects[f['pack']][(f['x'], f['y'], f['w'], f['h'])] = it
    for it in items:
        it['key'] = min(group_key(it['scenes'], nm, n, a.global_frac) for nm in sorted(it['names']))
    log('%d distinct frames, %d distinct pack rects; %d pairs of rects overlap in a pack'
        % (len(items), sum(len(r) for r in pack_rects), overlaps(pack_rects)))

    pages = pack(items, a.page, a.pad)
    log('%d pages' % len(pages))
    page_bytes = []
    for p, pg in enumerate(pages):
        canvas = np.zeros((pg['h'], pg['w'], 4), np.uint8)
        for it in pg['items']:
            canvas[it['py'] : it['py'] + it['h'], it['px'] : it['px'] + it['w']] = png_rect(decoded[it['src']['pack']], it['src'])
        data = encode(canvas, a.format)
        page_bytes.append(data)
        write_if_changed(out / page_name(p), data)
    for f in out.glob('p*.bin'):
        if f.name[1:4].isdigit() and int(f.name[1:4]) >= len(pages):
            f.unlink()
    write_if_changed(out / 'atlas.bin', manifest(pages, page_bytes, pack_rects, pngs, a.format))
    log('pages and atlas.bin written to %s' % out)

    bpt = 2 if a.format == 'rgba4444' else 4

    def size(p, per=bpt):
        return pages[p]['w'] * pages[p]['h'] * per

    scene_pages = [sorted({p for p, pg in enumerate(pages) if any(k in it['scenes'] for it in pg['items'])}) for k in range(n)]
    per_scene = []
    for k, sc in enumerate(scenes_json['scenes']):
        ps = scene_pages[k]
        per_scene.append({
            'scene': sc['name'],
            'keys': sc['keys'],
            'pages': ps,
            'oversize': sum(1 for p in ps if (pages[p]['w'], pages[p]['h']) != (a.page, a.page)),
            'mb_4444': sum(size(p, 2) for p in ps) / MB,
        })
    groups = collections.Counter(pg['key'][0] for pg in pages)
    report = {
        'build': build,
        'format': a.format,
        'page': a.page,
        'pad': a.pad,
        'pages': len(pages),
        'page_sizes': [(pg['w'], pg['h']) for pg in pages],
        'oversize_pages': sum(1 for pg in pages if (pg['w'], pg['h']) != (a.page, a.page)),
        'pages_by_group': {'shared': groups[0], 'scene': groups[1], 'language': groups[2], 'unreached': groups[3]},
        'total_mb': sum(size(p) for p in range(len(pages))) / MB,
        'total_mb_4444': sum(size(p, 2) for p in range(len(pages))) / MB,
        'fill': sum(it['w'] * it['h'] for it in items) / sum(pg['w'] * pg['h'] for pg in pages),
        'distinct_frames': len(items),
        'per_scene': per_scene,
        'unknown_scene_images': unknown,
    }
    if not a.no_check:
        res = check(out, decoded, a.pad, a.format)
        report['check'] = {
            'rects': res['rects'],
            'mismatched': len(res['mismatched']),
            'border_problems': len(res['border_problems']),
            'examples': [list(map(str, x)) for x in (res['mismatched'] + res['border_problems'])[:10]],
        }
        log('check: %d rects compared, %d differ, %d border problems'
            % (res['rects'], len(res['mismatched']), len(res['border_problems'])))
    (out / 'report.json').write_text(json.dumps(report, indent=1), encoding='utf-8')
    with open(out / 'memory.md', 'w', newline='\n', encoding='utf-8') as fh:
        fh.write('| Scene | pages | oversize | MB (RGBA 4444) |\n|---|---|---|---|\n')
        fh.writelines('| %s | %d | %d | %.1f |\n' % (s['scene'], len(s['pages']), s['oversize'], s['mb_4444']) for s in per_scene)
    log('%d pages (%d oversize), %.0f MB in all as %s (%.0f MB as RGBA 4444), fill %.0f%%'
        % (len(pages), report['oversize_pages'], report['total_mb'], a.format, report['total_mb_4444'], 100 * report['fill']))
    if not a.no_check and (report['check']['mismatched'] or report['check']['border_problems']):
        sys.exit('the check failed; see %s' % (out / 'report.json'))


if __name__ == '__main__':
    main()
