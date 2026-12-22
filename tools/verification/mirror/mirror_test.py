#!/usr/bin/env python3
"""The state mirror of mutter-rt's core (docs/rt-compositor.md, phase 2a).

    mirror_test.py MUTTER [--rate HZ] [--storm N] [--keep]

Runs the core (MUTTER with the rt plugin, PLUGIN=default for mutter's,
headless, two virtual monitors) with rt-mirror-dump as its UI process,
applications (rt-cadence, titled) on it, and checks:

  requests   every request of the protocol gives the state it should
  oracle     the state the UI built from the changes equals the whole state
             a new client gets (after every step and after the storms)
  storm      random requests and windows coming and going, then the oracle
  ui-stop    the UI stopped while the core sends: it stops answering pings,
             the core kills it and starts a new one, which gets the whole
             state
  ui-kill    the UI killed: restarted, whole state
  timing     an application measured during all of it, alone on monitor 1:
             no frame discarded, presented throughout, no gap of 0.5 s;
             missed refreshes checked with TIMING=strict (GPU host)

Everything runs privately (own runtime dir, D-Bus bus) in a process group
of its own: at the end every process started is stopped by PID, then the
group (what D-Bus activated, what the core started) is killed, also on
errors and on SIGTERM/SIGINT. Results in BUILD/mirror-test/.
Exit status 1 if any check fails.
"""
import atexit
import fcntl
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import time

M = os.path.abspath(sys.argv[1])
ARGS = sys.argv[2:]
RATE = int(ARGS[ARGS.index('--rate') + 1]) if '--rate' in ARGS else 60
# PLUGIN=default: the core with mutter's default plugin (effects) instead of rt
PLUGIN = os.environ.get('PLUGIN', 'rt')
STORM = int(ARGS[ARGS.index('--storm') + 1]) if '--storm' in ARGS else 3000
B = os.path.dirname(os.path.dirname(M))
T = os.path.dirname(os.path.abspath(__file__))
R = os.path.join(B, 'mirror-test')
shutil.rmtree(R, ignore_errors=True)
os.makedirs(R)
RUN = os.path.join(R, 'run')
os.mkdir(RUN, 0o700)
DISPLAY = 'rt-mirror'
PIDS = []
FAILED = []
random.seed(int(os.environ.get('SEED', '1')))


def log(*a):
    print(*a, flush=True)


def check(ok, what):
    log(('PASS  ' if ok else 'FAIL  ') + what)
    # CLOCK_MONOTONIC, as the presentation times in cadence.log
    with open(os.path.join(R, 'events.log'), 'a') as f:
        f.write('%.3f %s %s\n' % (time.monotonic(), 'PASS' if ok else 'FAIL', what))
    if not ok:
        FAILED.append(what)
    return ok


def spawn(argv, out, env=None, **kw):
    p = subprocess.Popen(argv, stdout=open(os.path.join(R, out), 'w'),
                         stderr=subprocess.STDOUT, env=env, **kw)
    PIDS.append(p)
    return p


CLEANED = []


def cleanup():
    if CLEANED:
        return
    CLEANED.append(1)
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    for p in PIDS:
        try:
            os.kill(p.pid, signal.SIGCONT)
            p.terminate()
        except ProcessLookupError:
            pass
    for p in PIDS:
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
    # whatever is left of the group (D-Bus activated services, children of
    # the core): this process ignores the TERM
    try:
        os.killpg(os.getpgid(0), signal.SIGTERM)
        time.sleep(0.5)
        signal.signal(signal.SIGTERM, signal.SIG_DFL)
    except ProcessLookupError:
        pass


def on_signal(sig, frame):
    raise SystemExit(1)


# a process group of its own, so that cleanup finds everything
if os.getpgid(0) != os.getpid():
    os.setpgid(0, 0)
signal.signal(signal.SIGTERM, on_signal)
signal.signal(signal.SIGINT, on_signal)
signal.signal(signal.SIGHUP, on_signal)
atexit.register(cleanup)


