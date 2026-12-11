#!/usr/bin/env zsh
# Calibrate swag-probe against swagstream's own harness in ONE run: the probe watches the harness marker square
# (64x64 at x=w-96, y=32 of the 1920x1080 stream) while the harness logs inject / SF present per marker flip.
#   probe-calib.sh <out-dir> [count=360] [host-ip=192.168.50.39] [probe w=480] [probe h=270]
#   NOPROBE=1: same run without the probe (neutrality A/B).
# Caller holds the Odin lock; swagstreamd (--source test) must NOT be running (this starts one).
set -u
out=$1 cnt=${2:-360} ip=${3:-192.168.50.39} pw=${4:-480} ph=${5:-270}
tools=${0:A:h:h}
a() { adb -s ${ODIN:-930ea4b1} "$@" }
mkdir -p $out
a install -r $tools/../probe/build/outputs/apk/debug/probe-debug.apk >/dev/null
a shell appops set com.swagstream.probe PROJECT_MEDIA allow
$tools/run-host.sh start ${SWAG_HOST_CONFIG:-$HOME/.config/swagstream} --source test --hdr off || exit 1
a shell input keyevent KEYCODE_WAKEUP; sleep 1.5; a shell wm dismiss-keyguard; sleep 1
secs=$(( cnt / 4 + 25 ))
[ -z "${NOPROBE:-}" ] && a shell am start -n com.swagstream.probe/.ProbeActivity --ei secs $secs --ei w $pw --ei h $ph \
    --es region 0.9542,0.0370,0.9792,0.0815 --es out probe.csv >/dev/null
sleep 2
$tools/harness/odin-run.sh $out 192.168.50.39 off 250 $cnt >/dev/null
[ -z "${NOPROBE:-}" ] && { a shell am start -n com.swagstream.probe/.ProbeActivity --ez stop true >/dev/null; sleep 2; }
a shell input keyevent KEYCODE_HOME; a shell input keyevent KEYCODE_SLEEP
$tools/run-host.sh stop
[ -n "${NOPROBE:-}" ] && { python3 -I $tools/harness/summary.py $out/latency | head -12; exit 0; }
python3 -I $tools/harness/summary.py $out/latency | head -12
a pull /sdcard/Android/data/com.swagstream.probe/files/probe.csv $out/probe.csv >/dev/null
python3 -I $tools/probe/probe_match.py $out/probe.csv --harness $out/latency/harness.csv --frames $out/latency/frames.csv
