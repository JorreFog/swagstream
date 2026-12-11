#!/usr/bin/env bash
# Plays a clip fullscreen and looping on the streaming output (default HDMI-A-1), HDR passthrough via mpv gpu-next.
# usage: play-on-plug.sh <clip> [connector]      stop: close the mpv window or kill the printed PID
set -euo pipefail
clip=$1; out=${2:-HDMI-A-1}
mpv --no-config --really-quiet --vo=gpu-next --target-colorspace-hint=yes --fs --fs-screen-name="$out" \
    --loop=inf --no-audio --title=swag-hdr-check "$clip" &
echo "mpv PID $!"
