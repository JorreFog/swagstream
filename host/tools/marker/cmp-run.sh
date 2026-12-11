#!/usr/bin/env zsh
# One head-to-head run (docs/design/COMPARISON.md): swag-marker on the plug, swag-probe + swag-inject on the Odin,
# the stack under test in between. The caller holds the Odin lock.
#   cmp-run.sh <stack> <out-dir> [presses=150]
#     stack: swag        swagstreamd, best config (CC + phase on)
#            swagfixed   swagstreamd, CC off at Artemis's bitrate (CMP_FIXED_KBPS, default 155500)
#            vp          Vibepollo (running system service, config untouched) + Artemis Handheld (current settings)
# Env: SWAG_BUILD (host build dir with host/swagstreamd + host/swag-marker), SWAG_HOST_CONFIG, CMP_HOST_IP,
#      ODIN, CMP_INJECT (path of swag-inject on the Odin), CMP_APP_APK / CMP_PROBE_APK (installed when set).
# Leaves the Odin on the home screen with the screen OFF (OLED rule). Prints the analysis at the end.
set -u
stack=$1 out=$2 n=${3:-150}
here=${0:A:h}
repo=${here:h:h:h}
build=${SWAG_BUILD:?set SWAG_BUILD}
cfg=${SWAG_HOST_CONFIG:-$HOME/.config/swagstream}
ip=${CMP_HOST_IP:-192.168.50.39}
inj=${CMP_INJECT:-/data/local/tmp/swag-inject}
host_uuid=${CMP_VP_UUID:-7A2B9D22-7D3B-6125-3F1C-55AE0B37A316} app_id=${CMP_VP_APPID:-1879962909}
hh=com.limelight.handhelddebug
a() { adb -s ${ODIN:-930ea4b1} "$@" }
mkdir -p $out
log() { print -r -- "$(date +%H:%M:%S) $*" | tee -a $out/run.log }

lockowner=$(cat /tmp/claude-1000/swagstream-odin.lock/owner 2>/dev/null)
[[ -n $lockowner && $lockowner != OWNER-HDR-CHECK ]] || { echo "take the Odin lock first (owner: '$lockowner')"; exit 1 }
pgrep -x swagstreamd >/dev/null && { echo "another swagstreamd is running"; exit 1 }
if [[ $stack == vp ]]; then
  # never while the owner streams: the last Vibepollo session event must be a disconnect (or none since the start)
  last=$(journalctl -u vibepollo --since -12h --no-pager 2>/dev/null | grep -aE 'CLIENT CONNECTED|CLIENT DISCONNECTED' | tail -1)
  [[ $last == *"CLIENT CONNECTED"* ]] && { echo "Vibepollo session active: $last"; exit 1 }
  systemctl is-active -q vibepollo.service || { echo "vibepollo.service not active (not starting it here)"; exit 1 }
fi

[[ -n ${CMP_APP_APK:-} ]] && a install -r $CMP_APP_APK >/dev/null
[[ -n ${CMP_PROBE_APK:-} ]] && a install -r $CMP_PROBE_APK >/dev/null
a shell appops set com.swagstream.probe PROJECT_MEDIA allow

hp=0
case $stack in
  swag) $build/host/swagstreamd --config $cfg --source kms --connector HDMI-A-1 -v > $out/host.log 2>&1 & hp=$! ;;
  swagfixed) $build/host/swagstreamd --config $cfg --source kms --connector HDMI-A-1 --no-cc \
               --bitrate ${CMP_FIXED_KBPS:-155500} --max-bitrate ${CMP_FIXED_KBPS:-155500} -v > $out/host.log 2>&1 & hp=$! ;;
  vp) ;;
  *) echo "unknown stack $stack"; exit 2 ;;
esac
secs=$(( n * 45 / 100 + 40 ))
a shell input keyevent KEYCODE_WAKEUP; sleep 1.5; a shell wm dismiss-keyguard; sleep 1
a shell am start -n com.swagstream.probe/.ProbeActivity --ei secs $secs --es region 0.30,0.30,0.70,0.70 --es out probe.csv >/dev/null
sleep 2
t_launch=$(date '+%Y-%m-%d %H:%M:%S')
if [[ $stack == vp ]]; then
  a shell am start -n $hh/com.limelight.ShortcutTrampoline --es UUID $host_uuid --es AppId $app_id >/dev/null
else
  a shell am start -n com.swagstream.client.debug/com.swagstream.client.stream.StreamActivity --es address $ip --es hdr off >/dev/null
fi
log "$stack: client started, waiting for the stream"
# The plug may be off (the Vibepollo display script turns it off after its streams); both hosts switch it on at
# session start, so the marker starts once it is enabled.
for i in {1..40}; do
  kscreen-doctor -j 2>/dev/null | python3 -I -c 'import json,sys; o=[x for x in json.load(sys.stdin)["outputs"] if x["name"]=="HDMI-A-1"]; sys.exit(0 if o and o[0]["enabled"] else 1)' && break
  sleep 0.5
done
$build/host/swag-marker --seconds $(( secs + 10 )) --csv $out/marker.csv > $out/marker.log 2>&1 & mp=$!
sleep 6
a shell $inj --count 2 --period-ms 500 --hold-ms 150 > $out/warmup.csv   # first press creates the host pad
sleep 1
log "$stack: injecting $n presses"
a shell $inj --count $n --period-ms 400 --hold-ms 150 --jitter-ms 8 > $out/inject.csv
sleep 1
a shell am start -n com.swagstream.probe/.ProbeActivity --ez stop true >/dev/null; sleep 2
if [[ $stack == vp ]]; then
  journalctl -u vibepollo --since "$t_launch" --no-pager | grep -av -E 'Timestamp tag|iteration|frame context|config:' > $out/vibepollo.log
  a shell input keyevent KEYCODE_BACK; sleep 1.2
  a exec-out uiautomator dump /dev/tty 2>/dev/null | grep -o 'text="Quit Session"[^>]*bounds="[^"]*"' > $out/quit.txt
  b=$(grep -oE 'bounds="\[[0-9]+,[0-9]+\]\[[0-9]+,[0-9]+\]"' $out/quit.txt | head -1 | grep -oE '[0-9]+' | tr '\n' ' ')
  if [[ -n $b ]]; then
    set -- ${=b}; a shell input tap $(( ($1 + $3) / 2 )) $(( ($2 + $4) / 2 )); sleep 2
  else
    log "vp: Quit Session not found in the quick menu"
  fi
  a shell am force-stop $hh
fi
a shell input keyevent KEYCODE_HOME; sleep 1; a shell input keyevent KEYCODE_SLEEP
(( hp )) && { kill $hp; wait $hp }
kill $mp 2>/dev/null; wait $mp 2>/dev/null
a pull /sdcard/Android/data/com.swagstream.probe/files/probe.csv $out/probe.csv >/dev/null
a shell dumpsys power | grep -m1 mWakefulness | tee -a $out/run.log
python3 -I $here/cmp_analyze.py $out | tee $out/summary.txt
