#!/usr/bin/env python3
"""Summarise a swagvideo frames CSV (swv_dump_csv). Usage: frames_summary.py run.csv [--skip N]"""
import csv, gzip, sys

def pct(v, p):
    if not v:
        return float('nan')
    v = sorted(v)
    return v[min(len(v) - 1, int(p * (len(v) - 1) + 0.5))]

def fmt(name, v):
    if not v:
        return f"{name:28s} n=0"
    return (f"{name:28s} p50 {pct(v,.5):6.2f}  p95 {pct(v,.95):6.2f}  p99 {pct(v,.99):6.2f}  "
            f"min {min(v):6.2f}  max {max(v):6.2f}  n={len(v)}")

def main():
    path = sys.argv[1]
    skip = int(sys.argv[sys.argv.index('--skip') + 1]) if '--skip' in sys.argv else 24
    rows = list(csv.DictReader((gzip.open(path, "rt") if path.endswith(".gz") else open(path))))[skip:]
    g = lambda r, k: int(r[k])
    dec, pres, tot, rx, slack, codec_out = [], [], [], [], [], []
    shown = [r for r in rows if r['shown'] == '1']
    dropped = sum(1 for r in rows if g(r, 'latch_ns') < 0 and g(r, 'complete_ns') > 0)
    for r in rows:
        if g(r, 'q_last_ns') > 0 and g(r, 'decoded_ns') > 0:
            dec.append((g(r, 'decoded_ns') - g(r, 'q_last_ns')) / 1e6)
        if g(r, 'q_last_ns') > 0 and g(r, 'codec_out_ns') > 0:
            codec_out.append((g(r, 'codec_out_ns') - g(r, 'q_last_ns')) / 1e6)
        if g(r, 'latch_ns') > 0 and g(r, 'txn_ns') > 0:
            slack.append((g(r, 'latch_ns') - g(r, 'txn_ns')) / 1e6)
    for r in shown:
        start = g(r, 'rx_last_ns') or g(r, 'q_last_ns')
        pres.append((g(r, 'present_ns') - g(r, 'decoded_ns')) / 1e6)
        tot.append((g(r, 'present_ns') - start) / 1e6)
        if g(r, 'rx_first_ns') > 0:
            rx.append((g(r, 'present_ns') - g(r, 'rx_first_ns')) / 1e6)
    pts = sorted(g(r, 'present_ns') for r in shown)
    iv = [(b - a) / 1e6 for a, b in zip(pts, pts[1:])]
    period = 1000 / 120
    hist = {1: 0, 2: 0, 3: 0}
    for x in iv:
        k = min(3, max(1, round(x / period)))
        hist[k] += 1
    print(f"frames {len(rows)}  shown {len(shown)}  sf_dropped {dropped}")
    print(fmt("queued -> codec out (ms)", codec_out))
    print(fmt("queued -> decoded (ms)", dec))
    print(fmt("txn apply -> latch (ms)", slack))
    print(fmt("decoded -> present (ms)", pres))
    print(fmt("queued/rx_last -> present", tot))
    print(fmt("rx_first -> present (ms)", rx))
    if iv:
        print(f"present intervals: 1x {hist[1]}  2x {hist[2]}  3x+ {hist[3]}  ({100*hist[1]/len(iv):.1f}% one refresh)")

main()
