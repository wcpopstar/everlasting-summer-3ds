#!/usr/bin/env python3
"""Everything the 3DS needs from the game, in one place: <game> -> <data> (the SD card's es3ds folder).

Usage: es3ds_build.py <game_dir> <data_dir>
<game_dir> is the folder with archive.rpa (".../Everlasting Summer/game").
Used by build.sh and by the installer; re-running only redoes what is missing.
"""
import glob
import os
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

DATA_VERSION = 1  # keep in sync with engine/source/main.c; bump when the data format changes
FONTS = [("font.bcfnt", "calibri.ttf", 22), ("font_head.bcfnt", "corbel.ttf", 26), ("font_menu.bcfnt", "gothic.ttf", 22)]
EXTRA_CHARS = "…«»—–№ёЁ’“”•▼·"


def find_font(game, name):
    d = os.path.join(game, "fonts")
    for f in os.listdir(d):
        if f.lower() == name:
            return os.path.join(d, f)
    raise FileNotFoundError(os.path.join(d, name))


def ui_chars():
    """Characters of the engine's own menu strings (from the sources, or the list saved from them)."""
    src = glob.glob(os.path.join(HERE, "..", "engine", "source", "*.[ch]"))
    if src:
        chars = set("".join(open(f, encoding="utf-8").read() for f in src))
        try:
            with open(os.path.join(HERE, "ui_chars.txt"), "w", encoding="utf-8") as f:
                f.write("".join(sorted(c for c in chars if ord(c) > 126)) + "\n")
        except OSError:
            pass
        return chars
    return set(open(os.path.join(HERE, "ui_chars.txt"), encoding="utf-8").read().strip())


def make_fonts(game, data, log):
    import bcfnt
    b = open(os.path.join(data, "script.bin"), "rb").read()
    n, bl = struct.unpack("<ii", b[4:12])
    blob = b[12 + 4 * n:12 + 4 * n + bl].decode("utf-8")
    chars = set(blob) | ui_chars() | {chr(c) for c in range(32, 127)} | set(EXTRA_CHARS)
    codes = sorted(ord(c) for c in chars if ord(c) >= 32)
    for out, ttf, pt in FONTS:
        dst = os.path.join(data, out)
        log(f"шрифт {out}")
        data_ = bcfnt.build(find_font(game, ttf), pt, codes)
        with open(dst + ".part", "wb") as f:
            f.write(data_)
        os.replace(dst + ".part", dst)


def find_game_dir(path):
    """Accept the Steam install folder, its game/ folder, or a folder a few levels above archive.rpa
    (the macOS build keeps it inside the .app)."""
    level = [path]
    for _ in range(7):  # breadth-first: the shallowest match wins
        nxt = []
        for d in level:
            if os.path.isfile(os.path.join(d, "archive.rpa")) and os.path.isdir(os.path.join(d, "fonts")):
                return d
            try:
                nxt += [e.path for e in os.scandir(d) if e.is_dir() and not e.name.startswith(".")]
            except OSError:
                pass
        level = sorted(nxt)
    return None


def build(game, data, log=print, progress=None):
    """progress(fraction 0..1, label) for a UI. Raises on fatal errors; returns asset errors."""
    import assets
    import compile as es_compile
    import gallery
    import gui
    import video

    t0 = time.time()
    prog = progress or (lambda f, s: None)
    os.makedirs(data, exist_ok=True)
    # weights: rough share of the total time
    prog(0.0, "Сценарий")
    log("== сценарий")
    es_compile.main([game, data])
    prog(0.05, "Шрифты")
    make_fonts(game, data, log)
    prog(0.08, "Интерфейс")
    log("== интерфейс")
    gui.main([game, data])
    gallery.main([game, data])
    prog(0.12, "Графика и звук")
    log("== графика и звук")
    errors = assets.convert(game, os.path.join(data, "assets.json"), data,
                            progress=lambda d, t: prog(0.12 + 0.78 * d / t, f"Графика и звук: {d} из {t}"))
    prog(0.9, "Видео")
    log("== видео")
    if os.path.exists(os.path.join(game, "video", "opening.ogv")):
        video.convert(game, "video/opening.ogv", data, 15)
    with open(os.path.join(data, "data_version.txt"), "w") as f:
        f.write(f"{DATA_VERSION}\n")
    prog(1.0, "Готово")
    log(f"данные готовы за {time.time() - t0:.0f} с")
    return errors


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    game = find_game_dir(argv[0])
    if not game:
        raise SystemExit(f"archive.rpa not found under {argv[0]}")
    errors = build(game, argv[1])
    if errors:
        raise SystemExit(f"{len(errors)} files failed")


if __name__ == "__main__":
    import multiprocessing
    multiprocessing.freeze_support()
    main()
