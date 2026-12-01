# Report of step1.sh: missed refreshes and latency of the application per
# phase of the UI process, and the UI frames shown in each phase.
import sys
R = sys.argv[1]
ev = dict(l.split() for l in open(R + '/events'))
ev = {k: int(v) for k, v in ev.items()}
P, C = {}, {}
for l in open(R + '/cadence.log'):
    p = l.split()
    if p[0] == 'C':
        C[int(p[1])] = int(p[2])
    elif p[0] == 'P':
        P[int(p[1])] = (int(p[2]), int(p[4]), int(p[3]))
U = [int(l.split()[2]) for l in open(R + '/bridge.log')]
phases = [('UI running', ev['start'], ev['stop']), ('UI stopped', ev['stop'], ev['cont']),
          ('UI continued', ev['cont'], ev['kill']), ('UI killed', ev['kill'], 1 << 62)]
print(f"{'phase':13s} {'presents':>8s} {'missed':>6s} {'lat p50':>7s} {'lat max':>7s} {'UI frames':>9s} {'UI gap max':>10s}")
for name, a, b in phases:
    fr = sorted((P[n][0], P[n][1], P[n][0] - C[n]) for n in P if n in C and a <= C[n] < b)
    missed = sum(max(0, m2 - m1 - 1) for (_, m1, _), (_, m2, _) in zip(fr, fr[1:]))
    lat = sorted(x[2] for x in fr)
    u = [x for x in U if a <= x < b]
    ug = max([y - x for x, y in zip(u, u[1:])] or [0])
    if lat:
        print(f"{name:13s} {len(fr):8d} {missed:6d} {lat[len(lat)//2]/1e6:7.2f} {lat[-1]/1e6:7.2f} {len(u):9d} {ug/1e6:9.0f}ms")
