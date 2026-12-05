#!/usr/bin/env python3
"""What a window resized every frame costs the other windows: the core's
main thread imports a wl_shm buffer it has never seen at every frame of
the resizing one.

    resize_test.py BUILD [SIZE] [SECONDS]

On the host (the GPU's Vulkan driver; not in the container), BUILD's
mutter headless with one virtual monitor of SIZE (3840x2160): shm-resize
(BUILD/shm-resize, build-cadence.sh) resizes its window between a third of
SIZE and back in 10 frames each way, a new buffer every frame (the sizes
come back: an image of the surface kept from an earlier size is picked
again), and rt-cadence (BUILD/rt-cadence),
started after it so that its window is on top (a window covered whole is
not drawn and gets no frames), draws a frame per refresh for SECONDS (10).
Per arm
(RESIZE_ARMS, default "copy stock": MUTTER_RT_SHM_COPY unset or 0), from
rt-cadence's presentations while shm-resize ran: refreshes missed, the
longest interval between two shown frames, and shm-resize's frames; the
core's main thread CPU. RESIZE_PERF=fp|lbr|dwarf: perf records the core's
main thread on the CPU (cycles) with call graphs of that kind
(perf-ARM.data; lbr gets through the GL driver's generated code, which has
no frame pointers).
Checks: each run happened; with the copier, it stayed on (no "shm copy
failed": a copy refused by the GPU loses the device) and no CRITICAL. The
rest is measured, not judged (stock misses refreshes too). Private runtime
dir and D-Bus session; everything started is stopped at the end.
"""
import atexit
import os
import shutil
import signal
import subprocess
import sys
import time

BUILD = os.path.abspath(sys.argv[1])
SIZE = sys.argv[2] if len(sys.argv) > 2 else '3840x2160'
SECONDS = float(sys.argv[3]) if len(sys.argv) > 3 else 10.0
W, H = (int(v) for v in SIZE.split('x'))
R = os.path.join(BUILD, 'resize-test')
PROCS = []
FAILED = []


def log(*a):
    print(*a, flush=True)


def spawn(argv, out, env, **kw):
    p = subprocess.Popen(argv, stdout=open(os.path.join(R, out), 'w'),
                         stderr=subprocess.STDOUT, env=env, **kw)
    PROCS.append(p)
    return p


def stop(p, sig=signal.SIGTERM):
    if p.poll() is None:
        p.send_signal(sig)
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()


def cleanup():
    for p in reversed(PROCS):
        stop(p)


atexit.register(cleanup)
for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    signal.signal(s, lambda *a: sys.exit(1))


def check(ok, what):
    log(('ok    ' if ok else 'FAIL  ') + what)
    if not ok:
        FAILED.append(what)


def wait_for(pred, secs, what):
    end = time.monotonic() + secs
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(0.05)
    log('timeout: ' + what)
    return False


def main_thread_cpu(pid):
    try:
        return int(open('/proc/%d/task/%d/schedstat' % (pid, pid)).read().split()[0]) / 1e9
    except (FileNotFoundError, ProcessLookupError):
        return 0.0


def presentations(path):
    """rt-cadence's presentations: [(presented_ns, refresh_ns, msc)]."""
    out = []
    for line in open(path, errors='replace'):
        p = line.split()
        if p and p[0] == 'P':
            out.append((int(p[2]), int(p[3]), int(p[4])))
    return sorted(out)


