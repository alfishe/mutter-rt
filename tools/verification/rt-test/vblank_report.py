# Feedback delay (arrival at the client minus the presented time) of an
# rt-cadence log, and the delay of the frames just before each missed
# refresh:  vblank_report.py CADENCE_LOG
import sys
P = []
for l in open(sys.argv[1]):
    p = l.split()
    if p[0] == 'P' and len(p) > 6:
        P.append((int(p[2]), int(p[4]), int(p[6])))
P.sort()
d = sorted(a - t for t, _, a in P)
q = lambda x: d[int(x * (len(d) - 1))] / 1e3
print(f"feedback delay us: p50 {q(.5):.0f} p90 {q(.9):.0f} p99 {q(.99):.0f} max {q(1):.0f}  ({len(d)} presents)")
before = [(P[i - 1][2] - P[i - 1][0]) / 1e3 for i in range(1, len(P)) if P[i][1] - P[i - 1][1] > 1]
print("misses", len(before), "| delay of the present before each miss, us:", " ".join(f"{x:.0f}" for x in before[:20]))
