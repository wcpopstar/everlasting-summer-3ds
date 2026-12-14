#!/usr/bin/env python3
"""Convert a Ren'Py cutscene (.ogv) into the engine's GPU-ready video format.

<out>/<name>.vid : "ES3V", nframes, fps, w, h, texw, texh, (nframes+1) offsets, LZ11 ETC1 frames
<out>/<name>.ogg : 32 kHz Vorbis soundtrack

Usage: video.py <game_dir> <rel_path.ogv> <out_dir> [fps]
"""
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

TEX3DS = os.path.join(os.environ.get("DEVKITPRO", "/opt/devkitpro"), "tools/bin/tex3ds")
W, H, TW, TH = 400, 225, 512, 256


def main():
    game, rel, out = sys.argv[1:4]
    fps = int(sys.argv[4]) if len(sys.argv) > 4 else 15
    src = os.path.join(game, rel)
    base = os.path.join(out, os.path.splitext(rel)[0])
    if os.path.exists(base + ".vid") and os.path.exists(base + ".ogg"):
        print(f"{rel}: up to date")
        return
    os.makedirs(os.path.dirname(base), exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="es3ds_vid_")
    subprocess.check_call(["ffmpeg", "-v", "error", "-y", "-i", src, "-vf",
                           f"fps={fps},scale={W}:{H}:flags=lanczos,pad={TW}:{TH}:0:0:black",
                           os.path.join(tmp, "f%05d.png")])
    frames = sorted(f for f in os.listdir(tmp) if f.endswith(".png"))

    def conv(f):
        p = os.path.join(tmp, f)
        subprocess.check_call([TEX3DS, "-f", "etc1", "-q", "medium", "-z", "lz11", "-r",
                               "-o", p[:-4] + ".bin", p], stdout=subprocess.DEVNULL)
        os.remove(p)

    with ThreadPoolExecutor(os.cpu_count()) as ex:
        list(ex.map(conv, frames))
    blobs = [open(os.path.join(tmp, f[:-4] + ".bin"), "rb").read() for f in frames]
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
    os.replace(base + ".vid.part", base + ".vid")

    wav = os.path.join(tmp, "a.wav")
    subprocess.check_call(["ffmpeg", "-v", "error", "-y", "-i", src, "-vn", "-ar", "32000", wav])
    subprocess.check_call(["oggenc", "-Q", "-q", "3", "-o", base + ".ogg", wav])
    for f in os.listdir(tmp):
        os.remove(os.path.join(tmp, f))
    os.rmdir(tmp)
    print(f"{rel}: {len(blobs)} frames, {off / 1e6:.1f} MB")


if __name__ == "__main__":
    main()
