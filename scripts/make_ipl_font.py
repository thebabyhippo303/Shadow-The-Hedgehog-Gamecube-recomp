#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 The SMS GC TNRP contributors.
"""Generate the host's IPL ROM ANSI font region (served at ROM 0x1FCF00).

The SDK's OSInitFont reads 0x3000 bytes from IPL ROM 0x1FCF00, requires the
'Yay0' magic, decompresses into an OSFontHeader + width table + 2-bit sheet,
then expands the sheet to GX I4 through the header's c0..c3 table (layout read
from this game's own OSInitFont / ReadFont / Decode / ExpandFontSheet code).

Nintendo's ROM font is not used or shipped. Glyphs are rendered from DejaVu
Sans (Bitstream Vera license, see third_party/fonts/DejaVu-LICENSE) into the
same container. Output: host/ipl_font_ansi.inc (a C byte array).

usage: make_ipl_font.py [--ttf PATH] [--out host/ipl_font_ansi.inc]
"""
import argparse, pathlib, struct
from PIL import Image, ImageDraw, ImageFont

FIRST, LAST, INVAL = 0x20, 0xFF, 0x3F
CELL = 24
SHEET_W = SHEET_H = 256
COLS, ROWS = SHEET_W // CELL, SHEET_H // CELL           # 10 x 10
PER_SHEET = COLS * ROWS
NCHARS = LAST - FIRST + 1
NSHEETS = (NCHARS + PER_SHEET - 1) // PER_SHEET
SHEET_I4 = SHEET_W * SHEET_H // 2
ROM_BUDGET = 0x3000
BUFFER = 0x20120                                        # OS_FONT_SIZE_ANSI used by the game


