#!/bin/sh
# End-to-end localhost test: swagstreamd (synthetic source) -> swag-netem (2 % bursty loss) -> swag-recv.
# Pass = every received frame's synthetic checksum verifies and >= 95 % of frames arrive.
set -eu
D=$1 R=$2 N=$3
T=$(mktemp -d)
trap 'kill $HP $NP 2>/dev/null || true; rm -rf "$T"' EXIT
"$D" --port 19920 --no-discovery --no-input --no-audio --source synthetic --fps 120 --slices 4 \
    --bitrate 40000 --pin 314159 --config "$T/host" >"$T/host.log" 2>&1 & HP=$!
"$N" --listen 19930 --to 127.0.0.1:19920 --loss 0.02 --burst 4 --delay-ms 1 --jitter-ms 0.3 >"$T/netem.log" 2>&1 & NP=$!
sleep 0.5
XDG_CONFIG_HOME="$T/cli" "$R" pair 127.0.0.1:19920 --pin 314159
XDG_CONFIG_HOME="$T/cli" "$R" stream 127.0.0.1:19930 --seconds 5 >"$T/recv.log" 2>&1
tail -1 "$T/recv.log"
frames=$(sed -n 's/^TOTAL frames \([0-9]*\).*/\1/p' "$T/recv.log")
bad=$(sed -n 's/.*synthetic ok [0-9]* bad \([0-9]*\).*/\1/p' "$T/recv.log")
[ "$bad" = 0 ] && [ "$frames" -ge 570 ]
