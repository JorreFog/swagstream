#!/usr/bin/env python3
"""Power-proxy analysis without a sync log (full streaming chain): the content is a repeating sequence of flat
segments (seg_s each, codes given); fold the samples on the sequence period, search the phase that maximises the
contrast, and print each segment's extra load over black (mA). Samples = psamp.sh output (uptime, dbv, uA, 0).
Usage: power_fold.py <samples> <seg_s> <code,code,...one period...> [--skip-s 3]"""
import statistics as st, sys

def main():
    path, seg = sys.argv[1], float(sys.argv[2])
    codes = [int(x) for x in sys.argv[3].split(',')]
    skip = float(sys.argv[sys.argv.index('--skip-s') + 1]) if '--skip-s' in sys.argv else 3.0
    rows = [(float(r[0]), int(r[2]) / 1000) for r in (l.split() for l in open(path)) if len(r) == 4]
    t0 = rows[0][0] + skip
    rows = [r for r in rows if r[0] >= t0]
    period = seg * len(codes)
    best = None
    for k in range(int(period / 0.05)):
        ph = k * 0.05
        bins = [[] for _ in codes]
        for t, c in rows:
            x = (t - t0 + ph) % period
            i = int(x // seg)
            if 0.35 * seg <= x - i * seg <= 0.95 * seg:  # skip transitions
                bins[i].append(c)
        if any(not b for b in bins): continue
        m = [st.mean(b) for b in bins]
        blk = st.mean(m[i] for i, c in enumerate(codes) if c <= 64)
        score = sum(blk - m[i] for i, c in enumerate(codes) if c > 64)
        if best is None or score > best[0]:
            best = (score, ph, m, blk, bins)
    _, ph, m, blk, bins = best
    print(f"phase {ph:.2f} s, period {period:.1f} s, {len(rows)} samples, dbv {st.mode([l.split()[1] for l in open(path) if len(l.split())==4])}")
    for i, c in enumerate(codes):
        if c > 64:
            sem = st.pstdev(bins[i]) / len(bins[i]) ** .5
            print(f"code {c}: +{blk - m[i]:.0f} mA (sem {sem:.0f}, n {len(bins[i])})")

main()
