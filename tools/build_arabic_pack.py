#!/usr/bin/env python3
"""Build xbox/Assets/arabic/arabic_pack.bin: the open, game-free Arabic asset pack.

The pack holds ONLY:
  * the community Arabic text (ar_text.json, logical order) shaped with upstream arshape.py, exactly as
    apply_ar.to_game() shapes it when no width is given, plus the EXTRA string; REWRAP strings stay logical;
  * 8-bit alpha glyph masks of the Arabic presentation forms and Arabic-Indic digits, rendered from
    Amiri-Bold (SIL OFL 1.1, the bundled xbox/Assets/fonts/Amiri-Bold.ttf, Amiri 1.003) for both dsfont24 and
    talkfont24 (chosen by inspection: Amiri-Regular loses its hairlines at 20 px), with the upstream dot spacing
    and joining overlap (make_ar_font.render);
  * the title logo as BC1 (DXT1) texels of the 1024x1024 texture "Title" (make_ar_title.py layout);
  * 8-bit alpha masks of the HUD labels (make_ar_hud.py letters) and of the five centre-screen banners
    (make_ar_banners.py phrases, Amiri-Bold, SIL OFL 1.1);
  * the bidi classes of the code points the strings use (exact, from unicodedata).
It holds no Sony / FromSoftware bytes: no disc file, no CCM / TPF / FMG / DRB, no English game text.
Layouts that depend on the player's disc (cell positions, BC3 page edits, the banner tint and the label box
colours) are NOT in the pack; the patcher derives them at install time from the player's own files.

Usage:
  build_arabic_pack.py --upstream /tmp/upstream_des --out xbox/Assets/arabic/arabic_pack.bin

Format (little-endian), version 1:
  0x00 'DSAR'  u16 version  u16 section_count  u32 total_size  u32 crc32(bytes[0x10:total_size])
  0x10 section table: section_count x (tag[4], u32 raw_size, u32 comp_size, u32 offset)
  sections: zlib (RFC 1950) streams, each raw_size bytes after inflation.
  STR0: u32 count; per string: u8 bnd (0 menu, 1 item), u16 fmg, u32 id, u8 flags, u32 units,
        units x UTF-16LE code units. flags: 1 US_ONLY, 2 REWRAP (logical text, wrapped by the patcher),
        4 EXTRA (string the game does not have, added for a menu.drb shape).
  GLY0: u32 count; per glyph: u32 cp, u8 style (0 dsfont24, 1 talkfont24), u8 is_digit, u8 width,
        u8 height, u8 advance (the CCM advance: width - 1 for joining-right forms, else width), i8 pre,
        i8 bearing_y, u8 reserved, then width*height alpha bytes. Cell height is 26, baseline row 19.
  TTL0: BC1 mip 0 of the 1024x1024 "Title" texture (524288 bytes); not compressed further than zlib.
  HUD0: u32 count (2); per label: u16 x0, u16 y0, u16 w, u16 h, u16 n, n x UTF-16LE text, w*h alpha.
  BAN0: u32 count (5); per banner: u8 name_len, name, u16 w, u16 h, u16 area_count, per area: u16 x0,
        u16 x1, u16 n, n x UTF-16LE text; then w*h alpha (the whole texture, areas composed).
  XBX0: u32 count (3); per atlas: u8 name_len, name, u16 cell count; per cell: u16 x0, y0, x1, y1, u8 flags
        (1 = Menu08 HUD label), then RGBA8 pixels (x1-x0)*(y1-y0)*4. The Xbox pad's button sprites, procedural.
  BIDI: u32 count; per entry: u32 cp, u8 class (0 L,1 R,2 AL,3 EN,4 ES,5 ET,6 AN,7 CS,8 NSM,9 BN,10 B,
        11 S,12 WS,13 ON).
  META: UTF-8 JSON with the upstream commit, the rendering settings and the SHA-256 of each input.
"""
import argparse
import hashlib
import json
import math
import os
import re
import struct
import sys
import unicodedata
import zlib

import numpy as np
from PIL import Image, ImageDraw, ImageFont

