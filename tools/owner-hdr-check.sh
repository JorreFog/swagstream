#!/usr/bin/env bash
# Owner HDR eye check (HDR test 5): sets everything up, runs for DURATION seconds, then cleans up.
# usage: tools/owner-hdr-check.sh [duration_s=180]
# While it runs: on the Odin open "swagstream dbg", HDR = Auto, tap this PC. BACK = menu (HDR on/off toggle).
set -uo pipefail
dur=${1:-180}
repo=$(cd "$(dirname "$0")/.." && pwd)
lock=/tmp/claude-1000/swagstream-odin.lock
adb=(adb -s 930ea4b1)
mpv_pid=; sd_pid=
cleanup() {
  [[ -n $sd_pid ]] && kill "$sd_pid" 2>/dev/null
  [[ -n $mpv_pid ]] && kill "$mpv_pid" 2>/dev/null
  kscreen-doctor output.HDMI-A-1.hdr.disable output.HDMI-A-1.wcg.disable >/dev/null 2>&1
  "${adb[@]}" shell input keyevent KEYCODE_SLEEP >/dev/null 2>&1
  rm -rf "$lock"
  echo "cleaned up: swagstreamd + mpv stopped, plug HDR off, Odin screen off, lock released"
}
trap cleanup EXIT INT TERM
echo "building swagstreamd from current main..."
(cd "$repo" && git pull -q --rebase; cmake --build build --target swagstreamd >/dev/null) || { echo "build failed"; exit 1; }
echo "waiting for the Odin lock..."
until mkdir "$lock" 2>/dev/null; do sleep 5; done
echo OWNER-HDR-CHECK > "$lock/owner"
if ss -ulpn | grep -q ':9900 '; then echo "port 9900 busy (an agent's swagstreamd?):"; ss -ulpn | grep ':9900 '; exit 1; fi
kscreen-doctor output.HDMI-A-1.hdr.enable output.HDMI-A-1.wcg.enable >/dev/null
clip=$("$repo/android/tools/hdr-check/make-hdr-clip.sh" | tail -1)
mpv --no-config --really-quiet --vo=gpu-next --target-colorspace-hint=yes --fs --fs-screen-name=HDMI-A-1 \
    --loop=inf --no-audio --title=swag-hdr-check "$clip" & mpv_pid=$!
"$repo/build/host/swagstreamd" --source kms --connector HDMI-A-1 & sd_pid=$!
echo ">>> READY: on the Odin open 'swagstream dbg', HDR = Auto, tap this PC. Ends by itself in ${dur}s."
sleep "$dur"
