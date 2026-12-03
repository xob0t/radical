"""Generic PS Vita LiveArea helpers (8-bit indexed PNG encoding, cover crop, drop shadow, and a1 template.xml).

Adapted from t2d-no-fate-vita/tools/downgrade/livearea.py (MIT, (c) 2026 xob0t) and katana-zero-vita/livearea/template.xml.
"""

import io

from PIL import Image, ImageFilter

PALETTE_COLORS = 256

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


def indexed_png(image):
    """Converts an image to a 256-color 8-bit indexed Pillow Image (Vita LiveArea format)."""
    return image.convert('RGB').quantize(PALETTE_COLORS, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)


def indexed_transparent_png(rgba):
    """Converts an RGBA image to 8-bit indexed with one transparent palette entry (tRNS)."""
    size = rgba.size
    rgb = Image.new('RGB', size, (0, 0, 0))
    rgb.paste(rgba, mask=rgba.getchannel('A'))
    image = rgb.quantize(PALETTE_COLORS - 1, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    clear = PALETTE_COLORS - 1
    palette = [*image.getpalette()[: 3 * clear], 0, 0, 0]
    alpha = rgba.getchannel('A').point(lambda a: 255 if a >= 128 else 0)
    image.paste(clear, mask=alpha.point(lambda a: 255 - a))
    image.putpalette(palette)
    image.info['transparency'] = clear
    return image


def cover_crop(image, size):
    """Scales `image` proportionally to cover `size` and centre-crops to exact `size`."""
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
    """Encodes a Pillow Image (preserving tRNS transparency if present) to PNG bytes."""
    buf = io.BytesIO()
    if 'transparency' in image.info:
        image.save(buf, format='PNG', optimize=True, transparency=image.info['transparency'])
    else:
        image.save(buf, format='PNG', optimize=True)
    return buf.getvalue()
