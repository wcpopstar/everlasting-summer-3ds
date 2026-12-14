#!/usr/bin/env python3
"""Build the 3DS interface textures from the game's own GUI art (archive.rpa).

Everything is laid out for the 3DS screens (top 400x240, bottom 320x240) and
written as .t3x into <romfs>/gui/, plus gui/hot.txt (title board hotspots).

Usage: gui.py <game_dir> <romfs_dir>
Needs Pillow + numpy (pip3 install --user pillow numpy).
"""
import io
import os
import subprocess
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpa  # noqa: E402

TEX3DS = os.path.join(os.environ.get("DEVKITPRO", "/opt/devkitpro"), "tools/bin/tex3ds")
TOP_K = 240.0 / 1080.0
TIMES = ["day", "sunset", "night", "prologue"]  # engine sprite time order

# title board hotspots in 1920x1080 space (hover areas of the original main menu)
HOTSPOTS = [
    ("start", (440, 250, 778, 892)),    # «Начать игру»
    ("load", (786, 250, 1070, 832)),    # «Сохранение»
    ("extra", (1078, 250, 1334, 782)),  # «Галерея»
    ("tools", (1060, 830, 1320, 1056)),  # «Инструменты» (settings)
    ("exit", (1450, 510, 1616, 860)),   # «Выход»
]


class Src:
    def __init__(self, game):
        self.arc = os.path.join(game, "archive.rpa")
        self.index = rpa.read_index(self.arc)
        self.f = open(self.arc, "rb")

    def img(self, path):
        off, ln, prefix = self.index["images/gui/" + path]
        self.f.seek(off)
        return Image.open(io.BytesIO(prefix + self.f.read(ln - len(prefix)))).convert("RGBA")


def save(im, out, name, fmt="rgba8"):
    os.makedirs(out, exist_ok=True)
    png = os.path.join(out, name + ".png")
    im.save(png)
    subprocess.check_call([TEX3DS, "-f", fmt, "-z", "auto", "-o", os.path.join(out, name + ".t3x"), png],
                          stdout=subprocess.DEVNULL)
    if not os.environ.get("GUI_PREVIEW"):
        os.remove(png)


def nine_slice(src, w, h, left, right, top, bottom, k):
    """Stretch src to w x h keeping the borders (scaled by k) intact."""
    sw, sh = src.size
    cols = [(0, left), (left, sw - right), (sw - right, sw)]
    rows = [(0, top), (top, sh - bottom), (sh - bottom, sh)]
    dw = [round(left * k), w - round(left * k) - round(right * k), round(right * k)]
    dh = [round(top * k), h - round(top * k) - round(bottom * k), round(bottom * k)]
    out = Image.new("RGBA", (w, h))
    y = 0
    for (y0, y1), th in zip(rows, dh):
        x = 0
        for (x0, x1), tw in zip(cols, dw):
            if tw > 0 and th > 0:
                out.alpha_composite(src.crop((x0, y0, x1, y1)).resize((tw, th), Image.LANCZOS), (x, y))
            x += tw
        y += th
    return out


def notebook(src, name):
    """Notebook page backgrounds (settings / save / load / history) -> 320x240."""
    im = src.img(name).convert("RGB")
    im = im.crop((300, 0, 1740, 1080)).resize((320, 240), Image.LANCZOS)
    return Image.eval(im, lambda v: min(255, int(v * 1.45 + 12)))  # the originals are dimmed


