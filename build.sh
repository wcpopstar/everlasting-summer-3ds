#!/bin/bash
# Full build: game -> 3DS data (tools/es3ds_build.py), engine -> es3ds.3dsx, dist/SD layout.
# Usage: ./build.sh [--install-azahar | --install-sd [path]]
# Needs: devkitPro (3ds-dev, 3ds-libvorbisidec) for the engine;
#        python3 + pip install pillow numpy etcpak freetype-py imageio-ffmpeg for the data.
set -euo pipefail
cd "$(dirname "$0")"
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro} DEVKITARM=${DEVKITARM:-/opt/devkitpro/devkitARM}

echo "== data (script, fonts, interface, images, sound, video)"
# not -I: the packages live in the user site
python3 tools/es3ds_build.py game build/data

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
