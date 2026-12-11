#!/usr/bin/env python3
"""Q1 check for KMS capture: decode a captured stream of the counter video (32 cells of 32x32 px at the top
AND bottom row encode the source frame number, LSB first) and report torn frames (top != bottom counter),
duplicates and skips between consecutive captured frames.
Usage: counter_check.py CAPTURED_STREAM [width height]"""
import subprocess, sys
path = sys.argv[1]
w = int(sys.argv[2]) if len(sys.argv) > 2 else 1920
h = int(sys.argv[3]) if len(sys.argv) > 3 else 1080
p = subprocess.Popen(["ffmpeg", "-v", "error", "-i", path, "-f", "rawvideo", "-pix_fmt", "gray", "-"], stdout=subprocess.PIPE)
def read_counter(frame, y):
    v = 0
    for bit in range(32):
        x = bit * 32 + 16
        if frame[y * w + x] > 128: v |= 1 << bit
    return v
tops, torn = [], 0
while True:
    f = p.stdout.read(w * h)
    if len(f) < w * h: break
    t, b = read_counter(f, 16), read_counter(f, h - 16)
    if t != b: torn += 1
    tops.append(t)
d = [b - a for a, b in zip(tops, tops[1:])]
from collections import Counter
c = Counter(d)
print(f"frames={len(tops)} torn(top!=bottom)={torn} step histogram={dict(sorted(c.items()))}")
print("first counters:", tops[:12])
