#!/usr/bin/env python3
"""CPU of the split (the core and gnome-shell in the UI role) against stock
gnome-shell, same load (docs/rt-compositor.md, "What it must not cost").

    run.sh python3 cpu_compare.py stock TOOLS
    UI_LIBS_BUILD=BUILD run.sh --ui-libs python3 cpu_compare.py mono|split TOOLS BUILD

stock: the system gnome-shell on the system's mutter (headless, it draws as
fast as it can: no refresh grid, not comparable). mono: the system
gnome-shell on BUILD's libmutter, one process (BUILD's virtual vblank: one
frame per refresh), the reference. split: BUILD's mutter with the rt plugin
as the core, the system gnome-shell on BUILD's libmutter as its UI. TOOLS: the build with rt-cadence. Headless, one virtual monitor
at RATE (60) Hz. Phases, each measured on its own (CPU seconds of the
compositor processes: gnome-shell; the core and the UI, from
/proc/PID/task/*/schedstat):

  idle       no application, PHASE seconds
  app        one rt-cadence drawing every refresh
  overview   the same with the overview open

Prints one line per phase:  MODE PHASE cpu_s wall_s [core_s ui_s]
and rt-cadence's summary. Private runtime dir and D-Bus buses, own process
group, everything stopped at the end (also on errors and signals).
"""
import atexit
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time

MODE = sys.argv[1]
TOOLS = os.path.abspath(sys.argv[2])
BUILD = os.path.abspath(sys.argv[3]) if MODE != 'stock' else None
RATE = int(os.environ.get('RATE', '60'))
PHASE = float(os.environ.get('PHASE', '20'))
R = os.path.join(TOOLS, 'cpu-compare-' + MODE)
shutil.rmtree(R, ignore_errors=True)
os.makedirs(R)
RUN = os.path.join(R, 'run')
os.mkdir(RUN, 0o700)
PIDS = []
HZ = os.sysconf('SC_CLK_TCK')


def log(*a):
    print(*a, flush=True)


def spawn(argv, out, env):
    p = subprocess.Popen(argv, stdout=open(os.path.join(R, out), 'w'),
                         stderr=subprocess.STDOUT, env=env)
    PIDS.append(p)
    return p


def cleanup():
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    for p in PIDS:
        try:
            p.terminate()
        except ProcessLookupError:
            pass
    for p in PIDS:
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
    try:
        os.killpg(os.getpgid(0), signal.SIGTERM)
        time.sleep(0.5)
    except ProcessLookupError:
        pass


def on_signal(sig, frame):
    raise SystemExit(1)


if os.getpgid(0) != os.getpid():
    os.setpgid(0, 0)
for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    signal.signal(s, on_signal)
atexit.register(cleanup)


def cpu(pid):
    """CPU seconds of all threads of PID: schedstat's run time (ns, exact;
    utime/stime come in lumps for threads running in short bursts, such as
    llvmpipe's)."""
    total = 0
    try:
        for t in os.listdir('/proc/%d/task' % pid):
            try:
                total += int(open('/proc/%d/task/%s/schedstat' % (pid, t)).read().split()[0])
            except (FileNotFoundError, ProcessLookupError):
                pass
    except FileNotFoundError:
        return 0.0
    return total / 1e9


def bus(env):
    p = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--print-address=1'],
                         stdout=subprocess.PIPE, text=True, env=env)
    PIDS.append(p)
    return p.stdout.readline().strip()


def schemas():
    d = os.path.join(R, 'schemas')
    os.makedirs(d)
    srcs = ['/usr/share/glib-2.0/schemas'] + ([os.path.join(BUILD, 'data')] if BUILD else [])
    for src in srcs:
        for f in os.listdir(src):
            if f.endswith('.gschema.xml') or f.endswith('.gschema.override'):
                shutil.copy(os.path.join(src, f), d)
    subprocess.check_call(['glib-compile-schemas', d])
    return d


ENV = dict(os.environ, XDG_RUNTIME_DIR=RUN, GSETTINGS_SCHEMA_DIR=schemas(),
           XDG_CURRENT_DESKTOP='GNOME')
