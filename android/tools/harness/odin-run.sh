#!/usr/bin/env zsh
# One scripted stream on the Odin with the latency harness; pulls the CSVs. Caller holds the Odin lock.
#   [PORT=9900] odin-run.sh <out-dir> <host-ip> <hdr auto|on|off> [period_ms=250] [count=240]
# Leaves the Odin on the home screen with the screen OFF (OLED rule).
set -u
out=$1 host=$2 hdr=$3 per=${4:-250} cnt=${5:-240} port=${PORT:-9900}
dev=${ODIN:-930ea4b1}
a() { adb -s $dev "$@" }
pkg=com.swagstream.client.debug
mkdir -p $out
a shell input keyevent KEYCODE_WAKEUP; sleep 1.5; a shell wm dismiss-keyguard; sleep 1   # starting while dozing finishes the activity
a shell rm -rf /sdcard/Android/data/$pkg/files/latency
a logcat -c
a shell am start -n $pkg/com.swagstream.client.stream.StreamActivity --es address $host --ei port $port --es hdr $hdr \
  --ei harness_period_ms $per --ei harness_count $cnt >/dev/null
sleep $(( per * cnt / 1000 + 6 ))
a shell dumpsys SurfaceFlinger > $out/surfaceflinger.txt
a logcat -d | grep -E "swag" | grep -v "output format" > $out/logcat.txt
a shell input keyevent KEYCODE_HOME; sleep 2
a pull /sdcard/Android/data/$pkg/files/latency/ $out/ >/dev/null
a shell input keyevent KEYCODE_SLEEP
ls $out/latency