def schemas():
    d = os.path.join(B, 'schemas')
    if not os.path.exists(os.path.join(d, 'gschemas.compiled')):
        os.makedirs(d, exist_ok=True)
        for src in ('/usr/share/glib-2.0/schemas', os.path.join(B, 'data')):
            for f in os.listdir(src):
                if f.endswith('.gschema.xml'):
                    shutil.copy(os.path.join(src, f), d)
        subprocess.check_call(['glib-compile-schemas', d])
    return d


# ---- the dump's output ----

def batches(path):
    """The complete batches of an rt-mirror-dump output, oldest first."""
    try:
        text = open(path).read()
    except FileNotFoundError:
        return []
    out = []
    cur = None
    for line in text.splitlines():
        if line.startswith('B '):
            cur = {'serial': int(line.split()[1]), 'M': [], 'W': {}, 'K': None,
                   'S': [], 'F': 0}
        elif cur is None:
            continue
        elif line.startswith('M '):
            cur['M'].append(line[2:])
        elif line.startswith('K '):
            cur['K'] = tuple(int(x) for x in line.split()[1:])
        elif line.startswith('W '):
            m = re.match(r'W (\d+) \|(.*)\| (.*)$', line)
            f = dict(kv.split('=', 1) for kv in m.group(3).split())
            f['title'] = m.group(2)
            cur['W'][int(m.group(1))] = f
        elif line.startswith('S'):
            cur['S'] = [int(x) for x in line.split()[1:]]
        elif line.startswith('F '):
            cur['F'] = int(line.split()[1])
        elif line == 'E':
            out.append(cur)
            cur = None
    return out


def last(path=None):
    b = batches(path or UI_OUT)
    return b[-1] if b else None


def strip(state):
    """The state without the serial (oracle comparisons)."""
    return {k: v for k, v in state.items() if k != 'serial'} if state else None


def wait_for(pred, timeout=10, path=None):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        s = last(path)
        if s is not None:
            try:
                if pred(s):
                    return s
            except (KeyError, IndexError, ValueError):
                pass
        time.sleep(0.02)
    return None


def by_title(s, title):
    for wid, w in s['W'].items():
        if w['title'] == title:
            return wid, w
    raise KeyError(title)


def flags(s, title):
    return int(by_title(s, title)[1]['flags'], 16)


def frame(s, title):
    return [int(x) for x in by_title(s, title)[1]['frame'].split(',')]


def covering(s, title='measured'):
    """The windows that overlap TITLE's frame (shown or not)."""
    x, y, w, h = frame(s, title)
    out = []
    for o in s['W'].values():
        if o['title'] == title:
            continue
        ox, oy, ow, oh = [int(v) for v in o['frame'].split(',')]
        if ox < x + w and x < ox + ow and oy < y + h and y < oy + oh:
            out.append('%s frame=%s flags=%s ws=%s' % (o['title'], o['frame'], o['flags'], o['ws']))
    return out


def mon(s, title):
    return int(by_title(s, title)[1]['mon'])


def ws(s, title):
    return int(by_title(s, title)[1]['ws'])


CMD = os.path.join(R, 'cmd')
UI_OUT = os.path.join(R, 'ui.out')


def cmd(line):
    """To the UI's command FIFO; never blocks (no reader: the UI is gone)."""
    try:
        fd = os.open(CMD, os.O_WRONLY | os.O_NONBLOCK)
    except OSError as e:
        log('  command %r: UI not reading (%s)' % (line, e))
        return
    try:
        os.write(fd, (line + '\n').encode())
    finally:
        os.close(fd)


def fifo_writer(path):
    """A FIFO opened for writing without waiting for a reader (ENXIO if
    there is none), then blocking: the reader is there."""
    fd = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
    fcntl.fcntl(fd, fcntl.F_SETFL, fcntl.fcntl(fd, fcntl.F_GETFL) & ~os.O_NONBLOCK)
    return os.fdopen(fd, 'w')


