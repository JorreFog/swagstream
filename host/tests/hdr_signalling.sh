#!/bin/sh
# HDR test 1 (docs/design/HDR.md): HDR10 signalling in the encoded stream, plus the SDR fallback after a
# mid-session HDR-off toggle. Runs swagstreamd with the GPU test pattern (needs NVENC) and swag-recv advertising
# the Odin 2 panel (HDR10/HLG, 420/210/0.323 nits, P3), dumps each config's stream and checks it with ffprobe:
#   config 1 (HDR): VUI bt2020 / smpte2084 / bt2020nc, mastering display + content light level SEI on the IDR
#   config 2 (after HDR off at 3 s): VUI bt709, no HDR SEI
# Usage: hdr_signalling.sh BUILD_DIR [OUT_DIR]      exit 0 = all checks pass
set -u
B=$1/host
O=${2:-$(mktemp -d)}
mkdir -p "$O"
PORT=19940
"$B/swagstreamd" --port $PORT --no-discovery --no-input --no-audio --source test --size 1920x1080 --fps 120 \
    --bitrate 50000 --pin 271828 --config "$O/host" >"$O/host.log" 2>&1 &
HP=$!
trap 'kill $HP 2>/dev/null' EXIT
sleep 0.7
XDG_CONFIG_HOME="$O/cli" "$B/swag-recv" pair 127.0.0.1:$PORT --pin 271828 >/dev/null 2>&1
XDG_CONFIG_HOME="$O/cli" "$B/swag-recv" stream 127.0.0.1:$PORT --seconds 6 --hdr --toggle-hdr-at 3 \
    --out "$O/stream.hevc" >"$O/recv.log" 2>&1
kill -INT $HP; wait $HP 2>/dev/null
fail=0
check() {  # name, condition result
    if [ "$2" = 1 ]; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi
}
vui() { ffprobe -v error -select_streams v:0 -show_entries stream=color_primaries,color_transfer,color_space,color_range,pix_fmt,profile -of default=nw=1 "$1"; }
sei() { ffprobe -v error -select_streams v:0 -read_intervals '%+#1' -show_frames -show_entries frame=side_data_list -of default=nw=1 "$1" 2>/dev/null; }
has() { printf '%s\n' "$1" | grep -q "$2" && echo 1 || echo 0; }
echo "--- config log"; cat "$O/stream.hevc.configs.txt" 2>/dev/null
echo "--- config 1 (requested HDR10): $O/stream.hevc"
V1=$(vui "$O/stream.hevc"); S1=$(sei "$O/stream.hevc"); echo "$V1"; printf '%s\n' "$S1" | grep -i 'side_data_type\|max_\|min_lum\|red_x' | head
check "protocol: config 1 is HDR10 (transfer 16)" "$(has "$(head -1 "$O/stream.hevc.configs.txt" 2>/dev/null)" 'range HDR10 primaries 9 transfer 16 matrix 9')"
check "vui: pix_fmt yuv420p10le" "$(has "$V1" 'pix_fmt=yuv420p10le')"
check "vui: color_primaries=bt2020" "$(has "$V1" 'color_primaries=bt2020')"
check "vui: color_transfer=smpte2084" "$(has "$V1" 'color_transfer=smpte2084')"
check "vui: color_space=bt2020nc" "$(has "$V1" 'color_space=bt2020nc')"
check "sei: mastering display metadata" "$(has "$S1" 'Mastering display metadata')"
check "sei: content light level" "$(has "$S1" 'Content light level metadata')"
echo "--- config 2 (after HDR off): $O/stream.cfg2.hevc"
if [ -f "$O/stream.cfg2.hevc" ]; then
    V2=$(vui "$O/stream.cfg2.hevc"); S2=$(sei "$O/stream.cfg2.hevc"); echo "$V2"
    check "toggle: config 2 decodes" "$(has "$V2" 'pix_fmt=yuv420p10le')"
    check "toggle: config 2 is not PQ" "$( [ "$(has "$V2" 'smpte2084')" = 0 ] && echo 1 || echo 0)"
    check "toggle: config 2 has no mastering SEI" "$( [ "$(has "$S2" 'Mastering display')" = 0 ] && echo 1 || echo 0)"
else
    check "toggle: config 2 stream dumped" 0
fi
tail -1 "$O/recv.log"
echo "output in $O"
exit $fail
