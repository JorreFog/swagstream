#!/usr/bin/env python3
"""Summarise one odin-run.sh result: summary.py <out-dir>/latency
harness.csv: inject -> marker detected / present fence; frames.csv: per-stage latencies (ms, p50/p95/p99)."""
import csv, statistics as st, sys

d = sys.argv[1]
q = lambda v, f: sorted(v)[min(len(v) - 1, int(f * len(v)))] if v else float('nan')
med = lambda v: st.median(v) if v else float('nan')
try:
    r = list(csv.DictReader(open(d + '/harness.csv')))
    det = [float(x['inject_to_detect_ms']) for x in r if float(x['inject_to_detect_ms']) > 0]
    pre = [float(x['inject_to_present_ms']) for x in r if float(x['inject_to_present_ms']) > 0]
    print(f"harness n={len(r)} detected={len(det)}")
    if det:
        print(f"  inject->detect  p50 {med(det):.2f} p95 {q(det, .95):.2f} max {max(det):.2f}")
        print(f"  inject->present p50 {med(pre):.2f} p95 {q(pre, .95):.2f} max {max(pre):.2f}")
except FileNotFoundError:
    print("no harness.csv")
try:
    f = list(csv.DictReader(open(d + '/frames.csv')))
except FileNotFoundError:
    sys.exit()
names = ['host+net (capture->last pkt rx)', 'rx last->decoded', 'decoded->latch', 'latch->present',
         'capture->present (glass)']
s = {k: [] for k in names}
drop = 0
for x in f:
    if x['shown'] != '1' or int(x['present_host_ns']) <= 0:
        drop += 1
        continue
    off = int(x['present_host_ns']) - int(x['present_ns'])   # client -> host clock
    cap = int(x['host_capture_ns'])
    s[names[0]].append((int(x['rx_last_ns']) + off - cap) / 1e6)
    s[names[1]].append((int(x['decoded_ns']) - int(x['rx_last_ns'])) / 1e6)
    if int(x['latch_ns']) > 0:
        s[names[2]].append((int(x['latch_ns']) - int(x['decoded_ns'])) / 1e6)
        s[names[3]].append((int(x['present_ns']) - int(x['latch_ns'])) / 1e6)
    s[names[4]].append((int(x['present_host_ns']) - cap) / 1e6)
print(f"frames {len(f)} shown {len(f) - drop} not shown {drop}")
for k, v in s.items():
    print(f"  {k:34s} p50 {med(v):6.2f} p95 {q(v, .95):6.2f} p99 {q(v, .99):6.2f}")
try:
    h = list(csv.DictReader(open(d + '/host_timing.csv')))
    hs = [(int(x['last_send']) - int(x['capture'])) / 1e3 for x in h]
    he = [(int(x['encode_end']) - int(x['capture'])) / 1e3 for x in h]
    print(f"  host capture->encode_end p50 {med(he):.2f} p95 {q(he, .95):.2f}; "
          f"capture->last_send p50 {med(hs):.2f} p95 {q(hs, .95):.2f} (n={len(h)})")
except (FileNotFoundError, KeyError) as e:
    print("host csv:", e)
