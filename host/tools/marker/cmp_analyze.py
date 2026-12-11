#!/usr/bin/env python3
"""Head-to-head analysis (docs/design/COMPARISON.md).

  cmp_analyze.py RUN_DIR [RUN_DIR ...] [--label NAME]

Each run dir holds inject.csv (swag-inject: press,value,t_in_ns), probe.csv (swag-probe: ts_ns,rx_ns,luma) and
optionally marker.csv (swag-marker). Press (value 1) is matched to the first probe frame after it whose region luma
crosses to "on", release (value 0) to "off"; both directions count as samples (white on black / black on white are
the same pipeline). A sample is missed when no matching transition comes within 500 ms.
Prints n, missed, p50 with a 95 % bootstrap CI, p90, p99, max, and the host-side marker evdev->present p50.
Several run dirs are pooled.
"""
import csv, os, random, statistics, sys


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p / 100 * len(v)))] if v else float('nan')


def load_probe(path):
    rows = [r for r in csv.reader(l for l in open(path) if not l.startswith('#'))][1:]
    return [int(r[0]) for r in rows], [float(r[2]) for r in rows]


def run(d):
    ts, lu = load_probe(os.path.join(d, 'probe.csv'))
    lo, hi = pct(lu, 2), pct(lu, 98)
    mid = (lo + hi) / 2
    on = [x > mid for x in lu]
    inj = list(csv.DictReader(open(os.path.join(d, 'inject.csv'))))
    lat, miss = [], 0
    j = 0
    for r in inj:
        t, want = int(r['t_in_ns']), r['value'] == '1'
        while j < len(ts) and ts[j] <= t:
            j += 1
        k = j
        # first frame at or after the inject (state could already be right only if the previous one was missed)
        while k < len(ts) and on[k] != want and ts[k] - t <= 500e6:
            k += 1
        # require an actual transition: the frame before k must show the other state
        if k < len(ts) and on[k] == want and ts[k] - t <= 500e6 and k > 0 and on[k - 1] != want:
            lat.append((ts[k] - t) / 1e6)
        else:
            miss += 1
    gaps = [(ts[i] - ts[i - 1]) / 1e6 for i in range(1, len(ts))]
    host = []
    mpath = os.path.join(d, 'marker.csv')
    if os.path.exists(mpath):
        host = [float(r['event_to_present_ms']) for r in csv.DictReader(open(mpath))]
    return lat, miss, len(inj), gaps, host, (lo, hi)


def boot_ci(v, it=4000, seed=1):
    rnd = random.Random(seed)
    m = [statistics.median(rnd.choices(v, k=len(v))) for _ in range(it)]
    return pct(m, 2.5), pct(m, 97.5)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    label = sys.argv[sys.argv.index('--label') + 1] if '--label' in sys.argv else ','.join(os.path.basename(a.rstrip('/')) for a in args)
    if '--label' in sys.argv:
        args.remove(label)
    L, M, N, G, H = [], 0, 0, [], []
    for d in args:
        lat, miss, n, gaps, host, lohi = run(d)
        L += lat; M += miss; N += n; G += gaps; H += host
        print(f"# {d}: {n} events, {len(lat)} matched, {miss} missed; probe {len(gaps)+1} frames, "
              f"interval p50 {pct(gaps,50):.2f} p99 {pct(gaps,99):.2f} ms; luma lo/hi {lohi[0]:.0f}/{lohi[1]:.0f}")
    if not L:
        print(f"{label}: no samples"); return 1
    lo, hi = boot_ci(L)
    print(f"{label}: n={len(L)} missed={M}/{N}  p50 {statistics.median(L):.2f} ms (95% CI {lo:.2f}-{hi:.2f})  "
          f"p90 {pct(L,90):.2f}  p99 {pct(L,99):.2f}  max {max(L):.2f}  mean {statistics.mean(L):.2f}"
          + (f"  | host marker evdev->present p50 {pct(H,50):.2f} p99 {pct(H,99):.2f} ms" if H else ""))
    return 0


if __name__ == '__main__':
    sys.exit(main())
