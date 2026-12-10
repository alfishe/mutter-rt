#!/usr/bin/env python3
"""Who was late for each missed refresh of an rt-cadence log.

    cadence_misses.py CADENCE_LOG

For frames a, b presented with an MSC step > 1, b's frame callback and
commit (C line) against a's presentation (P line):
  cb late       the callback reached the client after most of a refresh
                (the compositor dispatched it late, or the client woke late)
  commit late   the client committed after most of a refresh
  present late  the client committed in time, the compositor showed the
                frame a refresh or more later (the compositor's miss)
One line per miss, then the totals.
"""
import sys

C, P = {}, []
for line in open(sys.argv[1]):
    p = line.split()
    if p and p[0] == 'C':
        C[int(p[1])] = (int(p[2]), int(p[3]))
    elif p and p[0] == 'P':
        # P n presented refresh msc flags arrived
        P.append((int(p[4]), int(p[1]), int(p[2]), int(p[3])))
P.sort()
tot = {'cb late': 0, 'commit late': 0, 'present late': 0}
t0 = min((c for c, _ in C.values()), default=0)
for (ma, na, ta, ra), (mb, nb, tb, rb) in zip(P, P[1:]):
    gap = mb - ma - 1
    if gap <= 0 or nb not in C:
        continue
    commit, cb = C[nb]
    if cb - ta > ra * 0.8:
        k = 'cb late'
    elif commit - ta > ra * 0.9:
        k = 'commit late'
    else:
        k = 'present late'
    tot[k] += gap
    print('%.1f ms in: msc %d->%d (+%d), callback %.0f us after a, commit %.0f us '
          'after it, b %.0f us after the commit: %s'
          % ((ta - t0) / 1e6, ma, mb, gap, (cb - ta) / 1e3, (commit - cb) / 1e3,
             (tb - commit) / 1e3, k))
print('missed', sum(tot.values()), tot)