# The Xbox pad's button sprites (XBX0) are drawn here from the procedural shapes of kbm_icons.py. kbm_icons is
# imported for its pure helpers only (plate, round_button, menu_plate_icon, menu_button without text). Its
# xbox_cells() is NOT used: its letters come from the game's own dsfont24 glyphs, which need the player's disc.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kbm_icons as kbm                  # noqa: E402

# Upstream rules, mirrored from translations/arabic/apply_ar.py (kept in step by the cross-check test).
TOKENS = r'<\?[^?>]*\?>|\+\d+'
REWRAP = {('menu', 1), ('menu', 3), ('menu', 30), ('menu', 78),
          ('item', 16), ('item', 17), ('item', 23), ('item', 24),
          ('item', 25), ('item', 26), ('item', 27), ('item', 29)}
EXTRA = {('menu', 70): {6104: 'عناصر الشاشة'}}
US_ONLY = {('menu', 77): {30101}}
BND_ID = {'menu': 0, 'item': 1}

FLAG_US_ONLY, FLAG_REWRAP, FLAG_EXTRA = 1, 2, 4
BIDI_CLASSES = ['L', 'R', 'AL', 'EN', 'ES', 'ET', 'AN', 'CS', 'NSM', 'BN', 'B', 'S', 'WS', 'ON']
CELL_H = 26
BASELINE = 19
# The banner and HUD masks are drawn with Pillow's BASIC layout (arshape shapes the text) on every build machine,
# so the pack is the same wherever it is built (RAQM, when present, would order the text differently).
BANNER_SS, BANNER_ALEF, BANNER_WGHT, BANNER_MARGIN = 4, 1.0, 500, 12
BANNER_CAP_H, BANNER_BASE = 40, 84          # canonical capital height and baseline row of an English banner
HUD_SS, HUD_BOX = 6, (1, 2, 18, 17)         # canonical letter box inside the 19x19 label cell (x0, y0, x1, y1)
HUD_LABELS = [((79, 404), 'يس'), ((102, 404), 'يم')]   # menu.drb's L and R labels (make_ar_hud.py)
BANNERS = [('Menu15', [((0, 440), 'لقد مت'), ((440, 1024), 'ثم بعثت')]),     # YOU DIED / YOU REVIVED
           ('Menu14', [((0, 1024), 'تدمر الشيطان')]),                       # THE DEMON WAS DESTROYED
           ('Menu16', [((0, 1024), 'إسترجعت الأرواح المفقودة')]),           # YOU REGAINED LOST SOUL
           ('Menu17', [((0, 1024), 'تدمر الهدف')]),                         # TARGET WAS DESTROYED
           ('Menu18', [((0, 1024), 'تدمر الطيف الأسود')])]                  # BLACK PHANTOM WAS DESTROYED
BANNER_ORDER = ['Menu14', 'Menu15', 'Menu16', 'Menu17', 'Menu18']
TITLE_W, TITLE_H = 1024, 1024


