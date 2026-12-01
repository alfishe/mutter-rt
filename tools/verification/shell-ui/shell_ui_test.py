#!/usr/bin/env python3
"""gnome-shell as mutter-rt's UI process.

    run.sh --ui-libs python3 shell_ui_test.py MUTTER [--rate HZ]

Runs the core (MUTTER with the rt plugin, headless, two virtual monitors)
with the system gnome-shell, on this build's libmutter, as its UI process
(the UI role: the core's windows are MetaWindowMirror windows there), and
applications (rt-cadence) on the core. The shell's state is read through
org.gnome.Shell.Eval (unsafe mode, on the session bus) and compared
with the core's (rt-mirror-dump -1, a new client's whole state):

  mirror     windows (title, class, type, client type, pid, layer, frame
             and buffer rectangles, workspace, monitor, minimized,
             maximized, fullscreen, above, sticky, skip taskbar, transient
             parent), the stacking order, the focus window, the workspaces
             and the active one: the shell sees the core's state
  requests   the shell's calls on Meta.Window and the workspace manager
             (minimize, maximize, fullscreen, above, stick, move, resize,
             raise, lower, activate, change workspace, kill; append,
             activate, reorder, remove workspaces) act on the core
  struts     the shell's panel is the core's work area (maximized windows
             leave it free)
  overview   the overview opens and closes on mirrors, with an actor per
             window
  cadence    the overview's animation as the core shows it (the core's
             presentations of new frames of the UI's above layer,
             MUTTER_DEBUG=render): a frame every refresh, no frame shown
             twice (an interval of 1.5 refreshes or more) but in the first
             interval (the first frame builds the overview) and the last
             (the shell's heavy last frame tears it down), as in stock;
             the UI's frames paced by the core's
             (meta-wayland-rt-ui-client.c); the latency from a frame's
             start to its presentation. Tolerances TOL_GPU with a GPU
             (run.sh --gpu), wider TOL_SW without (software rendering: a
             frame takes longer than a refresh)
  layers     with a GPU, every buffer of the UI's layers the core shows is a
             dmabuf (no readback); without one, wl_shm
  pointer    the core's pointer reaches the shell through its above layer:
             clicks on the Activities button (a remote desktop session on
             the core) open and close the overview
  dynamic    the shell's dynamic workspaces converge (one empty workspace
             at the end) and stay put: no ping-pong between core and UI
  core side  windows coming and going on the core, and requests of another
             client, reach the shell
  restart    the shell killed: the core starts a new one, which gets the
             whole state

The UI is on the session's bus, as in a session (session-shell.sh): the
shell's services (org.gnome.Shell, portals) answer the applications there,
which otherwise wait for D-Bus timeouts before mapping a window (bus check).

Everything runs privately (own runtime dir and D-Bus buses) in a process group of its own: at the end every process started
is stopped by PID, then the group, also on errors and on SIGTERM/SIGINT.
Results in BUILD/shell-ui-test/. Exit status 1 if any check fails.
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

M = os.path.abspath(sys.argv[1])
ARGS = sys.argv[2:]
RATE = int(ARGS[ARGS.index('--rate') + 1]) if '--rate' in ARGS else 60
B = os.path.dirname(os.path.dirname(M))
R = os.path.join(B, 'shell-ui-test')
shutil.rmtree(R, ignore_errors=True)
os.makedirs(R)
RUN = os.path.join(R, 'run')
os.mkdir(RUN, 0o700)
DISPLAY = 'rt-core'
PIDS = []
FAILED = []


def log(*a):
    print(*a, flush=True)


def check(ok, what):
    log(('PASS  ' if ok else 'FAIL  ') + what)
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
    # the rest of the group (the UI the core started, D-Bus activated
    # services): this process ignores the TERM
    try:
        os.killpg(os.getpgid(0), signal.SIGTERM)
        time.sleep(0.5)
        signal.signal(signal.SIGTERM, signal.SIG_DFL)
    except ProcessLookupError:
        pass


def on_signal(sig, frame):
    raise SystemExit(1)


if os.getpgid(0) != os.getpid():
    os.setpgid(0, 0)
signal.signal(signal.SIGTERM, on_signal)
signal.signal(signal.SIGINT, on_signal)
signal.signal(signal.SIGHUP, on_signal)
atexit.register(cleanup)


def schemas():
    """The system's schemas with their overrides (a GNOME session's
    defaults: dynamic workspaces...), this build's mutter schemas."""
    d = os.path.join(R, 'schemas')
    if not os.path.exists(os.path.join(d, 'gschemas.compiled')):
        os.makedirs(d, exist_ok=True)
        for src in ('/usr/share/glib-2.0/schemas', os.path.join(B, 'data')):
            for f in os.listdir(src):
                if f.endswith('.gschema.xml') or f.endswith('.gschema.override'):
                    shutil.copy(os.path.join(src, f), d)
        subprocess.check_call(['glib-compile-schemas', d])
    return d


