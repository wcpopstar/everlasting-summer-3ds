#!/usr/bin/env python3
"""ES3DS installer: converts the player's own copy of Everlasting Summer and puts it on the 3DS SD card.

GUI (tkinter) by default; console: installer.py --game <dir> --sd <dir> [--nogui]
Converted data is cached on the PC, so a second run (e.g. a new SD card) only copies.
"""
import argparse
import os
import queue
import shutil
import sys
import threading
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

APP = "Бесконечное лето 3DS — установка"
GAME_NAME = "Everlasting Summer"
# player files on the card: never overwritten or deleted
KEEP = {"saves", "persistent.txt", "config.txt", "seen.bin", "gallery_seen.txt", "log.txt",
        "shots", "autotest.txt", "start.txt", "keys.txt"}  # (the last ones: test tools)
SKIP = {"assets.json"}  # build-only files


# ---------------------------------------------------------------- locating things

def resource(name):
    """A file shipped with the installer (PyInstaller bundle) or, from source, built by build.sh."""
    for d in (getattr(sys, "_MEIPASS", ""), HERE, os.path.join(HERE, "..", "engine", "build"),
              os.path.join(HERE, "..", "dist", "SD", "3ds")):
        p = os.path.join(d, name)
        if d and os.path.exists(p):
            return p
    return None


