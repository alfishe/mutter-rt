#!/usr/bin/env python3
"""panel_trace.py OUT [RUN]: where each missed refresh of a panel_test.sh
run (TRACE=1) was lost, from the kernel's side.

RUN (default 0: the monitor's first mode, no mode change in it) picks
OUT/cad-RUN.log (rt-cadence, CLOCK_MONOTONIC ns); OUT/trace.txt is the
ftrace of the session in the same clock.

Every compositor commit (the atomic ioctl from its "KMS thread") is followed
to the i915 pipe update it caused and the vblank its flip completed on
(the DRM vblank event that reported it: rt-cadence's presentation time).
For a commit:
  lead      how long before the start of the vertical blank (its interrupt)
            the ioctl came; the pipe update must start before the vblank
            evasion window (scanline >= min) or it waits for the next frame
  late      it completed a refresh or more after the first one it could
            have made
For each refresh rt-cadence missed (MSC step > 1 between frames a and b),
the refresh lost (the one after a) and why:
  no commit           no compositor commit between a's vblank and the lost
                      one: the KMS thread's wakeup (from the sched events:
                      woken when, ran when) or the frame's render (the
                      compositor's last GPU request before the commit that
                      came) explains how late
  commit too late     a commit came for the lost refresh but after its
                      vblank, or its pipe update was in the evasion window
  flip late           in time, yet completed later (kernel side)
  frame without the client's commit
                      the compositor's frame for the refresh flipped in
                      time but did not have the client's new buffer (the
                      client committed after the compositor composed it)
Then the leads of all commits (percentiles), and the KMS thread's wakeup
latency (woken -> on a CPU).
"""
import bisect, os, re, sys

O = sys.argv[1]
RUN = int(sys.argv[2]) if len(sys.argv) > 2 else 0

LINE = re.compile(r'^\s*(.+?)-(\d+)\s+\[(\d+)\]\s+\S+\s+(\d+)\.(\d+): (\w+): (.*)$')


def ns(sec, frac):
    return int(sec) * 1000000000 + int(frac.ljust(9, '0')[:9])


ev = []
for line in open(os.path.join(O, 'trace.txt'), errors='replace'):
    m = LINE.match(line)
    if m:
        comm, tid, cpu, sec, frac, name, rest = m.groups()
        ev.append((ns(sec, frac), name, comm.strip(), int(tid), int(cpu), rest))
ev.sort(key=lambda e: e[0])
# the core's main thread (its pid): its GPU requests are the frames' renders
core = 0
try:
    for line in open(os.path.join(O, 'facts')):
        if line.startswith('core_pid '):
            core = int(line.split()[1])
except (OSError, ValueError):
    pass

# the panel's pipe: the one the compositor's commits update
flips = []          # (irq_ns, vblank time ns, seq) for crtc of the panel
pu = []             # (t, kind, frame, scanline, min, max) pipe A..
commits = []        # [t_ioctl, t_ret, tid]
wake, switch_in = [], []   # KMS thread wakeups (t, pid, comm of waker), switch-ins (t, pid)
gpu = []            # compositor main thread request adds: (t, ctx, seqno)
work, psr_in, psr_out = [], [], []
kwake, kswitch = [], []   # unbound kworkers: wakeups (t, pid, waker, cpu), switch-ins (t, pid, prev, cpu)   # optional kprobes: commit work starts, PSR idle waits
retire = {}
pipes = {}
for t, name, comm, tid, cpu, rest in ev:
    if name in ('intel_pipe_update_start', 'intel_pipe_update_vblank_evaded', 'intel_pipe_update_end'):
        m = re.search(r'pipe (\w), frame=(\d+), scanline=(\d+)(?:, min=(\d+), max=(\d+))?', rest)
        if m:
            pipes[m.group(1)] = pipes.get(m.group(1), 0) + 1
            pu.append((t, name.split('_')[-1], m.group(1), int(m.group(2)), int(m.group(3)),
                       int(m.group(4) or 0), int(m.group(5) or 0)))
    elif name == 'drm_vblank_event':
        m = re.search(r'crtc=(\d+), seq=(\d+), time=(\d+)', rest)
        if m:
            flips.append((t, int(m.group(3)), int(m.group(2)), int(m.group(1))))
    elif name == 'atomic' and comm.startswith('KMS thread'):
        commits.append([t, None, tid])
    elif name == 'atomic_ret' and comm.startswith('KMS thread'):
        for c in reversed(commits):
            if c[2] == tid and c[1] is None:
                c[1] = t
                break
    elif name == 'commit_work':
        work.append(t)
    elif name == 'psr_wait':
        psr_in.append(t)
    elif name == 'psr_wait_ret':
        psr_out.append(t)
    elif name == 'sched_wakeup':
        m = re.search(r'comm=(.+?) pid=(\d+)', rest)
        if m and m.group(1).startswith('kworker/u'):
            kwake.append((t, int(m.group(2)), comm, cpu))
        elif m:
            wake.append((t, int(m.group(2)), comm))
    elif name == 'sched_switch':
        m = re.search(r'prev_comm=(.+?) prev_pid=.*next_comm=(.+?) next_pid=(\d+)', rest)
        if m and m.group(2).startswith('KMS thread'):
            switch_in.append((t, int(m.group(3))))
        elif m and m.group(2).startswith('kworker/u'):
            kswitch.append((t, int(m.group(3)), m.group(1), cpu))
    elif name == 'i915_request_add' and (tid == core if core else comm in ('mutter', 'gnome-shell')):
        m = re.search(r'ctx=(\d+), seqno=(\d+)', rest)
        if m:
            gpu.append((t, int(m.group(1)), int(m.group(2))))
    elif name == 'i915_request_retire':
        m = re.search(r'ctx=(\d+), seqno=(\d+)', rest)
        if m:
            retire[(int(m.group(1)), int(m.group(2)))] = t

