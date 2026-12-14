#!/bin/bash
# Fast play-through in Azahar: skip mode, random choices. Stops at the end of the
# route or after <seconds>. ALWAYS closes the emulator.
# Usage: tools/azahar_run.sh <start_label|-> <seed> <seconds> <out_dir> [shot_interval_ms] [slider]
set -u
SD="$HOME/Library/Application Support/Azahar/sdmc"
APP="$HOME/Applications/Azahar.app/Contents/MacOS/azahar"
label=$1 seed=$2 secs=$3 out=$4 interval=${5:-15000} slider=${6:-1.0}

kill_emu() {
    pkill -9 -x azahar 2>/dev/null
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        pgrep -x azahar >/dev/null || return 0
        perl -e 'select(undef,undef,undef,0.3)'
    done
}
trap kill_emu EXIT INT TERM
kill_emu

if [[ "$label" == "-" ]]; then rm -f "$SD/es3ds/start.txt"; else echo "$label" > "$SD/es3ds/start.txt"; fi
echo "$interval 100000 $slider 0 1 $seed" > "$SD/es3ds/autotest.txt"
rm -rf "$SD/es3ds/shots"; mkdir -p "$out"

for attempt in 1 2 3 4; do
    rm -f "$SD/es3ds/log.txt"
    ( "$APP" "$SD/3ds/es3ds.3dsx" </dev/null >/dev/null 2>&1 & )
    for ((i = 0; i < 45; i++)); do
        [[ -e "$SD/es3ds/log.txt" ]] && break 2
        perl -e 'select(undef,undef,undef,1)'
    done
    echo "attempt $attempt: app did not start, relaunching" >&2
    kill_emu
    perl -e 'select(undef,undef,undef,2)'
done
for ((i = 0; i < secs; i++)); do
    grep -q "END reached" "$SD/es3ds/log.txt" 2>/dev/null && break
    pgrep -x azahar >/dev/null || { echo "EMULATOR EXITED (crash?)"; break; }
    perl -e 'select(undef,undef,undef,1)'
done
perl -e 'select(undef,undef,undef,0.5)'
kill_emu
rm -f "$SD/es3ds/autotest.txt" "$SD/es3ds/start.txt"
cp "$SD/es3ds/log.txt" "$out/log.txt"
for f in "$SD/es3ds/shots"/*.ppm; do
    [[ -e "$f" ]] && sips -s format png "$f" --out "$out/$(basename "${f%.ppm}").png" >/dev/null 2>&1
done
echo "labels: $(grep -c '^label' "$out/log.txt")  last: $(grep '^label' "$out/log.txt" | tail -1)"
grep -E "ERROR|STUCK|unsupported|fail|bad opcode|END|underruns=[1-9]" "$out/log.txt" | sort | uniq -c | sort -rn | head -30
grep '^audio' "$out/log.txt" | tail -1
