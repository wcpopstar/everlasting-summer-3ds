#!/usr/bin/env python3
"""Convert Everlasting Summer assets for the 3DS engine.

  images (jpg/png, 1920x1080 space) -> scaled by 240/1080 -> .t3x (t3x.py)
  audio  (ogg/mp3)                   -> 32 kHz Vorbis q3 .ogg (ffmpeg)

Usage: assets.py <game_dir> <assets.json> <out_dir> [--only PREFIX ...] [-j N]

Files are taken from game/archive.rpa (or loose files in game/).
Already converted outputs are skipped, so the script can be re-run.
"""
import argparse
import io
import json
import os
import sys
import tempfile
from concurrent.futures import ProcessPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ffm  # noqa: E402
import rpa  # noqa: E402
import t3x  # noqa: E402

SCALE = 240.0 / 1080.0


def scaled(n):
    return max(1, int(round(n * SCALE)))


def convert_image(data, dst):
    from PIL import Image
    im = Image.open(io.BytesIO(data))
    alpha = im.mode in ("RGBA", "LA", "PA", "RGBa", "La") or "transparency" in im.info
    im = im.convert("RGBA" if alpha else "RGB")
    w, h = im.size
    tw, th = scaled(w), scaled(h)
    if tw > 1024 or th > 1024:
        raise RuntimeError(f"too big after scaling: {tw}x{th}")
    im = im.resize((tw, th), Image.LANCZOS)
    t3x.write_t3x(im, dst, "rgba8" if alpha else "rgb565")


def convert_audio(data, dst, ext):
    fd, src = tempfile.mkstemp(suffix=ext, prefix="es3ds_")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        ffm.to_ogg(src, dst)
    finally:
        os.remove(src)


def _work(job):
    """Runs in a worker process: (archive, path in game, entry or None, dst, is_img)."""
    arc_path, game, p, entry, dst, is_img = job
    try:
        if entry:
            off, ln, prefix = entry
            with open(arc_path, "rb") as f:
                f.seek(off)
                data = prefix + f.read(ln - len(prefix))
        else:
            with open(os.path.join(game, p), "rb") as f:
                data = f.read()
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        if is_img:
            convert_image(data, dst + ".part")
        else:
            convert_audio(data, dst + ".part", os.path.splitext(p)[1])
        os.replace(dst + ".part", dst)
        return None
    except Exception as e:  # noqa: BLE001
        if os.path.exists(dst + ".part"):
            os.remove(dst + ".part")
        return (p, str(e)[:160])


def convert(game, assets_json, out, only=(), jobs=None, progress=None):
    """progress(done, total) is called as files finish. Returns the list of (path, error)."""
    wanted = json.load(open(assets_json, encoding="utf-8"))
    if only:
        wanted = [p for p in wanted if any(p.startswith(o) for o in only)]
    arc_path = os.path.join(game, "archive.rpa")
    index = rpa.read_index(arc_path)

    work = []
    missing = []
    for p in wanted:
        is_img = p.lower().endswith((".png", ".jpg", ".jpeg", ".webp"))
        dst = os.path.join(out, os.path.splitext(p)[0] + (".t3x" if is_img else ".ogg"))
        if os.path.exists(dst):
            continue
        if p not in index and not os.path.exists(os.path.join(game, p)):
            missing.append(p)
            continue
        work.append((arc_path, game, p, index.get(p), dst, is_img))

    print(f"{len(wanted)} wanted, {len(work)} to convert, {len(missing)} missing", flush=True)
    errors = []
    done = 0
    if work:
        # big images first: they take longest, so the pool drains evenly
        work.sort(key=lambda j: -(j[3][1] if j[3] else 0) if j[5] else 0)
        with ProcessPoolExecutor(jobs or os.cpu_count()) as ex:
            for r in ex.map(_work, work, chunksize=1):
                done += 1
                if r:
                    errors.append(r)
                if progress:
                    progress(done, len(work))
                elif done % 50 == 0 or done == len(work):
                    print(f"  {done}/{len(work)}", flush=True)
    for p, e in errors:
        print("ERROR", p, e)
    for p in missing[:20]:
        print("MISSING", p)
    return errors


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("game")
    ap.add_argument("assets")
    ap.add_argument("out")
    ap.add_argument("--only", nargs="*", default=[])
    ap.add_argument("-j", type=int, default=os.cpu_count())
    a = ap.parse_args(argv)
    convert(a.game, a.assets, a.out, a.only, a.j)


if __name__ == "__main__":
    main()