def run(name, copier):
    d = os.path.join(R, name)
    os.makedirs(os.path.join(d, 'run'), mode=0o700)
    env = dict(os.environ, XDG_RUNTIME_DIR=os.path.join(d, 'run'),
               GSETTINGS_SCHEMA_DIR=os.path.join(BUILD, 'schemas'))
    for k in ('DISPLAY', 'WAYLAND_DISPLAY', 'MUTTER_RT_SHM_COPY'):
        env.pop(k, None)
    if not copier:
        env['MUTTER_RT_SHM_COPY'] = '0'
    bus = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--print-address=1'],
                           stdout=subprocess.PIPE, text=True, env=env)
    PROCS.append(bus)
    env['DBUS_SESSION_BUS_ADDRESS'] = bus.stdout.readline().strip()
    core = spawn([os.path.join(BUILD, 'src/mutter'),
                  '--mutter-plugin=' + os.path.join(BUILD, 'src/compositor/plugins/libdefault.so'),
                  '--headless', '--wayland', '--no-x11', '--wayland-display=resize',
                  '--virtual-monitor', SIZE], name + '/core.log', env)
    if not wait_for(lambda: os.path.exists(os.path.join(d, 'run', 'resize')), 20, 'core'):
        FAILED.append(name)
        return
    cenv = dict(env, WAYLAND_DISPLAY='resize', RT_CADENCE_TITLE='cadence')
    resize = spawn([os.path.join(BUILD, 'shm-resize'), str(SECONDS + 6), '10', str(W), str(H)],
                   name + '/resize.out', cenv)
    time.sleep(1)
    cadence_log = os.path.join(d, 'cadence.log')
    cadence = spawn([os.path.join(BUILD, 'rt-cadence'), str(int(SECONDS + 2)), cadence_log],
                    name + '/cadence.out', cenv)
    time.sleep(2)
    perf = None
    if os.environ.get('RESIZE_PERF'):
        perf = spawn(['perf', 'record', '-q', '--call-graph', os.environ['RESIZE_PERF'],
                      '-F', '999', '-e', 'cycles',
                      '-t', str(core.pid), '-o', os.path.join(d, 'perf-%s.data' % name)],
                     name + '/perf.out', env)
        time.sleep(1)
    cpu0 = main_thread_cpu(core.pid)
    t0 = time.monotonic_ns()
    time.sleep(SECONDS - 2)
    t1 = time.monotonic_ns()
    cpu = main_thread_cpu(core.pid) - cpu0
    if perf:
        stop(perf, signal.SIGINT)
    ok = wait_for(lambda: resize.poll() is not None, 30, 'shm-resize')
    cadence.wait(30)
    out = open(os.path.join(d, 'resize.out')).read().split()
    frames = int(out[1]) if ok and len(out) == 2 and out[0] == 'done' else None
    shown = [p for p in presentations(cadence_log) if t0 <= p[0] <= t1]
    if frames is None or len(shown) < 2:
        log('%s: no run (shm-resize %s, %d presentations)' % (name, out, len(shown)))
        FAILED.append(name)
        return
    missed = sum(b[2] - a[2] - 1 for a, b in zip(shown, shown[1:]) if b[2] - a[2] > 1)
    longest = max(b[0] - a[0] for a, b in zip(shown, shown[1:])) / 1e6
    refresh = shown[0][1] / 1e6
    gaps = sorted(((b[0] - a[0]) / 1e6 for a, b in zip(shown, shown[1:])), reverse=True)[:8]
    log('%s: %d frames shown over %.1f s, %d refreshes missed by the other window, longest interval %.1f ms '
        '(longest: %s); shm-resize %d frames; main thread %.2f s CPU' %
        (name, len(shown), (t1 - t0) / 1e9, missed, longest,
         ' '.join('%.0f' % g for g in gaps), frames, cpu))
    log('  %s' % open(os.path.join(d, 'cadence.out')).read().strip().splitlines()[-1:])
    log('%s: refresh %.2f ms' % (name, refresh))
    text = open(os.path.join(d, 'core.log'), errors='replace').read()
    check('CRITICAL' not in text, '%s: no CRITICAL in the core\'s log' % name)
    if copier:
        check('mutter-rt: shm copy on ' in text and 'shm copy failed' not in text,
              '%s: the copier stayed on through the resizes (%s)' %
              (name, [l for l in text.splitlines() if 'shm copy' in l][-1:]))
    stop(resize)
    stop(core)


shutil.rmtree(R, ignore_errors=True)
os.makedirs(R)
for arm in os.environ.get('RESIZE_ARMS', 'copy stock').split():
    run(arm, arm != 'stock')
log('all passed' if not FAILED else 'failed: %s (logs: %s)' % (FAILED, R))
sys.exit(1 if FAILED else 0)