def sha256(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()


def upstream_sha(root):
    """HEAD commit of the upstream clone, read from .git without running git."""
    head = open(os.path.join(root, '.git', 'HEAD'), encoding='utf-8').read().strip()
    if head.startswith('ref: '):
        ref = os.path.join(root, '.git', head[5:])
        if os.path.isfile(ref):
            return open(ref, encoding='utf-8').read().strip()
        packed = os.path.join(root, '.git', 'packed-refs')
        for line in open(packed, encoding='utf-8'):
            parts = line.split()
            if len(parts) == 2 and parts[1] == head[5:]:
                return parts[0]
        raise SystemExit('cannot resolve upstream HEAD')
    return head


def load_upstream(upstream):
    """arshape (pure stdlib), make_ar_font and make_ar_title (their own imports resolve inside the clone)."""
    arab = os.path.join(upstream, 'translations', 'arabic')
    sys.path.insert(0, arab)
    sys.path.insert(0, os.path.join(upstream, 'tools'))
    import arshape                    # noqa: E402
    import make_ar_font               # noqa: E402
    import make_ar_title              # noqa: E402
    return arshape, make_ar_font, make_ar_title


def to_game(arshape, text):
    """apply_ar.to_game(text) with width=None: strip each line, shape, put in visual order."""
    out = []
    for line in text.split('\n'):
        line = line.strip(' ')
        out.append(arshape.visual(arshape.shape(line, token_re=TOKENS), token_re=TOKENS))
    return '\n'.join(out)


LATIN = re.compile(r'[A-Za-z]')
ARABIC_LETTER = re.compile('[\u0621-\u064A]')
MIXED = [0]


def check_no_latin(text, where):
    """Refuse predominantly-Latin strings (English game text). Short Latin words such as button names
    inside Arabic sentences (e.g. "START") are allowed and counted."""
    stripped = re.sub(TOKENS, '', text)
    latin = len(LATIN.findall(stripped))
    arabic = len(ARABIC_LETTER.findall(stripped))
    if latin and latin >= arabic:
        raise SystemExit('English game text in %s: %r' % (where, stripped[:80]))
    if latin:
        MIXED[0] += 1


def build_strings(arshape, ar, seen_text):
    records = []
    seen = set()
    for bnd in ('menu', 'item'):
        for fmg_s, entries in ar.get(bnd, {}).items():
            fmg = int(fmg_s)
            for id_s, text in entries.items():
                eid = int(id_s)
                flags = 0
                if (bnd, fmg) in REWRAP:
                    flags |= FLAG_REWRAP
                    # logical; wrapped on device. NFC here, as arshape.shape() normalises first.
                    stored = unicodedata.normalize('NFC', '\n'.join(l.strip(' ') for l in text.split('\n')))
                else:
                    stored = to_game(arshape, text)
                if eid in US_ONLY.get((bnd, fmg), set()):
                    flags |= FLAG_US_ONLY
                check_no_latin(text, '%s/%d/%d' % (bnd, fmg, eid))
                records.append((BND_ID[bnd], fmg, eid, flags, stored))
                seen.add((bnd, fmg, eid))
                seen_text.append(stored)
    for (bnd, fmg), table in EXTRA.items():
        for eid, text in table.items():
            if (bnd, fmg, eid) in seen:
                raise SystemExit('EXTRA id already in ar_text.json: %s/%d/%d' % (bnd, fmg, eid))
            check_no_latin(text, 'extra %s/%d/%d' % (bnd, fmg, eid))
            stored = to_game(arshape, text)
            records.append((BND_ID[bnd], fmg, eid, FLAG_EXTRA, stored))
            seen_text.append(stored)
    records.sort(key=lambda r: (r[0], r[1], r[2]))
    out = bytearray(struct.pack('<I', len(records)))
    for bnd, fmg, eid, flags, text in records:
        units = text.encode('utf-16-le')
        out += struct.pack('<BHIBI', bnd, fmg, eid, flags, len(units) // 2) + units
    return bytes(out), len(records)


def render_glyphs(make_ar_font):
    """The glyph cells of make_ar_font.build(): render() for every presentation form and digit, with the
    upstream dot spreading and joining strokes. The advance stored is the CCM advance the patcher writes."""
    out = bytearray()
    count = 0
    records = []
    for style_name, st0 in make_ar_font.STYLE.items():
        st = dict(st0)
        style_id = 0 if style_name == 'dsfont24' else 1
        for cp in make_ar_font.ARABIC + list(make_ar_font.DIGITS):
            cell = make_ar_font.render(cp, st, CELL_H)
            if cell is None:
                continue
            w = cell.shape[1]
            is_digit = 1 if cp in make_ar_font.DIGITS else 0
            if is_digit:
                adv = w
            else:
                adv = w - st['overlap'] if cp in make_ar_font.JOINS_RIGHT else w
            if not (0 < w <= 255 and 0 < adv <= 255):
                raise SystemExit('glyph U+%04X does not fit the record' % cp)
            records.append((cp, style_id, is_digit, w, CELL_H, adv, 0, 0, cell.tobytes()))
            count += 1
    out += struct.pack('<I', count)
    for cp, style_id, is_digit, width, height, advance, pre, bearing, alpha in records:
        out += struct.pack('<IBBBBBbbB', cp, style_id, is_digit, width, height, advance, pre, bearing, 0)
        out += alpha
    return bytes(out), count


def title_bc1(make_ar_title, art_path):
    """TTL0: mip 0 of the Title texture, built as make_ar_title.build() does (its layout and BC1 encoder)."""
    im = Image.open(art_path)
    if im.mode in ('RGBA', 'LA'):
        bg = Image.new('RGBA', im.size, (0, 0, 0, 255))
        bg.alpha_composite(im.convert('RGBA'))
        im = bg
    scr = np.asarray(im.convert('L').resize((make_ar_title.W, make_ar_title.H), Image.LANCZOS))
    page = np.zeros((TITLE_H, TITLE_W), np.uint8)
    page[0:720, 0:1024] = scr[:, :1024]
    page[729:985, 0:720] = np.asarray(Image.fromarray(scr[:, 1024:1280]).transpose(Image.ROTATE_270))
    data = make_ar_title.bc1_encode(page)
    if len(data) != TITLE_W * TITLE_H // 2:
        raise SystemExit('title BC1 size %d' % len(data))
    return data


def banner_font(size, naskh):
    f = ImageFont.truetype(naskh, size, layout_engine=ImageFont.Layout.BASIC)
    try:
        f.set_variation_by_axes([BANNER_WGHT])
    except Exception:
        pass
    return f


def alef_height(size, naskh):
    f = banner_font(size, naskh)
    im = Image.new('L', (size * 2, size * 3), 0)
    ImageDraw.Draw(im).text((size // 2, size * 2), 'ا', font=f, fill=255, anchor='ls')
    b = im.getbbox()
    return b[3] - b[1]


def banner_area_alpha(x0, x1, text, arshape, naskh):
    """make_ar_banners.draw_area with the English capitals replaced by BANNER_CAP_H, baseline BANNER_BASE, and
    the centre of the area. Returns an (128, x1-x0) uint8 alpha mask."""
    SS = BANNER_SS
    cx = (x1 - x0) / 2
    size = round(1000 * BANNER_CAP_H * SS * BANNER_ALEF / alef_height(1000, naskh))
    f = banner_font(size, naskh)
    W, H = (x1 - x0) * SS * 3, 128 * SS * 2
    big = Image.new('L', (W, H), 0)
    by = 128 * SS
    ImageDraw.Draw(big).text((W // 2, by), arshape.layout(text), font=f, fill=255, anchor='ms')
    l, t, r, b = big.getbbox()
    room = ((x1 - x0) - 2 * BANNER_MARGIN) * SS
    k = min(1.0, room / (r - l))
    g = big.crop((l, 0, r, H))
    if k < 1:
        g = g.resize((round(g.width * k), round(H * k)), Image.LANCZOS)
    out = Image.new('L', ((x1 - x0) * SS, 128 * SS), 0)
    out.paste(g, (round(cx * SS - g.width / 2), round(BANNER_BASE * SS - by * k)))
    return np.asarray(out.resize((x1 - x0, 128), Image.LANCZOS)).astype(np.uint8)


def hud_alpha(text, arshape, font_path):
    """make_ar_hud.draw_label's glyph, fitted to the canonical letter box, as a 19x19 alpha mask."""
    SS = HUD_SS
    ix0, iy0, ix1, iy1 = HUD_BOX
    w, h = 19, 19
    bw_, bh_ = (ix1 - ix0) * SS, (iy1 - iy0) * SS
    vis = arshape.visual(arshape.shape(text))
    f = ImageFont.truetype(font_path, 16 * SS, layout_engine=ImageFont.Layout.BASIC)
    try:
        f.set_variation_by_axes([700])
    except Exception:
        pass
    tmp = Image.new('L', (40 * SS, 30 * SS), 0)
    td = ImageDraw.Draw(tmp)
    bb = td.textbbox((4 * SS, 4 * SS), vis, font=f)
    td.text((4 * SS, 4 * SS), vis, font=f, fill=255)
    glyph = tmp.crop(bb)
    gh = bh_
    gw = round(glyph.width * gh / glyph.height)
    if gw > bw_:
        gw2 = max(bw_, round(gw * 0.7))
        if gw2 > bw_:
            gh = round(gh * bw_ / gw2)
            gw2 = bw_
        gw = gw2
    glyph = glyph.resize((gw, gh), Image.LANCZOS)
    big = Image.new('L', (w * SS, h * SS), 0)
    big.paste(glyph, (round((ix0 + ix1) / 2 * SS - gw / 2), round((iy0 + iy1) / 2 * SS - gh / 2)))
    return np.asarray(big.resize((w, h), Image.LANCZOS)).astype(np.uint8)


def pack_hud(arshape, font_path):
    out = bytearray(struct.pack('<I', len(HUD_LABELS)))
    for (x0, y0), text in HUD_LABELS:
        alpha = hud_alpha(text, arshape, font_path)
        units = text.encode('utf-16-le')
        out += struct.pack('<HHHHH', x0, y0, alpha.shape[1], alpha.shape[0], len(units) // 2) + units
        out += alpha.tobytes()
    return bytes(out)


def pack_banners(arshape, naskh):
    out = bytearray(struct.pack('<I', len(BANNER_ORDER)))
    table = dict(BANNERS)
    for name in BANNER_ORDER:
        areas = table[name]
        mask = np.zeros((128, 1024), np.uint8)
        for (x0, x1), text in areas:
            mask[:, x0:x1] = banner_area_alpha(x0, x1, text, arshape, naskh)
        nb = name.encode('ascii')
        out += struct.pack('<B', len(nb)) + nb + struct.pack('<HHH', 1024, 128, len(areas))
        for (x0, x1), text in areas:
            units = text.encode('utf-16-le')
            out += struct.pack('<HHH', x0, x1, len(units) // 2) + units
        out += mask.tobytes()
    return bytes(out)


def pack_bidi(texts):
    cps = set()
    for t in texts:
        cps.update(ord(ch) for ch in t)
    cps.discard(0x0A)                       # line breaks are not in a line
    out = bytearray(struct.pack('<I', len(cps)))
    for cp in sorted(cps):
        cls = unicodedata.bidirectional(chr(cp)) or 'L'
        if cls in ('LRE', 'RLE', 'LRO', 'RLO', 'PDF', 'LRI', 'RLI', 'FSI', 'PDI', 'BN'):
            cls = 'BN'
        if cls not in BIDI_CLASSES:
            raise SystemExit('bidi class %s of U+%04X is not supported' % (cls, cp))
        out += struct.pack('<IB', cp, BIDI_CLASSES.index(cls))
    return bytes(out), len(cps)


# ---------------------------------------------------------------------------- XBX0: the Xbox pad's button sprites
# Layout of kbm_icons.xbox_cells(): (atlas, cell box (x0, y0, x1, y1)) for every PS3 button cell the Xbox pad
# redraws. Letters and key names are drawn with the OFL font below; no game glyph is read.
XBX_ATLASES = ['DSFont24_1000', 'Menu00', 'Menu08']
AMIRI_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'xbox', 'Assets', 'fonts')
AMIRI_REG = os.path.join(AMIRI_DIR, 'Amiri-Regular.ttf')
AMIRI_BOLD = os.path.join(AMIRI_DIR, 'Amiri-Bold.ttf')
XBX_FONT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                        'xbox', 'Assets', 'fonts', 'SourceSans3-VF.ttf')
XBX_WEIGHT = 700
XBX_HUD_CELLS = {(79, 404, 98, 423), (102, 404, 121, 423)}   # Menu08 L / R hand labels: Arabic HUD on top, when applied
XBX_FLAG_HUD = 1
_xbx_fonts = {}


def _xbx_font(px):
    if px not in _xbx_fonts:
        f = ImageFont.truetype(XBX_FONT, px)
        f.set_variation_by_axes([XBX_WEIGHT])
        _xbx_fonts[px] = f
    return _xbx_fonts[px]


def _xbx_mask(text, px=96):
    """Ink of a label in the OFL font, cropped to its bounds (L mode, 0..255)."""
    f = _xbx_font(px)
    l, t, r, b = f.getbbox(text)
    m = Image.new('L', (r - l + 8, b - t + 8), 0)
    ImageDraw.Draw(m).text((4 - l, 4 - t), text, font=f, fill=255)
    return m.crop(m.getbbox())


def _xbx_label(mask, col):
    im = Image.new('RGBA', mask.size, tuple(col) + (0,))
    im.putalpha(mask)
    return im


def _xbx_place(base_ss, lab, frac, maxw=0.78):
    """Label centred on an SS-scaled plate, height = frac of the plate, with the plate's drop shadow."""
    W, H = base_ss.size
    sc = min(H * frac / lab.height, W * maxw / lab.width)
    L = lab.resize((max(1, int(lab.width * sc)), max(1, int(lab.height * sc))), Image.LANCZOS)
    shadow = Image.new('RGBA', L.size, (0, 0, 0, 0))
    shadow.putalpha(L.getchannel('A'))
    x, y = (W - L.width) // 2, (H - L.height) // 2
    base_ss.alpha_composite(shadow, (x + kbm.SS // 2, y + kbm.SS // 2))
    base_ss.alpha_composite(L, (x, y))
    return base_ss


def _xbx_key(s, frac):
    def f(w, h):
        return kbm.down(_xbx_place(kbm.plate(w, h), _xbx_label(_xbx_mask(s), kbm.CREAM), frac), w, h)
    return f


def _xbx_face(letter):
    def f(w, h):
        lab = _xbx_label(_xbx_mask(letter), kbm.XBOX_FACE[letter])
        return kbm.down(_xbx_place(kbm.round_button(w, h), lab, 0.58, 0.70), w, h)
    return f


def _xbx_stick(s):
    def f(w, h):
        im = kbm.round_button(w, h)
        W, H = im.size
        r = min(W, H) / 2 - kbm.SS * 3.2
        ImageDraw.Draw(im).ellipse((W / 2 - r, H / 2 - r, W / 2 + r, H / 2 + r), outline=kbm.CREAM + (255,),
                                   width=max(2, kbm.SS))
        return kbm.down(_xbx_place(im, _xbx_label(_xbx_mask(s), kbm.CREAM), 0.40, 0.70), w, h)
    return f


def _xbx_menu(kind, wide_text=None):
    if not wide_text:
        return kbm.menu_button(kind)
    def f(w, h):
        p = kbm.plate(w, h)
        d = ImageDraw.Draw(p)
        W, H = p.size
        c = kbm.CREAM + (255,)
        lw = max(2, int(H * 0.07))
        side = H * 0.46
        x0 = W * 0.08
        y0 = (H - side) / 2
        if kind == 'menu':
            for k in range(3):
                y = y0 + side * (0.16 + 0.34 * k)
                d.line((x0, y, x0 + side, y), fill=c, width=lw)
        else:
            s2 = side * 0.68
            d.rounded_rectangle((x0 + side - s2, y0, x0 + side, y0 + s2), int(lw), outline=c, width=lw)
            d.rounded_rectangle((x0, y0 + side - s2, x0 + s2, y0 + side), int(lw), outline=c, width=lw,
                                fill=kbm.PLATE_BOT + (255,))
        lab = _xbx_label(_xbx_mask(wide_text), kbm.CREAM)
        sc = H * 0.50 / lab.height
        L = lab.resize((max(1, int(lab.width * sc)), max(1, int(lab.height * sc))), Image.LANCZOS)
        p.alpha_composite(L, (int(x0 + side + W * 0.06), int((H - L.height) / 2)))
        return kbm.down(p, w, h)
    return f


def _xbx_emboss(s):
    """Menu00 L2 / R2: engraved text in a muted blue-grey (kbm_icons.emboss, with the OFL font)."""
    def f(w, h):
        m = _xbx_mask(s)
        sc = min(h * 0.52 / m.height, w * 0.92 / m.width)
        size = (max(1, int(m.width * sc)), max(1, int(m.height * sc)))
        im = Image.new('RGBA', (w, h), (0, 0, 0, 0))
        x, y = (w - size[0]) // 2, (h - size[1]) // 2
        dark = _xbx_label(m.resize(size, Image.LANCZOS), (40, 52, 70))
        light = _xbx_label(m.resize(size, Image.LANCZOS), (150, 165, 185))
        im.alpha_composite(dark, (x + 1, y + 1))
        im.alpha_composite(light, (x, y))
        return im
    return f


def _xbx_menu_plate(inner):
    return kbm.menu_plate_icon(inner)


def xbox_cells():
    """atlas -> [(box, maker)] for the Xbox pad. Same boxes and pictures as kbm_icons.xbox_cells(); letters from the
    OFL font, so this needs no disc."""
    font = [((0, 0, 26, 26), _xbx_face('Y')), ((26, 0, 52, 26), _xbx_face('X')),
            ((52, 0, 78, 26), _xbx_face('B')), ((78, 0, 104, 26), _xbx_face('A')),
            ((156, 0, 182, 26), _xbx_key('RB', 0.46)), ((182, 0, 208, 26), _xbx_key('RT', 0.46)),
            ((208, 0, 234, 26), _xbx_key('LB', 0.46)), ((234, 0, 260, 26), _xbx_key('LT', 0.46)),
            ((260, 0, 286, 26), _xbx_stick('RS')), ((286, 0, 312, 26), _xbx_stick('LS')),
            ((0, 52, 112, 78), _xbx_menu('view', 'View')), ((112, 52, 208, 78), _xbx_menu('menu', 'Menu')),
            ((130, 0, 156, 26), _xbx_menu('view')), ((390, 0, 416, 26), _xbx_menu('menu'))]
    menu00 = [((160, 0, 192, 32), _xbx_menu_plate(_xbx_face('X'))),
              ((192, 0, 224, 32), _xbx_menu_plate(_xbx_face('Y'))),
              ((160, 32, 192, 64), _xbx_menu_plate(_xbx_face('B'))),
              ((192, 32, 224, 64), _xbx_menu_plate(_xbx_face('A'))),
              ((256, 0, 288, 32), _xbx_key('LB', 0.46)), ((256, 32, 288, 64), _xbx_key('RB', 0.46)),
              ((288, 0, 320, 32), _xbx_emboss('LT')), ((320, 0, 352, 32), _xbx_emboss('LT')),
              ((288, 32, 320, 64), _xbx_emboss('RT')), ((320, 32, 352, 64), _xbx_emboss('RT'))]
    menu08 = [((79, 404, 98, 423), _xbx_key('LB', 0.5)), ((102, 404, 121, 423), _xbx_key('RB', 0.5)),
              ((79, 426, 98, 445), _xbx_menu_plate(_xbx_face('X')))]
    return {'DSFont24_1000': font, 'Menu00': menu00, 'Menu08': menu08}


def render_xbox_cells():
    """-> [(atlas, [(x0, y0, x1, y1, flags, rgba bytes)])], every sprite straight RGBA at its cell size."""
    table = xbox_cells()
    out = []
    for name in XBX_ATLASES:
        cells = []
        for (x0, y0, x1, y1), mk in table[name]:
            w, h = x1 - x0, y1 - y0
            im = mk(w, h).convert('RGBA')
            if im.size != (w, h):
                raise SystemExit('xbox cell %s %s rendered %s' % (name, (x0, y0, x1, y1), im.size))
            flags = XBX_FLAG_HUD if name == 'Menu08' and (x0, y0, x1, y1) in XBX_HUD_CELLS else 0
            cells.append((x0, y0, x1, y1, flags, im.tobytes()))
        out.append((name, cells))
    return out


def pack_xbox():
    """XBX0: u32 atlas count (3); per atlas: u8 name length, name, u16 cell count; per cell: u16 x0, y0, x1, y1,
    u8 flags (1 = Menu08 HUD label, skipped when the Arabic HUD is applied), then (x1-x0)*(y1-y0)*4 RGBA bytes."""
    atlases = render_xbox_cells()
    out = bytearray(struct.pack('<I', len(atlases)))
    n_cells = 0
    for name, cells in atlases:
        nb = name.encode('ascii')
        out += struct.pack('<B', len(nb)) + nb + struct.pack('<H', len(cells))
        for x0, y0, x1, y1, flags, rgba in cells:
            out += struct.pack('<HHHHB', x0, y0, x1, y1, flags) + rgba
            n_cells += 1
    return bytes(out), n_cells


def build_pack(sections):
    count = len(sections)
    table_end = 0x10 + 16 * count
    body = bytearray()
    table = bytearray()
    for tag, raw in sections:
        comp = zlib.compress(raw, 9)
        table += struct.pack('<4sIII', tag.encode('ascii'), len(raw), len(comp), table_end + len(body))
        body += comp
    total = table_end + len(body)
    head = bytearray(struct.pack('<4sHHII', b'DSAR', 1, count, total, 0))
    data = bytes(head[:0x0C]) + b'\0\0\0\0' + bytes(table) + bytes(body)
    crc = zlib.crc32(data[0x10:]) & 0xFFFFFFFF
    data = data[:0x0C] + struct.pack('<I', crc) + data[0x10:]
    return data


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--upstream', required=True, help='shallow clone of timboat/demons-souls-recomp')
    ap.add_argument('--out', required=True)
    a = ap.parse_args()
    arab = os.path.join(a.upstream, 'translations', 'arabic')
    text_path = os.path.join(arab, 'ar_text.json')
    font_path = AMIRI_BOLD      # HUD0 labels
    naskh_path = AMIRI_BOLD     # BAN0 banners
    logo_path = os.path.join(arab, 'title_logo_ar.png')
    for p in (text_path, font_path, naskh_path, logo_path, AMIRI_REG):
        if not os.path.isfile(p):
            raise SystemExit('missing upstream input: %s' % p)

    arshape, make_ar_font, make_ar_title = load_upstream(a.upstream)
    ar = json.load(open(text_path, encoding='utf-8'))
    texts = []
    str_raw, n_str = build_strings(arshape, ar, texts)
    # GLY0: make_ar_font.render() reads its font from the module-level FONT; both styles use the bundled Amiri-Bold.
    saved_font = make_ar_font.FONT
    make_ar_font.FONT = AMIRI_BOLD
    try:
        gly_raw, n_gly = render_glyphs(make_ar_font)
    finally:
        make_ar_font.FONT = saved_font
    ttl = title_bc1(make_ar_title, logo_path)
    hud = pack_hud(arshape, font_path)
    ban = pack_banners(arshape, naskh_path)
    bidi_raw, n_bidi = pack_bidi(texts)
    xbx_raw, n_xbx = pack_xbox()
    meta = {
        'format': 'DSAR v1',
        'upstream': 'timboat/demons-souls-recomp',
        'upstream_commit': upstream_sha(a.upstream),
        'strings': n_str,
        'glyphs': n_gly,
        'bidi_codepoints': n_bidi,
        'rendering': {'glyph_cell_height': CELL_H, 'glyph_baseline': BASELINE, 'banner_layout': 'BASIC',
                      'banner_cap_height': BANNER_CAP_H, 'banner_baseline': BANNER_BASE,
                      'hud_box': list(HUD_BOX)},
        'inputs_sha256': {
            'ar_text.json': sha256(text_path),
            'xbox/Assets/fonts/Amiri-Regular.ttf': sha256(AMIRI_REG),
            'xbox/Assets/fonts/Amiri-Bold.ttf': sha256(AMIRI_BOLD),
            'title_logo_ar.png': sha256(logo_path),
            'xbox_font: Assets/fonts/SourceSans3-VF.ttf': sha256(XBX_FONT),
            'tools/kbm_icons.py (pure helpers only)': sha256(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'kbm_icons.py')),
        },
        'xbox_cells': n_xbx,
        'licence': 'community text; Amiri 1.003 (Amiri-Bold, Amiri-Regular) SIL OFL 1.1; title logo per upstream README',
    }
    sections = [('STR0', str_raw), ('GLY0', gly_raw), ('TTL0', ttl), ('HUD0', hud), ('BAN0', ban),
                ('BIDI', bidi_raw), ('XBX0', xbx_raw),
                ('META', json.dumps(meta, sort_keys=True, ensure_ascii=False).encode('utf-8'))]
    data = build_pack(sections)
    if len(data) > 1_200_000:
        raise SystemExit('arabic_pack.bin is over 1.2 MiB: %d bytes' % len(data))
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, 'wb') as f:
        f.write(data)
    print('strings %d (%d with a Latin button name), glyphs %d, title BC1 %d bytes, bidi %d code points'
          % (n_str, MIXED[0], n_gly, len(ttl), n_bidi))
    print('arabic_pack.bin %d bytes, crc32 %08x' % (len(data), struct.unpack_from('<I', data, 0x0C)[0]))


if __name__ == '__main__':
    main()
