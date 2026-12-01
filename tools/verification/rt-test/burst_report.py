#!/usr/bin/env python3
"""Missed refreshes against another GPU client's bursts.

  burst_report.py CADENCE_LOG BURST_LOG

A miss is a gap of more than one refresh between two presents; it is
"during a burst" when a burst (start..end of its GPU work) overlaps the
refresh that was missed, widened by one refresh before it (the frame for it
was dispatched then)."""
import sys

P = sorted((int(l.split()[2]), int(l.split()[3]), int(l.split()[4]))
           for l in open(sys.argv[1]) if l.startswith('P '))
B = [(int(l.split()[2]), int(l.split()[3]))
     for l in open(sys.argv[2]) if l.startswith('B ')]
misses = [(a, b) for a, b in zip(P, P[1:]) if b[2] - a[2] > 1]
hit = 0
for a, b in misses:
    lo, hi = a[0] - a[1], b[0]
    if any(s < hi and e > lo for s, e in B):
        hit += 1
dur = sorted((e - s) / 1e6 for s, e in B)
span = (P[-1][0] - P[0][0]) / 1e9
cover = sum(min(e, P[-1][0]) - max(s, P[0][0]) + 2 * P[0][1]
            for s, e in B if e > P[0][0] and s < P[-1][0]) / 1e9
print('bursts %d (GPU time p50 %.1f ms max %.1f ms), covering %.1f%% of the run'
      % (len(B), dur[len(dur) // 2] if dur else 0, dur[-1] if dur else 0,
         100 * cover / span))
print('miss events %d, refreshes lost %d; during a burst: %d events'
      % (len(misses), sum(b[2] - a[2] - 1 for a, b in misses), hit))
