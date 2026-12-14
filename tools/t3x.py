#!/usr/bin/env python3
"""Pure-Python replacement for the parts of devkitPro's tex3ds this port uses.

  write_t3x(img, path, fmt)   .t3x (one sub-texture, no mipmaps), formats rgba8 / rgb565, LZ11
  etc1_raw(img)               raw 3DS-tiled ETC1 data (video frames), LZ11
  lz11(data) / unlz11(data)   Nintendo LZ11 (what libctru's decompress() reads)

Layout (checked against tex3ds output): texture size is the next power of two (>= 8),
the image sits at the top-left, rows top-down in 8x8 Morton-ordered tiles (row-major),
fully transparent pixels are stored as 0.
"""
import struct

import numpy as np

FORMATS = {"rgba8": 0x0, "rgb565": 0x3, "etc1": 0xC}


def pot(n):
    p = 8
    while p < n:
        p *= 2
    return p


def _morton8():
    # index inside an 8x8 tile for (y, x): bit-interleaved x0 y0 x1 y1 x2 y2
    m = np.zeros((8, 8), np.int64)
    for y in range(8):
        for x in range(8):
            v = 0
            for b in range(3):
                v |= ((x >> b) & 1) << (2 * b) | ((y >> b) & 1) << (2 * b + 1)
            m[y, x] = v
    return m


_M8 = _morton8()


