#!/usr/bin/env python3
"""Q1 check for KMS capture: decode a captured stream of the counter video (32 cells of 32x32 px at the top
AND bottom row encode the source frame number, LSB first) and report torn frames (top != bottom counter),
duplicates and skips between consecutive captured frames.
Usage: counter_check.py CAPTURED_STREAM [width height [x0 y0 scale]]
  x0 y0 scale: where the clip's top-left lands in the capture and its scale (windowed playback)."""
import subprocess, sys
path = sys.argv[1]
w = int(sys.argv[2]) if len(sys.argv) > 2 else 1920
h = int(sys.argv[3]) if len(sys.argv) > 3 else 1080
x0 = float(sys.argv[4]) if len(sys.argv) > 4 else 0.0
y0 = float(sys.argv[5]) if len(sys.argv) > 5 else 0.0
sc = float(sys.argv[6]) if len(sys.argv) > 6 else 1.0
p = subprocess.Popen(["ffmpeg", "-v", "error", "-i", path, "-f", "rawvideo", "-pix_fmt", "gray", "-"], stdout=subprocess.PIPE)
def read_counter(frame, ysrc):
    v = 0
    y = int(y0 + ysrc * sc)
    for bit in range(32):
        x = int(x0 + (bit * 32 + 16) * sc)
        if frame[y * w + x] > 128: v |= 1 << bit
    return v
tops, torn = [], 0
while True:
    f = p.stdout.read(w * h)
    if len(f) < w * h: break
    t, b = read_counter(f, 16), read_counter(f, 1080 - 16)
    if t != b: torn += 1
    tops.append(t)
d = [b - a for a, b in zip(tops, tops[1:])]
from collections import Counter
c = Counter(d)
print(f"frames={len(tops)} torn(top!=bottom)={torn} step histogram={dict(sorted(c.items()))}")
print("first counters:", tops[:12])