def cache_dir():
    if os.environ.get("ES3DS_CACHE"):
        return os.environ["ES3DS_CACHE"]
    if sys.platform == "win32":
        base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
        return os.path.join(base, "ES3DS", "data")
    if sys.platform == "darwin":
        return os.path.expanduser("~/Library/Caches/ES3DS/data")
    return os.path.join(os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache"), "es3ds", "data")


def steam_roots():
    roots = []
    if sys.platform == "win32":
        try:
            import winreg
            for hive, key in ((winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam"),
                              (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Valve\Steam")):
                try:
                    with winreg.OpenKey(hive, key) as k:
                        for v in ("SteamPath", "InstallPath"):
                            try:
                                roots.append(winreg.QueryValueEx(k, v)[0])
                            except OSError:
                                pass
                except OSError:
                    pass
        except ImportError:
            pass
        for env in ("ProgramFiles(x86)", "ProgramFiles"):
            if os.environ.get(env):
                roots.append(os.path.join(os.environ[env], "Steam"))
    elif sys.platform == "darwin":
        roots.append(os.path.expanduser("~/Library/Application Support/Steam"))
    else:
        roots += [os.path.expanduser(p) for p in ("~/.steam/steam", "~/.local/share/Steam",
                                                    "~/.var/app/com.valvesoftware.Steam/data/Steam")]
    libs = []
    for r in roots:
        r = os.path.normpath(r)
        if not os.path.isdir(r):
            continue
        libs.append(r)
        vdf = os.path.join(r, "steamapps", "libraryfolders.vdf")
        try:
            import re
            for m in re.finditer(r'"path"\s+"([^"]+)"', open(vdf, encoding="utf-8", errors="replace").read()):
                libs.append(m.group(1).replace("\\\\", "\\"))
        except OSError:
            pass
    seen, out = set(), []
    for l in libs:
        k = os.path.normcase(os.path.normpath(l))
        if k not in seen:
            seen.add(k)
            out.append(l)
    return out


def find_game():
    from es3ds_build import find_game_dir
    for lib in steam_roots():
        p = os.path.join(lib, "steamapps", "common", GAME_NAME)
        if os.path.isdir(p):
            g = find_game_dir(p)
            if g:
                return g
    return None


def find_sd_cards():
    """Mounted volumes that look like a 3DS SD card (have a "Nintendo 3DS" folder)."""
    cands = []
    if sys.platform == "win32":
        import string
        cands = [f"{d}:\\" for d in string.ascii_uppercase if d not in "AB"]
    elif sys.platform == "darwin":
        cands = [os.path.join("/Volumes", v) for v in _ls("/Volumes")]
    else:
        user = os.environ.get("USER", "")
        for base in ("/media", f"/media/{user}", f"/run/media/{user}", "/mnt"):
            cands += [os.path.join(base, v) for v in _ls(base)]
    return [c for c in cands if os.path.isdir(os.path.join(c, "Nintendo 3DS"))]


def _ls(d):
    try:
        return sorted(os.listdir(d))
    except OSError:
        return []


# ---------------------------------------------------------------- copying

def _same(src, dst):
    try:
        a, b = os.stat(src), os.stat(dst)
    except OSError:
        return False
    return a.st_size == b.st_size and abs(a.st_mtime - b.st_mtime) <= 2  # FAT: 2 s mtime precision


def copy_to_sd(data, sd, log, progress=None):
    dst_root = os.path.join(sd, "es3ds")
    files = []
    for root, dirs, names in os.walk(data):
        rel = os.path.relpath(root, data)
        dirs[:] = [d for d in dirs if not (rel == "." and d in KEEP)]
        for n in names:
            if rel == "." and (n in KEEP or n in SKIP):
                continue
            if n.endswith((".part", ".tmp")) or n.startswith("._"):
                continue
            files.append(os.path.normpath(os.path.join(rel, n)))
    total = sum(os.path.getsize(os.path.join(data, f)) for f in files) or 1
    done = 0
    copied = 0
    for f in files:
        s, d = os.path.join(data, f), os.path.join(dst_root, f)
        size = os.path.getsize(s)
        if not _same(s, d):
            os.makedirs(os.path.dirname(d), exist_ok=True)
            shutil.copyfile(s, d + ".tmp")
            os.replace(d + ".tmp", d)
            st = os.stat(s)
            os.utime(d, (st.st_atime, st.st_mtime))
            copied += 1
        done += size
        if progress:
            progress(done / total, f"Копирование на карту: {done >> 20} из {total >> 20} МБ")
    # files of older versions of the port (never player files)
    wanted = set(os.path.normcase(f) for f in files)
    for root, dirs, names in os.walk(dst_root):
        rel = os.path.relpath(root, dst_root)
        if rel == ".":
            dirs[:] = [d for d in dirs if d not in KEEP]
        for n in names:
            r = os.path.normpath(os.path.join(rel, n))
            if rel == "." and n in KEEP:
                continue
            if os.path.normcase(r) not in wanted:
                os.remove(os.path.join(root, n))
    tdsx = resource("es3ds.3dsx")
    if not tdsx:
        raise RuntimeError("es3ds.3dsx не найден рядом с установщиком")
    os.makedirs(os.path.join(sd, "3ds"), exist_ok=True)
    shutil.copyfile(tdsx, os.path.join(sd, "3ds", "es3ds.3dsx"))
    log(f"на карту скопировано файлов: {copied} (остальные уже были)")
    if sys.platform == "darwin":
        import subprocess
        subprocess.run(["dot_clean", "-m", dst_root, os.path.join(sd, "3ds")], capture_output=True)  # "._" files confuse 3DS homebrew


def install(game, sd, log, progress=lambda f, s: None):
    """Convert (cached) and copy. sd may be None: then only the data is prepared."""
    import es3ds_build
    g = es3ds_build.find_game_dir(game)
    if not g:
        raise RuntimeError(f"В папке «{game}» не нашлась игра (нет game/archive.rpa).")
    data = cache_dir()
    log(f"игра: {g}")
    log(f"данные: {data}")
    errors = es3ds_build.build(g, data, log, lambda f, s: progress(0.85 * f, s))
    if errors:
        raise RuntimeError(f"Не удалось сконвертировать файлов: {len(errors)} (подробности в журнале)")
    if sd:
        log(f"== копирование на {sd}")
        copy_to_sd(data, sd, log, lambda f, s: progress(0.85 + 0.15 * f, s))
        dsp = os.path.exists(os.path.join(sd, "3ds", "dspfirm.cdc"))
        progress(1.0, "Готово!")
        return dsp
    progress(1.0, "Готово")
    return True


# ---------------------------------------------------------------- GUI

class _Stream:
    """sys.stdout/stderr replacement: lines go to the window's log (windowed apps have no console)."""

    def __init__(self, put):
        self.put = put
        self.buf = ""

    def write(self, s):
        self.buf += s
        while "\n" in self.buf:
            line, self.buf = self.buf.split("\n", 1)
            self.put(("log", line))
        return len(s)

    def flush(self):
        pass


def run_gui():
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    q = queue.Queue()
    root = tk.Tk()
    root.title(APP)
    root.minsize(620, 440)
    pad = {"padx": 10, "pady": 4}

    tk.Label(root, text="Бесконечное лето для Nintendo 3DS", font=("TkDefaultFont", 15, "bold")).pack(**pad)
    tk.Label(root, justify="left", wraplength=600, text=(
        "1. Установи «Бесконечное лето» из Steam (игра бесплатная).\n"
        "2. Вставь SD-карту от 3DS в компьютер.\n"
        "3. Нажми «Установить». В первый раз игра конвертируется несколько минут, потом всё быстро.")).pack(**pad)

    game_var, sd_var = tk.StringVar(value=find_game() or ""), tk.StringVar()

    def row(label, var, browse, refresh=None):
        f = tk.Frame(root)
        f.pack(fill="x", **pad)
        tk.Label(f, text=label, width=12, anchor="w").pack(side="left")
        tk.Entry(f, textvariable=var).pack(side="left", fill="x", expand=True)
        tk.Button(f, text="Выбрать…", command=browse).pack(side="left", padx=4)
        if refresh:
            tk.Button(f, text="Найти", command=refresh).pack(side="left")

    def pick_game():
        d = filedialog.askdirectory(title="Папка игры Everlasting Summer")
        if d:
            game_var.set(d)

    def pick_sd():
        d = filedialog.askdirectory(title="SD-карта 3DS (её корень)")
        if d:
            sd_var.set(d)

    def refresh_sd(quiet=False):
        cards = find_sd_cards()
        if cards:
            sd_var.set(cards[0])
        elif not quiet:
            messagebox.showinfo(APP, "SD-карта 3DS не найдена.\nВставь карту (на ней должна быть папка "
                                     "«Nintendo 3DS») или выбери её вручную.")

    row("Игра:", game_var, pick_game)
    row("SD-карта:", sd_var, pick_sd, refresh_sd)
    refresh_sd(quiet=True)

    bar = ttk.Progressbar(root, maximum=1000)
    bar.pack(fill="x", **pad)
    status = tk.Label(root, text="", anchor="w")
    status.pack(fill="x", **pad)
    btn = tk.Button(root, text="Установить", font=("TkDefaultFont", 13, "bold"))
    btn.pack(**pad)
    logbox = tk.Text(root, height=10, state="disabled", font=("TkFixedFont", 10), relief="sunken", bd=1)
    logbox.pack(fill="both", expand=True, **pad)

    def worker(game, sd):
        old = sys.stdout, sys.stderr
        sys.stdout = sys.stderr = _Stream(q.put)
        try:
            dsp = install(game, sd, lambda s: q.put(("log", s)), lambda f, s: q.put(("prog", f, s)))
            q.put(("done", dsp, sd))
        except Exception as e:  # noqa: BLE001
            q.put(("log", traceback.format_exc()))
            q.put(("fail", str(e)))
        finally:
            sys.stdout, sys.stderr = old

    def start():
        game, sd = game_var.get().strip(), sd_var.get().strip()
        if not game:
            messagebox.showwarning(APP, "Укажи папку с игрой Everlasting Summer.")
            return
        if not sd:
            if not messagebox.askyesno(APP, "SD-карта не выбрана. Только подготовить данные на компьютере, "
                                            "без копирования на карту?"):
                return
            sd = None
        elif not os.path.isdir(sd):
            messagebox.showwarning(APP, f"Папка «{sd}» не найдена.")
            return
        btn.config(state="disabled")
        threading.Thread(target=worker, args=(game, sd), daemon=True).start()

    btn.config(command=start)

    def poll():
        try:
            while True:
                m = q.get_nowait()
                if m[0] == "log":
                    logbox.config(state="normal")
                    logbox.insert("end", m[1] + "\n")
                    logbox.see("end")
                    logbox.config(state="disabled")
                elif m[0] == "prog":
                    bar["value"] = int(m[1] * 1000)
                    status.config(text=m[2])
                elif m[0] == "done":
                    btn.config(state="normal")
                    if m[2]:
                        msg = ("Готово! Игра на карте.\n\nВставь карту в 3DS и запусти «Бесконечное лето» "
                               "из Homebrew Launcher.")
                        if not m[1]:
                            msg += ("\n\nЗвук: на карте нет 3ds/dspfirm.cdc. Один раз запусти на приставке "
                                    "DSP1 (Homebrew Launcher → DSP1), иначе игра будет без звука.")
                        msg += "\n\nСохранения на карте не тронуты."
                    else:
                        msg = f"Данные готовы: {cache_dir()}\nСкопируй их на карту в папку es3ds."
                    messagebox.showinfo(APP, msg)
                elif m[0] == "fail":
                    btn.config(state="normal")
                    status.config(text="Ошибка")
                    messagebox.showerror(APP, f"Не получилось:\n\n{m[1]}")
        except queue.Empty:
            pass
        root.after(100, poll)

    poll()
    root.mainloop()


def main():
    ap = argparse.ArgumentParser(description=APP)
    ap.add_argument("--game", help="папка игры (Steam: .../steamapps/common/Everlasting Summer)")
    ap.add_argument("--sd", help="корень SD-карты 3DS")
    ap.add_argument("--nogui", action="store_true")
    a = ap.parse_args()
    if not a.nogui and not a.game:
        try:
            return run_gui()
        except ImportError:
            pass  # no tkinter: console mode
    game = a.game or find_game()
    if not game:
        raise SystemExit("Игра не найдена: укажи --game <папка Everlasting Summer>")
    sd = a.sd
    if not sd:
        cards = find_sd_cards()
        sd = cards[0] if cards else None
    dsp = install(game, sd, print, lambda f, s: None)
    if sd and not dsp:
        print("ВНИМАНИЕ: нет 3ds/dspfirm.cdc — запусти на 3DS DSP1 один раз, иначе не будет звука")
    print("готово" + (f": {sd}" if sd else f", данные в {cache_dir()}"))


if __name__ == "__main__":
    import multiprocessing
    multiprocessing.freeze_support()
    main()