ENV.pop('DISPLAY', None)
ENV.pop('WAYLAND_DISPLAY', None)
ENV['DBUS_SESSION_BUS_ADDRESS'] = bus(ENV)
ENV['DBUS_SYSTEM_BUS_ADDRESS'] = bus(ENV)
SHELL_BUS = ENV['DBUS_SESSION_BUS_ADDRESS']
mon = '1920x1080@%d' % RATE
shell_args = ['/usr/bin/gnome-shell', '--headless', '--wayland', '--no-x11', '--unsafe-mode',
              '--virtual-monitor', mon]

if MODE == 'stock':
    comp = [spawn(shell_args + ['--wayland-display=rt-core'], 'compositor.log', ENV)]
else:
    if not os.path.realpath('/usr/lib/x86_64-linux-gnu/mutter-18/Meta-18.typelib').startswith(BUILD):
        log('%s: run with UI_LIBS_BUILD=%s run.sh --ui-libs' % (MODE, os.path.relpath(BUILD, '/src')))
        sys.exit(2)
    libdirs = [os.path.join(BUILD, d) for d in ('src', 'clutter/clutter', 'cogl/cogl',
                                                'cogl/cogl-pango', 'mtk/mtk')]
if MODE == 'mono':
    comp = [spawn(['env', 'LD_LIBRARY_PATH=' + ':'.join(libdirs)] + shell_args +
                  ['--wayland-display=rt-core'], 'compositor.log', ENV)]
elif MODE == 'split':
    SHELL_BUS = bus(ENV)
    ui = ['env', 'DBUS_SESSION_BUS_ADDRESS=' + SHELL_BUS,
          'LD_LIBRARY_PATH=' + ':'.join(libdirs)] + shell_args + ['--wayland-display=rt-ui']
    core_env = dict(ENV, MUTTER_RT_UI_COMMAND=' '.join(ui))
    comp = [spawn([os.path.join(BUILD, 'src/mutter'),
                   '--mutter-plugin=' + os.path.join(BUILD, 'src/compositor/plugins/librt.so'),
                   '--headless', '--wayland', '--no-x11', '--wayland-display=rt-core',
                   '--virtual-monitor', mon], 'compositor.log', core_env)]


def ev(js):
    r = subprocess.run(['gdbus', 'call', '--session', '-d', 'org.gnome.Shell', '-o',
                        '/org/gnome/Shell', '-m', 'org.gnome.Shell.Eval', js],
                       env=dict(ENV, DBUS_SESSION_BUS_ADDRESS=SHELL_BUS),
                       capture_output=True, text=True, timeout=10)
    return r.stdout.strip()


end = time.monotonic() + 90
while time.monotonic() < end:
    if ev('Main.layoutManager._startingUp') == "(true, 'false')":
        break
    time.sleep(0.3)
else:
    log('the shell did not start')
    sys.exit(1)
time.sleep(3)  # startup animation

procs = [comp[0].pid]
if MODE == 'split':
    pids = re.findall(r'UI process started \(pid (\d+)\)',
                      open(os.path.join(R, 'compositor.log')).read())
    procs.append(int(pids[-1]))


def measure(phase):
    t0 = time.monotonic()
    c0 = [cpu(p) for p in procs]
    time.sleep(PHASE)
    c1 = [cpu(p) for p in procs]
    wall = time.monotonic() - t0
    d = [b - a for a, b in zip(c0, c1)]
    log('%s %s %.2f %.1f %s' % (MODE, phase, sum(d), wall,
                                ' '.join('%.2f' % x for x in d) if len(d) > 1 else ''))


measure('idle')
env = dict(ENV, WAYLAND_DISPLAY='rt-core', RT_CADENCE_TITLE='app')
app = spawn([os.path.join(TOOLS, 'rt-cadence'), str(int(3 * PHASE + 20)),
             os.path.join(R, 'cadence.log')], 'app.out', env)
time.sleep(3)
measure('app')
ev('Main.overview.show()')
time.sleep(2)
measure('overview')
ev('Main.overview.hide()')
app.terminate()
app.wait(5)
log('app: ' + open(os.path.join(R, 'app.out')).read().strip().replace('\n', ' | '))