def oracle(what):
    """A new client's whole state equals the state the UI built (within 2 s:
    a change between the dump and the read reaches the UI a batch later;
    a real difference stays)."""
    out = os.path.join(R, 'oracle.out')
    # settle: the UI's last batch has to be the core's current state
    time.sleep(0.3)
    end = time.monotonic() + 2
    while True:
        subprocess.run([os.path.join(B, 'rt-mirror-dump'), '-1', '-', out],
                       env=ENV, timeout=10)
        whole = strip(last(out))
        time.sleep(0.05)
        built = strip(last())
        ok = whole is not None and whole == built
        if ok or time.monotonic() > end:
            break
        time.sleep(0.2)
    if not ok:
        for k in ('M', 'K', 'S', 'F'):
            if whole and built and whole[k] != built[k]:
                log('  %s: whole %s, built %s' % (k, whole[k], built[k]))
        if whole and built:
            for wid in set(whole['W']) | set(built['W']):
                if whole['W'].get(wid) != built['W'].get(wid):
                    log('  W %s: whole %s\n        built %s' % (wid, whole['W'].get(wid),
                                                             built['W'].get(wid)))
    return check(ok, 'oracle after %s' % what)


def ui_pid():
    pids = re.findall(r'UI process started \(pid (\d+)\)', open(os.path.join(R, 'core.log')).read())
    return int(pids[-1]) if pids else None


def app(title, seconds=900, log_name=None):
    env = dict(ENV, RT_CADENCE_TITLE=title)
    argv = [os.path.join(B, 'rt-cadence'), str(seconds)]
    if log_name:
        argv.append(os.path.join(R, log_name))
    return spawn(argv, 'app-%s.out' % title, env=env)


# ---- setup ----

ENV = dict(os.environ, XDG_RUNTIME_DIR=RUN, WAYLAND_DISPLAY=DISPLAY,
           GSETTINGS_SCHEMA_DIR=schemas())
ENV.pop('DISPLAY', None)
# --nofork: the daemon (and what it activates) stays in this group
bus = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--print-address=1'],
                       stdout=subprocess.PIPE, text=True, env=ENV)
PIDS.append(bus)
ENV['DBUS_SESSION_BUS_ADDRESS'] = bus.stdout.readline().strip()


os.mkfifo(CMD)

# the watchdog: a UI that has not answered pings for 2 s is restarted, but
# not before its first answer: each UI leaves the pings of its first
# SLOW_START s unanswered, as a shell whose JS starts slowly
SLOW_START = 5
core_env = dict(ENV, MUTTER_RT_UI_ANY_CLIENT='1', MUTTER_RT_UI_TIMEOUT_MS='2000',
                MUTTER_RT_UI_COMMAND='env RT_MIRROR_DUMP_SLOW_START_MS=%d %s %s %s' % (
                    SLOW_START * 1000, os.path.join(B, 'rt-mirror-dump'), CMD, UI_OUT))
