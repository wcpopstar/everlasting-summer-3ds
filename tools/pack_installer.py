#!/usr/bin/env python3
"""Pack tools/installer.py into a standalone app with PyInstaller (used by CI; works locally too).

Usage: pack_installer.py <es3ds.3dsx> <out_dir>
Needs: pip install pyinstaller pillow numpy etcpak freetype-py imageio-ffmpeg
Windows -> <out_dir>/ES3DS-Installer.exe (one file); macOS -> <out_dir>/ES3DS Installer.app
"""
import os
import sys

import PyInstaller.__main__

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    tdsx, out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    work = os.path.join(out, "_work")
    sep = os.pathsep
    args = [
        os.path.join(HERE, "installer.py"),
        "--noconfirm", "--clean", "--windowed",
        "--distpath", out, "--workpath", work, "--specpath", work,
        "--paths", HERE,
        "--add-data", f"{tdsx}{sep}.",
        "--add-data", f"{os.path.join(HERE, 'ui_chars.txt')}{sep}.",
        "--collect-all", "imageio_ffmpeg",
        "--collect-all", "freetype",
        "--collect-all", "etcpak",
        "--collect-all", "archspec",
        # converter modules are imported inside functions: list them explicitly
        *sum((["--hidden-import", m] for m in
              ("es3ds_build", "assets", "compile", "gallery", "gui", "video", "bcfnt", "t3x", "ffm", "rpa", "rpyc",
               "rpy_lite")), []),
    ]
    if sys.platform == "win32":
        args += ["--onefile", "--name", "ES3DS-Installer"]
    else:
        args += ["--onedir", "--name", "ES3DS Installer",
                 "--osx-bundle-identifier", "io.github.es3ds.installer"]
    PyInstaller.__main__.run(args)


if __name__ == "__main__":
    main()