def render(ttf):
    font = ImageFont.truetype(ttf, 20)
    ascent, descent = font.getmetrics()
    sheets = [Image.new('L', (SHEET_W, SHEET_H), 0) for _ in range(NSHEETS)]
    widths = []
    for i, code in enumerate(range(FIRST, LAST + 1)):
        ch = bytes([code]).decode('latin-1')
        if code in (0x7F, 0xA0) or 0x80 <= code < 0xA0:
            ch = ' ' if code != 0x7F else ' '
        w = max(1, min(CELL, int(round(font.getlength(ch)))))
        widths.append(w)
        s, k = divmod(i, PER_SHEET)
        r, c = divmod(k, COLS)
        ImageDraw.Draw(sheets[s]).text((c * CELL, r * CELL + (CELL - ascent - descent) // 2), ch, fill=255, font=font)
    return sheets, widths, ascent, descent


def sheet_2bpp(img):
    """I4 tile order (8x8 texel blocks, rows of blocks), 2 bits per texel, MSB first."""
    px = img.load()
    out = bytearray()
    for by in range(0, SHEET_H, 8):
        for bx in range(0, SHEET_W, 8):
            for y in range(8):
                for x in range(0, 8, 4):
                    b = 0
                    for j in range(4):
                        v = px[bx + x + j, by + y] >> 6          # 0..3
                        b = (b << 2) | v
                    out.append(b)
    return bytes(out)


def yay0(data):
    """Greedy Yay0 encoder (dist <= 4096, len 3..273)."""
    masks, links, chunks = [], bytearray(), bytearray()
    bits, nbits = 0, 0
    heads = {}
    i, n = 0, len(data)

    def flag(bit):
        nonlocal bits, nbits
        bits = (bits << 1) | bit
        nbits += 1
        if nbits == 32:
            masks.append(bits)
            bits, nbits = 0, 0

    while i < n:
        best_len, best_dist = 0, 0
        if i + 3 <= n:
            for j in reversed(heads.get(data[i:i + 3], [])[-64:]):
                d = i - j
                if d > 4096:
                    break
                L = 3
                while L < 273 and i + L < n and data[j + L] == data[i + L]:
                    L += 1
                if L > best_len:
                    best_len, best_dist = L, d
                    if L == 273:
                        break
        if best_len >= 3:
            flag(0)
            d = best_dist - 1
            if best_len >= 18:
                links += struct.pack('>H', d)
                chunks.append(best_len - 18)
            else:
                links += struct.pack('>H', ((best_len - 2) << 12) | d)
            step = best_len
        else:
            flag(1)
            chunks.append(data[i])
            step = 1
        for k in range(i, min(i + step, n - 2)):
            heads.setdefault(data[k:k + 3], []).append(k)
        i += step
    if nbits:
        masks.append(bits << (32 - nbits))
    mask_bytes = b''.join(struct.pack('>I', m) for m in masks)
    link_off = 16 + len(mask_bytes)
    chunk_off = link_off + len(links)
    return b'Yay0' + struct.pack('>III', n, link_off, chunk_off) + mask_bytes + bytes(links) + bytes(chunks)


def yay0_decode(src):
    """Mirror of the game's decoder (func 8004AE0C), used to self-check."""
    size, lo, co = struct.unpack('>III', src[4:16])
    out = bytearray()
    mp, bits, nb = 16, 0, 0
    while len(out) < size:
        if nb == 0:
            bits = struct.unpack('>I', src[mp:mp + 4])[0]; mp += 4; nb = 32
        if bits & 0x80000000:
            out.append(src[co]); co += 1
        else:
            v = struct.unpack('>H', src[lo:lo + 2])[0]; lo += 2
            cnt = v >> 12
            back = len(out) - (v & 0xFFF) - 1
            if cnt == 0:
                cnt = src[co] + 18; co += 1
            else:
                cnt += 2
            for k in range(cnt):
                out.append(out[back + k])
        bits = (bits << 1) & 0xFFFFFFFF; nb -= 1
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--ttf', default='/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf')
    ap.add_argument('--out', default=str(pathlib.Path(__file__).resolve().parents[1] / 'host/ipl_font_ansi.inc'))
    a = ap.parse_args()
    sheets, widths, ascent, descent = render(a.ttf)
    width_off = 0x30
    sheet_off = (width_off + NCHARS + 31) & ~31
    full = NSHEETS * SHEET_I4
    assert ((sheet_off + 31) & ~31) + full <= BUFFER
    hdr = struct.pack('>8H2HIH4HHII4B',
                      0, FIRST, LAST, INVAL, ascent, descent, max(widths), CELL,   # type..leading
                      CELL, CELL, SHEET_I4,                                       # cell w/h, sheetSize
                      0, COLS, ROWS, SHEET_W, SHEET_H,                            # GX_TF_I4, column, row, w, h
                      width_off, sheet_off, full,                                 # widthTable, sheetImage, full size
                      0x00, 0x55, 0xAA, 0xFF)
    assert len(hdr) == 0x30
    body = bytearray(hdr) + bytes(widths)
    body += bytes(sheet_off - len(body))
    for s in sheets:
        body += sheet_2bpp(s)
    comp = yay0(bytes(body))
    assert yay0_decode(comp) == bytes(body), 'Yay0 self-check failed'
    assert len(comp) <= ROM_BUDGET, f'compressed font {len(comp)} > ROM read of {ROM_BUDGET}'
    lines = ['// Generated by scripts/make_ipl_font.py - do not edit.',
             '// IPL ROM ANSI font region (ROM 0x1FCF00): Yay0 OSFontHeader + widths + 2-bit sheets.',
             '// Glyphs rendered from DejaVu Sans (see third_party/fonts/DejaVu-LICENSE).',
             f'// {NCHARS} chars, {NSHEETS} sheets {SHEET_W}x{SHEET_H}, cell {CELL}, decompressed {len(body)} bytes.',
             f'static const unsigned char kIplFontAnsi[{len(comp)}] = {{']
    for k in range(0, len(comp), 16):
        lines.append('    ' + ', '.join(f'0x{b:02x}' for b in comp[k:k + 16]) + ',')
    lines.append('};')
    pathlib.Path(a.out).write_text('\n'.join(lines) + '\n')
    print(f'wrote {a.out}: {len(comp)} bytes compressed ({len(body)} decompressed)')


if __name__ == '__main__':
    main()
