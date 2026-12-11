#!/usr/bin/env python3
"""Put a frames CSV on the display's refresh grid (<out>_vsync.txt from the test app's vsync=1).
SC mode: scan-out start = last vsync <= present fence. FB mode (present_ns = GPU-done, pixels in the scanned
buffer): scan-out start = first vsync >= GPU-done (conservative: ignores partial pickup mid-refresh).
Usage: vsync_photon.py <csv> <vsync.txt> sc|fb [--skip 240]"""
import bisect, csv, sys

def pct(v, p):
    v = sorted(v); return v[min(len(v) - 1, int(p * len(v)))] if v else float('nan')

def main():
    path, vpath, mode = sys.argv[1], sys.argv[2], sys.argv[3]
    skip = int(sys.argv[sys.argv.index('--skip') + 1]) if '--skip' in sys.argv else 240
    off = float(sys.argv[sys.argv.index('--hw-offset-ms') + 1]) if '--hw-offset-ms' in sys.argv else 7.38
    vs = sorted(int(x) + int(off * 1e6) for x in open(vpath) if x.strip())
    rows = list(csv.DictReader(open(path)))[skip:]
    out, gaps, last_v = [], 0, None
    for r in rows:
        p, q = int(r['present_ns']), int(r['rx_last_ns']) or int(r['q_last_ns'])
        if p <= 0 or q <= 0: continue
        if mode == 'sc':
            if r['shown'] != '1': continue
            out.append((p - q) / 1e6)
            continue
        k = bisect.bisect_left(vs, p)
        if k >= len(vs) or k == last_v: continue  # superseded in the same refresh
        last_v = k
        out.append((vs[k] - q) / 1e6)
    per = (vs[-1] - vs[0]) / (len(vs) - 1) / 1e6 if len(vs) > 1 else 0
    print(f"vsyncs {len(vs)} period {per:.3f} ms  frames on screen {len(out)} of {len(rows)}")
    print(f"queued -> scan-out start (ms)  p50 {pct(out,.5):.2f}  p95 {pct(out,.95):.2f}  p99 {pct(out,.99):.2f}")

main()
