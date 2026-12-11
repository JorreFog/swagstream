#!/usr/bin/env python3
"""Reference-selection check: decode the full and the lossy elementary streams written by
`swag-capbench --out FULL --lossy-out LOSSY --loss FIRST:COUNT[:EVERY]` and verify that
(1) the lossy stream decodes without decoder errors and
(2) every frame the client would have received is bit-identical to the same frame decoded from the full stream.
(2) only holds if no received frame ever predicted from a lost one. Exit 0 = pass.
Usage: loss_check.py FULL LOSSY FIRST:COUNT[:EVERY] TOTAL_FRAMES"""
import subprocess, sys

def hashes(path):
    p = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "framemd5", "-"], capture_output=True, text=True)
    h = [l.split(",")[-1].strip() for l in p.stdout.splitlines() if l and not l.startswith("#")]
    return h, p.stderr.strip()

full, lossy, spec, total = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
parts = [int(x) for x in spec.split(":")] + [0, 0]
first, count, every = parts[0], parts[1] or 1, parts[2]
def lost(i):
    if i < first: return False
    return (i - first) % every < count if every else i < first + count
fh, ferr = hashes(full)
lh, lerr = hashes(lossy)
kept = [fh[i - 1] for i in range(1, len(fh) + 1) if not lost(i)]
mism = sum(a != b for a, b in zip(kept, lh))
nlost = sum(lost(i) for i in range(1, len(fh) + 1))
ok = not lerr and mism == 0 and len(kept) == len(lh)
print(f"full={len(fh)} lossy={len(lh)} lost={nlost} mismatched={mism} decoder_errors={'yes: ' + lerr[:200] if lerr else 'none'} -> {'PASS' if ok else 'FAIL'}")
sys.exit(0 if ok else 1)
