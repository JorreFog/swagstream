#!/usr/bin/env bash
# Run one test on the device and pull its CSV. Usage: run.sh <out-dir> "<args>"   (args: see main.cpp)
# Caller holds the device lock. Screen is put to sleep afterwards (OLED rule).
set -uo pipefail
serial="${SERIAL:?set SERIAL}"
outdir="$1"; args="$2"
A() { adb -s "$serial" "$@"; }
pkg=dev.swagstream.videotest
name=$(sed -n 's/.*out=\([^ ]*\).*/\1/p' <<<"$args"); name=${name:-run}
mkdir -p "$outdir"
A shell input keyevent KEYCODE_WAKEUP; A shell wm dismiss-keyguard >/dev/null 2>&1
sleep 1
A logcat -c
A shell am start -W -n $pkg/.TestActivity --es args "'$args'" >/dev/null
secs=$(sed -n 's/.*secs=\([0-9]*\).*/\1/p' <<<"$args"); secs=${secs:-20}
for _ in $(seq 1 $((secs * 2 + 40))); do
  sleep 0.5
  A logcat -d -s swvtest:I | grep -q 'RESULT' && break
done
A logcat -d -s swvtest:I swagvideo:* > "$outdir/$name.log"
grep RESULT "$outdir/$name.log" | sed 's/.*RESULT/RESULT/'
for f in $(A shell ls /sdcard/Android/data/$pkg/files/ | tr -d "\r" | grep -E "^${name}(_s[0-9]+|_vsync)?\.(csv|txt)$"); do A pull /sdcard/Android/data/$pkg/files/$f "$outdir/" >/dev/null 2>&1; done
A shell am force-stop $pkg
A shell input keyevent KEYCODE_SLEEP