def tile(pixels):
    """pixels: (H, W, C) array already padded to POT.
    Returns the tiled array flattened to (H*W, C)."""
    h, w, c = pixels.shape
    t = pixels.reshape(h // 8, 8, w // 8, 8, c).transpose(0, 2, 1, 3, 4)  # ty, tx, y, x, c
    out = np.empty((h // 8, w // 8, 64, c), pixels.dtype)
    out[:, :, _M8.reshape(-1)] = t.reshape(h // 8, w // 8, 64, c)
    return out.reshape(-1, c)


def _canvas(img, mode):
    """PIL image -> (padded flipped array, w, h, tw, th)."""
    src = np.asarray(img.convert("RGBA"))
    src = np.where(src[:, :, 3:] == 0, 0, src)  # like tex3ds: fully transparent -> black
    w, h = img.size
    tw, th = pot(w), pot(h)
    a = np.zeros((th, tw, len(mode)), np.uint8)
    a[:h, :w] = src[:, :, :len(mode)]
    return a, w, h, tw, th


def encode_pixels(img, fmt):
    if fmt == "rgba8":
        a, w, h, tw, th = _canvas(img, "RGBA")
        return tile(a[:, :, ::-1]).tobytes(), w, h, tw, th  # bytes A B G R
    if fmt == "rgb565":
        a, w, h, tw, th = _canvas(img, "RGB")
        a = a.astype(np.uint16)
        v = ((a[:, :, 0] >> 3) << 11) | ((a[:, :, 1] >> 2) << 5) | (a[:, :, 2] >> 3)
        return tile(v[:, :, None]).astype("<u2").tobytes(), w, h, tw, th
    if fmt == "etc1":
        return _etc1(img)
    raise ValueError(fmt)


def _etc1(img):
    import etcpak
    a, w, h, tw, th = _canvas(img, "RGBA")
    blocks = np.frombuffer(etcpak.compress_etc1_rgb(a.tobytes(), tw, th), np.uint8)
    blocks = blocks.reshape(th // 4, tw // 4, 8)
    # 3DS: 8x8 tiles row-major, inside a tile the 4x4 blocks in Z order, each block little-endian
    t = blocks.reshape(th // 8, 2, tw // 8, 2, 8).transpose(0, 2, 1, 3, 4)[..., ::-1]
    return np.ascontiguousarray(t).tobytes(), w, h, tw, th


# ---------------------------------------------------------------- LZ11

def lz11(data):
    """Greedy LZ11 with a 3-byte hash chain (short chains: speed matters more than ratio)."""
    n = len(data)
    out = bytearray(b"\x11" + struct.pack("<I", n)[:3]) if 0 < n < 1 << 24 else \
        bytearray(b"\x11\0\0\0" + struct.pack("<I", n))
    mv = data if isinstance(data, (bytes, bytearray)) else bytes(data)
    head = {}
    i = 0
    flag_pos = -1
    bit = 0
    while i < n:
        if bit == 0:
            flag_pos = len(out)
            out.append(0)
            bit = 0x80
        best_len = 0
        best_dist = 0
        if i + 3 <= n:
            key = mv[i:i + 3]
            cands = head.get(key)
            if cands:
                maxl = min(0x10110, n - i)
                for j in reversed(cands):
                    d = i - j
                    if d > 0x1000:
                        break
                    if mv[j + best_len:j + best_len + 1] != mv[i + best_len:i + best_len + 1] and best_len:
                        continue
                    ln = 3
                    # extend in chunks, then byte by byte
                    while ln + 32 <= maxl and mv[j + ln:j + ln + 32] == mv[i + ln:i + ln + 32]:
                        ln += 32
                    while ln < maxl and mv[j + ln] == mv[i + ln]:
                        ln += 1
                    if ln > best_len:
                        best_len, best_dist = ln, d
                        if ln == maxl:
                            break
        if best_len >= 3:
            out[flag_pos] |= bit
            d = best_dist - 1
            if best_len <= 0x10:
                out += bytes((((best_len - 1) << 4) | (d >> 8), d & 0xFF))
            elif best_len <= 0x110:
                l = best_len - 0x11
                out += bytes((l >> 4, ((l & 0xF) << 4) | (d >> 8), d & 0xFF))
            else:
                l = best_len - 0x111
                out += bytes((0x10 | (l >> 12), (l >> 4) & 0xFF, ((l & 0xF) << 4) | (d >> 8), d & 0xFF))
            end = i + best_len
            # index the positions we skip over (sparsely inside long runs)
            step = 1 if best_len < 64 else 16
            while i < end:
                if i + 3 <= n:
                    lst = head.setdefault(mv[i:i + 3], [])
                    lst.append(i)
                    if len(lst) > 16:
                        del lst[:8]
                i += step
            i = end
        else:
            if i + 3 <= n:
                lst = head.setdefault(mv[i:i + 3], [])
                lst.append(i)
                if len(lst) > 16:
                    del lst[:8]
            out.append(mv[i])
            i += 1
        bit >>= 1
    return bytes(out)


def unlz11(src):
    assert src[0] == 0x11
    n = src[1] | src[2] << 8 | src[3] << 16
    p = 4
    if n == 0:
        n = struct.unpack_from("<I", src, 4)[0]
        p = 8
    out = bytearray()
    while len(out) < n:
        flags = src[p]
        p += 1
        for b in range(7, -1, -1):
            if len(out) >= n:
                break
            if not flags >> b & 1:
                out.append(src[p])
                p += 1
                continue
            hi = src[p] >> 4
            if hi == 0:
                ln = ((src[p] & 0xF) << 4 | src[p + 1] >> 4) + 0x11
                d = ((src[p + 1] & 0xF) << 8 | src[p + 2]) + 1
                p += 3
            elif hi == 1:
                ln = ((src[p] & 0xF) << 12 | src[p + 1] << 4 | src[p + 2] >> 4) + 0x111
                d = ((src[p + 2] & 0xF) << 8 | src[p + 3]) + 1
                p += 4
            else:
                ln = hi + 1
                d = ((src[p] & 0xF) << 8 | src[p + 1]) + 1
                p += 2
            for _ in range(ln):
                out.append(out[-d])
    return bytes(out)


# ---------------------------------------------------------------- .t3x

def t3x_bytes(img, fmt="rgba8", compress=True):
    data, w, h, tw, th = encode_pixels(img, fmt)
    lw, lh = tw.bit_length() - 1, th.bit_length() - 1
    head = struct.pack("<HBBB", 1, (lw - 3) | ((lh - 3) << 3), FORMATS[fmt], 0)
    sub = struct.pack("<6H", w, h, 0, 1024, round(w / tw * 1024), round((1 - h / th) * 1024))
    if compress:
        body = lz11(data)
    else:
        body = b"\0" + struct.pack("<I", len(data))[:3] + data
    return head + sub + body


def write_t3x(img, path, fmt="rgba8"):
    with open(path, "wb") as f:
        f.write(t3x_bytes(img, fmt))


def etc1_raw(img, compress=True):
    """Raw ETC1 texture data (no t3x header) as a decompress() stream (LZ11 or stored)."""
    data = _etc1(img)[0]
    return lz11(data) if compress else b"\0" + struct.pack("<I", len(data))[:3] + data