def bus(env):
    # --nofork: the daemon (and what it activates) stays in this group
    p = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--print-address=1'],
                         stdout=subprocess.PIPE, text=True, env=env)
    PIDS.append(p)
    return p.stdout.readline().strip()


# ---- the core's state: rt-mirror-dump -1 ----

def core_state():
    out = os.path.join(R, 'oracle.out')
    try:
        subprocess.run([os.path.join(B, 'rt-mirror-dump'), '-1', '-', out],
                       env=ENV, timeout=10, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        text = open(out).read()
    except (subprocess.TimeoutExpired, FileNotFoundError):
        return None
    cur = None
    for line in text.splitlines():
        if line.startswith('B '):
            cur = {'W': {}, 'K': None, 'S': [], 'F': 0, 'M': []}
        elif cur is None:
            continue
        elif line.startswith('M '):
            cur['M'].append(line[2:])
        elif line.startswith('K '):
            cur['K'] = [int(x) for x in line.split()[1:]]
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
            return cur
    return None


# ---- the shell's state: Eval ----

STATE_JS = r'''
(() => {
  const wm = global.workspace_manager;
  // the mirrors (the UI's own windows, e.g. desktop icons, are not the core's)
  const wins = global.display.list_all_windows().filter(w => w.constructor.$gtype.name == 'MetaWindowMirror');
  const f = global.display.focus_window;
  const tracker = imports.gi.Shell.WindowTracker.get_default();
  const area = wm.get_active_workspace().get_work_area_for_monitor(0);
  return {
    K: [wm.n_workspaces, wm.get_active_workspace_index()],
    // -1: a window of the UI's own has the focus (the core does not know it)
    F: !f ? 0 : f.constructor.$gtype.name == 'MetaWindowMirror' ? f.get_id() : -1,
    S: global.display.sort_windows_by_stacking(wins).map(w => w.get_id()),
    overview: Main.overview.visible,
    infs: Main.layoutManager.monitors.map(m => m.inFullscreen),
    panel: Main.layoutManager.panelBox.visible,
    // bottom to top, with the UI's own windows (marked by a leading '+')
    stack: global.display.sort_windows_by_stacking(global.display.list_all_windows()).map(w =>
      (w.constructor.$gtype.name == 'MetaWindowMirror' ? '' : '+') + w.title),
    actors: global.get_window_actors().length,
    area: [area.x, area.y, area.width, area.height],
    empty: Array.from({length: wm.n_workspaces}, (_, i) =>
      wm.get_workspace_by_index(i).list_windows().filter(w => !w.is_on_all_workspaces()).length == 0),
    W: wins.map(w => {
      const r = w.get_frame_rect(), b = w.get_buffer_rect(), ws = w.get_workspace();
      const t = w.get_transient_for(), app = tracker.get_window_app(w);
      return {
        id: w.get_id(), title: w.title, cls: w.get_wm_class(),
        type: w.get_window_type(), client: w.get_client_type(),
        pid: w.get_pid(), layer: w.get_layer(),
        frame: [r.x, r.y, r.width, r.height], buffer: [b.x, b.y, b.width, b.height],
        ws: w.is_on_all_workspaces() || !ws ? -1 : ws.index(), mon: w.get_monitor(),
        min: w.minimized, maxh: w.maximized_horizontally, maxv: w.maximized_vertically,
        fs: w.fullscreen, above: w.is_above(), sticky: w.is_on_all_workspaces(),
        skip: w.skip_taskbar, parent: t ? t.get_id() : 0,
        app: app ? app.get_id() : null,
      };
    }),
  };
})()
'''

_shell = []
# UI processes the core has started so far (one more: the shell crashed)
UI_STARTS = [0]


def shell():
    import dbus
    if not _shell:
        b = dbus.bus.BusConnection(UI_BUS)
        _shell.append(dbus.Interface(b.get_object('org.gnome.Shell', '/org/gnome/Shell'),
                                     'org.gnome.Shell'))
    return _shell[0]


def ev(js):
    """Evaluates JS in the shell: the result, or None."""
    import dbus
    try:
        ok, out = shell().Eval(js, timeout=10)
    except dbus.exceptions.DBusException as e:
        _shell.clear()
        return None
    if not ok:
        log('  eval failed: %s' % out)
        return None
    return json.loads(out) if out else None


def ui_state():
    return ev(STATE_JS)


def win(title):
    """JS for the shell's window TITLE."""
    return ("global.display.list_all_windows().find(w => w.title == %s)" % json.dumps(title))


def call(title, js):
    return ev('(() => { const w = %s; %s; return true; })()' % (win(title), js))


def ui_win(u, title):
    for w in u['W']:
        if w['title'] == title:
            return w
    raise KeyError(title)


def core_win(c, title):
    for wid, w in c['W'].items():
        if w['title'] == title:
            return wid, w
    raise KeyError(title)


def diff(c, u):
    """Where the shell's state differs from the core's ([] if nowhere)."""
    out = []
    if c is None or u is None:
        return ['no state (core %s, shell %s)' % (c is not None, u is not None)]
    if c['K'] != u['K']:
        out.append('workspaces: core %s, shell %s' % (c['K'], u['K']))
    if c['F'] != u['F'] and u['F'] != -1:
        out.append('focus: core %s, shell %s' % (c['F'], u['F']))
    uw = {w['id']: w for w in u['W']}
    if set(c['W']) != set(uw):
        out.append('windows: core %s, shell %s' % (sorted(c['W']), sorted(uw)))
    for wid, cw in c['W'].items():
        w = uw.get(wid)
        if not w:
            continue
        fl = int(cw['flags'], 16)
        want = {
            'title': cw['title'], 'cls': None if cw['class'] == '-' else cw['class'],
            'type': int(cw['type']), 'client': int(cw['client']), 'pid': int(cw['pid']),
            'layer': int(cw['layer']),
            'frame': [int(x) for x in cw['frame'].split(',')],
            'buffer': [int(x) for x in cw['buffer'].split(',')],
            'ws': -1 if fl & 0x20 else int(cw['ws']), 'mon': int(cw['mon']),
            'min': bool(fl & 0x1), 'maxh': bool(fl & 0x2), 'maxv': bool(fl & 0x4),
            'fs': bool(fl & 0x8), 'above': bool(fl & 0x10), 'sticky': bool(fl & 0x20),
            'skip': bool(fl & 0x40), 'parent': int(cw['parent']),
        }
        for k, v in want.items():
            if w.get(k) != v:
                out.append('window %s %s: core %r, shell %r' % (cw['title'], k, v, w.get(k)))
    cs = [i for i in c['S'] if i in uw]
    us = [i for i in u['S'] if i in c['W']]
    if cs != us:
        out.append('stack: core %s, shell %s' % (cs, us))
    return out


def converge(what, timeout=8, extra=None):
    """Waits until the shell's state is the core's (and EXTRA (core, shell)
    holds); checks it."""
    end = time.monotonic() + timeout
    d = ['never compared']
    if len(ui_pids()) != UI_STARTS[0]:
        check(False, what + ' (the shell is gone)')
        raise SystemExit(1)
    while time.monotonic() < end:
        c, u = core_state(), ui_state()
        d = diff(c, u)
        if not d and extra:
            try:
                if not extra(c, u):
                    d = ['condition not met: core K %s; shell K %s empty %s, stack %s, %s' % (
                        c['K'], u['K'], u['empty'], u.get('stack'),
                        ', '.join('%s ws %s' % (w['title'], w['ws']) for w in u['W']))]
            except (KeyError, IndexError, TypeError) as e:
                d = ['condition: %r' % e]
        if not d:
            return check(True, what) and (c, u)
        time.sleep(0.1)
    check(False, what)
    for line in d[:20]:
        log('  ' + line)
    return None


def app(title, seconds=900, log_name=None):
    env = dict(ENV, RT_CADENCE_TITLE=title)
    argv = [os.path.join(B, 'rt-cadence'), str(seconds)]
    if log_name:
        argv.append(os.path.join(R, log_name))
    return spawn(argv, 'app-%s.out' % title, env=env)


def ui_pids():
    return [int(p) for p in re.findall(r'UI process started \(pid (\d+)\)',
                                       open(os.path.join(R, 'core.log')).read())]


def wait_shell(timeout=60):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if ev('true') is True and ev('Main.layoutManager._startingUp') is False:
            return True
        time.sleep(0.2)
    return False


# ---- the overview's cadence: the core's presentations of the UI's frames ----

CADENCE_RUNS = int(os.environ.get('CADENCE_RUNS', '4'))


def shown(monitor=0):
    """The core's presentations of new frames of the UI's above layer on
    MONITOR (MUTTER_DEBUG=render): (shown, committed), µs, CLOCK_MONOTONIC."""
    return [(int(t), int(c)) for t, c in re.findall(
        r'mutter-rt: layer %d above shown at (\d+), committed at (\d+)' % monitor,
        open(os.path.join(R, 'core.log')).read())]


def painted_too(t0, monitor=0):
    """shown() after T0 with the core's paint: (shown, committed, painted)."""
    return [(int(t), int(c), int(p)) for t, c, p in re.findall(
        r'mutter-rt: layer %d above shown at (\d+), committed at (\d+), painted at (\d+)' % monitor,
        open(os.path.join(R, 'core.log')).read()) if int(t) > t0]


def animation(f):
    """The first burst of frames in F: up to the first pause of 100 ms."""
    for i in range(1, len(f)):
        if f[i][0] - f[i - 1][0] > 100000:
            return f[:i]
    return f


# the shell's frame starts (the view of monitor 0): the animation's time
DISPATCH_JS = r'''
(() => {
  const GLib = imports.gi.GLib;
  global._rtDispatch = [];
  global._rtDispatchId = global.stage.connect('before-update', (s, v) =>
    v.layout.x == 0 && global._rtDispatch.push(GLib.get_monotonic_time()));
  return true;
})()
'''


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p))] / 1000 if v else 0


