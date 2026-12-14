#!/bin/bash
# Run es3ds in Azahar with autotest, collect shots as PNG, ALWAYS close the emulator.
# Usage: tools/azahar_test.sh <start_label|-> <interval_ms> <shots> <slider> <skip_lines> <out_dir>
set -u
SD="$HOME/Library/Application Support/Azahar/sdmc"
APP="$HOME/Applications/Azahar.app/Contents/MacOS/azahar"
label=$1 interval=$2 shots=$3 slider=$4 skip=$5 out=$6

kill_emu() {
    # SIGKILL right away: after a SIGTERM shutdown the next Azahar launch often fails to boot the app
    pkill -9 -x azahar 2>/dev/null
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        pgrep -x azahar >/dev/null || return 0
        perl -e 'select(undef,undef,undef,0.3)'
    done
}
trap kill_emu EXIT INT TERM
kill_emu

if [[ "$label" == "-" ]]; then rm -f "$SD/es3ds/start.txt"; else echo "$label" > "$SD/es3ds/start.txt"; fi
echo "$interval $shots $slider $skip" > "$SD/es3ds/autotest.txt"
rm -rf "$SD/es3ds/shots"; mkdir -p "$out"

# Azahar often fails to boot the app right after a previous (killed) run: relaunch then
for attempt in 1 2 3 4; do
    rm -f "$SD/es3ds/log.txt"
    # detached (own session): as a plain background child of this script Azahar often never boots the app
    ( "$APP" "$SD/3ds/es3ds.3dsx" </dev/null >/dev/null 2>&1 & )
    for ((i = 0; i < 45; i++)); do
        [[ -e "$SD/es3ds/log.txt" || -d "$SD/es3ds/shots" ]] && break 2
        perl -e 'select(undef,undef,undef,1)'
    done
    echo "attempt $attempt: app did not start, relaunching" >&2
    kill_emu
    perl -e 'select(undef,undef,undef,2)'
done
limit=$(( 90 + skip / 4 + shots * interval / 1000 * 2 ))
for ((i = 0; i < limit; i++)); do
    n=$(ls "$SD/es3ds/shots" 2>/dev/null | grep -c _B)
    [[ $n -ge $shots ]] && break
    perl -e 'select(undef,undef,undef,1)'
done
perl -e 'select(undef,undef,undef,0.5)'
kill_emu
rm -f "$SD/es3ds/autotest.txt"

for f in "$SD/es3ds/shots"/*.ppm; do
    [[ -e "$f" ]] && sips -s format png "$f" --out "$out/$(basename "${f%.ppm}").png" >/dev/null 2>&1
done
grep -v '^shot' "$SD/es3ds/log.txt" | head -40
tail -3 "$SD/es3ds/log.txt"
echo "shots in $out: $(ls "$out" | wc -l)"
