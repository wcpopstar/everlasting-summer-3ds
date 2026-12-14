#!/usr/bin/env python3
"""Checks the converter's building blocks without the game files (CI): texture layout, LZ11, ETC1, ffmpeg."""
import os
import struct
import sys
import tempfile

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ffm  # noqa: E402
import t3x  # noqa: E402


def main():
    rng = np.random.default_rng(1)
    y, x = np.mgrid[0:203, 0:301]
    a = np.stack([x % 256, y % 256, (x + y) % 256, np.where((x - 150) ** 2 + (y - 100) ** 2 < 8100, 255, 0)], -1)
    a = a.astype(np.uint8)
    a[50:60, 10:200] = rng.integers(0, 255, (10, 190, 4))
    img = Image.fromarray(a, "RGBA")

    # .t3x header + tiled data round trip (pixel order checked against tex3ds when this was written)
    b = t3x.t3x_bytes(img, "rgba8")
    assert b[:5] == bytes([1, 0, 0x2E, 0, 0]), b[:5].hex()
    assert struct.unpack_from("<6H", b, 5) == (301, 203, 0, 1024, 602, 212)
    data = np.frombuffer(t3x.unlz11(b[17:]), np.uint8).reshape(32, 64, 64, 4)  # 256/8, 512/8 tiles
    pix = data[:, :, t3x._M8.reshape(-1)].reshape(32, 64, 8, 8, 4).transpose(0, 2, 1, 3, 4).reshape(256, 512, 4)
    src = np.where(a[:, :, 3:] == 0, 0, a)
    assert (pix[:203, :301, ::-1] == src).all(), "rgba8 layout"
    assert not pix[203:].any() and not pix[:, 301:].any()

    # LZ11 on mixed data
    for blob in (b"", b"a", bytes(100000), rng.integers(0, 4, 70000, dtype=np.uint8).tobytes()):
        assert t3x.unlz11(t3x.lz11(blob)) == blob

    # ETC1 (video frames)
    e = t3x.etc1_raw(img.convert("RGB"))
    assert len(t3x.unlz11(e)) == 512 * 256 // 2

    # ffmpeg with the Vorbis encoder the engine needs
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, "t.ogg")
        ffm.run(["-f", "lavfi", "-i", "sine=frequency=440:duration=1", "-ar", "32000",
                 "-c:a", "libvorbis", "-q:a", "3", out])
        assert open(out, "rb").read(4) == b"OggS"
    print("selftest ok")


if __name__ == "__main__":
    main()
