#!/usr/bin/env bash
# Recreate the test-app clips (1920x1080, 120 fps, Main10). NVENC clips need an NVIDIA GPU; x265 ones are CPU.
# Usage: make_test_clips.sh <outdir>; push to /sdcard/Android/data/dev.swagstream.videotest/files/
set -euo pipefail
out="${1:?outdir}"; mkdir -p "$out"; cd "$out"
src="testsrc2=s=1920x1080:r=120:d=4"
nv=(-preset p1 -tune ull -rc cbr -bf 0 -g 100000 -color_primaries bt709 -color_trc bt709 -colorspace bt709 -color_range tv -an)
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -vf "noise=alls=10:allf=t+u,format=p010le" -c:v hevc_nvenc -profile:v main10 -b:v 60M -maxrate 60M -bufsize 500k "${nv[@]}" clip_hevc.mp4
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -vf "noise=alls=10:allf=t+u,format=p010le" -c:v av1_nvenc -b:v 60M -maxrate 60M -bufsize 500k "${nv[@]}" clip_av1.mp4
for b in 100 150; do
  ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc2=s=1920x1080:r=120:d=3" -vf "noise=alls=14:allf=t+u,format=p010le" -c:v hevc_nvenc -profile:v main10 -b:v ${b}M -maxrate ${b}M -bufsize $((b*1000/120))k "${nv[@]}" clip_hevc$b.mp4
done
# marker: white 128x128 square top-right on frames (n % 48) < 24
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -vf "noise=alls=10:allf=t+u,drawbox=x=iw-128:y=0:w=128:h=128:color=black:t=fill,drawbox=x=iw-128:y=0:w=128:h=128:color=white:t=fill:enable='lt(mod(n\,48)\,24)',format=p010le" -c:v hevc_nvenc -profile:v main10 -b:v 60M -maxrate 60M -bufsize 500k "${nv[@]}" clip_marker.mp4
# 4 slices per frame (x265)
x=(-c:v libx265 -preset ultrafast -tune zerolatency -profile:v main10 -an)
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -vf "noise=alls=10:allf=t+u,format=yuv420p10le" "${x[@]}" -b:v 60M -x265-params "slices=4:bframes=0:keyint=100000:vbv-maxrate=60000:vbv-bufsize=500:log-level=error" clip_slices.mp4
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src" -vf "format=yuv420p10le" "${x[@]}" -b:v 30M -x265-params "slices=4:bframes=0:keyint=100000:vbv-maxrate=30000:vbv-bufsize=250:log-level=error" clip_slices_clean.mp4
# HDR10 / SDR patch clips: 256x256 flat patches centred at x=192+320i, y=192 with known 10-bit luma codes,
# Cb=Cr=512, moving testsrc2 below. HDR codes = PQ limited for 0.5/100/203/420/1000 nits.
patch() { echo "if(between(Y\,64\,319)*between(mod(X\,320)\,64\,319)\,$1*eq(floor(X/320)\,0)+$2*eq(floor(X/320)\,1)+$3*eq(floor(X/320)\,2)+$4*eq(floor(X/320)\,3)+$5*eq(floor(X/320)\,4)+64*eq(floor(X/320)\,5)\,64)"; }
mk() { # out lum x265-colour-params
  ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$src,format=yuv420p10le" \
    -f lavfi -i "color=c=black:s=1920x384:r=120:d=4,format=yuv420p10le,geq=lum='$2':cb=512:cr=512" \
    -filter_complex "[0][1]overlay=0:0:format=yuv420p10,format=yuv420p10le" "${x[@]}" -b:v 40M \
    -x265-params "bframes=0:keyint=100000:vbv-maxrate=40000:vbv-bufsize=333:repeat-headers=1:range=limited:$3:log-level=error" "$1"
}
mk clip_hdr.mp4 "$(patch 167 509 573 640 723)" "hdr10=1:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:master-display=G(8500,39850)B(6550,2300)R(35400,14600)WP(15635,16450)L(4200000,50):max-cll=1000,400"
mk clip_sdrp.mp4 "$(patch 100 300 502 700 940)" "colorprim=bt709:transfer=bt709:colormatrix=bt709"
ls -la
