#!/usr/bin/env python3
"""Pure-Python port of devkitPro's mkbcfnt (single font, whitelist), via freetype-py.

Usage: bcfnt.py <font.ttf> <size_pt> <charset.txt|-> <out.bcfnt>
charset.txt: whitespace-separated code points (like mkbcfnt -w).
Mirrors tex3ds/source/bcfnt.cpp: 96 dpi, 1024x1024 A4 sheets, cell = max glyph + 1,
CMAP runs shorter than 7 folded into one scan map.
"""
import struct
import sys

import numpy as np

from t3x import tile

SHEET_W = SHEET_H = 1024
SHEET_SIZE = SHEET_W * SHEET_H // 2
MIN_CHARS = 7


def build(ttf, pt, codes=None):
    import freetype
    face = freetype.Face(ttf)
    face.set_char_size(int(pt * 64), 0, 96, 0)
    m = face.size
    line_feed = (m.height >> 6) & 0xFF
    height = ((face.bbox.yMax - face.bbox.yMin) >> 6) & 0xFF
    width = ((face.bbox.xMax - face.bbox.xMin) >> 6) & 0xFF
    max_w = (m.max_advance >> 6) & 0xFF
    ascent = (m.ascender >> 6) & 0xFF
    descent = m.descender >> 6
    allow = set(codes) if codes is not None else None

    glyphs = {}  # code -> (left, glyphWidth, charWidth, bitmap_top, bitmap array)
    code, idx = face.get_first_char()
    while idx:
        if code < 0xFFFF and code not in glyphs and (allow is None or code in allow):
            face.load_glyph(idx, freetype.FT_LOAD_RENDER)
            g = face.glyph
            bm = g.bitmap
            arr = np.array(bm.buffer, np.uint8).reshape(bm.rows, bm.pitch)[:, :bm.width] \
                if bm.rows and bm.width else None
            gm = g.metrics
            glyphs[code] = ((gm.horiBearingX >> 6), (gm.width >> 6) & 0xFF, (gm.horiAdvance >> 6) & 0xFF,
                            g.bitmap_top, arr)
            ascent = max(ascent, g.bitmap_top)
            descent = min(descent, g.bitmap_top - bm.rows)
            max_w = max(max_w, bm.width)
        code, idx = face.get_next_char(code, idx)
    if not glyphs:
        raise ValueError(f"{ttf}: no glyphs")
    codes = sorted(glyphs)

    cell_w = max_w + 1
    cell_h = ascent - descent
    gw, gh = cell_w + 1, cell_h + 1
    per_row, per_col = SHEET_W // gw, SHEET_H // gh
    per_sheet = per_row * per_col
    n_sheets = (len(codes) - 1) // per_sheet + 1

    if 0xFFFD in glyphs:
        alt = codes.index(0xFFFD)
    elif ord("?") in glyphs:
        alt = codes.index(ord("?"))
    elif ord(" ") in glyphs:
        alt = codes.index(ord(" "))
    else:
        alt = 0

    # CMAPs: direct runs; runs shorter than MIN_CHARS go into one scan map at the end
    runs = []
    for i, c in enumerate(codes):
        if runs and runs[-1][1] == c - 1:
            runs[-1][1] = c
        else:
            runs.append([c, c, i])
    cmaps = []
    scan = {}
    for b, e, off in runs:
        if e - b < MIN_CHARS - 1:
            for c in range(b, e + 1):
                scan[c] = c - b + off
        else:
            cmaps.append(("direct", b, e, off))
    if scan:
        cmaps.append(("scan", min(scan), max(scan), sorted(scan.items())))

    # sheets: glyph images composited at their cell, ascent-aligned
    sheets = []
    for s in range(n_sheets):
        a = np.zeros((SHEET_H, SHEET_W), np.uint8)
        for k, c in enumerate(codes[s * per_sheet:(s + 1) * per_sheet]):
            arr = glyphs[c][4]
            if arr is None:
                continue
            x = (k % per_row) * gw + 1
            y = (k // per_row) * gh + 1 + ascent - glyphs[c][3]
            h, w = arr.shape
            # composite "over" onto a transparent sheet = max of alphas where glyphs overlap
            y0, x0 = max(y, 0), max(x, 0)
            src = arr[y0 - y:, x0 - x:]
            src = src[:SHEET_H - y0, :SHEET_W - x0]
            dst = a[y0:y0 + src.shape[0], x0:x0 + src.shape[1]]
            np.maximum(dst, src, out=dst)
        q = ((a.astype(np.uint32) * 257 * 16) >> 16).astype(np.uint8)  # quantum_to_bits<4>
        t = tile(q[:, :, None]).reshape(-1)
        sheets.append((t[0::2] | (t[1::2] << 4)).tobytes())

    # ---- layout
    finf_off = 0x14
    tglp_off = finf_off + 0x20
    sheet_off = (tglp_off + 0x20 + 0x7F) & ~0x7F
    cwdh_off = sheet_off + n_sheets * SHEET_SIZE
    cwdh_size = 0x10 + ((3 * len(codes) + 3) & ~3)
    cmap_off = cwdh_off + cwdh_size
    cmap_sizes = [0x18 if c[0] == "direct" else 0x14 + 4 + 4 * len(c[3]) for c in cmaps]
    file_size = cmap_off + sum(cmap_sizes)

    out = bytearray(file_size)
    struct.pack_into("<4sHHBBBBII", out, 0, b"CFNT", 0xFEFF, 0x14, 0, 0, 0, 3, file_size, 3 + len(cmaps))
    struct.pack_into("<4sIBBHBBBBIIIBBBB", out, finf_off, b"FINF", 0x20, 1, line_feed, alt, 0, 0, 0, 1,
                     tglp_off + 8, cwdh_off + 8, cmap_off + 8, height, width, ascent, 0)
    struct.pack_into("<4sIBBBBIHHHHHHI", out, tglp_off, b"TGLP", 0x20, cell_w, cell_h, ascent, max_w & 0xFF,
                     SHEET_SIZE, n_sheets, 0xB, per_row, per_col, SHEET_W, SHEET_H, sheet_off)
    for i, sh in enumerate(sheets):
        out[sheet_off + i * SHEET_SIZE:sheet_off + (i + 1) * SHEET_SIZE] = sh
    struct.pack_into("<4sIHHI", out, cwdh_off, b"CWDH", cwdh_size, 0, len(codes), 0)
    p = cwdh_off + 0x10
    for c in codes:
        left, gwid, cwid = glyphs[c][:3]
        struct.pack_into("<bBB", out, p, max(-128, min(127, left)), gwid, cwid)
        p += 3
    p = cmap_off
    for i, (cm, size) in enumerate(zip(cmaps, cmap_sizes)):
        nxt = 0 if i == len(cmaps) - 1 else p + size + 8
        kind = 0 if cm[0] == "direct" else 2
        struct.pack_into("<4sIHHHHI", out, p, b"CMAP", size, cm[1], cm[2], kind, 0, nxt)
        if kind == 0:
            struct.pack_into("<HH", out, p + 0x14, cm[3], 0)
        else:
            struct.pack_into("<H", out, p + 0x14, len(cm[3]))
            for j, (c, gi) in enumerate(cm[3]):
                struct.pack_into("<HH", out, p + 0x16 + 4 * j, c, gi)
        p += size
    return bytes(out)


def main():
    ttf, pt, cs, out = sys.argv[1:5]
    codes = None
    if cs != "-":
        codes = [int(x) for x in open(cs).read().split()]
    data = build(ttf, float(pt), codes)
    with open(out, "wb") as f:
        f.write(data)


if __name__ == "__main__":
    main()
