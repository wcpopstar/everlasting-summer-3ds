#!/usr/bin/env python3
"""Convert Everlasting Summer assets for the 3DS engine.

  images (jpg/png, 1920x1080 space) -> scaled by 240/1080 -> .t3x (tex3ds)
  audio  (ogg/mp3)                   -> 32 kHz Vorbis q3 .ogg

Usage: assets.py <game_dir> <assets.json> <out_dir> [--only PREFIX ...] [-j N]

Files are taken from game/archive.rpa (or loose files in game/).
Already converted outputs are skipped, so the script can be re-run.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rpa  # noqa: E402

SCALE = 240.0 / 1080.0
TEX3DS = os.path.join(os.environ.get("DEVKITPRO", "/opt/devkitpro"), "tools/bin/tex3ds")


def scaled(n):
    return max(1, int(round(n * SCALE)))


def probe_size(path):
    out = subprocess.check_output(
        ["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
         "stream=width,height", "-of", "csv=p=0", path], text=True)
    w, h = out.strip().split(",")[:2]
    return int(w), int(h)


def convert_image(src, dst, tmpdir):
    w, h = probe_size(src)
    tw, th = scaled(w), scaled(h)
    if tw > 1024 or th > 1024:
        raise RuntimeError(f"too big after scaling: {tw}x{th}")
    alpha = src.lower().endswith(".png")
    tmp = os.path.join(tmpdir, os.path.basename(dst) + ".png")
    subprocess.check_call(
        ["ffmpeg", "-v", "error", "-y", "-i", src, "-vf",
         f"scale={tw}:{th}:flags=lanczos", "-pix_fmt", "rgba" if alpha else "rgb24", tmp])
    fmt = "rgba8" if alpha else "rgb565"
    subprocess.check_call([TEX3DS, "-f", fmt, "-z", "auto", "-o", dst, tmp],
                          stdout=subprocess.DEVNULL)
    os.remove(tmp)


def convert_audio(src, dst, tmpdir):
    wav = os.path.join(tmpdir, os.path.basename(dst) + ".wav")
    subprocess.check_call(["ffmpeg", "-v", "error", "-y", "-i", src, "-ar", "32000", wav])
    subprocess.check_call(["oggenc", "-Q", "-q", "3", "-o", dst, wav])
    os.remove(wav)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("game")
    ap.add_argument("assets")
    ap.add_argument("out")
    ap.add_argument("--only", nargs="*", default=[])
    ap.add_argument("-j", type=int, default=os.cpu_count())
    a = ap.parse_args()

    wanted = json.load(open(a.assets, encoding="utf-8"))
    if a.only:
        wanted = [p for p in wanted if any(p.startswith(o) for o in a.only)]
    arc_path = os.path.join(a.game, "archive.rpa")
    index = rpa.read_index(arc_path)

    jobs = []
    missing = []
    for p in wanted:
        is_img = p.lower().endswith((".png", ".jpg", ".jpeg", ".webp"))
        dst = os.path.join(a.out, os.path.splitext(p)[0] + (".t3x" if is_img else ".ogg"))
        if os.path.exists(dst):
            continue
        if p not in index and not os.path.exists(os.path.join(a.game, p)):
            missing.append(p)
            continue
        jobs.append((p, dst, is_img))

    print(f"{len(wanted)} wanted, {len(jobs)} to convert, {len(missing)} missing")
    tmpdir = tempfile.mkdtemp(prefix="es3ds_")
    arc = open(arc_path, "rb")
    import threading
    lock = threading.Lock()
    done = [0]
    errors = []

    def work(job):
        p, dst, is_img = job
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        src = os.path.join(tmpdir, "src_" + p.replace("/", "_"))
        if p in index:
            off, ln, prefix = index[p]
            with lock:
                arc.seek(off)
                data = prefix + arc.read(ln - len(prefix))
            with open(src, "wb") as f:
                f.write(data)
        else:
            src = os.path.join(a.game, p)
        try:
            (convert_image if is_img else convert_audio)(src, dst + ".part", tmpdir)
            os.replace(dst + ".part", dst)
        except Exception as e:  # noqa: BLE001
            errors.append((p, str(e)[:120]))
        finally:
            if src.startswith(tmpdir) and os.path.exists(src):
                os.remove(src)
        with lock:
            done[0] += 1
            if done[0] % 50 == 0 or done[0] == len(jobs):
                print(f"  {done[0]}/{len(jobs)}", flush=True)

    with ThreadPoolExecutor(a.j) as ex:
        list(ex.map(work, jobs))
    for p, e in errors:
        print("ERROR", p, e)
    for p in missing[:20]:
        print("MISSING", p)


if __name__ == "__main__":
    main()