pipe = max(pipes, key=pipes.get) if pipes else 'A'
pu = [p for p in pu if p[2] == pipe]
crtcs = {}
for f in flips:
    crtcs[f[3]] = crtcs.get(f[3], 0) + 1
crtc = max(crtcs, key=crtcs.get) if crtcs else 0
flips = [f for f in flips if f[3] == crtc]

# rt-cadence's run
C, P = {}, []
for line in open(os.path.join(O, 'cad-%d.log' % RUN)):
    p = line.split()
    if p and p[0] == 'C':
        C[int(p[1])] = (int(p[2]), int(p[3]))
    elif p and p[0] == 'P':
        P.append((int(p[4]), int(p[1]), int(p[2]), int(p[3])))   # msc, n, presented, refresh
P.sort()
if not P:
    sys.exit('no presented frames in cad-%d.log' % RUN)
R = P[len(P) // 2][3]
t0, t1 = P[0][2] - R, P[-1][2] + R

# the vblank interrupt of a presented frame: its vblank event's (flip time ->
# irq time); between them a grid of R
flip_by_time = {f[1]: f for f in flips}
irq_times = sorted(f[0] for f in flips if t0 <= f[0] <= t1)
offs = sorted(f[1] - f[0] for f in flips if t0 <= f[0] <= t1)
OFF = offs[len(offs) // 2] if offs else 0      # vblank irq -> reported time


def irq_of(presented):
    f = flip_by_time.get(presented)
    return f[0] if f else presented - OFF


pu_t = [p[0] for p in pu]
flip_t = [f[0] for f in flips]


def follow(c):
    """the pipe update after commit c and the vblank its flip completed on"""
    i = bisect.bisect_left(pu_t, c[0])
    start = evaded = end = None
    while i < len(pu) and (end is None):
        if pu[i][1] == 'start' and start is None:
            start = pu[i]
        elif pu[i][1] == 'evaded' and start is not None and evaded is None:
            evaded = pu[i]
        elif pu[i][1] == 'end' and start is not None:
            end = pu[i]
        i += 1
    if end is None:
        return None
    j = bisect.bisect_right(flip_t, end[0])
    return start, evaded, end, (flips[j] if j < len(flips) else None)


run_commits = [c for c in commits if t0 <= c[0] <= t1]
info = []
for c in run_commits:
    f = follow(c)
    if not f or not f[3]:
        continue
    start, evaded, end, flip = f
    # the first vblank interrupt after the ioctl: on the grid of the flip
    nxt = flip[0]
    while nxt - R > c[0] + R * 0.02:
        nxt -= R
    late = round((flip[0] - nxt) / R)
    info.append(dict(t=c[0], ret=c[1], start=start, evaded=evaded, end=end, flip=flip,
                     lead=nxt - c[0], late=late))

wake_t = [w[0] for w in wake]
sw_t = [s[0] for s in switch_in]
gpu_t = [g[0] for g in gpu]


def kms_wake_before(t):
    """the KMS thread's last wakeup before t and when it got a CPU"""
    i = bisect.bisect_right(wake_t, t) - 1
    if i < 0:
        return None
    w = wake[i]
    j = bisect.bisect_left(sw_t, w[0])
    return w, (switch_in[j][0] if j < len(switch_in) and switch_in[j][0] <= t else None)


def stages(c_t, start_t):
    """ioctl -> commit work started -> PSR idle wait -> pipe update"""
    if not work:
        return ''
    i = bisect.bisect_left(work, c_t)
    if i >= len(work) or work[i] > start_t:
        return ''
    out = '; ioctl -> commit work %.3f ms' % ms(work[i] - c_t)
    # the kworker that ran it: its switch-in before the work, its wakeup before that
    ks = [k for k in kswitch if c_t <= k[0] <= work[i]]
    if ks:
        k = ks[-1]
        kw = [w for w in kwake if w[1] == k[1] and c_t - 1e6 <= w[0] <= k[0]]
        out += ' (kworker %s, on CPU %d %.3f ms after the ioctl, after %s' % (
            k[1], k[3], ms(k[0] - c_t), k[2])
        out += ', woken %.3f ms after the ioctl)' % ms(kw[-1][0] - c_t) if kw else ', no wakeup traced)'
    else:
        out += ' (kworker was running already)'

    j = bisect.bisect_left(psr_in, work[i])
    if j < len(psr_in) and psr_in[j] <= start_t:
        k = bisect.bisect_left(psr_out, psr_in[j])
        if k < len(psr_out) and psr_out[k] <= start_t:
            out += ', PSR idle wait %.3f ms' % ms(psr_out[k] - psr_in[j])
    return out


def wakes_around(t, before, after):
    i = bisect.bisect_left(wake_t, t - before)
    out = []
    while i < len(wake) and wake[i][0] <= t + after:
        out.append('%+.3f %s' % (ms(wake[i][0] - t), wake[i][2]))
        i += 1
    return ', '.join(out) or 'none'


def render_before(t):
    i = bisect.bisect_right(gpu_t, t) - 1
    if i < 0:
        return None
    g = gpu[i]
    return g[0], retire.get((g[1], g[2]))


ms = lambda v: v / 1e6
print('run %d: %d frames presented, refresh %.3f ms, pipe %s, crtc %d, %d compositor commits '
      'traced, vblank irq -> reported time %.3f ms' % (RUN, len(P), ms(R), pipe, crtc, len(info), ms(OFF)))

kinds = {}
info_t = [x['t'] for x in info]
print('\nmissed refreshes:')
for (ma, na, ta, ra), (mb, nb, tb, rb) in zip(P, P[1:]):
    gap = mb - ma - 1
    if gap <= 0:
        continue
    ia = irq_of(ta)
    lost = ia + R          # the lost refresh's vblank interrupt
    cc = C.get(nb)
    lo, hi = bisect.bisect_right(info_t, ia), bisect.bisect_right(info_t, lost + R)
    cand = info[lo:hi]
    first = cand[0] if cand else None
    if first is None or first['t'] > lost:
        kind = 'no commit'
        detail = 'next commit %s after the lost vblank; KMS thread wakeups (ms from it, by): %s' % (
            '%.3f ms' % ms(first['t'] - lost) if first else 'none',
            wakes_around(lost, R, first['t'] - lost + 1e5 if first else R))
        if first:
            w = kms_wake_before(first['t'])
            if w:
                (wt, wpid, wcomm), on = w
                detail += '; KMS thread woken %.3f ms %s it by %s, on a CPU %s' % (
                    abs(ms(wt - lost)), 'after' if wt > lost else 'before', wcomm,
                    ('%.3f ms later' % ms(on - wt)) if on else '?')
            r = render_before(first['t'])
            if r:
                detail += '; last render submitted %.3f ms %s it, done %s' % (
                    abs(ms(r[0] - lost)), 'after' if r[0] > lost else 'before',
                    ('%.3f ms %s it' % (abs(ms(r[1] - lost)), 'after' if r[1] > lost else 'before'))
                    if r[1] else '?')
    else:
        s = first['start']
        if first['late'] > 0 and s[4] >= s[5] > 0:
            kind = 'commit too late'
        elif first['late'] > 0:
            kind = 'flip late'
        else:
            # the refresh got a new compositor frame, without the client's
            kind = 'frame without the client\'s commit'
        detail = 'commit %.3f ms before the vblank, pipe update at scanline %d (evasion %d-%d)%s, ' \
                 'ioctl -> update %.3f ms, completed %d refresh(es) late' % (
                     ms(first['lead']), s[4], s[5], s[6],
                     ', waited to scanline %d' % first['evaded'][4]
                     if first['evaded'] and first['evaded'][4] != s[4] else '',
                     ms(s[0] - first['t']), first['late'])
        detail += stages(first['t'], s[0])
        r = render_before(first['t'])
        if r:
            detail += '; its render submitted %.3f ms before the ioctl, done %s' % (
                ms(first['t'] - r[0]), ('%.3f ms after the ioctl, %.3f ms before the update' % (
                    ms(r[1] - first['t']), ms(s[0] - r[1]))) if r[1] else '?')
        w = kms_wake_before(first['t'])
        if w:
            (wt, wpid, wcomm), on = w
            detail += '; KMS thread woken %.3f ms before the vblank, on a CPU %s' % (
                ms(lost - wt), ('%.3f ms later' % ms(on - wt)) if on else '?')
    kinds[kind] = kinds.get(kind, 0) + gap
    print('  %.3f s in, msc +%d: client committed %s; %s: %s' % (
        ms(ta - P[0][2]) / 1000, gap + 1,
        ('%.3f ms before the lost vblank' % ms(lost - cc[0])) if cc else '?', kind, detail))
print('missed %d %s' % (sum(kinds.values()), kinds))


def pct(v, q):
    return v[min(len(v) - 1, int(len(v) * q))] if v else 0


leads = sorted(x['lead'] for x in info)
print('\ncommit lead before the vblank interrupt, ms: min %.3f p1 %.3f p5 %.3f p50 %.3f p99 %.3f' % (
    ms(pct(leads, 0)), ms(pct(leads, 0.01)), ms(pct(leads, 0.05)), ms(pct(leads, 0.5)), ms(pct(leads, 0.99))))
scan = sorted(x['start'][4] for x in info)
mn = info[0]['start'][5] if info else 0
print('pipe update start scanline: p50 %d p99 %d max %d (evasion window from %d)' % (
    pct(scan, 0.5), pct(scan, 0.99), scan[-1] if scan else 0, mn))
upd = sorted(x['start'][0] - x['t'] for x in info)
print('ioctl -> pipe update, ms: p50 %.3f p99 %.3f max %.3f' % (
    ms(pct(upd, 0.5)), ms(pct(upd, 0.99)), ms(upd[-1] if upd else 0)))
if work:
    q = []
    for x in info:
        i = bisect.bisect_left(work, x['t'])
        if i < len(work) and work[i] <= x['start'][0]:
            q.append(work[i] - x['t'])
    q.sort()
    pw = sorted(o - i for i, o in zip(psr_in, psr_out) if 0 <= o - i < 50e6 and t0 <= i <= t1)
    print('ioctl -> commit work, ms: p50 %.3f p99 %.3f max %.3f; PSR idle waits %d, p50 %.3f max %.3f' % (
        ms(pct(q, 0.5)), ms(pct(q, 0.99)), ms(q[-1] if q else 0), len(pw),
        ms(pct(pw, 0.5)), ms(pw[-1] if pw else 0)))
lat = []
for w in wake:
    if not (t0 <= w[0] <= t1):
        continue
    j = bisect.bisect_left(sw_t, w[0])
    if j < len(switch_in) and switch_in[j][1] == w[1] and switch_in[j][0] - w[0] < 50e6:
        lat.append(switch_in[j][0] - w[0])
lat.sort()
print('KMS thread wakeup -> on a CPU, ms: p50 %.3f p99 %.3f max %.3f (%d wakeups)' % (
    ms(pct(lat, 0.5)), ms(pct(lat, 0.99)), ms(lat[-1] if lat else 0), len(lat)))