def have_gpu():
    return 'Created gbm renderer' in open(os.path.join(R, 'core.log')).read()


def layers_dmabuf():
    """With a GPU the UI's layers are dmabufs (a GPU copy, no readback),
    without one wl_shm: the type of every buffer of the layers the core
    showed (MUTTER_DEBUG=render)."""
    log_ = open(os.path.join(R, 'core.log')).read()
    types = re.findall(r'mutter-rt: layer \d+ (above|below) shown at \d+, committed at \d+, '
                       r'painted at \d+, (\w+)', log_)
    want = 'dmabuf' if have_gpu() else 'shm'
    count = {}
    for pos, t in types:
        count[(pos, t)] = count.get((pos, t), 0) + 1
    log('  layer buffers shown: %s' % sorted(count.items()))
    check(all(count.get((pos, want), 0) > 0 for pos in ('above', 'below')) and
          all(t == want for _, t in types),
          'layers: every buffer of both layers shown is %s (%s)' %
          (want, 'GPU' if have_gpu() else 'no GPU'))
    if have_gpu():
        m = re.findall(r'mutter-rt UI: no dmabuf for a layer[^\n]*', log_)
        check(not m, 'layers: no fallback from dmabuf: %s' % (m[:1] or 'none'))


# the tolerances: with a GPU a frame every refresh; with software rendering
# (no GPU: llvmpipe, a frame takes 2-3 refreshes at 1080p) still animated,
# but slower
# (timeouts: the UI's frames the core did not take within
# DEFERRED_TIMEOUT_MS; with software rendering a frame of the core's
# itself has taken that long)
TOL_GPU = dict(frames=8, rate=0.8, inside=3, latency=2, timeouts=0)
TOL_SW = dict(frames=4, rate=0.25, inside=8, latency=6, timeouts=2)


