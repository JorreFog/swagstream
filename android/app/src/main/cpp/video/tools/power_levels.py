#!/usr/bin/env python3
"""Display-power proxy analysis (Odin: USB input is pinned at its input limit, so the battery charging current
drops 1:1 with extra display load). Input: the on-device sampler file (uptime, DBV, battery uA, 0) and the
logcat sync file (monotonic times of the sampler start 'psamp u=<uptime>' and the test app's 'feeding').
Prints, for each non-black segment, the extra load (mA) over the mean of its neighbouring black segments.
Usage: power_levels.py <samples> <sync> <segment_s> <code,code,...> (the clip's per-segment luma codes)"""
import re, statistics as st, sys

def main():
    samples, sync, seg = sys.argv[1], sys.argv[2], float(sys.argv[3])
    levels = [int(x) for x in sys.argv[4].split(',')]
    s = open(sync).read()
    mono_ps = float(re.search(r'([\d.]+) .*psamp', s).group(1))
    up_ps = float(re.search(r'u=([\d.]+)', s).group(1))
    mono_feed = float(re.search(r'([\d.]+) .*feeding', s).group(1))
    t0 = up_ps + (mono_feed - mono_ps) + 0.07  # first frame on screen ~50 ms start delay + ~17 ms pipeline
    rows = [l.split() for l in open(samples) if len(l.split()) == 4]
    means = []
    for k in range(len(levels)):
        xs = [int(r[2]) / 1000 for r in rows if t0 + seg * k + 0.6 <= float(r[0]) < t0 + seg * (k + 1) - 0.1]
        means.append((st.mean(xs), st.pstdev(xs) / max(1, len(xs)) ** .5) if xs else (float('nan'), 0))
    dbv = st.mode([r[1] for r in rows])
    out = []
    for k, v in enumerate(levels):
        if v <= 64: continue
        nb = [means[j][0] for j in (k - 1, k + 1) if 0 <= j < len(levels) and levels[j] <= 64]
        out.append((v, st.mean(nb) - means[k][0], 2 * means[k][1]))
    print(f"dbv {dbv}")
    for v, d, e in out: print(f"Y{v} +{d:.0f} mA (+-{e:.0f})")

main()
