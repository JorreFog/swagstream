#!/usr/bin/env python3
"""Merge the per-stripe CSVs of a stripes=N test-app run by frame_id.
Usage: stripes_summary.py <prefix> N [--skip 240]   (reads <prefix>_s0.csv .. <prefix>_s{N-1}.csv)
A frame is complete when ALL stripes have decoded / been presented; it is 'torn' when its stripes were latched
by SurfaceFlinger in different refreshes (or some stripe was dropped)."""
import csv, sys

def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p * len(v)))] if v else float('nan')

def fmt(name, v):
    return f"{name:30s} p50 {pct(v,.5):6.2f}  p95 {pct(v,.95):6.2f}  p99 {pct(v,.99):6.2f}  max {max(v) if v else 0:6.2f}  n={len(v)}"

def main():
    prefix, n = sys.argv[1], int(sys.argv[2])
    skip = int(sys.argv[sys.argv.index('--skip') + 1]) if '--skip' in sys.argv else 240
    per = []
    for k in range(n):
        rows = {int(r['frame_id']): {c: int(x) for c, x in r.items()} for r in csv.DictReader(open(f"{prefix}_s{k}.csv"))}
        per.append(rows)
    ids = sorted(set.intersection(*(set(p) for p in per)))[skip:]
    dec_max, dec_spread, tot, torn, complete = [], [], [], 0, 0
    for i in ids:
        rs = [p[i] for p in per]
        q = min(r['q_last_ns'] for r in rs)
        if all(r['decoded_ns'] > 0 for r in rs):
            d = [(r['decoded_ns'] - r['q_last_ns']) / 1e6 for r in rs]
            dec_max.append((max(r['decoded_ns'] for r in rs) - q) / 1e6)
            dec_spread.append(max(d) - min(d))
        latches = {r['latch_ns'] for r in rs}
        if all(r['latch_ns'] > 0 and r['present_ns'] > 0 for r in rs):
            complete += 1
            if len(latches) > 1:
                torn += 1
            else:
                tot.append((max(r['present_ns'] for r in rs) - q) / 1e6)
        else:
            torn += 1
    print(f"frames {len(ids)}  all stripes latched together {len(tot)}  torn/partly-dropped {torn}")
    print(fmt("queued -> last stripe decoded", dec_max))
    print(fmt("stripe decode spread (ms)", dec_spread))
    print(fmt("queued -> present (whole)", tot))

main()