def frame_timeouts():
    """The UI's frames presented by the timeout so far (MUTTER_DEBUG=render)."""
    return open(os.path.join(R, 'core.log')).read().count('without the core taking it')


def switch_done(timeout=5):
    """Waits for the shell's workspace switch animation to end. A window
    moved to a workspace while it runs has no clone in the animation's
    groups (gnome-shell 46, as in a stock session: "record is undefined" in
    workspaceAnimation.js _syncStacking); a user is not that fast."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if ev('Main.wm._workspaceAnimation._switchData === null'):
            return True
        time.sleep(0.05)
    check(False, 'the workspace switch animation ends')
    return False


def overview_cadence():
    refresh = 1e6 / RATE
    tol = TOL_GPU if have_gpu() else TOL_SW
    log('  cadence tolerances: %s (%s)' % (tol, 'GPU' if have_gpu() else 'no GPU'))
    gaps = edge = 0
    total, show, render = [], [], []
    timeouts0 = frame_timeouts()
    ev(DISPATCH_JS)
    for i in range(CADENCE_RUNS):
        for what in ('show', 'hide'):
            # CLOCK_MONOTONIC, the core's clock (time.monotonic on Linux)
            t0 = time.monotonic() * 1e6
            ev('Main.overview.%s()' % what)
            # nothing asked of the shell while it animates (an Eval is JS
            # on its main loop)
            time.sleep(1.2)
            converge('overview %s %d' % (what, i), 10, lambda c, u: u['overview'] == (what == 'show'))
            d = ev('(() => { const r = global._rtDispatch; global._rtDispatch = []; return r; })()') or []
            a = animation([f for f in shown() if f[0] > t0])
            if os.environ.get('CADENCE_DUMP') == '1':
                # the frames' timeline, µs: the UI's frame starts, and the
                # core's (shown, committed, painted) of each frame shown
                with open(os.path.join(R, 'cadence-%s%d.json' % (what, i)), 'w') as f:
                    json.dump(dict(starts=d, shown=painted_too(t0)), f)
            t = [f[0] for f in a]
            iv = [round((y - x) / 1000, 1) for x, y in zip(t, t[1:])]
            log('  %s %d: %d frames, intervals (ms) %s' % (what, i, len(a), iv))
            span = (t[-1] - t[0]) if len(t) > 1 else 0
            # a frame every refresh, give or take one shown twice: the
            # UI's frames paced by the core's (100 ms each if it never
            # hears: DEFERRED_TIMEOUT_MS)
            check(len(a) >= tol['frames'] and len(a) - 1 >= tol['rate'] * span / refresh and
                  max(iv[1:-1] or [0]) * 1000 < tol['inside'] * refresh,
                  'cadence: the overview %s %d animated at the refresh rate: %d frames in %.0f ms, '
                  'longest interval inside %.1f ms' % (what, i, len(a), span / 1000, max(iv[1:-1] or [0])))
            late = [k for k, x in enumerate(iv) if x * 1000 >= 1.5 * refresh]
            mid = [k for k in late if 0 < k < len(iv) - 1]
            gaps += len(mid)
            edge += len(late) - len(mid)
            for st, c in a[1:]:
                u = [x for x in d if x <= c]
                if u:
                    total.append(st - u[-1])
                    render.append(c - u[-1])
                show.append(st - c)
    ev('global.stage.disconnect(global._rtDispatchId); true')
    # every UI frame taken by the core: one it never takes is presented
    # after DEFERRED_TIMEOUT_MS (a frame of 100 ms)
    timeouts = frame_timeouts() - timeouts0
    check(timeouts <= tol['timeouts'],
          'cadence: every UI frame paced by the core, at most %d by the timeout (%d)' %
          (tol['timeouts'], timeouts))
    # (not checked: the core's own frames start at a phase of their own on
    # a virtual monitor, with other clients drawing)
    log('  cadence: frames shown twice inside the animations: %d in %d transitions '
        '(%d in first or last intervals)' % (gaps, 2 * CADENCE_RUNS, edge))
    log('  latency (ms, p50/p90/max): frame start to shown %.1f/%.1f/%.1f, frame start to '
        'commit %.1f/%.1f/%.1f, commit to shown %.1f/%.1f/%.1f' %
        tuple(pct(v, p) for v in (total, render, show) for p in (0.5, 0.9, 1.0)))
    # a frame shown at the core's first vblank after it was done: within
    # two refreshes of its start (with a GPU), but for frames that took longer
    check(total and pct(total, 0.5) * 1000 <= tol['latency'] * refresh,
          'latency: half the frames shown within %d refreshes of their start (%.1f ms)' %
          (tol['latency'], pct(total, 0.5)))


# ---- setup ----

# XDG_CURRENT_DESKTOP: a GNOME session's overrides apply (dynamic workspaces)
ENV = dict(os.environ, XDG_RUNTIME_DIR=RUN, WAYLAND_DISPLAY=DISPLAY,
           GSETTINGS_SCHEMA_DIR=schemas(), XDG_CURRENT_DESKTOP='GNOME')
ENV.pop('DISPLAY', None)
ENV['DBUS_SESSION_BUS_ADDRESS'] = bus(ENV)
UI_BUS = ENV['DBUS_SESSION_BUS_ADDRESS']
# an empty system bus (no logind: gnome-shell uses its dummy login manager)
ENV['DBUS_SYSTEM_BUS_ADDRESS'] = bus(ENV)

# the UI: the system gnome-shell on this build's libmutter (the private
# libraries and typelibs: run.sh --ui-libs)
if not os.path.realpath('/usr/lib/x86_64-linux-gnu/mutter-14/Meta-14.typelib').startswith(B):
    log('run in the container with --ui-libs (tools/verification/rt-test/run.sh)')
    sys.exit(2)
# all of them: the build's libraries find each other through $ORIGIN, which
# is wrong behind the links
libdirs = [os.path.join(B, d) for d in ('src', 'clutter/clutter', 'cogl/cogl',
                                        'cogl/cogl-pango', 'mtk/mtk')]
mon = '1920x1080@%d' % RATE
# UI_WRAP: e.g. "gdb -batch -ex run -ex bt --args" (core.log has the trace)
ui_cmd = os.environ.get('UI_WRAP', '').split() + ['env', '-u', 'WAYLAND_DISPLAY',
          'DBUS_SESSION_BUS_ADDRESS=' + UI_BUS,
          'LD_LIBRARY_PATH=' + ':'.join(libdirs),
          '/usr/bin/gnome-shell', '--headless', '--wayland', '--no-x11', '--unsafe-mode',
          '--wayland-display=rt-ui',
          # the shell's animations, which it turns off on software rendering
          # (the container's): the cadence check
          '--force-animations']
# UI_OWN_MONITORS=1: the UI's own virtual monitors (not the core's mirrored)
if os.environ.get('UI_OWN_MONITORS') == '1':
    ui_cmd[ui_cmd.index('env') + 1:ui_cmd.index('env') + 1] = ['MUTTER_RT_UI_MONITORS=0']
    ui_cmd += ['--virtual-monitor', mon, '--virtual-monitor', mon]

core_env = dict(ENV, MUTTER_RT_UI_ANY_CLIENT='1', MUTTER_RT_UI_TIMEOUT_MS='10000',
                MUTTER_RT_UI_COMMAND=' '.join(ui_cmd), MUTTER_DEBUG='render')
core_env.pop('WAYLAND_DISPLAY')
try:
    core = spawn(os.environ.get('CORE_WRAP', '').split() +
                 [M, '--mutter-plugin=' + os.path.join(B, 'src/compositor/plugins/librt.so'),
                  '--headless', '--wayland', '--no-x11', '--wayland-display=' + DISPLAY,
                  '--virtual-monitor', mon, '--virtual-monitor', mon], 'core.log', env=core_env)

    if not check(wait_shell(90), 'the core started gnome-shell in the UI role'):
        raise SystemExit
    UI_STARTS[0] = len(ui_pids())
    r = subprocess.run(['gdbus', 'call', '--session', '-d', 'org.freedesktop.DBus', '-o',
                        '/org/freedesktop/DBus', '-m', 'org.freedesktop.DBus.GetConnectionUnixProcessID',
                        'org.gnome.Shell'], env=ENV, capture_output=True, text=True, timeout=10)
    m = re.search(r'uint32 (\d+)', r.stdout)
    check(m is not None and int(m.group(1)) in ui_pids(),
          'bus: org.gnome.Shell is the UI on the applications\' session bus: %s' %
          (r.stdout.strip() or r.stderr.strip()))
    log('  shell pid %s' % ui_pids())
    u = ui_state()
    check(u is not None and u['W'] == [], 'no windows yet: %s' % (u and u['W']))

    measured = app('measured', 900, 'cadence.log')
    apps = {t: app(t) for t in 'ABC'}
    r = converge('four windows mirrored in the shell', 20,
                 lambda c, u: all(ui_win(u, t) for t in ('A', 'B', 'C', 'measured')))
    if r:
        c, u = r
        check(u['actors'] == 4, 'a window actor per mirror: %d' % u['actors'])
        check(all(ui_win(u, t)['client'] == 0 for t in 'ABC'),
              'client type: the core\'s (Wayland)')
        check(ui_win(u, 'A')['pid'] == apps['A'].pid, 'pid: the application\'s')
        check(all(ui_win(u, t)['app'] for t in 'ABC'),
              'the shell\'s window tracker has an app per window: %s' %
              [ui_win(u, t)['app'] for t in 'ABC'])

    # the measured application out of the way: on monitor 1, on all workspaces
    call('measured', 'w.move_to_monitor(1)')
    converge('move to monitor (shell request)', extra=lambda c, u: ui_win(u, 'measured')['mon'] == 1)
    call('measured', 'w.stick()')
    converge('stick', extra=lambda c, u: ui_win(u, 'measured')['sticky'])

    # ---- the shell's requests ----
    def req(title, js, what, cond):
        call(title, js)
        return converge(what, extra=cond)

    req('B', 'w.minimize()', 'minimize', lambda c, u: ui_win(u, 'B')['min'])
    req('B', 'w.unminimize()', 'unminimize', lambda c, u: not ui_win(u, 'B')['min'])
    # the frame follows the flags once the client has drawn the new size
    r = req('A', 'w.maximize(imports.gi.Meta.MaximizeFlags.BOTH)', 'maximize',
            lambda c, u: ui_win(u, 'A')['maxh'] and ui_win(u, 'A')['maxv'] and
            ui_win(u, 'A')['frame'] == u['area'])
    if r:
        c, u = r
        check(ui_win(u, 'A')['frame'] == u['area'] and u['area'][1] > 0,
              'struts: the shell\'s panel is the core\'s work area (frame %s, work area %s)' %
              (ui_win(u, 'A')['frame'], u['area']))
    req('A', 'w.unmaximize(imports.gi.Meta.MaximizeFlags.BOTH)', 'unmaximize',
        lambda c, u: not ui_win(u, 'A')['maxh'])
    # the overview of the shell's start out of the way (a session's desktop)
    ev('Main.overview.hide()')
    converge('overview closed before fullscreen', 10, lambda c, u: not u['overview'])
    # a window of the UI's own, as the desktop icons' (a Wayland client of
    # the shell, maximized and kept at the bottom of its layer): the mirrors'
    # stacking leaves it there, under a fullscreen window, which then hides
    # the panel (and the dock) as in a stock session
    ev('(() => { const L = new imports.gi.Gio.SubprocessLauncher({flags: 0});'
       ' L.setenv("RT_CADENCE_TITLE", "local", true);'
       ' global._rtLocal = imports.gi.Meta.WaylandClient.new(global.context, L);'
       ' global._rtLocalP = global._rtLocal.spawnv(global.display, [%s, "900"]); return true; })()'
       % json.dumps(os.path.join(B, 'rt-cadence')))
    local = 'global.display.list_all_windows().find(w => w.title == "local")'
    # shown, not only managed: on its first show mutter stacks a new window
    # on top or under the focus window (window.c, showing_for_first_time),
    # a lower() before that is undone (as in a stock session)
    shown_js = ('(() => { const w = %s; const a = w && w.get_compositor_private();'
                ' return !!(a && a.visible && a.mapped); })()' % local)
    if check(converge('a window of the UI\'s own', 20, lambda c, u: '+local' in u['stack'] and
                      ev(shown_js)) is not None,
             'the UI shows a window of its own'):
        ev('(() => { const w = %s; w.move_to_monitor(0);'
           ' w.maximize(imports.gi.Meta.MaximizeFlags.BOTH); w.lower(); return true; })()' % local)
        converge('the UI\'s window maximized at the bottom', 10,
                 lambda c, u: u['stack'][0] == '+local')
    r = req('C', 'w.make_fullscreen()', 'fullscreen',
            lambda c, u: ui_win(u, 'C')['fs'] and ui_win(u, 'C')['frame'] == [0, 0, 1920, 1080])
    if r:
        r = converge('fullscreen: the monitor is in fullscreen, the panel hidden', 10,
                     lambda c, u: u['infs'][0] and not u['panel'])
        u = ui_state()
        check(u and u['stack'].index('+local') < u['stack'].index('C') if u and '+local' in u['stack']
              else False, 'fullscreen: the UI\'s own window stays under the mirrors: %s' % (u and u['stack']))
        if r is None and u:
            log('  inFullscreen %s, panel visible %s' % (u['infs'], u['panel']))
    ev('global._rtLocalP && global._rtLocalP.force_exit()')
    converge('the UI\'s window gone', 10, lambda c, u: '+local' not in u['stack'])
    req('C', 'w.unmake_fullscreen()', 'unfullscreen', lambda c, u: not ui_win(u, 'C')['fs'])
    req('A', 'w.make_above()', 'above', lambda c, u: ui_win(u, 'A')['above'])
    req('A', 'w.unmake_above()', 'unabove', lambda c, u: not ui_win(u, 'A')['above'])
    req('B', 'w.stick()', 'stick B', lambda c, u: ui_win(u, 'B')['sticky'])
    req('B', 'w.unstick()', 'unstick B', lambda c, u: not ui_win(u, 'B')['sticky'])
    req('A', 'w.move_frame(true, 300, 200)', 'move',
        lambda c, u: ui_win(u, 'A')['frame'][:2] == [300, 200])
    req('A', 'w.move_resize_frame(true, 200, 150, 700, 500)', 'move and resize',
        lambda c, u: ui_win(u, 'A')['frame'] == [200, 150, 700, 500])
    req('A', 'w.raise()', 'raise', lambda c, u: [i for i in u['S'] if i != ui_win(u, 'measured')['id']][-1]
        == ui_win(u, 'A')['id'])
    req('A', 'w.lower()', 'lower', lambda c, u: u['S'].index(ui_win(u, 'A')['id']) <
        min(u['S'].index(ui_win(u, t)['id']) for t in 'BC'))
    req('B', 'w.activate(global.get_current_time())', 'activate',
        lambda c, u: u['F'] == ui_win(u, 'B')['id'])
    req('C', 'Main.activateWindow(w)', 'Main.activateWindow',
        lambda c, u: u['F'] == ui_win(u, 'C')['id'])

    # ---- workspaces: dynamic in the shell ----
    log('  shell: dynamic %s, tracker paused %s' % (
        ev('imports.gi.Meta.prefs_get_dynamic_workspaces()'),
        ev('Main.wm._workspaceTracker._pauseWorkspaceCheck')))
    r = converge('dynamic workspaces: one empty at the end', 10,
                 lambda c, u: u['empty'][-1] and not any(u['empty'][:-1]))
    if r:
        n0 = r[1]['K'][0]
        time.sleep(2)
        c2, u2 = core_state(), ui_state()
        check(c2 and u2 and c2['K'] == r[0]['K'] and u2['K'] == r[1]['K'],
              'workspaces stay put (no ping-pong): %s' % (c2 and c2['K']))
        req('A', 'w.change_workspace_by_index(%d, false)' % (n0 - 1),
            'window to the empty workspace: the shell appends another',
            lambda c, u: ui_win(u, 'A')['ws'] == n0 - 1 and u['K'][0] == n0 + 1)
        ev('global.workspace_manager.get_workspace_by_index(%d).activate(global.get_current_time())'
           % (n0 - 1))
        converge('activate workspace (shell request)', extra=lambda c, u: u['K'][1] == n0 - 1)
        switch_done()
        ev('global.workspace_manager.get_workspace_by_index(0).activate(global.get_current_time())')
        converge('activate workspace 0', extra=lambda c, u: u['K'][1] == 0)
        switch_done()
        ev('global.workspace_manager.reorder_workspace('
           'global.workspace_manager.get_workspace_by_index(%d), 0)' % (n0 - 1))
        converge('reorder workspaces (shell request)', extra=lambda c, u: ui_win(u, 'A')['ws'] == 0
                 and ui_win(u, 'B')['ws'] == 1)
        # the emptied workspace goes (the shell's), the indices shift
        req('A', 'w.change_workspace_by_index(1, false)', 'A back with the others',
            lambda c, u: ui_win(u, 'A')['ws'] == ui_win(u, 'B')['ws'])
        r = converge('the shell removes the emptied workspace', 10,
                     lambda c, u: u['empty'][-1] and not any(u['empty'][:-1]))
        if r:
            time.sleep(2)
            c2, u2 = core_state(), ui_state()
            check(c2 and u2 and not diff(c2, u2) and c2['K'] == r[0]['K'],
                  'workspaces stay put again: %s' % (c2 and c2['K']))
        ev('global.workspace_manager.get_workspace_by_index(%d).activate(global.get_current_time())'
           % (ui_win(ui_state(), 'A')['ws']))
        converge('to the windows\' workspace', extra=lambda c, u: u['K'][1] == ui_win(u, 'A')['ws'])
        switch_done()

    # ---- overview ----
    ev('Main.overview.show()')
    converge('overview open', 10, lambda c, u: u['overview'])
    time.sleep(1)
    u = ui_state()
    check(u and u['actors'] == len(u['W']), 'overview: an actor per window')
    ev('Main.overview.hide()')
    converge('overview closed', 10, lambda c, u: not u['overview'])
    layers_dmabuf()
    overview_cadence()

    # ---- pointer: the core's input reaches the shell through its layer ----
    # (a remote desktop session on the core: relative motion to the top left
    # corner, then to the Activities button, a click toggles the overview)
    if os.environ.get('MUTTER_RT_UI_LAYERS') != '0':
        import dbus
        sb = dbus.bus.BusConnection(ENV['DBUS_SESSION_BUS_ADDRESS'])
        rd = dbus.Interface(sb.get_object('org.gnome.Mutter.RemoteDesktop',
                                          '/org/gnome/Mutter/RemoteDesktop'),
                            'org.gnome.Mutter.RemoteDesktop')
        session = dbus.Interface(sb.get_object('org.gnome.Mutter.RemoteDesktop',
                                               rd.CreateSession()),
                                 'org.gnome.Mutter.RemoteDesktop.Session')
        session.Start()
        pos = ev('(() => { const a = Main.panel.statusArea.activities;'
                 ' const [x, y] = a.get_transformed_position();'
                 ' const [w, h] = a.get_transformed_size();'
                 ' return [Math.round(x + w / 2), Math.round(y + h / 2)]; })()')

        def click():
            session.NotifyPointerMotionRelative(-100000.0, -100000.0)
            time.sleep(0.1)
            session.NotifyPointerMotionRelative(float(pos[0]), float(pos[1]))
            time.sleep(0.2)
            session.NotifyPointerButton(0x110, True)   # BTN_LEFT
            time.sleep(0.05)
            session.NotifyPointerButton(0x110, False)

        click()
        converge('pointer: a click on Activities opens the overview %s' % pos, 10,
                 lambda c, u: u['overview'])
        time.sleep(1)
        click()
        converge('pointer: a second click closes it', 10, lambda c, u: not u['overview'])
        session.Stop()

    # ---- core side ----
    apps['D'] = app('D')
    converge('a new window on the core reaches the shell', 10,
             lambda c, u: ui_win(u, 'D') and u['actors'] == len(u['W']))
    apps['D'].terminate()
    apps['D'].wait(5)
    converge('a window gone on the core leaves the shell', 10,
             lambda c, u: not any(w['title'] == 'D' for w in u['W']) and u['actors'] == len(u['W']))
    other = os.path.join(R, 'other.cmd')
    os.mkfifo(other)
    drv = spawn([os.path.join(B, 'rt-mirror-dump'), other, os.path.join(R, 'other.out')],
                'other.log', env=ENV)
    time.sleep(0.5)
    with open(other, 'w') as f:
        f.write('win B minimize\n')
        f.flush()
        converge('another client\'s request reaches the shell', extra=lambda c, u: ui_win(u, 'B')['min'])
        f.write('win B unminimize\n')
        f.flush()
        converge('and back', extra=lambda c, u: not ui_win(u, 'B')['min'])
        f.write('quit\n')

    # ---- kill through the shell ----
    pid_c = apps['C'].pid
    call('C', 'w.kill()')
    converge('kill (shell request): the core kills the client', 10,
             lambda c, u: not any(w['title'] == 'C' for w in u['W']))
    check(apps['C'].poll() is not None, 'C\'s process is gone (pid %d)' % pid_c)

    # ---- restart ----
    old = ui_pids()[-1]
    os.kill(old, signal.SIGKILL)
    end = time.monotonic() + 30
    while time.monotonic() < end and ui_pids()[-1] == old:
        time.sleep(0.2)
    check(ui_pids()[-1] != old, 'the core started a new shell after the kill')
    _shell.clear()
    UI_STARTS[0] = len(ui_pids())
    if check(wait_shell(90), 'the new shell is up'):
        converge('the new shell has the whole state', 20,
                 lambda c, u: u['actors'] == len(u['W']) and len(u['W']) == 3)

    m = re.findall(r'mutter-rt UI: lost the core|CRITICAL|Segmentation|assert',
                   open(os.path.join(R, 'core.log')).read())
    check(not m, 'no criticals or crashes in the logs: %s' % m[:5])
finally:
    shown = os.path.join(R, 'core.log')
    if os.path.exists(shown):
        for line in open(shown).read().splitlines():
            if 'CRITICAL' in line or 'WARNING' in line and 'mutter-rt' in line:
                log('log: ' + line[:300])

log('%d failed' % len(FAILED) if FAILED else 'all passed')
sys.exit(1 if FAILED else 0)
