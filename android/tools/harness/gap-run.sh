#!/usr/bin/env zsh
# Freeze-after-gap reproducer: swagstreamd (test pattern) behind swag-netem, which holds the downlink for GAP_MS every
# EVERY_S seconds and then releases it as one burst. The Odin connects to the proxy on :9905.
#   gap-run.sh <out-dir> [gap_ms=140] [every_s=3] [harness_count=360] [host-ip=192.168.50.39]
# Caller holds the Odin lock. Prints, per 10 s bucket, frames received / shown / decoded-to-image.
set -u
out=$1 gap=${2:-140} every=${3:-3} cnt=${4:-360} ip=${5:-192.168.50.39}
tools=${0:A:h:h}
build=${SWAG_BUILD:-${XDG_CACHE_HOME:-$HOME/.cache}/swagstream-build}
cfg=${SWAG_HOST_CONFIG:-$HOME/.config/swagstream}
$tools/run-host.sh start $cfg --source test || exit 1
mkdir -p $out
$build/host/swag-netem --listen 9905 --to 127.0.0.1:9900 --delay-ms 0 --gap-every-s $every --gap-ms $gap > $out/netem.log 2>&1 &
np=$!
adb -s ${ODIN:-930ea4b1} install -r $tools/../app/build/outputs/apk/debug/app-debug.apk >/dev/null
PORT=9905 $tools/harness/odin-run.sh $out $ip off 250 $cnt >/dev/null
kill $np; $tools/run-host.sh stop
echo "gaps injected: $(grep -c 'gap ' $out/netem.log)"
python3 -I - $out/latency/frames.csv <<'PY'
import csv, sys
f = list(csv.DictReader(open(sys.argv[1])))
t0 = int(f[0]['rx_last_ns']); b = {}
for x in f:
    k = b.setdefault((int(x['rx_last_ns']) - t0) // 10_000_000_000, [0, 0, 0])
    k[0] += 1; k[1] += x['shown'] == '1'; k[2] += int(x['image_ns']) > 0
for s in sorted(b): print(f"{s*10:4d}-{s*10+10:<4d}s rx {b[s][0]:5d} shown {b[s][1]:5d} imaged {b[s][2]:5d}")
PY
