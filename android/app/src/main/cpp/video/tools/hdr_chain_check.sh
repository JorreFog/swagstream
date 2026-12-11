#!/usr/bin/env zsh
# HDR blocker 1, full-chain check (android-video): plug in HDR, flat alternating content on the plug via mpv,
# swagstreamd (KMS) -> Wi-Fi -> the real app on the Odin, display power sampled on the Odin (power proxy).
# Compares the app in HDR (boosted window) with the app in SDR at the user's slider for the same SDR-white content,
# then HDR highlights (PQ 420 / 1000 on the plug). Caller holds the Odin lock.
# usage: hdr_chain_check.sh <outdir> <swagstreamd> <host-ip> <sdr_alt.mkv> <hdr_alt.mkv>
set -u
out=$1 sd=$2 ip=$3 sdrclip=$4 hdrclip=$5
a() { adb -s ${ODIN:-930ea4b1} "$@" }
pkg=com.swagstream.client.debug
mkdir -p $out
here=${0:A:h}
a push $here/../../../../../../../docs/results/android-video/hdr_brightness/psamp.sh /data/local/tmp/psamp.sh >/dev/null
a shell chmod 755 /data/local/tmp/psamp.sh
kscreen-doctor output.HDMI-A-1.hdr.enable output.HDMI-A-1.wcg.enable >/dev/null 2>&1
sleep 2
$sd --source kms --connector HDMI-A-1 -v > $out/swagstreamd.log 2>&1 &
sdpid=$!
mpvpid=
play() { [[ -n $mpvpid ]] && kill $mpvpid 2>/dev/null; sleep 0.5
  mpv --no-config --really-quiet --vo=gpu-next --target-colorspace-hint=yes --fs --fs-screen-name=HDMI-A-1 \
      --loop=inf --no-audio --title=swag-hdr-chain "$1" & mpvpid=$!; sleep 2 }
stream() { # tag hdr secs
  a shell input keyevent KEYCODE_WAKEUP; sleep 1.5; a shell wm dismiss-keyguard; sleep 1
  a logcat -c
  a shell am start -n $pkg/com.swagstream.client.stream.StreamActivity --es address $ip --es hdr $2 >/dev/null
  sleep 6
  a shell sh /data/local/tmp/psamp.sh $3 > $out/p_$1.txt
  a shell dumpsys SurfaceFlinger > $out/sf_$1.txt 2>/dev/null
  a shell dumpsys window windows | grep -E 'sbrt=|screenBrightness' | head -3 > $out/win_$1.txt
  a logcat -d | grep -iE 'swag' | grep -iE 'hdr|luminance|display volume|boost|config' | tail -30 > $out/log_$1.txt
  a shell input keyevent KEYCODE_HOME; sleep 2 }
play $sdrclip
stream hdr_sdrwhite on 33
stream sdr_sdrwhite off 33
play $hdrclip
stream hdr_highlights on 38
a shell input keyevent KEYCODE_SLEEP
kill $mpvpid $sdpid 2>/dev/null
kscreen-doctor output.HDMI-A-1.hdr.disable output.HDMI-A-1.wcg.disable >/dev/null 2>&1
echo done