def main():
    game, romfs = sys.argv[1], sys.argv[2]
    out = os.path.join(romfs, "gui")
    src = Src(game)

    # dialogue frame for the bottom screen, one per time of day: the original box
    # (raised name tab on the left, notch) stretched to the whole screen
    for t in TIMES:
        box = src.img(f"dialogue_box/{t}/dialogue_box_large.png")
        frame = nine_slice(box, 320, 214, left=420, right=300, top=40, bottom=24, k=0.32)
        save(frame, out, f"dlg_{t}")
    # leaf buttons (history / skip / auto) and the small icons
    leaves = Image.new("RGBA", (128, 128))
    for i, n in enumerate(["backward", "fast_forward", "forward"]):
        for j, st in enumerate(["idle", "hover"]):
            leaf = src.img(f"dialogue_box/day/{n}_{st}.png").resize((46, 33), Image.LANCZOS)
            leaves.alpha_composite(leaf, (j * 48, i * 36))
    icons = [src.img(f"dialogue_box/day/{n}_{st}.png") for n in ["save", "load", "menu", "hide"] for st in ["idle", "hover"]]
    ic_sheet = Image.new("RGBA", (128, 128))
    for k, ic in enumerate(icons):
        ic_sheet.alpha_composite(ic.resize((32, 24), Image.LANCZOS), ((k % 2) * 34, (k // 2) * 26))
    save(leaves, out, "leaves")
    save(ic_sheet, out, "icons")

    # in-game menu: paper on twigs
    paper = src.img("ingame_menu/day/ingame_menu.png")
    save(paper.resize((300, 210), Image.LANCZOS), out, "paper")
    # its hover bar (one row of ingame_menu_hover) without the text: the bar is uniform
    # along x between the faded ends, so the middle is a repeated clean column
    hov = src.img("ingame_menu/day/ingame_menu_hover.png")
    row = hov.crop((0, 150, 660, 210))
    bar = Image.new("RGBA", row.size)
    bar.alpha_composite(row.crop((0, 0, 150, 60)), (0, 0))
    bar.alpha_composite(row.crop((520, 0, 660, 60)), (520, 0))
    bar.alpha_composite(row.crop((150, 0, 151, 60)).resize((370, 60)), (150, 0))
    save(bar.resize((300, 26), Image.LANCZOS), out, "menubar")

    # notebook pages
    save(notebook(src, "save_load/load_bg.jpg"), out, "nb_prefs", "rgb565")
    save(notebook(src, "save_load/load_bg.jpg"), out, "nb_save", "rgb565")
    save(notebook(src, "save_load/load_bg.jpg"), out, "nb_load", "rgb565")
    save(notebook(src, "settings/history_bg.jpg"), out, "nb_history", "rgb565")
    # sliders, leaf bullet
    misc = Image.new("RGBA", (256, 64))
    misc.alpha_composite(src.img("settings/bar_null.png").resize((160, 9), Image.LANCZOS), (0, 0))
    misc.alpha_composite(src.img("settings/bar_full.png").resize((160, 9), Image.LANCZOS), (0, 10))
    misc.alpha_composite(src.img("settings/htumb.png").resize((16, 16), Image.LANCZOS), (0, 20))
    misc.alpha_composite(src.img("settings/leaf.png").resize((13, 17), Image.LANCZOS), (20, 20))
    misc.alpha_composite(src.img("settings/star.png").resize((20, 19), Image.LANCZOS), (40, 20))
    save(misc, out, "misc")

    # title: bottom screen = the board, blurred and darkened
    ground = src.img("title_menu/mainmenu_ground.jpg").convert("RGB")
    tb = ground.crop((240, 0, 1680, 1080)).resize((320, 240), Image.LANCZOS).filter(ImageFilter.GaussianBlur(3))
    tb = Image.eval(tb, lambda v: int(v * 0.42))
    save(tb, out, "title_bottom", "rgb565")
    # title: hover highlights, only the pixels that differ, at top-screen scale
    hover = src.img("title_menu/mainmenu_hover.jpg").convert("RGB")
    ga = np.asarray(ground).astype(int)
    ha = np.asarray(hover)
    diff = np.abs(ga - ha.astype(int)).sum(2)
    lines = []
    for i, (name, (x1, y1, x2, y2)) in enumerate(HOTSPOTS):
        m = np.clip((diff[y1:y2, x1:x2] - 18) * 6, 0, 255).astype(np.uint8)
        mask = Image.fromarray(m).filter(ImageFilter.MaxFilter(5)).filter(ImageFilter.GaussianBlur(4))
        crop = Image.fromarray(ha[y1:y2, x1:x2]).convert("RGBA")
        crop.putalpha(mask)
        w, h = max(1, round((x2 - x1) * TOP_K)), max(1, round((y2 - y1) * TOP_K))
        save(crop.resize((w, h), Image.LANCZOS), out, f"hot_{i}")
        lines.append(f"{x1 * TOP_K:.2f} {y1 * TOP_K:.2f}")
    with open(os.path.join(out, "hot.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    cards_atlas(src, out)
    # gallery: locked slot
    save(src.img("gallery/not_opened_idle.png").resize((84, 47), Image.LANCZOS), out, "gal_locked")
    print(f"gui: {len(os.listdir(out))} files in {out}")


CARD_W, CARD_H = 48, 72  # one atlas cell = a card at (about) its size on the 3DS screens
SUITS = ["2ch", "ussr", "utan", "uvao"]


def cards_atlas(src, out):
    """52 cards + cover, sharp at 3DS size, with the corner index (rank + suit) enlarged:
    the original corner is ~4 px tall at this size and unreadable."""
    atlas = Image.new("RGBA", (512, 512))
    def card(path):
        off, ln, prefix = src.index[path]
        src.f.seek(off)
        im = Image.open(io.BytesIO(prefix + src.f.read(ln - len(prefix)))).convert("RGBA")
        return im.crop(im.getbbox())  # the files have transparent margins
    cells = [(v, t) for v in range(1, 14) for t in range(4)] + [None]
    for k, c in enumerate(cells):
        im = card("images/cards/cover.png" if c is None else f"images/cards/{c[0]}_{SUITS[c[1]]}.png")
        small = im.resize((CARD_W, CARD_H), Image.LANCZOS)
        if c is not None:
            # corner index of the original (rank over suit), scaled up into a badge
            w, h = im.size
            corner = im.crop((int(w * 0.012), int(h * 0.01), int(w * 0.125), int(h * 0.185)))
            bh = 38
            bw = max(1, round(corner.width * bh / corner.height))
            badge = corner.resize((bw, bh), Image.LANCZOS).filter(ImageFilter.UnsharpMask(1, 120, 2))
            bg = Image.new("RGBA", (bw + 2, bh + 2), (120, 100, 60, 255))
            bg.alpha_composite(Image.new("RGBA", (bw, bh), (253, 249, 214, 255)), (1, 1))
            bg.alpha_composite(badge, (1, 1))
            small.alpha_composite(bg, (0, 0))
        atlas.alpha_composite(small, ((k % 10) * CARD_W, (k // 10) * CARD_H))
    save(atlas, out, "cards")


if __name__ == "__main__":
    main()
