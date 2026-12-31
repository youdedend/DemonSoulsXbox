#!/usr/bin/env python3
"""Build xbox/Assets/arabic/arabic_pack.bin: the open, game-free Arabic asset pack.

The pack holds ONLY:
  * the community Arabic text (ar_text.json, logical order) shaped with upstream arshape.py, exactly as
    apply_ar.to_game() shapes it when no width is given, plus the EXTRA string;
  * 8-bit alpha glyph masks of the Arabic presentation forms and Arabic-Indic digits, rendered from
    Noto Sans Arabic (SIL OFL 1.1) at the upstream weights (dsfont24 = 500, talkfont24 = 700);
  * the community title logo picture (title_logo_ar.png).
It holds no Sony / FromSoftware bytes: no disc file, no CCM / TPF / FMG / DRB, no English game text.
Layouts that depend on the player's disc (cell positions, BC3 page edits, DRB patches) are NOT in the
pack; the Part 2 patcher derives them at install time from the player's own files.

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
        u8 height, u8 advance, i8 pre, i8 bearing_y, u8 reserved, then width*height alpha bytes.
  TTL0: the title logo PNG, unchanged.
  META: UTF-8 JSON with the upstream commit and the SHA-256 of each input.
"""
import argparse
import hashlib
import json
import math
import os
import re
import struct
import sys
import zlib

from PIL import Image, ImageDraw, ImageFont

# Upstream rules, mirrored from translations/arabic/apply_ar.py (kept in step by the cross-check test).
TOKENS = r'<\?[^?>]*\?>|\+\d+'
REWRAP = {('menu', 1), ('menu', 3), ('menu', 30), ('menu', 78),
          ('item', 16), ('item', 17), ('item', 23), ('item', 24),
          ('item', 25), ('item', 26), ('item', 27), ('item', 29)}
EXTRA = {('menu', 70): {6104: 'عناصر الشاشة'}}
US_ONLY = {('menu', 77): {30101}}
BND_ID = {'menu': 0, 'item': 1}

FLAG_US_ONLY, FLAG_REWRAP, FLAG_EXTRA = 1, 2, 4

# glyph set: apply_ar / make_ar_font ARABIC + DIGITS
ARABIC_CPS = list(range(0xFE80, 0xFEFD)) + [0x060C, 0x061B, 0x061F, 0x0640]
DIGIT_CPS = list(range(0x0660, 0x066A))
JOIN_OVERLAP = 1
STYLES = {'dsfont24': (0, 500), 'talkfont24': (1, 700)}   # style id, weight
GLYPH_SIZE = 20
CELL_H = 26
BASELINE = 19

GLYPH_TAG = 'GLY0'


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


def load_shaper(upstream):
    sys.path.insert(0, os.path.join(upstream, 'translations', 'arabic'))
    import arshape  # noqa: E402  (pure stdlib)
    return arshape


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


def build_strings(arshape, ar):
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
                    stored = '\n'.join(l.strip(' ') for l in text.split('\n'))   # logical; wrapped on device
                else:
                    stored = to_game(arshape, text)
                if eid in US_ONLY.get((bnd, fmg), set()):
                    flags |= FLAG_US_ONLY
                check_no_latin(text, '%s/%d/%d' % (bnd, fmg, eid))
                records.append((BND_ID[bnd], fmg, eid, flags, stored))
                seen.add((bnd, fmg, eid))
    for (bnd, fmg), table in EXTRA.items():
        for eid, text in table.items():
            if (bnd, fmg, eid) in seen:
                raise SystemExit('EXTRA id already in ar_text.json: %s/%d/%d' % (bnd, fmg, eid))
            check_no_latin(text, 'extra %s/%d/%d' % (bnd, fmg, eid))
            records.append((BND_ID[bnd], fmg, eid, FLAG_EXTRA, to_game(arshape, text)))
    records.sort(key=lambda r: (r[0], r[1], r[2]))
    out = bytearray(struct.pack('<I', len(records)))
    for bnd, fmg, eid, flags, text in records:
        units = text.encode('utf-16-le')
        out += struct.pack('<BHIBI', bnd, fmg, eid, flags, len(units) // 2) + units
    return bytes(out), len(records)


def render_glyphs(font_path):
    out = bytearray()
    count = 0
    records = []
    for style_name, (style_id, weight) in STYLES.items():
        font = ImageFont.truetype(font_path, GLYPH_SIZE)
        font.set_variation_by_axes([weight])
        for cp in ARABIC_CPS + DIGIT_CPS:
            ch = chr(cp)
            adv = font.getlength(ch)
            width = int(math.ceil(adv)) + 4
            img = Image.new('L', (width, CELL_H), 0)
            ImageDraw.Draw(img).text((2, BASELINE), ch, font=font, fill=255, anchor='ls')
            is_digit = 1 if cp in DIGIT_CPS else 0
            overlap = 0 if is_digit or cp not in ARABIC_CPS else JOIN_OVERLAP
            advance = max(0, min(255, int(adv) - overlap))
            records.append((cp, style_id, is_digit, width, CELL_H, advance, 0, 0, img.tobytes()))
            count += 1
    out += struct.pack('<I', count)
    for cp, style_id, is_digit, width, height, advance, pre, bearing, alpha in records:
        out += struct.pack('<IBBBBBbbB', cp, style_id, is_digit, width, height, advance, pre, bearing, 0)
        out += alpha
    return bytes(out), count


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
    font_path = os.path.join(arab, 'fonts', 'NotoSansArabic.ttf')
    logo_path = os.path.join(arab, 'title_logo_ar.png')
    for p in (text_path, font_path, logo_path):
        if not os.path.isfile(p):
            raise SystemExit('missing upstream input: %s' % p)

    arshape = load_shaper(a.upstream)
    ar = json.load(open(text_path, encoding='utf-8'))
    str_raw, n_str = build_strings(arshape, ar)
    gly_raw, n_gly = render_glyphs(font_path)
    logo = open(logo_path, 'rb').read()
    if logo[:8] != b'\x89PNG\r\n\x1a\n':
        raise SystemExit('title_logo_ar.png is not a PNG')
    meta = {
        'format': 'DSAR v1',
        'upstream': 'timboat/demons-souls-recomp',
        'upstream_commit': upstream_sha(a.upstream),
        'strings': n_str,
        'glyphs': n_gly,
        'inputs_sha256': {
            'ar_text.json': sha256(text_path),
            'fonts/NotoSansArabic.ttf': sha256(font_path),
            'title_logo_ar.png': sha256(logo_path),
        },
        'licence': 'community text; Noto Sans Arabic SIL OFL 1.1; title logo per upstream README',
    }
    sections = [('STR0', str_raw), (GLYPH_TAG, gly_raw), ('TTL0', logo),
                ('META', json.dumps(meta, sort_keys=True, ensure_ascii=False).encode('utf-8'))]
    data = build_pack(sections)
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, 'wb') as f:
        f.write(data)
    print('strings %d (%d with a Latin button name), glyphs %d, title logo %d bytes'
          % (n_str, MIXED[0], n_gly, len(logo)))
    print('arabic_pack.bin %d bytes, crc32 %08x' % (len(data), struct.unpack_from('<I', data, 0x0C)[0]))


if __name__ == '__main__':
    main()
