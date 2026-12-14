"""Locate ffmpeg: $ES3DS_FFMPEG, the copy bundled with imageio-ffmpeg (the installer), or PATH."""
import os
import shutil
import subprocess
import sys

_path = None


def ffmpeg():
    global _path
    if _path:
        return _path
    p = os.environ.get("ES3DS_FFMPEG")
    if not p:
        try:
            import imageio_ffmpeg
            p = imageio_ffmpeg.get_ffmpeg_exe()
        except Exception:  # noqa: BLE001
            p = shutil.which("ffmpeg")
    if not p:
        raise RuntimeError("ffmpeg not found (pip install imageio-ffmpeg, or install ffmpeg)")
    _path = p
    return p


def run(args, **kw):
    """ffmpeg <args>, quiet; no console window pops up on Windows.
    std handles are always explicit: a windowed (console-less) app has none to inherit."""
    if sys.platform == "win32":
        kw.setdefault("creationflags", 0x08000000)  # CREATE_NO_WINDOW
    kw.setdefault("stdin", subprocess.DEVNULL)
    kw.setdefault("stdout", subprocess.DEVNULL)
    kw.setdefault("stderr", subprocess.PIPE)
    r = subprocess.run([ffmpeg(), "-v", "error", "-nostdin", "-y"] + args, **kw)
    if r.returncode:
        err = (r.stderr or b"").decode("utf-8", "replace").strip()[-300:]
        raise RuntimeError(f"ffmpeg failed ({r.returncode}): {err}")
    return r


def to_ogg(src, dst):
    """Any audio -> 32 kHz Vorbis q3 (what the engine streams)."""
    run(["-i", src, "-vn", "-ar", "32000", "-c:a", "libvorbis", "-q:a", "3", "-f", "ogg", dst])
