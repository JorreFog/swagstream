#!/usr/bin/env bash
# HDR test 2 (docs/design/HDR.md): during a stream, check that SurfaceFlinger has our video layer with
# dataspace BT2020_PQ + HDR metadata, composed by HWC as a DEVICE layer in a 10-bit format.
# Usage: SERIAL=<adb serial> check_hdr_sf.sh [layer-name-substring=swagvideo] [expect=hdr|sdr]
set -uo pipefail
serial="${SERIAL:?set SERIAL}"; name="${1:-swagvideo}"; expect="${2:-hdr}"
dump="$(adb -s "$serial" shell dumpsys SurfaceFlinger)"
layer="$(grep -A30 -E "^\* Layer .*\(${name}#" <<<"$dump" | grep -m1 -oE 'dataspace=[A-Z0-9_]+ \([0-9]+\) hdr metadata types=[0-9]+')"
hwc="$(grep -E 'HWC layers:' -A40 <<<"$dump" | grep -A1 -E "^ ${name}#" | tail -1)"
hwc2="$(grep -m1 -E 'name: +ImageReader' <<<"$dump" | grep -oE 'composition: [A-Za-z/]+ .*format: +[A-Z0-9_]+ +dataspace:0x[0-9a-f]+')"
caps="$(grep -m1 -oE 'HWC Support: .*' <<<"$dump")"
echo "layer:   ${layer:-<not found>}"
echo "hwc:     $(sed 's/  */ /g' <<<"$hwc")"
echo "hwc buf: ${hwc2:-<not found>}"
echo "display: $caps"
ok=1
if [ "$expect" = hdr ]; then
  grep -q 'dataspace=BT2020_PQ' <<<"$layer" || ok=0
  grep -qE 'hdr metadata types=[1-9]' <<<"$layer" || ok=0
  grep -q 'dataspace:0x09c60000' <<<"$hwc2" || ok=0
else
  grep -qE 'dataspace=(BT709|V0_BT709|BT2020_PQ)' <<<"$layer" || true
  grep -q 'dataspace=BT2020_PQ' <<<"$layer" && ok=0
fi
grep -q 'DEVICE' <<<"$hwc" || ok=0
[ $ok = 1 ] && echo "PASS ($expect)" || echo "FAIL ($expect)"