core_env.pop('WAYLAND_DISPLAY')
try:
    # CORE_WRAP: e.g. "gdb -batch -ex run -ex bt --args" (core.log has the trace)
    core = spawn(os.environ.get('CORE_WRAP', '').split() + [M, '--mutter-plugin=' + os.path.join(B, 'src/compositor/plugins/lib%s.so' % PLUGIN),
                  '--headless', '--wayland', '--no-x11', '--wayland-display=' + DISPLAY,
                  '--virtual-monitor', '1920x1080@%d' % RATE,
                  # the measured application alone on a second monitor: the
                  # storm on the first neither covers it nor hides it
                  '--virtual-monitor', '1920x1080@%d' % RATE], 'core.log', env=core_env)

    s0 = wait_for(lambda s: True, 20)
    if not check(s0 is not None, 'the core started the UI and sent the whole state'):
        # the totals line and status here: the ones after the try are not reached
        log('%d failed' % len(FAILED))
        raise SystemExit(1)
    pid0 = ui_pid()
    time.sleep(SLOW_START + 1)
    check(ui_pid() == pid0 and 'has not answered' not in open(os.path.join(R, 'core.log')).read(),
          'a UI starting up is not killed before its first answer (%d s unanswered)' % SLOW_START)
    check(s0['M'] and s0['M'][0].startswith('0 0 1920 1080 1.000 %d' % (RATE * 1000))
          or s0['M'][0].split()[5].startswith(str(RATE - 1)),
          'monitor mirrored: %s' % s0['M'])
    check(len(s0['M']) == 2, 'both monitors mirrored')
    n0, a0 = s0['K']
    check(a0 == 0 and n0 >= 1, 'workspaces mirrored: %d, active %d' % (n0, a0))

    # the measured application, for the whole run
    t_start = time.monotonic()
    measured = app('measured', 900, 'cadence.log')
    apps = {t: app(t) for t in 'ABC'}
    s = wait_for(lambda s: all(by_title(s, t) for t in ('A', 'B', 'C', 'measured')), 20)
    check(s is not None, 'four windows mirrored')
    s = wait_for(lambda s: all(int(by_title(s, t)[1]['flags'], 16) & 0x80000 for t in 'ABC'), 10)
    check(s is not None, 'windows mapped')
    check(s and all(by_title(s, t)[0] in s['S'] for t in 'ABC'), 'windows in the stack')
    check(s and s['F'] in s['W'], 'focus is a mirrored window')
    check(s and by_title(s, 'A')[1]['app'] == '-' and by_title(s, 'A')[1]['gtkapp'] == '-'
          and by_title(s, 'A')[1]['client'] == '0', 'client type Wayland, no app ids')
    oracle('windows')

    def req(line, pred, what, timeout=5):
        cmd(line)
        if check(wait_for(pred, timeout) is not None, what):
            return True
        s = last()
        for w in (s or {}).get('W', {}).values():
            log('  %s' % (w,))
        log('  K %s S %s F %s' % tuple((s or {}).get(k) for k in 'KSF'))
        return False

    req('win measured monitor 1', lambda s: mon(s, 'measured') == 1, 'window to monitor 1')
    req('win measured stick', lambda s: flags(s, 'measured') & 0x20, 'measured on all workspaces')
    # the far corner: the others (moved to x < 900, at most 1920 wide)
    # never reach it, so it is never covered (no frame callbacks then)
    req('win measured move 3584 824', lambda s: frame(s, 'measured')[:2] == [3584, 824],
        'measured in the far corner of monitor 1')

    # ---- requests ----

    req('win B minimize', lambda s: flags(s, 'B') & 0x1, 'minimize')
    req('win B unminimize', lambda s: not flags(s, 'B') & 0x1, 'unminimize')
    req('win A maximize', lambda s: flags(s, 'A') & 0x6 == 0x6 and frame(s, 'A') == [0, 0, 1920, 1080],
        'maximize: flags, frame = work area')
    req('win A unmaximize', lambda s: not flags(s, 'A') & 0x6, 'unmaximize')
    req('win C fullscreen', lambda s: flags(s, 'C') & 0x8 and frame(s, 'C') == [0, 0, 1920, 1080],
        'fullscreen')
    req('win C unfullscreen', lambda s: not flags(s, 'C') & 0x8, 'unfullscreen')
    req('win A above', lambda s: flags(s, 'A') & 0x10, 'above')
    req('win A unabove', lambda s: not flags(s, 'A') & 0x10, 'unabove')
    req('win B stick', lambda s: flags(s, 'B') & 0x20, 'stick')
    req('win B unstick', lambda s: not flags(s, 'B') & 0x20, 'unstick')
    req('win A move 300 200', lambda s: frame(s, 'A')[:2] == [300, 200], 'move')
    req('win A raise', lambda s: s['S'][-1] == by_title(s, 'A')[0], 'raise: top of the stack')
    req('win A lower', lambda s: s['S'].index(by_title(s, 'A')[0]) <
        min(s['S'].index(by_title(s, t)[0]) for t in ('B', 'C')), 'lower: below the others')
    req('win B activate', lambda s: s['F'] == by_title(s, 'B')[0], 'activate: focus')
    req('win C focus', lambda s: s['F'] == by_title(s, 'C')[0], 'focus')
    oracle('window requests')

    req('ws-append', lambda s: s['K'][0] == n0 + 1, 'append workspace')
    req('win A ws %d' % n0, lambda s: ws(s, 'A') == n0, 'window to workspace')
    req('ws-activate %d' % n0, lambda s: s['K'][1] == n0, 'activate workspace')
    req('ws-activate 0', lambda s: s['K'][1] == 0, 'activate workspace 0')
    req('ws-reorder %d 0' % n0, lambda s: ws(s, 'A') == 0 and ws(s, 'B') == 1, 'reorder workspaces')
    req('ws-reorder 0 %d' % n0, lambda s: ws(s, 'A') == n0, 'reorder back')
    req('ws-remove %d' % n0, lambda s: s['K'][0] == n0 and ws(s, 'A') < n0, 'remove workspace')
    # maximized only once shown: a hidden window does not commit the new size
    req('win A ws 0', lambda s: ws(s, 'A') == 0, 'window back to workspace 0')
    req('struts 0 0 1920 32 4', lambda s: True, 'struts sent')
    req('win A maximize', lambda s: frame(s, 'A') == [0, 32, 1920, 1048],
        'maximize within the struts')
    req('win A unmaximize', lambda s: not flags(s, 'A') & 0x6, 'unmaximize')
    req('struts', lambda s: True, 'struts cleared')
    s = last()
    log('  C pid %s, app pids %s, test %d' % (by_title(s, 'C')[1]['pid'],
                                             {t: p.pid for t, p in apps.items()}, os.getpid()))
    check(int(by_title(s, 'C')[1]['pid']) == apps['C'].pid, 'pid mirrored')
    req('win C kill', lambda s: not any(w['title'] == 'C' for w in s['W'].values()),
        'kill: window removed')
    apps['C'] = app('C')
    req('sync', lambda s: True, 'sync')
    check(wait_for(lambda s: by_title(s, 'C'), 10) is not None, 'a new window after a removal')
    # placed on the focused window's monitor, which may be the measured one's
    req('win C monitor 0', lambda s: mon(s, 'C') == 0, 'new window to monitor 0')
    oracle('workspace requests')

    # ---- storm ----
    titles = ['A', 'B', 'C']
    ops = ['minimize', 'unminimize', 'maximize', 'unmaximize', 'raise', 'lower',
           'activate', 'above', 'unabove', 'stick', 'unstick', 'fullscreen', 'unfullscreen']
    extra = []
    t0 = time.monotonic()
    with fifo_writer(CMD) as f:
        for i in range(STORM):
            r = random.random()
            t = random.choice(titles)
            if r < 0.4:
                # x < 900: even a maximized window (moved, it is maximized
                # again where it lands) stays on monitor 0
                f.write('win %s move %d %d\n' % (t, random.randrange(0, 900), random.randrange(0, 800)))
            elif r < 0.85:
                f.write('win %s %s\n' % (t, random.choice(ops)))
            elif r < 0.9:
                f.write('ws-append\n')
            elif r < 0.95:
                f.write('win %s ws %d\n' % (t, random.randrange(0, 3)))
            else:
                f.write('ws-activate %d\n' % random.randrange(0, 3))
            if i % 300 == 0:
                f.flush()
                if len(extra) > 4:
                    p = extra.pop(0)
                    p.terminate()
                extra.append(app('x%d' % i, 60))
            if i % 50 == 0:
                f.flush()
                time.sleep(0.01)
    s = last()
    check(s and not covering(s), 'storm: nothing covers the measured window (%s)'
          % (covering(s) if s else None))
    for p in extra:
        p.terminate()
    # gone before the oracle: one still exiting under load was removed
    # between the whole state's dump and the built state's read
    for p in extra:
        p.wait(10)
    log('storm: %d requests in %.1f s' % (STORM, time.monotonic() - t0))
    time.sleep(1)
    oracle('the storm')

    # ---- the UI stopped while the core sends ----
    pid = ui_pid()
    os.kill(pid, signal.SIGSTOP)
    # another client sends (any client may in tests): moves that change state
    cmd2 = os.path.join(R, 'cmd2')
    os.mkfifo(cmd2)
    spawn([os.path.join(B, 'rt-mirror-dump'), cmd2, os.path.join(R, 'second.out')], 'second.log', env=ENV)
    time.sleep(0.5)
    t0 = time.monotonic()
    restarted = None
    with fifo_writer(cmd2) as f:
        i = 0
        while time.monotonic() - t0 < 30:
            for _ in range(200):
                t = titles[i % 3]
                f.write('win %s move %d %d\n' % (t, (i * 7) % 900, (i * 13) % 800))
                i += 1
            f.flush()
            time.sleep(0.005)
            p = ui_pid()
            if p != pid:
                restarted = p
                break
    check(restarted is not None,
          'UI stopped: killed, restarted (after %d moves, %.1f s)' % (i, time.monotonic() - t0))
    check(wait_for(lambda s: by_title(s, 'A'), 10) is not None, 'the new UI got the whole state')
    oracle('the UI restarted after a stop')

    # ---- the UI killed ----
    pid = ui_pid()
    os.kill(pid, signal.SIGKILL)
    t0 = time.monotonic()
    while ui_pid() == pid and time.monotonic() - t0 < 10:
        time.sleep(0.05)
    check(ui_pid() != pid, 'UI killed: restarted in %.2f s' % (time.monotonic() - t0))
    time.sleep(0.5)
    check(wait_for(lambda s: by_title(s, 'A'), 10) is not None, 'the new UI got the whole state')
    oracle('the UI restarted after a kill')

    # ---- timing of the measured application ----
    # a quiet end: the core presents steadily after all of it
    time.sleep(3)
    s = last()
    check(s and not covering(s), 'end: nothing covers the measured window (%s)'
          % (covering(s) if s else None))
    t_end = time.monotonic()
    measured.terminate()
    measured.wait(5)
    P = []
    D = 0
    for line in open(os.path.join(R, 'cadence.log')):
        p = line.split()
        if p[0] == 'P':
            P.append((int(p[2]), int(p[4])))
        elif p[0] == 'D':
            D += 1
    P.sort()
    missed = sum(max(0, b[1] - a[1] - 1) for a, b in zip(P, P[1:]))
    gap = max(((b[0] - a[0]) / 1e9 for a, b in zip(P, P[1:])), default=0)
    check(D == 0, 'timing: discarded frames %d (must be 0)' % D)
    check(len(P) > 1 and P[0][0] / 1e9 - t_start < 2 and t_end - P[-1][0] / 1e9 < 0.2,
          'timing: presented through the whole run (%d frames, %.1f s)'
          % (len(P), (P[-1][0] - P[0][0]) / 1e9 if P else 0))
    # the core never stalls: not on the storm, not on a stopped or killed UI
    check(gap < 0.5, 'timing: longest gap between presentations %.3f s' % gap)
    # Missed refreshes need a GPU and the KMS thread at RT priority: on
    # llvmpipe in a container on a shared host stock mutter misses as many
    # (PLUGIN=default). TIMING=strict (the gate's hosts) checks them.
    if os.environ.get('TIMING') == 'strict':
        check(missed <= max(3, len(P) // 200), 'timing: missed refreshes %d' % missed)
    else:
        log('timing: missed refreshes %d of %d (not checked without TIMING=strict)'
            % (missed, missed + len(P)))
    log('core: %s' % ''.join(l for l in open(os.path.join(R, 'core.log'))
                              if 'CRITICAL' in l or 'WARNING' in l)[:2000])
    check('CRITICAL' not in open(os.path.join(R, 'core.log')).read(), 'no criticals in the core log')
finally:
    cleanup()

log('%d failed' % len(FAILED) if FAILED else 'all passed')
sys.exit(1 if FAILED else 0)
