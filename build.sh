#!/bin/bash
# Full build: script -> bytecode, assets -> 3DS formats, font, engine.
# Usage: ./build.sh [--install-azahar]
set -euo pipefail
cd "$(dirname "$0")"
export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM

echo "== compile script"
python3 -I tools/compile.py game build/data

echo "== gallery thumbnails"
python3 tools/gallery.py game build/data  # not -I: needs Pillow from the user site

echo "== convert assets (incremental)"
python3 -I tools/assets.py game build/data/assets.json build/data 2>&1 | grep -v "Skipping chunk" || true

echo "== video"
python3 -I tools/video.py game video/opening.ogv build/data 15

echo "== font"
python3 -I - <<'EOF'
import struct
b = open('build/data/script.bin', 'rb').read()
n, bl = struct.unpack('<ii', b[4:12])
blob = b[12 + 4 * n:12 + 4 * n + bl].decode('utf-8')
import glob
ui = "".join(open(f, encoding="utf-8").read() for f in glob.glob("engine/source/*.[ch]"))  # menu strings
chars = set(blob) | set(ui) | {chr(c) for c in range(32, 127)} | set("…«»—–№ёЁ’“”•▼·")
open('build/charset.txt', 'w').write(' '.join(str(ord(c)) for c in sorted(chars) if ord(c) >= 32))
EOF
mkdir -p engine/romfs
"$DEVKITPRO/tools/bin/mkbcfnt" -s 22 -w build/charset.txt -o engine/romfs/font.bcfnt game/fonts/calibri.ttf
# the game's other fonts: corbel (headers, chapter titles, credits), century gothic (title menu)
"$DEVKITPRO/tools/bin/mkbcfnt" -s 26 -w build/charset.txt -o engine/romfs/font_head.bcfnt game/fonts/corbel.ttf
"$DEVKITPRO/tools/bin/mkbcfnt" -s 22 -w build/charset.txt -o engine/romfs/font_menu.bcfnt game/fonts/gothic.TTF

echo "== interface art (from the game's GUI)"
if [[ ! -f engine/romfs/gui/hot.txt || tools/gui.py -nt engine/romfs/gui/hot.txt ]]; then
    # not -I: needs Pillow/numpy from the user site (pip3 install --user pillow numpy)
    python3 tools/gui.py game engine/romfs
fi

echo "== engine"
cmake -S engine -B engine/build -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/3DS.cmake" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build engine/build

echo "== dist (ready-to-copy SD card layout)"
mkdir -p dist/SD/3ds dist/SD/es3ds
rsync -a --delete --exclude assets.json --exclude 'saves' --exclude 'persistent.txt' build/data/ dist/SD/es3ds/
cp engine/build/es3ds.3dsx dist/SD/3ds/
cp tools/INSTALL.txt "dist/КАК УСТАНОВИТЬ.txt"
echo "dist/SD: $(du -sh dist/SD | cut -f1)"

case "${1:-}" in
--install-azahar)
    SD="$HOME/Library/Application Support/Azahar/sdmc"
    mkdir -p "$SD/es3ds" "$SD/3ds"
    rsync -a --exclude assets.json build/data/ "$SD/es3ds/"
    cp engine/build/es3ds.3dsx "$SD/3ds/"
    echo "installed to Azahar SD"
    ;;
--install-sd)
    # the 3DS SD card: given path, or the mounted volume that has a "Nintendo 3DS" folder
    SD="${2:-}"
    if [[ -z "$SD" ]]; then
        for v in /Volumes/*; do [[ -d "$v/Nintendo 3DS" ]] && SD="$v" && break; done
    fi
    if [[ -z "$SD" || ! -d "$SD" ]]; then
        echo "SD-карта 3DS не найдена: вставь карту или укажи путь: ./build.sh --install-sd /Volumes/ИМЯ" >&2
        exit 1
    fi
    echo "== copying to $SD (saves on the card are kept)"
    mkdir -p "$SD/3ds" "$SD/es3ds"
    # FAT keeps mtimes with 2 s precision; player data on the card is never touched
    rsync -rt --modify-window=2 --delete --exclude 'saves' --exclude 'persistent.txt' --exclude 'log.txt' \
        --exclude 'config.txt' --exclude 'seen.bin' --exclude 'gallery_seen.txt' --exclude '*.tmp' \
        dist/SD/es3ds/ "$SD/es3ds/"
    cp dist/SD/3ds/es3ds.3dsx "$SD/3ds/"
    dot_clean -m "$SD" 2>/dev/null || true   # macOS "._" junk files confuse 3DS homebrew
    [[ -f "$SD/3ds/dspfirm.cdc" ]] || echo "ВНИМАНИЕ: нет $SD/3ds/dspfirm.cdc — запусти на 3DS DSP1 один раз, иначе не будет звука"
    sync
    echo "готово: можно извлечь карту ($SD)"
    ;;
esac
echo "done: dist/SD -> корень SD-карты"
