#!/usr/bin/env python3
"""Convert a Ren'Py cutscene (.ogv) into the engine's GPU-ready video format.

<out>/<name>.vid : "ES3V", nframes, fps, w, h, texw, texh, (nframes+1) offsets, ETC1 frames
                   (each frame a libctru decompress() stream: LZ11, 3DS-tiled ETC1)
<out>/<name>.ogg : 32 kHz Vorbis soundtrack

Usage: video.py <game_dir> <rel_path.ogv> <out_dir> [fps]
"""
import os
import struct
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ffm  # noqa: E402
import t3x  # noqa: E402

W, H, TW, TH = 400, 225, 512, 256


def frames(src, fps):
    """Yield padded RGB frames (TH x TW x 3) decoded by ffmpeg."""
    kw = {"creationflags": 0x08000000} if sys.platform == "win32" else {}
    p = subprocess.Popen([ffm.ffmpeg(), "-v", "error", "-nostdin", "-i", src, "-vf",
                          f"fps={fps},scale={W}:{H}:flags=lanczos,pad={TW}:{TH}:0:0:black",
                          "-f", "rawvideo", "-pix_fmt", "rgb24", "-"], stdin=subprocess.DEVNULL,
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, **kw)
    n = TW * TH * 3
    while True:
        b = p.stdout.read(n)
        if len(b) < n:
            break
        yield b
    if p.wait():
        raise RuntimeError(f"ffmpeg failed on {src}")


def encode_frame(raw):
    import numpy as np
    from PIL import Image
    img = Image.fromarray(np.frombuffer(raw, np.uint8).reshape(TH, TW, 3), "RGB")
    return t3x.etc1_raw(img)


def convert(game, rel, out, fps=15):
    src = os.path.join(game, rel)
    base = os.path.join(out, os.path.splitext(rel)[0])
    if os.path.exists(base + ".vid") and os.path.exists(base + ".ogg"):
        print(f"{rel}: up to date")
        return
    os.makedirs(os.path.dirname(base), exist_ok=True)
    blobs = []
    batch = []
    with ProcessPoolExecutor(os.cpu_count()) as ex:  # in batches: map() would read every frame first
        for raw in frames(src, fps):
            batch.append(raw)
            if len(batch) == 64:
                blobs += ex.map(encode_frame, batch, chunksize=4)
                batch = []
        blobs += ex.map(encode_frame, batch, chunksize=4)
    head = struct.pack("<4s6i", b"ES3V", len(blobs), fps, W, H, TW, TH)
    off = len(head) + 4 * (len(blobs) + 1)
    offsets = []
    for b in blobs:
        offsets.append(off)
        off += len(b)
    offsets.append(off)
    with open(base + ".vid.part", "wb") as f:
        f.write(head)
        f.write(struct.pack(f"<{len(offsets)}I", *offsets))
        for b in blobs:
            f.write(b)
    ffm.to_ogg(src, base + ".ogg.part")
    os.replace(base + ".ogg.part", base + ".ogg")
    os.replace(base + ".vid.part", base + ".vid")
    print(f"{rel}: {len(blobs)} frames, {off / 1e6:.1f} MB")


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    convert(argv[0], argv[1], argv[2], int(argv[3]) if len(argv) > 3 else 15)


if __name__ == "__main__":
    main()
