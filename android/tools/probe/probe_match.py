#!/usr/bin/env python3
"""swag-probe CSV -> marker transitions, optionally matched to inject times.

  probe_match.py probe.csv [--harness harness.csv --frames frames.csv]   calibration vs swagstream's own harness
  probe_match.py probe.csv --inject inject.csv [--col t_in_ns]            black-box: inject time -> first frame showing it
  probe_match.py probe.csv --transitions out.csv                          just write the transitions

All times CLOCK_MONOTONIC on the Odin. A transition is the first probe frame whose region luma crosses the midpoint
between the 5th and 95th percentile (both directions; 'rise' = marker on for a white marker).
"""
import argparse, bisect, csv, statistics, sys


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(p / 100 * len(v)))] if v else float('nan')


def load_probe(path):
    rows = [r for r in csv.reader(l for l in open(path) if not l.startswith('#'))]
    rows = rows[1:]
    ts = [int(r[0]) for r in rows]; rx = [int(r[1]) for r in rows]; lu = [float(r[2]) for r in rows]
    return ts, rx, lu


def transitions(ts, lu):
    lo, hi = pct(lu, 5), pct(lu, 95)
    mid = (lo + hi) / 2
    out = []
    st = lu[0] > mid
    for i in range(1, len(ts)):
        s = lu[i] > mid
        if s != st:
            out.append((ts[i], 'rise' if s else 'fall', i))
            st = s
    return out, lo, hi


def stats(name, v):
    if not v:
        print(f"  {name:38s} n=0"); return
    print(f"  {name:38s} n={len(v):4d} p50 {pct(v,50):7.2f} p5 {pct(v,5):7.2f} p95 {pct(v,95):7.2f} "
          f"min {min(v):7.2f} max {max(v):7.2f} sd {statistics.pstdev(v):5.2f}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('probe')
    ap.add_argument('--harness'); ap.add_argument('--frames')
    ap.add_argument('--inject'); ap.add_argument('--col', default='t_in_ns')
    ap.add_argument('--transitions')
    ap.add_argument('--window-ms', type=float, default=500)
    a = ap.parse_args()
    ts, rx, lu = load_probe(a.probe)
    tr, lo, hi = transitions(ts, lu)
    gaps = [(ts[i] - ts[i - 1]) / 1e6 for i in range(1, len(ts))]
    print(f"probe: {len(ts)} frames over {(ts[-1]-ts[0])/1e9:.1f} s, luma lo {lo:.1f} hi {hi:.1f}, {len(tr)} transitions")
    stats("frame interval ms", gaps)
    stats("probe delivery (rx - ts) ms", [(r - t) / 1e6 for t, r in zip(ts, rx)])
    if a.transitions:
        with open(a.transitions, 'w') as f:
            f.write('ts_ns,kind\n')
            for t, k, _ in tr: f.write(f'{t},{k}\n')
    tt = [t for t, _, _ in tr]

    def first_after(t_ns):
        j = bisect.bisect_right(tt, t_ns)
        if j < len(tt) and tt[j] - t_ns <= a.window_ms * 1e6:
            return tt[j]
        return None

    if a.harness:
        H = list(csv.DictReader(open(a.harness)))
        F = {}
        if a.frames:
            for r in csv.DictReader(open(a.frames)):
                F[int(r['frame_id'])] = r
        d_pres, d_latch, probe_lat, own_lat, miss = [], [], [], [], 0
        for h in H:
            ti = int(h['t_inject_us']) * 1000
            tp = int(h['t_present_us']) * 1000 if h['t_present_us'] not in ('', '0', '-1') else None
            t = first_after(ti)
            if t is None or tp is None:
                miss += 1; continue
            d_pres.append((t - tp) / 1e6)
            probe_lat.append((t - ti) / 1e6); own_lat.append((tp - ti) / 1e6)
            fr = F.get(int(h['frame_id']))
            if fr and int(fr['latch_ns']) > 0:
                d_latch.append((t - int(fr['latch_ns'])) / 1e6)
        print(f"calibration vs swagstream harness: {len(H)} samples, {miss} unmatched")
        stats("inject->probe ms", probe_lat)
        stats("inject->present (harness, SF present) ms", own_lat)
        stats("probe - SF present ms (offset)", d_pres)
        stats("probe - latch ms", d_latch)
    if a.inject:
        I = list(csv.DictReader(open(a.inject)))
        lat, miss = [], 0
        for r in I:
            v = float(r[a.col]); ti = int(v if a.col.endswith('_ns') else v * 1000)
            t = first_after(ti)
            if t is None: miss += 1
            else: lat.append((t - ti) / 1e6)
        print(f"inject -> first probe frame showing the change: {len(I)} injects, {miss} missed (> {a.window_ms:.0f} ms)")
        stats("inject->probe ms", lat)


if __name__ == '__main__':
    sys.exit(main())
