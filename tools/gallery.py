#!/usr/bin/env python3
"""Gallery thumbnails: one atlas of 84x47 thumbs, in gallery.txt order (made by compile.py).

Usage: gallery.py <game_dir> <data_dir>   -> <data_dir>/gallery/thumbs.t3x
Needs Pillow + numpy.
"""
import io
import os
import sys

from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpa  # noqa: E402
import t3x  # noqa: E402

TW, TH, COLS = 84, 47, 12  # keep in sync with engine/source/gallery.c


def main(argv=None):
    game, data = (sys.argv[1:] if argv is None else argv)[:2]
    rows = [l.rstrip("\n").split("\t") for l in open(os.path.join(data, "gallery.txt"), encoding="utf-8") if "\t" in l and not l.startswith("mu ")]
    out = os.path.join(data, "gallery", "thumbs.t3x")
    src_list = os.path.join(data, "gallery.txt")
    if os.path.exists(out) and os.path.getmtime(out) > os.path.getmtime(src_list):
        print("gallery thumbs: up to date")
        return
    arc = os.path.join(game, "archive.rpa")
    index = rpa.read_index(arc)
    f = open(arc, "rb")
    atlas = Image.new("RGB", (1024, 1024))
    for k, (_, path) in enumerate(rows):
        off, ln, prefix = index[path]
        f.seek(off)
        im = Image.open(io.BytesIO(prefix + f.read(ln - len(prefix)))).convert("RGB")
        atlas.paste(im.resize((TW, TH), Image.LANCZOS), ((k % COLS) * TW, (k // COLS) * TH))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    t3x.write_t3x(atlas, out, "rgb565")
    print(f"gallery thumbs: {len(rows)}")


if __name__ == "__main__":
    main()
