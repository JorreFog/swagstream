#!/usr/bin/env bash
# Makes a 30 s moving HDR10 test clip (BT.2020 PQ, HEVC Main10, HDR10 SEI): the testsrc2 pattern with its white
# mapped to ${NITS:-600} nits, so highlights sit above the Odin's 420-nit peak and exercise the host tone-mapping.
# usage: make-hdr-clip.sh [out.mkv]
set -euo pipefail
out=${1:-${XDG_CACHE_HOME:-$HOME/.cache}/swagstream/hdr-moving.mkv}
mkdir -p "$(dirname "$out")"
nits=${NITS:-600}
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=1920x1080:rate=60" -t 30 \
  -vf "zscale=transferin=bt709:primariesin=bt709:matrixin=bt709:rangein=limited:transfer=smpte2084:primaries=bt2020:matrix=2020_ncl:range=limited:npl=${nits},format=yuv420p10le" \
  -c:v libx265 -preset fast -crf 18 \
  -x265-params "log-level=error:hdr10=1:repeat-headers=1:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,50):max-cll=${nits},${nits}" \
  -color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc "$out"
echo "$out"
