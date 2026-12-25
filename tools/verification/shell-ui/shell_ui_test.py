#!/usr/bin/env python3
"""gnome-shell as mutter-rt's UI process (docs/rt-compositor.md, phase 2b).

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
  cadence    the overview's opening, closing, and the zoom into a chosen
             window from it, as the core shows them (the core's
             presentations of new frames of the UI's above layer,
             MUTTER_DEBUG=render): a frame every refresh, no frame shown
             twice (an interval of 1.5 refreshes or more) but in the first
             interval (the first frame builds the overview) and the last
             (the shell's heavy last frame tears it down), as in stock;
             the UI's frames paced by the core's
             (meta-wayland-rt-ui-client.c); the opening's first step of
             progress no longer than about its second (the build frame
             does not jump the animation: clutter-timeline-step.h); the
             latency from a frame's start to its presentation. Tolerances TOL_GPU with a GPU
             (run.sh --gpu), wider TOL_SW without (software rendering: a
             frame takes longer than a refresh)
  layers     with a GPU, every buffer of the UI's layers the core shows is a
             dmabuf (no readback); without one, wl_shm
  pointer    the core's pointer reaches the shell through its above layer:
             clicks on the Activities button (a remote desktop session on
             the core) open and close the overview, the pointer moved off
             the panel takes the button's hover with it; after that session
             ended and a new one started (the core's seat lost its pointer
             and keyboard and got them back) a click and a key (Escape
             closes the overview) still reach the shell; a session's first
             key, its keyboard's coming, while the overview is open reaches
             the shell too
  dynamic    the shell's dynamic workspaces converge (one empty workspace
             at the end) and stay put: no ping-pong between core and UI
  core side  windows coming and going on the core, and requests of another
             client, reach the shell
  restart    the shell killed: the core starts a new one, which gets the
             whole state

The UI is on the session's bus, as in a session (session-shell.sh): the
shell's services (org.gnome.Shell, portals) answer the applications there,
which otherwise wait for D-Bus timeouts before mapping a window (bus check).

  clones     (--clones, alone) window clones drawn by the core: with the
             UI stopped (SIGSTOP) a clone of a window that keeps drawing
             (shm-pattern) changes in the core's own frames
             (MUTTER_RT_CORE_FRAME_DUMP); a window of single-pixel buffers
             it destroys once committed has content; no criticals

Options: --rate HZ (the virtual monitors' refresh); --kms (the core on the
machine's KMS outputs, in the kms-vm VM: tools/verification/kms-vm/vm.sh),
which adds mode changes and hot plug checks; --vrr (with --kms: VRR through
vrr-shim.so); --monitor-index (only the check of a mirror on a monitor the
UI does not have).

Everything runs privately (own runtime dir and D-Bus buses) in a process group of its own: at the end every process started
is stopped by PID, then the group, also on errors and on SIGTERM/SIGINT.
Results in BUILD/shell-ui-test/. Exit status 1 if any check fails.
"""
import atexit
import bisect
import collections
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
# --kms: the core on the KMS outputs of the machine (tools/verification/kms-vm:
# vkms in a VM, logind mocked on the system bus) instead of two virtual
# monitors; the outputs' refresh rate is theirs (--rate is ignored)
KMS = '--kms' in ARGS or '--vrr' in ARGS
# --vrr (with --kms): every output VRR capable through vrr-shim.so (built
# in BUILD, tools/verification/kms-vm/vrr-shim.c: vkms has no VRR), the
# experimental feature on, and the VRR checks
VRR = '--vrr' in ARGS
# --monitor-index: only the check that a mirror on a monitor the UI does not
# have (yet) is no error: the UI with one monitor of its own, the core with
# two, a window moved to the second. On a KMS unplug the UI's monitors change
# before the windows' indices; that order is a race there, here it is fixed.
MONITOR_INDEX = '--monitor-index' in ARGS
# --clones: only the check of window clones drawn by the core
CLONES = '--clones' in ARGS
B = os.path.dirname(os.path.dirname(M))
# SHELL_UI_DIR: the results elsewhere (kms-vm: the guest's tmpfs, the
# build dir there is on 9p)
R = os.environ.get('SHELL_UI_DIR') or os.path.join(B, 'shell-ui-test')
shutil.rmtree(R, ignore_errors=True)
os.makedirs(R)
# mutter-rt's extension of the UI (data/rt-ui-shell)
UI_JS_UUID = 'mutter-rt-ui@mutter-rt'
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


# gnome-shell 50 asks logind for the user at start: the container has no
# system bus services (a session's host has); not mutter-rt's
ENV_ONLY = re.compile(r'.*Could not get a proxy for user \d+: .*org\.freedesktop\.login1.*')


def core_log():
    """The core's log without the lines the container alone causes."""
    return ENV_ONLY.sub('', open(os.path.join(R, 'core.log'), errors='replace').read())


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
                if f.endswith(('.gschema.xml', '.gschema.override', '.enums.xml')):
                    shutil.copy(os.path.join(src, f), d)
        if VRR:
            with open(os.path.join(d, 'zz-kms-vrr.gschema.override'), 'w') as f:
                f.write("[org.gnome.mutter]\nexperimental-features=['variable-refresh-rate']\n")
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
    mon0: (m => [m.x, m.y, m.width, m.height])(Main.layoutManager.monitors[0]),
    mons: Main.layoutManager.monitors.map(m => [m.x, m.y, m.width, m.height]),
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
                                       open(os.path.join(R, 'core.log'), errors='replace').read())]


def wait_shell(timeout=60):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if ev('true') is True and ev('Main.layoutManager._startingUp') is False:
            return True
        time.sleep(0.2)
    return False


# ---- window clones drawn by the core (--clones) ----

def read_ppm(path):
    """(width, height, view x and y, RGB bytes) of a core frame dump."""
    data = open(path, 'rb').read()
    view = re.search(rb'# view (-?\d+) (-?\d+)', data)
    fields, pos = [], 0
    while len(fields) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b'#':
            pos = data.index(b'\n', pos) + 1
            continue
        end = pos
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[pos:end])
        pos = end
    w, h = int(fields[1]), int(fields[2])
    return w, h, (int(view.group(1)), int(view.group(2))), data[pos + 1:pos + 1 + w * h * 3]


def core_frame(redraw=True):
    """The core's next frame of the monitor at 0, 0 (MUTTER_RT_CORE_FRAME_DUMP):
    (width, height, RGB bytes) or None. REDRAW: the UI redraws (else the
    core paints only for its windows)."""
    for attempt in range(5):
        before = set(os.listdir(CLONES_DUMP))
        open(os.path.join(CLONES_DUMP, 'request'), 'w').close()
        if redraw:
            ev('global.stage.queue_redraw()')
        end = time.monotonic() + 5
        while time.monotonic() < end:
            new = [f for f in set(os.listdir(CLONES_DUMP)) - before
                   if f.startswith('frame-') and f.endswith('.ppm')]
            if new:
                w, h, view, px = read_ppm(os.path.join(CLONES_DUMP, new[0]))
                if view == (0, 0):
                    return w, h, px
                break
            time.sleep(0.02)
    return None


def frames_differ(a, b, tol, skip_top=0):
    """Pixels of frames A and B (core_frame) more than TOL apart in a channel,
    rows from SKIP_TOP on: (count, bounding box or None)."""
    w, h, pa = a
    pb = b[2]
    n, box = 0, None
    for y in range(skip_top, h):
        ra, rb = pa[y * w * 3:(y + 1) * w * 3], pb[y * w * 3:(y + 1) * w * 3]
        if ra == rb:
            continue
        for x in range(w):
            if max(abs(ra[3 * x + i] - rb[3 * x + i]) for i in range(3)) > tol:
                n += 1
                box = [x, y, x, y] if not box else [min(box[0], x), min(box[1], y),
                                                     max(box[2], x), max(box[3], y)]
    return n, box


def clones_check():
    # no banner over the overview (the first start's "Screen Lock disabled")
    ev('Main.messageTray.bannerBlocked = true')

    # a window of single-pixel buffers it destroys once committed (rt-cadence):
    # its clone has content (the colour from the core's texture)
    app('pixel', 900)
    converge('clones: a window of single-pixel buffers mirrored', 20,
             lambda c, u: ui_win(u, 'pixel') is not None)
    ev('Main.overview.show()')
    time.sleep(2)
    check(ev('global.get_window_actors().some(a => a.meta_window.title == "pixel" && '
             'a.get_content() != null)') is True,
          'clones: a window of single-pixel buffers destroyed once committed has content in the UI')
    ev('Main.overview.hide()')
    time.sleep(1)

    # a window that keeps drawing (shm-pattern changing a rectangle a frame),
    # the UI stopped: the clone moves on only if the core draws it
    spawn([os.path.join(B, 'shm-pattern'), '1', '1000000', os.path.join(R, 'shm-moving.raw')],
          'app-moving.out', env=ENV)
    converge('clones: a drawing window mirrored', 20,
             lambda c, u: ui_win(u, 'shm-pattern') is not None)
    ev('Main.overview.show()')
    time.sleep(2)
    ui = ui_pids()[-1]
    os.kill(ui, signal.SIGSTOP)
    try:
        time.sleep(0.3)
        a = core_frame(redraw=False)
        time.sleep(0.3)
        b = core_frame(redraw=False)
    finally:
        os.kill(ui, signal.SIGCONT)
    changed = frames_differ(a, b, 0, skip_top=48) if a and b else (-1, None)
    ev('Main.overview.hide()')
    time.sleep(1)
    check(changed[0] > 0,
          'clones: the core drawing them, the clone moves on with the UI stopped: %d pixels '
          '(box %s)' % changed)
    shown = len(re.findall(r'clones shown at', open(os.path.join(R, 'core.log'),
                                                     errors='replace').read()))
    check(shown > 0, 'clones: the core logged frames that showed new clone content: %d' % shown)
    # shm-pattern makes itself fullscreen before its first commit: raised
    # before it was in the stack (meta_stack_raise)
    m = re.findall(r'CRITICAL.*|Segmentation.*', core_log())
    check(not m, 'clones: no criticals in the core\'s log: %s' % m[:3])


# ---- the overview's cadence: the core's presentations of the UI's frames ----

CADENCE_RUNS = int(os.environ.get('CADENCE_RUNS', '4'))


def shown(monitor=0):
    """The core's presentations of new frames of the UI's above layer on
    MONITOR (MUTTER_DEBUG=render): (shown, committed), µs, CLOCK_MONOTONIC."""
    return [(int(t), int(c)) for t, c in re.findall(
        r'mutter-rt: layer %d above shown at (\d+), committed at (\d+)' % monitor,
        open(os.path.join(R, 'core.log'), errors='replace').read())]


def painted_too(t0, monitor=0):
    """shown() after T0 with the core's paint: (shown, committed, painted)."""
    return [(int(t), int(c), int(p)) for t, c, p in re.findall(
        # the buffer type ends a whole line: a line another process's output
        # cut into is left out
        r'mutter-rt: layer %d above shown at (\d+), committed at (\d+), painted at (\d+), (?:dmabuf|shm)' % monitor,
        open(os.path.join(R, 'core.log'), errors='replace').read()) if int(t) > t0]


def animation(f):
    """The first burst of frames in F: up to the first pause of 100 ms."""
    for i in range(1, len(f)):
        if f[i][0] - f[i - 1][0] > 100000:
            return f[:i]
    return f


# the shell's frame starts (the view of monitor 0): the animation's time;
# and where each frame's time went: [start, updated (timelines, relayout),
# painted, the overview's state] per frame (prepare-frame, after-paint; the
# state: the controls' adjustment the opening animates, 0 to 1)
DISPATCH_JS = r'''
(() => {
  const GLib = imports.gi.GLib;
  global._rtDispatch = [];
  global._rtPhases = [];
  let cur = null;
  global._rtDispatchIds = [
    global.stage.connect('before-update', (s, v) => {
      if (v.layout.x != 0)
        return;
      const t = GLib.get_monotonic_time();
      global._rtDispatch.push(t);
      cur = [t, 0, 0, -1];
      global._rtPhases.push(cur);
    }),
    global.stage.connect('prepare-frame', (s, v) => {
      if (v.layout.x != 0 || !cur)
        return;
      cur[1] = GLib.get_monotonic_time();
      const a = Main.overview._overview?.controls?._stateAdjustment;
      if (a)
        cur[3] = a.value;
    }),
    global.stage.connect('after-paint', (s, v) => {
      if (v.layout.x == 0 && cur)
        cur[2] = GLib.get_monotonic_time();
    }),
  ];
  return true;
})()
'''


def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, int(len(v) * p))] / 1000 if v else 0


def have_gpu():
    # vkms renders in software (kms_swrast) behind a gbm renderer
    log_ = open(os.path.join(R, 'core.log'), errors='replace').read()
    return 'Created gbm renderer' in log_ and not re.search(r"Added device '[^']*' \(vkms\)", log_)


def layers_dmabuf():
    """With a GPU the UI's layers are dmabufs (a GPU copy, no readback),
    without one wl_shm: the type of every buffer of the layers the core
    showed (MUTTER_DEBUG=render)."""
    log_ = open(os.path.join(R, 'core.log'), errors='replace').read()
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
TOL_GPU = dict(frames=8, rate=0.8, inside=3, latency=2, timeouts=0, closing_after_open=1)
TOL_SW = dict(frames=4, rate=0.25, inside=8, latency=6, timeouts=2, closing_after_open=None)


def frame_timeouts():
    """The UI's frames presented by the timeout so far (MUTTER_DEBUG=render)."""
    return open(os.path.join(R, 'core.log'), errors='replace').read().count('without the core taking it')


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


HOLD_LOW_JS = r'''
(() => {
  const GLib = imports.gi.GLib;
  const r = global._rtHold = {start: 0, shown: 0, low: 0};
  const id = Main.overview.connect('shown', () => {
    r.shown = GLib.get_monotonic_time();
    Main.overview.disconnect(id);
  });
  Main.overview.show();
  r.start = GLib.get_monotonic_time();
  GLib.timeout_add(GLib.PRIORITY_LOW, 30, () => {
    r.low = GLib.get_monotonic_time();
    return GLib.SOURCE_REMOVE;
  });
  return true;
})()
'''


def hold_low_check():
    """The UI's main loop holds its least urgent sources (GJS's full garbage
    collection among them) while an animation runs: a G_PRIORITY_LOW
    timeout due 30 ms into the overview's opening runs after it is shown,
    not in the middle of it (and within the hold's limit, 1 s)."""
    ev(HOLD_LOW_JS)
    converge('overview open (hold)', 10, lambda c, u: u['overview'])
    time.sleep(0.5)
    r = ev('global._rtHold')
    ok = r and r['shown'] and r['low']
    check(ok and r['low'] >= r['shown'] and r['low'] - r['start'] < 1500000,
          'hold: a low-priority source due during the opening runs after it '
          '(due at +30 ms, shown at +%.0f ms, ran at +%.0f ms)' % (
              (r['shown'] - r['start']) / 1e3 if ok else -1,
              (r['low'] - r['start']) / 1e3 if ok else -1))
    ev('Main.overview.hide()')
    converge('overview closed (hold)', 10, lambda c, u: not u['overview'])


def overview_cadence():
    refresh = 1e6 / RATE
    tol = TOL_GPU if have_gpu() else TOL_SW
    log('  cadence tolerances: %s (%s)' % (tol, 'GPU' if have_gpu() else 'no GPU'))
    gaps = edge = 0
    total, show, render, wait, core = [], [], [], [], []
    first_steps = []
    closing_last = []
    dumped = {}
    timeouts0 = frame_timeouts()
    ev(DISPATCH_JS)
    for i in range(CADENCE_RUNS):
        # the opening and the closing; then the zoom into a window chosen
        # in the overview (a click on it: Main.activateWindow, the overview
        # closes onto it), the other of A and B each run
        chosen = 'AB'[i % 2]
        for what in ('show', 'hide', 'show', 'zoom'):
            # CLOCK_MONOTONIC, the core's clock (time.monotonic on Linux)
            t0 = time.monotonic() * 1e6
            if what == 'zoom':
                call(chosen, 'Main.activateWindow(w)')
            else:
                ev('Main.overview.%s()' % what)
            # nothing asked of the shell while it animates (an Eval is JS
            # on its main loop)
            time.sleep(1.2)
            if what == 'zoom':
                converge('zoom into %s %d' % (chosen, i), 10,
                         lambda c, u: not u['overview'] and u['F'] == ui_win(u, chosen)['id'])
            else:
                converge('overview %s %d' % (what, i), 10, lambda c, u: u['overview'] == (what == 'show'))
            d = ev('(() => { const r = global._rtDispatch; global._rtDispatch = []; return r; })()') or []
            dp = ev('(() => { const r = global._rtPhases; global._rtPhases = []; return r; })()') or []
            a = animation([f for f in shown() if f[0] > t0])
            if os.environ.get('CADENCE_DUMP') == '1':
                # the frames' timeline, µs: the UI's frame starts, their
                # phases [start, updated, painted], and the core's (shown,
                # committed, painted) of each frame shown
                with open(os.path.join(R, 'cadence-%s%d%s.json' % (
                        what, i, 'z' if what == 'show' and dumped.get(i) else '')), 'w') as f:
                    dumped[i] = True
                    json.dump(dict(starts=d, phases=dp, shown=painted_too(t0)), f)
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
            if what in ('hide', 'zoom') and iv:
                closing_last.append(iv[-1])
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
            # the opening's progress in the frames shown: its first step
            # against its second (the capped first step, clutter-timeline-step.h)
            if what == 'show':
                starts = [p[0] for p in dp]
                prog = []
                for st, c in a:
                    k = bisect.bisect_right(starts, c) - 1
                    if k >= 0 and dp[k][3] >= 0:
                        prog.append(dp[k][3])
                steps = [y - x for x, y in zip(prog, prog[1:])]
                if len(steps) > 1 and steps[1] > 0:
                    first_steps.append(round(steps[0] / steps[1], 1))
            # commit to shown split: waiting for the core's paint, and the
            # core's paint to the screen (its own frame)
            for st, c, pt in painted_too(t0):
                if pt and a and a[0][0] < st <= a[-1][0]:
                    wait.append(pt - c)
                    core.append(st - pt)
    ev('global._rtDispatchIds.forEach(id => global.stage.disconnect(id)); true')
    # every UI frame taken by the core: one it never takes is presented
    # after DEFERRED_TIMEOUT_MS (a frame of 100 ms)
    timeouts = frame_timeouts() - timeouts0
    check(timeouts <= tol['timeouts'],
          'cadence: every UI frame paced by the core, at most %d by the timeout (%d)' %
          (tol['timeouts'], timeouts))
    # (not checked: the core's own frames start at a phase of their own on
    # a virtual monitor, with other clients drawing)
    log('  cadence: frames shown twice inside the animations: %d in %d transitions '
        '(%d in first or last intervals)' % (gaps, 4 * CADENCE_RUNS, edge))
    log('  cadence: the closings\' last intervals (ms) %s' % closing_last)
    # the frame that starts the opening builds the overview (30-40 ms at
    # 60 Hz): counted in full, the second frame jumped half the way (first
    # step 4-11 times the second); capped at a refresh, the steps are even
    # (ease-out: the first a little longer)
    check(first_steps and max(first_steps) <= 2.5,
          'cadence: the opening starts with even steps: first step / second %s' % first_steps)
    log('  latency (ms, p50/p90/max): frame start to shown %.1f/%.1f/%.1f, frame start to '
        'commit %.1f/%.1f/%.1f, commit to shown %.1f/%.1f/%.1f' %
        tuple(pct(v, p) for v in (total, render, show) for p in (0.5, 0.9, 1.0)))
    log('  commit to shown (ms, p50/p90/max): commit to the core\'s paint %.1f/%.1f/%.1f, '
        'paint to shown %.1f/%.1f/%.1f' % tuple(pct(v, p) for v in (wait, core) for p in (0.5, 0.9, 1.0)))
    # a frame shown at the core's first vblank after it was done: within
    # two refreshes of its start (with a GPU), but for frames that took longer
    check(total and pct(total, 0.5) * 1000 <= tol['latency'] * refresh,
          'latency: half the frames shown within %d refreshes of their start (%.1f ms)' %
          (tol['latency'], pct(total, 0.5)))


CLOSING_RUNS = int(os.environ.get('CADENCE_CLOSINGS', '12'))


def closing_after_open():
    """The closing of an overview left open for seconds while its windows
    draw: the UI then draws only cheap frames (the windows' live previews)
    and its frame clock's estimate falls within about a second; the
    closing's first frames are the transition's heaviest. They must still
    make the core's frames: no frame shown twice in the closing's second
    and third intervals (the transition estimate). The first
    interval (from the last live preview frame to the closing's first
    frame) is only logged: hide() itself runs on the main loop before the
    closing's first frame, whatever the frame clock does."""
    refresh = 1e6 / RATE
    tol = TOL_GPU if have_gpu() else TOL_SW
    late, first, hide_ms = [], [], []
    ev(DISPATCH_JS)
    for i in range(CLOSING_RUNS):
        ev('Main.overview.show()')
        if not converge('overview open (left open %d)' % i, 10, lambda c, u: u['overview']):
            return
        # the estimate's long-term max halves its excess every second
        time.sleep(3)
        t0 = time.monotonic() * 1e6
        # hide() itself, timed in the shell (it runs on the UI's main loop
        # before the closing's first frame)
        hw = ev('(() => { const G = imports.gi.GLib, a = G.get_monotonic_time();'
                ' Main.overview.hide(); return [a, G.get_monotonic_time()]; })()') or [0, 0]
        hide_ms.append(round((hw[1] - hw[0]) / 1000, 1))
        time.sleep(1.2)
        converge('overview closed (left open %d)' % i, 10, lambda c, u: not u['overview'])
        a = animation([f for f in shown() if f[0] > t0])
        d = ev('(() => { const r = global._rtDispatch; global._rtDispatch = []; return r; })()') or []
        dp = ev('(() => { const r = global._rtPhases; global._rtPhases = []; return r; })()') or []
        if os.environ.get('CADENCE_DUMP') == '1':
            with open(os.path.join(R, 'cadence-closing%d.json' % i), 'w') as f:
                json.dump(dict(t0=t0, hide=hw, starts=d, phases=dp, shown=painted_too(t0)), f)
        iv = [round((y - x) / 1000, 1) for x, y in zip([f[0] for f in a], [f[0] for f in a[1:]])]
        late.append(len([x for x in iv[1:3] if x * 1000 >= 1.5 * refresh]))
        first.append(int(bool(iv) and iv[0] * 1000 >= 1.5 * refresh))
        log('  closing after 3 s open %d: first intervals (ms) %s' % (i, iv[:6]))
    ev('global._rtDispatchIds.forEach(id => global.stage.disconnect(id)); true')
    log('  closings after 3 s open: the first interval doubled in %d of %d; hide() itself took '
        '(ms) %s' % (sum(first), len(first), sorted(hide_ms)))
    if tol['closing_after_open'] is None:
        # software rendering: every closing frame takes 40-60 ms, none
        # makes the refresh; shown, not checked
        log('  info: closings after 3 s open (no GPU): %d frames shown twice in their second and '
            'third intervals (%s)' % (sum(late), late))
        return
    check(sum(late) <= tol['closing_after_open'],
          'cadence: closings of an overview left open 3 s make the core\'s frames: %d frames shown '
          'twice in their second and third intervals (%s)' % (sum(late), late))


UI_JS_EXT = "Main.extensionManager.lookup('%s')" % UI_JS_UUID
# the overview's views as the shell has them: the WorkspacesDisplay's, the
# secondary monitors' displays in overviewGroup, the teardowns pending
VIEWS_JS = ("(() => { const wd = Main.overview._overview.controls._workspacesDisplay;"
            " const sec = Main.layoutManager.overviewGroup.get_children()"
            ".filter(a => a.constructor.name.endsWith('SecondaryMonitorDisplay')).length;"
            " const p = %s?.stateObj?.patch?.('deferOverviewTeardown');"
            " return [wd._workspacesViews.length, sec, p ? p.pending : -1]; })()" % UI_JS_EXT)
UI_JS_KEEP = "%s.stateObj.patch('keepOverviewViews')" % UI_JS_EXT
UI_JS_THUMBS = "%s.stateObj.patch('keepThumbnails')" % UI_JS_EXT
# the open overview's workspace thumbnails: per box (the controls', each
# secondary monitor's) its monitor, visibility, children, per thumbnail its
# workspace, state, slide, collapse, opacity, scale, visibility, allocation
# and window clones (in stacking order, with their allocations); no
# allocations in a hidden box (one never shown has none)
THUMBS_SHOWN_JS = (
    "(() => { const wd = Main.overview._overview.controls._workspacesDisplay;"
    " const al = a => { const b = a.get_allocation_box();"
    " return [b.x1, b.y1, b.x2, b.y2].map(Math.round); };"
    " const boxes = [Main.overview._overview.controls._thumbnailsBox,"
    " ...wd._workspacesViews.filter(v => v._thumbnails).map(v => v._thumbnails)];"
    " return boxes.map(b => { const at = a => b.visible ? al(a) : null;"
    " return [b._monitorIndex, b.visible, b.should_show,"
    " b.get_children().length, b._thumbnails.map(t => [t.metaWorkspace.index(), t.state,"
    " t.slide_position, t.collapse_fraction, t.opacity, Math.round(t.scale_x * 100), t.visible,"
    " at(t), t._windows.map(c => [c.metaWindow.title, at(c)])])]; }); })()")
# reuses and misses of the kept views and thumbnails
KEEP_COUNTS_JS = ("(() => { const k = %s, t = %s;"
                  " return [k ? [k.reuses, k.misses] : null, t ? [t.reuses, t.misses] : null]; })()"
                  % (UI_JS_KEEP, UI_JS_THUMBS))
# what the open overview's views show: per view its class, visibility and
# parent, per workspace its index, monitor and frozen layout, per preview
# (in stacking order) its window, overlay, visibility, opacity, windows
# (with attached dialogs) and allocation
VIEWS_SHOWN_JS = (
    "(() => { const wd = Main.overview._overview.controls._workspacesDisplay;"
    " const ws = v => { const i = v._workspacesView ?? v;"
    " return i._workspaces ?? (i._workspace ? [i._workspace] : []); };"
    " return wd._workspacesViews.map(v => [v.constructor.name, v.visible,"
    " v.get_parent()?.constructor.name, ws(v).map(w => ["
    " w.metaWorkspace ? w.metaWorkspace.index() : null, w.monitorIndex,"
    " w._container.layout_manager.layout_frozen,"
    " w._container.get_children().filter(c => c.metaWindow).map(c => {"
    " const b = c.get_allocation_box(); return [c.metaWindow.title, c._overlayShown,"
    " c.visible, c.opacity, c.window_container.layout_manager.get_windows().length,"
    " [b.x1, b.y1, b.x2, b.y2].map(Math.round)]; })])]); })()")


def keep_checks(patches):
    """The overview's views kept between openings: an opening takes them
    when they are what a build would make, and they show what new ones
    show, after each change made while the overview was closed."""
    check(patches.get('keepOverviewViews') == 'on',
          'ui js: the overview\'s views kept between openings: %s' % patches.get('keepOverviewViews'))
    if patches.get('keepOverviewViews') != 'on':
        return
    thumbs = patches.get('keepThumbnails') == 'on'
    check(thumbs, 'ui js: the workspace thumbnails kept between openings: %s' %
          patches.get('keepThumbnails'))
    log('  ui js: openings with the kept views and thumbnails, built anew: %s' % ev(KEEP_COUNTS_JS))
    kept = ev(UI_JS_KEEP + '.kept')
    v = ev(VIEWS_JS)
    monitors = ev('Main.layoutManager.monitors.length')
    check(kept == monitors and v == [0, monitors - 1, 0],
          'ui js: closed, the views kept: %s (%s views as the shell has them)' % (kept, v))

    def shown(what):
        ev('Main.overview.show()')
        if not converge('overview open (%s)' % what, 10, lambda c, u: u['overview']):
            return None
        time.sleep(1.2)
        r = [ev(VIEWS_SHOWN_JS), ev(THUMBS_SHOWN_JS)]
        ev('Main.overview.hide()')
        converge('overview closed (%s)' % what, 10, lambda c, u: not u['overview'])
        time.sleep(1.5)
        return r

    # MISS: why the opening builds new views; THUMBS: the boxes taking
    # their kept thumbnails, and building anew though some were kept
    def same(what, change=None, miss=None, thumbs_took=None, thumbs_missed=0):
        if change:
            change()
            time.sleep(1)
        before = ev(KEEP_COUNTS_JS)
        a = shown(what)
        after = ev(KEEP_COUNTS_JS)
        ev('(() => { %s?.drop(); %s.drop(); return true; })()' % (UI_JS_THUMBS, UI_JS_KEEP))
        time.sleep(1.5)
        b = shown(what + ', built anew')
        (r0, m0), (r1, m1) = before[0], after[0]
        if miss:
            took = r1 == r0 and m1.get(miss, 0) == m0.get(miss, 0) + 1
        else:
            took = r1 == r0 + 1 and m1 == m0
        check(took, 'ui js: %s: the opening %s the kept views (reuses, misses: %s -> %s)' %
              (what, 'built anew instead of' if miss else 'took', before[0], after[0]))
        if thumbs:
            (r0, m0), (r1, m1) = before[1], after[1]
            want = monitors if thumbs_took is None else thumbs_took
            check(r1 - r0 == want and sum(m1.values()) - sum(m0.values()) == thumbs_missed,
                  'ui js: %s: %d boxes took their kept thumbnails, %d built anew '
                  '(reuses, misses: %s -> %s)' % (what, want, thumbs_missed, before[1], after[1]))
        for i, part in enumerate(('views', 'thumbnails')):
            x, y = a and a[i], b and b[i]
            check(x and x == y, 'ui js: %s: the kept %s show what new ones show%s' %
                  (what, part, '' if x == y else ': %s / %s' % (x, y)))
            if x != y:
                log('  kept: %s' % x)
                log('  new:  %s' % y)

    same('as closed')
    k = app('K', 300)
    same('a new window', lambda: converge(
        'window K in the shell', 10, lambda c, u: any(w['title'] == 'K' for w in u['W'])))
    # a workspace more: the thumbnails are built anew; from here the
    # controls' thumbnails are shown (three workspaces)
    same('a window on another workspace', lambda: call(
        'K', 'w.change_workspace_by_index(global.workspace_manager.n_workspaces - 1, false)'),
        thumbs_took=0, thumbs_missed=monitors)
    if thumbs:
        ev('Main.overview.show()')
        converge('overview open (thumbnails shown)', 10, lambda c, u: u['overview'])
        time.sleep(1.2)
        t = ev(THUMBS_SHOWN_JS)
        ev('Main.overview.hide()')
        converge('overview closed (thumbnails shown)', 10, lambda c, u: not u['overview'])
        time.sleep(1.5)
        check(t and t[0][1] and len(t[0][4]) == 3,
              'ui js: the controls\' thumbnails shown, three workspaces: %s' % (t and t[0][:4]))
    # the bottom window of the active workspace on the primary monitor
    # raised (the stacking
    # changed while the overview was closed)
    TOP_JS = ("global.display.sort_windows_by_stacking("
              "global.workspace_manager.get_active_workspace().list_windows()"
              ".filter(w => w.window_type === 0 && !w.minimized &&"
              " w.get_monitor() === Main.layoutManager.primaryIndex)).map(w => w.title)")

    def raise_bottom():
        before = ev(TOP_JS)
        ev("(() => { const w = global.display.list_all_windows().find(x => x.title === %s);"
           " w.raise(); w.focus(global.get_current_time()); return true; })()" % json.dumps(before[0]))
        r = converge('the bottom window raised', 5,
                     lambda c, u: (ev(TOP_JS) or [None])[-1] == before[0])
        check(r and len(before) > 1, 'ui js: the bottom window raised: %s -> %s' % (before, ev(TOP_JS)))
    same('another window raised', raise_bottom)
    same('a window moved and resized',
         lambda: call('K', 'w.move_resize_frame(true, 200, 150, 900, 600)'))
    same('a window minimized', lambda: call('K', 'w.minimize()'))
    same('a window unminimized', lambda: call('K', 'w.unminimize()'))
    k2 = app('K2', 300)
    same('a new window on a shown thumbnail', lambda: converge(
        'window K2 in the shell', 10, lambda c, u: any(w['title'] == 'K2' for w in u['W'])))

    def close(p, title, removed):
        n = ev('global.workspace_manager.n_workspaces')
        p.terminate()
        p.wait()
        converge('window %s gone' % title, 10,
                 lambda c, u: not any(w['title'] == title for w in u['W']))
        if removed:
            converge('its workspace removed', 10,
                     lambda c, u: ev('global.workspace_manager.n_workspaces') == n - 1)
    same('a window closed', lambda: close(k2, 'K2', False))
    same('a window closed, its workspace removed', lambda: close(k, 'K', True),
         thumbs_took=0, thumbs_missed=monitors)
    # the views built anew: the new secondary displays' boxes have nothing
    # kept, the controls' box takes its thumbnails; then the same for the
    # thumbnails
    same('the monitors changed', lambda: ev(UI_JS_KEEP + "._key = 'changed'"), miss='config',
         thumbs_took=1)
    if thumbs:
        same('the thumbnails\' monitor changed', lambda: ev(
            "(() => { for (const b of %s._boxes) b._rtKeptThumbnails.key = 'changed'; return true; })()"
            % UI_JS_THUMBS), thumbs_took=0, thumbs_missed=monitors)
    ev('(() => { %s?.drop(); %s.drop(); return true; })()' % (UI_JS_THUMBS, UI_JS_KEEP))
    time.sleep(1.5)
    check(ev(UI_JS_KEEP + '.kept') == 0 and ev('%s?.kept ?? 0' % UI_JS_THUMBS) == 0 and
          ev(VIEWS_JS) == [0, 0, 0], 'ui js: dropped, nothing kept: %s' % ev(VIEWS_JS))


UI_JS_HIDE_DONE = "%s.stateObj.patch('deferHideDone')" % UI_JS_EXT


def hide_done_checks(patches):
    """The closing's end (Overview._hideDone) run after the closing's last
    frame is painted: the overview closed after it, 'hidden' emitted, a
    show() while it is pending opens the overview again as stock does; left
    out when the shell's _hideDone differs."""
    check(patches.get('deferHideDone') == 'on',
          'ui js: the closing\'s end deferred past its last frame: %s' % patches.get('deferHideDone'))
    if patches.get('deferHideDone') != 'on':
        return
    runs = lambda: ev('(() => { const r = %s.runs; return (r.idle ?? 0) + (r.timeout ?? 0); })()'
                      % UI_JS_HIDE_DONE)
    # a closing: 'hidden' emitted once, after the animation's last frame
    # was painted (from the deferred run), the overview closed for the shell
    before = runs()
    ev("(() => { global._rtHidden = []; const o = Main.overview;"
       " const id = o.connect('hidden', () => { o.disconnect(id);"
       " global._rtHidden.push([%s.pending, o._animationInProgress]); });"
       " o.show(); return true; })()" % UI_JS_HIDE_DONE)
    converge('overview open (deferred end)', 10, lambda c, u: u['overview'])
    time.sleep(1)
    ev('Main.overview.hide()')
    converge('overview closed (deferred end)', 10, lambda c, u: not u['overview'])
    time.sleep(0.5)
    after = runs()
    hidden = ev('global._rtHidden')
    state = ev('[Main.overview.visible, Main.overview._shown, Main.overview._animationInProgress,'
               ' %s.pending]' % UI_JS_HIDE_DONE)
    check(before is not None and after == before + 1 and hidden == [[False, False]] and
          state == [False, False, False, False],
          'ui js: the closing\'s end ran once after its last frame: runs %s -> %s, hidden %s,'
          ' [visible, shown, animating, pending] %s' % (before, after, hidden, state))
    # show() while the end is pending: the overview opens again
    ev("(() => { global._rtPendingShow = null; const p = %s; const o = Main.overview;"
       " const id = GLib.timeout_add(GLib.PRIORITY_HIGH, 1, () => {"
       " if (!p.pending) return GLib.SOURCE_CONTINUE;"
       " global._rtPendingShow = o._animationInProgress; o.show(); return GLib.SOURCE_REMOVE; });"
       " global._rtPendingId = id; return true; })()" % UI_JS_HIDE_DONE)
    ev('Main.overview.show()')
    converge('overview open (show while the end is pending)', 10, lambda c, u: u['overview'])
    time.sleep(1)
    ev('Main.overview.hide()')
    ok = converge('overview reopened (show while the end is pending)', 10,
                  lambda c, u: u['overview'] and ev('global._rtPendingShow') is not None)
    time.sleep(1)
    state = ev('[Main.overview.visible, Main.overview._shown, global._rtPendingShow]')
    check(ok and state == [True, True, True],
          'ui js: a show() while the closing\'s end is pending opens the overview again:'
          ' [visible, shown, animating at the show] %s' % state)
    ev('Main.overview.hide()')
    converge('overview closed (after the pending show)', 10, lambda c, u: not u['overview'])
    time.sleep(1)
    # the shell's _hideDone changed: other arguments or without the steps
    # leave the change out and the overview working; the original installs
    # it again
    def with_done(fn):
        return ev("(() => { const e = %s.stateObj; e.disable();"
                  " const O = Object.getPrototypeOf(Main.overview);"
                  " global._rtOrigDone ??= O._hideDone; O._hideDone = %s;"
                  " e.enable(); const k = e.patch('keepOverviewViews'); if (k) k.active = false;"
                  " return e.patches.deferHideDone; })()" % (UI_JS_EXT, fn))
    r = with_done('function (x) { return global._rtOrigDone.call(this); }')
    check(r and r.startswith('skipped: _hideDone: takes 1 arguments'),
          'ui js: closing end not deferred when _hideDone takes other arguments: %s' % r)
    r = with_done('function () { return global._rtOrigDone.call(this); }')
    check(r and r.startswith('skipped: _hideDone: no '),
          'ui js: closing end not deferred when _hideDone lost its steps: %s' % r)
    ev('Main.overview.show()')
    converge('overview open (closing end not deferred)', 10, lambda c, u: u['overview'])
    time.sleep(1)
    ev('Main.overview.hide()')
    converge('overview closed (closing end not deferred)', 10, lambda c, u: not u['overview'])
    r = with_done('global._rtOrigDone')
    check(r == 'on', 'ui js: closing end deferred again with the original code: %s' % r)
    ev('(() => { const k = %s; if (k) k.active = true; return true; })()' % UI_JS_KEEP)


def hot_corner_check(session):
    """The top left hot corner follows the core pointer's motion: pushed
    against, it opens the overview; the way along the screen's edge does not,
    nor does the pointer resting there when the overview closes. (The UI's
    pointer jumps from where it waited while the core's was on a window.)"""
    if not ev('!!(Main.layoutManager.hotCorners[0] && Main.layoutManager.hotCorners[0]._pressureBarrier)'):
        log('  hot corner: none (the setting, or a panel elsewhere)')
        return

    def move(x, y, n=1):
        for _ in range(n):
            session.NotifyPointerMotionRelative(float(x), float(y))
            time.sleep(0.012)

    def away():
        # from the corner (whatever the pointer's position was) onto the
        # desktop, then the overview closed
        move(-100000, -100000)
        move(400, 300)
        time.sleep(1)
        ev('Main.overview.hide()')
        converge('hot corner: the overview closed, the pointer away', 10, lambda c, u: not u['overview'])
        time.sleep(1)

    def visible(after=1.0):
        time.sleep(after)
        return ev('Main.overview.visible')

    # twice: the UI's pointer waits elsewhere only once the core's has left it
    for i in range(2):
        away()
        move(-10, 0, 45)   # to the left edge, no further than pushing it there
        move(0, -10, 28)   # up it, onto the panel, not to the corner
        check(visible() is False, 'hot corner: up the left edge onto the panel, the overview stays closed %d' % i)
    away()
    move(-10, -7.5, 40)    # into the corner, nothing left to push
    check(visible() is False, 'hot corner: reached slowly, the overview stays closed')
    move(-10, -10, 20)     # pushed on
    check(visible() is True, 'hot corner: pushed against, the overview opens (pointer %s)' %
          ev('global.get_pointer().slice(0, 2)'))
    for i in range(3):
        ev('Main.overview.hide()')
        check(visible(1.5) is False, 'hot corner: closed with the pointer in the corner, it stays closed %d' % i)
        ev('Main.overview.show()')
        check(visible(1.5) is True, 'hot corner: opened again, the pointer still there %d' % i)
    away()
    move(-400, -300)       # one fast motion from the desktop, nothing left to push
    check(visible() is True, 'hot corner: one fast motion into it opens the overview')
    away()
    # the clicks below pass the corner on their way
    ev("new imports.gi.Gio.Settings({schema_id: 'org.gnome.desktop.interface'})"
       ".set_boolean('enable-hot-corners', false)")


def ui_js_checks():
    """mutter-rt's changes to the shell's JS: on, each one off when the
    shell's code differs, the deferred teardown of the overview and its
    views kept between openings, the closing's end after its last frame."""
    patches = ev('%s?.stateObj?.patches ?? null' % UI_JS_EXT)
    if patches:
        keep_checks(patches)
        hide_done_checks(patches)
    # the teardown on its own (the closing's views not kept)
    ev('(() => { const k = %s; if (k) { k.active = false; k.drop(); } return true; })()'
       % UI_JS_KEEP)
    time.sleep(1.5)
    check(patches and patches.get('deferOverviewTeardown') == 'on',
          'ui js: mutter-rt\'s extension loaded in the UI, its patches on: %s' % patches)
    if not patches or patches.get('deferOverviewTeardown') != 'on':
        return
    log('  ui js: overview teardowns by what ran them: %s' %
        ev("%s.stateObj.patch('deferOverviewTeardown').flushes" % UI_JS_EXT))
    monitors = ev('Main.layoutManager.monitors.length')
    # closed: nothing left of the overview's views once the closing's last
    # frame is painted and the shell idle
    v = ev(VIEWS_JS)
    check(v == [0, 0, 0], 'ui js: closed, the overview\'s views torn down after the closing: %s' % v)
    # reopened before the deferred teardown ran (from the 'hidden' signal,
    # before the closing's last frame is painted): the closing's views still
    # there then (the secondary monitors' displays in overviewGroup: stock
    # destroyed them before 'hidden'), the old views go first, one set of
    # views is shown
    ev("(() => { const id = Main.overview.connect('hidden', () => {"
       " Main.overview.disconnect(id);"
       " GLib.idle_add(GLib.PRIORITY_HIGH, () => {"
       " global._rtReopen = [%s.stateObj.patch('deferOverviewTeardown').pending, %s[1]];"
       " Main.overview.show(); return GLib.SOURCE_REMOVE; }); });"
       " Main.overview.show(); return true; })()" % (UI_JS_EXT, VIEWS_JS))
    converge('overview open', 10, lambda c, u: u['overview'])
    time.sleep(1)
    ev('Main.overview.hide()')
    time.sleep(1.5)
    if converge('overview closed and reopened', 10,
                lambda c, u: u['overview'] and ev('global._rtReopen') is not None):
        time.sleep(1)
        at = ev('global._rtReopen')
        v = ev(VIEWS_JS)
        check(at == [monitors, monitors - 1] and v == [monitors, monitors - 1, 0],
              'ui js: reopened before the teardown, one set of views: %s (at the reopening: %s '
              'views pending, %s secondary displays)' % (v, at and at[0], at and at[1]))
    ev('Main.overview.hide()')
    converge('overview closed', 10, lambda c, u: not u['overview'])
    time.sleep(1)
    # the shell's code changed: other source with the same steps leaves the
    # change on; a function the patch wraps taking other arguments, or
    # without the step the patch works with, leaves it out and the shell as
    # it is; installed again once the code is the original
    def with_hide(fn):
        return ev("(() => { const e = %s.stateObj; e.disable();"
                  " const L = Object.getPrototypeOf(Main.layoutManager);"
                  " global._rtOrigHide ??= L.hideOverview; L.hideOverview = %s;"
                  " e.enable(); const k = e.patch('keepOverviewViews'); if (k) k.active = false;"
                  " return e.patches.deferOverviewTeardown; })()" % (UI_JS_EXT, fn))

    def open_close(what):
        ev('Main.overview.show()')
        converge('overview open (%s)' % what, 10, lambda c, u: u['overview'])
        time.sleep(1)
        ev('Main.overview.hide()')
        if converge('overview closed (%s)' % what, 10, lambda c, u: not u['overview']):
            time.sleep(1.5)
            return ev(VIEWS_JS)
        return None

    same = ('function () { /* changed elsewhere */ const g = this.overviewGroup;'
            ' this.overviewGroup.hide(); this.screenTransition.hide();'
            ' this._inOverview = false; this._updateVisibility(); }')
    r = with_hide(same)
    check(r == 'on', 'ui js: installed when the shell\'s code changed around its steps: %s' % r)
    v = open_close('changed code')
    check(v == [0, 0, 0], 'ui js: the overview with the changed code: %s' % v)
    r = with_hide(same.replace('function ()', 'function (animate)'))
    check(r and r.startswith('skipped: hideOverview: takes 1 arguments'),
          'ui js: not installed when a function takes other arguments: %s' % r)
    r = with_hide('function () { return global._rtOrigHide.call(this); }')
    check(r and r.startswith('skipped: hideOverview: no '),
          'ui js: not installed when a function lost the step it works with: %s' % r)
    v = open_close('patch skipped')
    check(v == [0, 0, -1], 'ui js: the overview works as in stock with the patch skipped: %s' % v)
    r = with_hide('global._rtOrigHide')
    check(r == 'on', 'ui js: installed again with the original code: %s' % r)
    ev('(() => { const k = %s; if (k) k.active = true; return true; })()' % UI_JS_KEEP)


def shell_rt_checks():
    """gnome-shell-rt's changes to the shell (a gnome-shell-rt UI, e.g.
    UI_SHELL_BUILD; the stock shell has none: skipped). A theme node
    transition paints its nodes once: the top bar's transitions at the
    overview's openings and closings after the first reuse that painting."""
    renders = re.findall(r'mutter-rt: transition render (hit|miss) (\S*)',
                         open(os.path.join(R, 'core.log'), errors='replace').read())
    if not renders:
        if os.environ.get('UI_SHELL_BUILD'):
            check(False, 'ui shell: gnome-shell-rt (UI_SHELL_BUILD) logs its transitions\' renders')
        else:
            log('  ui shell: the stock gnome-shell, no gnome-shell-rt checks')
        return
    restyle_skip_check()
    restyle_copy_check()
    label_skip_check()
    layout_copy_check()
    paint_state_check()
    panel = collections.Counter(k for k, node in renders if node == 'panel')
    log('  ui shell: transition renders (hit, miss) per node: %s' %
        sorted(collections.Counter((node, k) for k, node in renders).items()))
    # the first transition paints both of the top bar's nodes, every later
    # one (here: one per opening and closing) takes them
    check(panel['miss'] <= 2 and panel['hit'] >= 2,
          'ui shell: the top bar\'s transitions reuse their nodes\' renders: %s' % dict(panel))


# a parent with a child under a stylesheet of the test's: style-changed of
# the child counted for pseudo classes toggled on the parent; the child's
# color read back where a selector names the pseudo class above it; a second
# stylesheet loaded after the first changes (the selector index dropped)
RESTYLE_JS = r'''
(() => {
  const St = imports.gi.St, Gio = imports.gi.Gio;
  const theme = St.ThemeContext.get_for_stage(global.stage).get_theme();
  const f1 = Gio.File.new_for_path('%s/restyle-1.css'), f2 = Gio.File.new_for_path('%s/restyle-2.css');
  theme.load_stylesheet(f1);
  const parent = new St.BoxLayout({style_class: 'rt-restyle-parent'});
  const child = new St.Label({style_class: 'rt-restyle-child', text: 'x'});
  parent.add_child(child);
  Main.uiGroup.add_child(parent);
  child.get_theme_node();
  let n = 0;
  child.connect('style-changed', () => n++);
  const col = () => { const c = child.get_theme_node().get_foreground_color(); return [c.red, c.green, c.blue].join(','); };
  const r = {};
  const toggle = (p, cls) => { n = 0; cls ? parent.add_style_class_name(p) : parent.add_style_pseudo_class(p);
    cls ? parent.remove_style_class_name(p) : parent.remove_style_pseudo_class(p); return n; };
  r.unused = toggle('rtunused', false);
  r.other = toggle('rty', false);
  r.unusedClass = toggle('rt-unused-class', true);
  n = 0; parent.add_style_pseudo_class('rtx'); r.used = n; r.red = col();
  parent.remove_style_pseudo_class('rtx'); r.back = col();
  theme.load_stylesheet(f2);
  parent.add_style_pseudo_class('rtz'); r.blue = col();
  parent.destroy();
  theme.unload_stylesheet(f1);
  theme.unload_stylesheet(f2);
  return JSON.stringify(r);
})()
'''


def restyle_skip_check():
    """gnome-shell-rt: a pseudo class or class that no selector can tell on
    a widget restyles nothing (the dock's container losing :overview at the
    overview's closing restyled its 165 widgets); one a selector names above
    a widget restyles it."""
    with open(os.path.join(R, 'restyle-1.css'), 'w') as f:
        f.write('.rt-restyle-parent:rtx .rt-restyle-child { color: rgb(255, 0, 0); }\n'
                '#rt-restyle-other:rty .rt-restyle-child { color: rgb(0, 255, 0); }\n')
    with open(os.path.join(R, 'restyle-2.css'), 'w') as f:
        f.write('.rt-restyle-parent:rtz .rt-restyle-child { color: rgb(0, 0, 255); }\n')
    r = json.loads(ev(RESTYLE_JS % (R, R)) or '{}')
    log('  ui shell: restyles of the child per toggle on its parent: %s' % r)
    styled = (r.get('red') == '255,0,0' and r.get('back') not in (None, '255,0,0') and
              r.get('blue') == '0,0,255' and r.get('used', 0) > 0)
    check(styled, 'ui shell: a pseudo class a selector names above a widget restyles it, from a '
          'stylesheet loaded later too (red %s, back %s, blue %s)' % (r.get('red'), r.get('back'), r.get('blue')))
    skipped = [r.get(k) for k in ('unused', 'other', 'unusedClass')]
    check(skipped == [0, 0, 0],
          'ui shell: pseudo classes and classes no selector can tell on a widget restyle nothing '
          '(unused, selected on another element only, unused class): %s' % skipped)


# a parent with leaves, one target and a deeper target under a box: the
# class rt-copy-on, named above the targets only, added and removed; the
# targets' and a leaf's colours read back, a leaf's own pseudo class added
# while the parent has the class (its new node's parent chain must have
# it). Then the cost on fresh subtrees of leaves with classes of their own
# (a node is matched once, then interned): the class added with
# add_style_class_name (descendants no selector naming it can select keep
# their matched properties) and with set_style_class_name (no cause: every
# descendant matched, as stock)
RESTYLE_COPY_JS = r'''
(() => {
  const St = imports.gi.St, Gio = imports.gi.Gio, GLib = imports.gi.GLib;
  const theme = St.ThemeContext.get_for_stage(global.stage).get_theme();
  const f = Gio.File.new_for_path('%s/restyle-copy.css');
  theme.load_stylesheet(f);
  const parent = new St.BoxLayout({style_class: 'rt-copy-parent', x: -4000, y: -4000});
  const target = new St.Label({style_class: 'rt-copy-target', text: 't'});
  const box = new St.BoxLayout();
  const deep = new St.Label({style_class: 'rt-copy-deep', text: 'd'});
  box.add_child(deep);
  parent.add_child(target);
  parent.add_child(box);
  const leaves = [];
  for (let i = 0; i < 20; i++) {
    const l = new St.Label({style_class: 'rt-copy-leaf rt-copy-l' + i, text: 'l'});
    leaves.push(l);
    parent.add_child(l);
  }
  Main.uiGroup.add_child(parent);
  for (const a of [target, deep, ...leaves]) a.get_theme_node().get_foreground_color();
  const col = a => { const c = a.get_theme_node().get_foreground_color(); return [c.red, c.green, c.blue].join(','); };
  const r = {};
  r.leafBefore = col(leaves[0]);
  parent.add_style_class_name('rt-copy-on');
  r.target = col(target); r.deep = col(deep); r.leaf = col(leaves[0]);
  leaves[1].add_style_pseudo_class('rtpick');
  r.picked = col(leaves[1]);
  leaves[1].remove_style_pseudo_class('rtpick');
  parent.remove_style_class_name('rt-copy-on');
  r.targetBack = col(target); r.deepBack = col(deep);
  parent.destroy();
  // the cost is a node's first match (interned nodes are kept): fresh
  // subtrees, leaves of their own classes, one change each, the best of 3
  const fresh = tag => {
    const p = new St.BoxLayout({style_class: 'rt-copy-parent', x: -4000, y: -4000});
    for (let i = 0; i < %d; i++)
      p.add_child(new St.Label({style_class: 'rt-copy-leaf rt-copy-' + tag + '-' + i, text: 'l'}));
    Main.uiGroup.add_child(p);
    for (const c of p.get_children()) c.get_theme_node().get_foreground_color();
    return p;
  };
  const time = (tag, fn) => { let best = 1e9;
    for (let k = 0; k < 3; k++) { const p = fresh(tag + k); const t0 = GLib.get_monotonic_time(); fn(p);
      best = Math.min(best, GLib.get_monotonic_time() - t0); p.destroy(); }
    return best; };
  r.addUs = time('a', p => p.add_style_class_name('rt-copy-on'));
  r.setUs = time('s', p => p.set_style_class_name('rt-copy-parent rt-copy-on'));
  theme.unload_stylesheet(f);
  return JSON.stringify(r);
})()
'''


def restyle_copy_check():
    """gnome-shell-rt: a class added to or removed from a widget restyles
    its subtree, but descendants that no selector naming the class can
    select keep their matched properties instead of matching every selector
    again (the dock's container gaining and losing .overview, selected only
    on the dock's background, restyled its 165 widgets: 9-35 ms at the
    first opening and closing). The descendants it selects, deeper ones
    too, change; a leaf's later restyle sees the class above it."""
    with open(os.path.join(R, 'restyle-copy.css'), 'w') as f:
        f.write('.rt-copy-parent.rt-copy-on .rt-copy-target { color: rgb(255, 0, 0); }\n'
                '.rt-copy-parent.rt-copy-on .rt-copy-deep { color: rgb(0, 255, 0); }\n'
                '.rt-copy-parent.rt-copy-on .rt-copy-leaf:rtpick { color: rgb(0, 0, 255); }\n')
    r = json.loads(ev(RESTYLE_COPY_JS % (R, 600)) or '{}')
    log('  ui shell: restyle below a class change: %s' % r)
    check(r.get('target') == '255,0,0' and r.get('deep') == '0,255,0' and r.get('picked') == '0,0,255'
          and r.get('leaf') == r.get('leafBefore') and r.get('targetBack') not in (None, '255,0,0')
          and r.get('deepBack') not in (None, '0,255,0'),
          'ui shell: a class a selector names above widgets restyles them, deeper ones too, and a '
          'leaf\'s own later change sees it (target %s, deep %s, picked %s, leaf %s, back %s %s)' %
          (r.get('target'), r.get('deep'), r.get('picked'), r.get('leaf'), r.get('targetBack'),
           r.get('deepBack')))
    add, full = r.get('addUs', 0), r.get('setUs', 0)
    check(full > 0 and add < full * 0.6,
          'ui shell: descendants a class cannot select keep their matched properties: 600 leaves '
          'restyled in %d us, matched again (set_style_class_name) in %d us' % (add, full))


# a parent with a child whose background is prerendered (a gradient), on
# screen; classes of the parent toggled, each change then a frame
PAINT_STATE_JS = r'''
(() => {
  const St = imports.gi.St, Gio = imports.gi.Gio;
  const theme = St.ThemeContext.get_for_stage(global.stage).get_theme();
  const f = Gio.File.new_for_path('%s/paint-state.css');
  theme.load_stylesheet(f);
  const parent = new St.BoxLayout({style_class: 'rt-ps-parent', x: 40, y: 200});
  const child = new St.Widget({style_class: 'rt-ps-child', width: 60, height: 30});
  parent.add_child(child);
  Main.uiGroup.add_child(parent);
  global._rtPs = {theme, f, parent, child};
  return true;
})()
'''


def paint_state_check():
    """gnome-shell-rt: a widget whose style changes to a node that paints
    the same keeps its paint state (the panel's buttons under the top bar's
    :overview at every opening and closing: the quick settings button's
    background was prerendered again through cairo in each transition's
    first frame); a change that paints differently makes it again, a
    background image only one node has too (st_theme_node_paint_equal
    counts that as equal)."""
    with open(os.path.join(R, 'paint-state.svg'), 'w') as f:
        f.write('<svg xmlns="http://www.w3.org/2000/svg" width="8" height="8">'
                '<rect width="8" height="8" fill="#c03"/></svg>\n')
    with open(os.path.join(R, 'paint-state.css'), 'w') as f:
        f.write('.rt-ps-child { border-radius: 6px; background-gradient-direction: vertical;\n'
                '  background-gradient-start: rgb(40, 80, 120); background-gradient-end: rgb(10, 20, 30); }\n'
                '.rt-ps-parent.rt-ps-same .rt-ps-child { color: rgb(255, 0, 0); }\n'
                '.rt-ps-parent.rt-ps-color .rt-ps-child { background-gradient-end: rgb(0, 255, 0); }\n'
                '.rt-ps-parent.rt-ps-img .rt-ps-child { background-image: url("%s/paint-state.svg"); }\n' % R)
    core = os.path.join(R, 'core.log')

    def states():
        return re.findall(r'mutter-rt: paint state (kept|rendered) \[\S+ StWidget\S*\.rt-ps-child',
                          open(core, errors='replace').read())

    def step(js):
        n = len(states())
        ev('(() => { const p = global._rtPs; %s; p.child.queue_redraw(); return true; })()' % js)
        time.sleep(0.4)
        return dict(collections.Counter(states()[n:]))

    n = len(states())
    ev(PAINT_STATE_JS % R)
    time.sleep(0.4)
    r = {'first': dict(collections.Counter(states()[n:]))}
    for cls in ('same', 'color', 'img'):
        r[cls] = step("p.parent.add_style_class_name('rt-ps-%s')" % cls)
        r[cls + 'Back'] = step("p.parent.remove_style_class_name('rt-ps-%s')" % cls)
    ev('(() => { const p = global._rtPs; p.parent.destroy(); p.theme.unload_stylesheet(p.f); '
       'delete global._rtPs; return true; })()')
    log('  ui shell: the child\'s paint states (kept, rendered) per change of its parent: %s' % r)
    check(r['first'].get('rendered', 0) >= 1,
          'ui shell: the paint state check\'s widget painted: %s' % r['first'])
    check(all(r[k].get('kept', 0) >= 1 and not r[k].get('rendered') for k in ('same', 'sameBack')),
          'ui shell: a style change to a node that paints the same keeps the paint state: %s, back %s'
          % (r['same'], r['sameBack']))
    check(all(r[k].get('rendered', 0) >= 1 and not r[k].get('kept') for k in ('color', 'img')),
          'ui shell: a style change that paints differently makes the paint state again (another '
          'gradient %s, a background image %s)' % (r['color'], r['img']))


LABEL_JS = r'''(() => {
  const items = [];
  const walk = a => { if (a.label && typeof a.hideLabel === 'function') items.push(a);
                      for (const c of a.get_children()) walk(c); };
  walk(Main.overview.dash);
  const eases = items.map(() => 0);
  items.forEach((it, i) => { it.label.ease = function (...a) {
    eases[i]++; return Object.getPrototypeOf(this).ease.apply(this, a); }; });
  const shown = items.findIndex(it => it._labelText);
  if (shown >= 0) items[shown].showLabel();
  const visible = items.map(it => it.label.visible);
  eases.fill(0);
  Main.overview.hide();
  items.forEach(it => delete it.label.ease);
  global._rtLabelShown = shown >= 0 ? items[shown].label : null;
  return JSON.stringify({n: items.length, shown, visible, eases});
})()'''


def label_skip_check():
    """gnome-shell-rt: at the overview's closing every dash item hides its
    label ('hiding'); a hidden label is not eased out again, a shown one
    is."""
    ev('Main.overview.show()')
    converge('overview open (dash labels)', 10, lambda c, u: u['overview'])
    time.sleep(1)
    r = json.loads(ev(LABEL_JS) or '{}')
    converge('overview closed (dash labels)', 10, lambda c, u: not u['overview'])
    time.sleep(0.5)
    gone = ev('global._rtLabelShown ? !global._rtLabelShown.visible : null')
    log('  ui shell: dash labels at the closing: %s, the shown one hidden after: %s' % (r, gone))
    eases, shown = r.get('eases', []), r.get('shown', -1)
    check(len(eases) > 1 and shown >= 0 and r['visible'][shown] and eases[shown] == 1 and gone is True,
          'ui shell: a shown dash label eases out at the closing and ends hidden (%s items, shown %s)'
          % (len(eases), shown))
    others = [e for i, e in enumerate(eases) if i != shown]
    check(others and not any(others),
          'ui shell: hidden dash labels are not eased at the closing: %s' % others)


# the boxed copies (Mtk.Rectangle, Clutter.ActorBox) made from JS, counted
# per calling file (the stack's first frame): installed, one copy of our own
# (the counting works), the overview's closing, removed at RT_COPY_STOP
COPY_COUNT_JS = r'''(() => {
  const counts = {}, orig = [];
  for (const proto of [imports.gi.Mtk.Rectangle.prototype, imports.gi.Clutter.ActorBox.prototype]) {
    const copy = proto.copy;
    orig.push([proto, copy]);
    proto.copy = function (...a) {
      const m = /@(resource:\/\/\/\S+?\.js):/.exec(new Error().stack.split('\n')[1] || '');
      const k = m ? m[1].replace(/.*\//, '') : 'other';
      counts[k] = (counts[k] || 0) + 1;
      return copy.apply(this, a);
    };
  }
  new (imports.gi.Mtk.Rectangle)().copy();
  global._rtCopyCounts = counts;
  global._rtCopyStop = () => orig.forEach(([p, c]) => (p.copy = c));
  Main.overview.hide();
  return true;
})()'''


def layout_copy_check():
    """gnome-shell-rt: the overview's layouts make no boxed copies per frame
    of a transition: none from workspace.js (its preferred size read the
    work area through a copy, its allocation kept a copy of the copy the
    getter returns), overviewControls.js and workspacesView.js (each state's
    workspaces box was a copy of the allocation box) through a closing."""
    ev('Main.overview.show()')
    converge('overview open (layout copies)', 10, lambda c, u: u['overview'])
    time.sleep(1)
    ev(COPY_COUNT_JS)
    converge('overview closed (layout copies)', 10, lambda c, u: not u['overview'])
    time.sleep(0.3)
    counts = json.loads(ev('(() => { global._rtCopyStop(); return JSON.stringify(global._rtCopyCounts); })()')
                        or '{}')
    log('  ui shell: boxed copies from JS through a closing, per file: %s' % counts)
    check(counts.get('other', 0) >= 1, 'ui shell: the copy count sees a copy made from JS: %s' % counts)
    for f in ('workspace.js', 'overviewControls.js', 'workspacesView.js'):
        check(counts.get(f, 0) == 0,
              'ui shell: %s makes no boxed copies through a closing: %s' % (f, counts.get(f, 0)))


# ---- KMS outputs (--kms): vkms hot plug, the core's DisplayConfig ----

def vkms(*a):
    """tools/verification/kms-vm/vkms.sh on the guest's device (KMS_VKMS)."""
    r = subprocess.run(['sh', os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                           '..', 'kms-vm', 'vkms.sh')] +
                       [a[0], os.environ.get('KMS_VKMS', 'rt')] + [str(x) for x in a[1:]],
                       capture_output=True, text=True, timeout=30)
    return r.returncode == 0


def display_config(method, args=None):
    """org.gnome.Mutter.DisplayConfig of the core (its names come first on
    the session bus; the UI's queue behind them)."""
    from gi.repository import Gio, GLib
    conn = Gio.DBusConnection.new_for_address_sync(
        UI_BUS, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
    try:
        r = conn.call_sync('org.gnome.Mutter.DisplayConfig', '/org/gnome/Mutter/DisplayConfig',
                           'org.gnome.Mutter.DisplayConfig', method,
                           GLib.Variant('(uua(iiduba(ssa{sv}))a{sv})', args) if args else None,
                           None, Gio.DBusCallFlags.NONE, 10000, None)
        return r.unpack()
    finally:
        conn.close_sync(None)


VARIABLE_MODES = set()


def outputs_state():
    """(serial, {connector: (current mode, [modes])}, [(x, y, [connectors])]);
    a mode is (id, width, height, refresh)."""
    serial, monitors, logical, _ = display_config('GetCurrentState')
    mons = {}
    for spec, modes, _ in monitors:
        ms = [(m[0], m[1], m[2], m[3]) for m in modes]
        cur = [(m[0], m[1], m[2], m[3]) for m in modes if m[6].get('is-current')]
        VARIABLE_MODES.update(m[0] for m in modes if m[6].get('refresh-rate-mode') == 'variable')
        mons[spec[0]] = (cur[0] if cur else None, ms)
    lms = sorted((lm[0], lm[1], [c[0] for c in lm[5]]) for lm in logical)
    return serial, mons, lms


def apply_outputs(serial, layout):
    """LAYOUT: [(x, connector, mode id)] in a row, the first one primary;
    temporary (method 1), no confirmation dialog in a test."""
    display_config('ApplyMonitorsConfig',
                   (serial, 1, [(x, 0, 1.0, 0, i == 0, [(c, mode, {})])
                                for i, (x, c, mode) in enumerate(layout)], {}))


def core_monitors(c):
    """The core's monitors from rt-mirror-dump: [[x, y, w, h], ...], refreshes."""
    geo = [[int(v) for v in m.split()[:4]] for m in c['M']]
    return geo, [float(m.split()[5]) for m in c['M']]


def cadence_log(path):
    """rt-cadence's presentations: [(presented_ns, refresh_ns, msc)]."""
    out = []
    for line in open(path, errors='replace'):
        p = line.split()
        if p and p[0] == 'P':
            out.append((int(p[2]), int(p[3]), int(p[4])))
    return sorted(out)


def host_steal():
    """In the KMS VM: [(ns, steal_ns)], when the host's time taken from the
    vCPUs grew (kms-vm/guest.sh); [] elsewhere."""
    path = os.path.join(os.environ.get('KMS_VM_OUT', ''), 'steal.log')
    if not os.environ.get('KMS_VM_OUT') or not os.path.exists(path):
        return []
    out = []
    for line in open(path):
        p = line.split()
        if len(p) == 2:
            out.append((int(p[0]), int(p[1])))
    return out


def host_took(steal, a_ns, b_ns):
    """Did the host take a vCPU between two frames (a refresh's margin: the
    steal is counted in clock ticks, seen up to a tick late)? A frame late
    then is the host's, not the compositor's."""
    if not steal:
        return False
    times = [t for t, _ in steal]
    lo = bisect.bisect_left(times, a_ns - 20_000_000)
    hi = bisect.bisect_right(times, b_ns + 20_000_000)
    before = steal[lo - 1][1] if lo > 0 else steal[0][1]
    return hi > lo and steal[hi - 1][1] > before


def outputs_checks():
    """The core on KMS outputs follows their mode changes and hot plugs, and
    the UI process its monitors (mirrored, a layer pair each), while an
    application on the first output keeps being shown at its refresh."""
    n0 = len(core_state()['M'])
    mons_ok = lambda c, u: core_monitors(c)[0] == u['mons']
    converge('outputs: the shell has the core\'s monitors', 10, mons_ok)
    o_log = os.path.join(R, 'outputs-cadence.log')
    o = app('O', 45, 'outputs-cadence.log')
    converge('outputs: application window O', 10, lambda c, u: ui_win(u, 'O'))
    call('O', 'w.move_to_monitor(0)')
    converge('outputs: O on the first output', extra=lambda c, u: ui_win(u, 'O')['mon'] == 0)
    time.sleep(2)
    events = []

    # a mode of another refresh rate on the first output (the one farthest
    # from the current: vkms has no EDID, its modes are DMT ones of up to
    # 60 Hz, 800x600@56 among them), another size on the second
    serial, mons, lms = outputs_state()
    first, second = lms[0][2][0], lms[1][2][0]
    cur0, modes0 = mons[first]
    cur1, modes1 = mons[second]
    other_rate = [m for m in modes0 if abs(m[3] - cur0[3]) > 1 and m[0] not in VARIABLE_MODES]
    smaller = [m for m in modes1 if m[1] < cur1[1] and m[2] < cur1[2] and m[0] not in VARIABLE_MODES]
    if check(other_rate and smaller, 'outputs: modes to switch to (%s: %d of another rate than '
             '%.2f; %s: %d smaller)' % (first, len(other_rate), cur0[3], second, len(smaller))):
        new0 = max(other_rate, key=lambda m: abs(m[3] - cur0[3]))
        new1 = max(smaller, key=lambda m: (m[1] * m[2], m[3]))
        events.append(('mode', time.monotonic_ns(), new0[3]))
        apply_outputs(serial, [(0, first, new0[0]), (new0[1], second, new1[0])])
        r = converge('mode change: the shell follows the core (%dx%d@%.2f, %dx%d@%.2f)' %
                     (new0[1], new0[2], new0[3], new1[1], new1[2], new1[3]), 15,
                     lambda c, u: mons_ok(c, u) and u['mons'][0][2:] == [new0[1], new0[2]] and
                     u['mons'][1][2:] == [new1[1], new1[2]])
        if r:
            log('  core monitors after the mode change: %s' % r[0]['M'])
        time.sleep(3)
        serial, _, _ = outputs_state()
        events.append(('mode back', time.monotonic_ns(), cur0[3]))
        apply_outputs(serial, [(0, first, cur0[0]), (cur0[1], second, cur1[0])])
        converge('mode change back', 15,
                 lambda c, u: mons_ok(c, u) and u['mons'][0][2:] == [cur0[1], cur0[2]] and
                 u['mons'][1][2:] == [cur1[1], cur1[2]])
        time.sleep(2)

    # hot plug: the second output unplugged and back, a third one plugged in
    pid = ui_pids()[-1]
    for what, a, n in (('unplug', (1, 'off'), n0 - 1), ('plug', (1, 'on'), n0),
                       ('plug a new output', (n0, 'on'), n0 + 1),
                       ('unplug it', (n0, 'off'), n0)):
        events.append((what, time.monotonic_ns(), 0))
        if not check(vkms('plug', *a), 'hot plug: %s (connector %d %s)' % (what, a[0], a[1])):
            continue
        converge('hot plug: %s, the shell has the core\'s %d monitors' % (what, n), 15,
                 lambda c, u: len(c['M']) == n and mons_ok(c, u))
        time.sleep(2)
    check(ui_pids()[-1] == pid, 'hot plug: the same UI process throughout')
    converge('hot plug: O still on the first output', extra=lambda c, u: ui_win(u, 'O')['mon'] == 0)

    o.wait(60)
    P = cadence_log(o_log)
    if not check(len(P) > 100, 'outputs: O presented %d frames' % len(P)):
        return
    # every event: O shown again soon after it; the longest gap around it
    for what, t, rate in events:
        after = [p for p in P if p[0] > t]
        before = [p for p in P if p[0] <= t]
        gap = (after[0][0] - before[-1][0]) / 1e6 if after and before else -1
        nxt = [p for p in after if p[0] > t + 1.5e9]
        check(after and gap < 1000, 'outputs: O shown again after "%s" (gap %.1f ms)' % (what, gap))
        if rate and nxt:
            # the refresh after the switch: the presentation feedback's
            got = 1e9 / nxt[0][1]
            check(abs(got - rate) < 0.5, 'outputs: O at %.2f Hz after "%s" (%.2f Hz)' % (rate, what, got))
    # the steady parts: from 1.5 s after an event until the next event. Every
    # pair of frames inside one part counts (a stall too); pairs across an
    # event do not. The VM renders in software on a few vCPUs, scheduled by
    # a host that runs other work: missed refreshes are noise there (12 to
    # 40 of ~2100 seen) and only reported; a stall fails. Frame timing proper
    # is gated by the host checks, not here. Pairs while the host took a
    # vCPU (steal) do not count: at load 50-60 it stopped the guest for
    # 100+ ms.
    steal = host_steal()
    edges = sorted(t for _, t, _ in events)
    bounds = [P[0][0]] + edges + [P[-1][0] + 1]
    missed = frames = took = 0
    longest = 0.0
    for lo, hi in zip(bounds, bounds[1:]):
        part = [p for p in P if lo + (1.5e9 if lo in edges else 0) <= p[0] < hi]
        frames += len(part)
        for a, b in zip(part, part[1:]):
            if b[2] - a[2] > 1 and host_took(steal, a[0], b[0]):
                took += 1
                continue
            missed += max(0, b[2] - a[2] - 1)
            longest = max(longest, (b[0] - a[0]) / 1e6)
    print('  outputs: O missed %d refreshes in %d steady frames '
          '(%d late frames while the host took a vCPU left out)' % (missed, frames, took))
    check(0 < longest < 100,
          'outputs: O never stalled in the steady parts (longest interval %.1f ms)'
          % longest)


def vrr_events(t0):
    """vrr-shim's VRR_ENABLED changes since T0 (ns): [(ns, crtc, value)]."""
    out = []
    for m in re.finditer(r'vrr-shim: crtc (\d+) VRR_ENABLED (\d) at (\d+)',
                         open(os.path.join(R, 'core.log'), errors='replace').read()):
        if int(m.group(3)) > t0:
            out.append((int(m.group(3)), int(m.group(1)), int(m.group(2))))
    return out


def vrr_checks():
    """VRR (--vrr): the first output in its variable refresh rate mode, a
    fullscreen application there turns VRR on (mutter's frame sync: the
    view's frame clock in variable mode), the UI's frames still paced by the
    core (the overview opening and closing over it), and VRR off again
    when the application leaves fullscreen."""
    serial, mons, lms = outputs_state()
    first = lms[0][2][0]
    cur0, modes0 = mons[first]
    var = [m for m in modes0 if m[0] in VARIABLE_MODES and m[1:3] == cur0[1:3]]
    if not check(var, 'vrr: %s has a variable refresh rate mode at %dx%d (%d of %d modes)' %
                 (first, cur0[1], cur0[2], len(var), len(modes0))):
        return
    layout = [(0, first, var[0][0])]
    x = cur0[1]
    for lm in lms[1:]:
        c = lm[2][0]
        layout.append((x, c, mons[c][0][0]))
        x += mons[c][0][1]
    apply_outputs(serial, layout)
    converge('vrr: the variable mode applied, the shell follows', 15,
             lambda c, u: core_monitors(c)[0] == u['mons'])
    v_log = os.path.join(R, 'vrr-cadence.log')
    t0 = time.monotonic_ns()
    v = app('V', 25, 'vrr-cadence.log')
    converge('vrr: application window V', 10, lambda c, u: ui_win(u, 'V'))
    call('V', 'w.move_to_monitor(0)')
    converge('vrr: V on the first output', extra=lambda c, u: ui_win(u, 'V')['mon'] == 0)
    call('V', 'w.make_fullscreen()')
    converge('vrr: V fullscreen', extra=lambda c, u: ui_win(u, 'V')['fs'])
    end = time.monotonic() + 5
    while time.monotonic() < end and not any(e[2] == 1 for e in vrr_events(t0)):
        time.sleep(0.1)
    on = [e for e in vrr_events(t0) if e[2] == 1]
    check(on, 'vrr: VRR on for the fullscreen application: %s' % on[:2])
    time.sleep(3)
    timeouts0 = frame_timeouts()
    t_ov = time.monotonic_ns()
    ev('Main.overview.show()')
    converge('vrr: the overview opens over the fullscreen application', 10,
             lambda c, u: u['overview'])
    time.sleep(1.5)
    ev('Main.overview.hide()')
    converge('vrr: and closes', 10, lambda c, u: not u['overview'])
    t_ov_end = time.monotonic_ns()
    check(frame_timeouts() - timeouts0 == 0,
          'vrr: every UI frame paced by the core (%d by the timeout)' % (frame_timeouts() - timeouts0))
    time.sleep(3)
    t_off = time.monotonic_ns()
    call('V', 'w.unmake_fullscreen()')
    converge('vrr: V leaves fullscreen', extra=lambda c, u: not ui_win(u, 'V')['fs'])
    end = time.monotonic() + 5
    while time.monotonic() < end and not any(e[2] == 0 for e in vrr_events(t_off)):
        time.sleep(0.1)
    check(any(e[2] == 0 for e in vrr_events(t_off)),
          'vrr: VRR off when no surface is fullscreen: %s' % vrr_events(t_off)[:2])
    v.wait(40)
    P = cadence_log(v_log)
    if not check(len(P) > 100, 'vrr: V presented %d frames' % len(P)):
        return
    # with VRR on and no overview: a frame of V every refresh of the
    # device (vkms keeps its fixed rate) but for one in a hundred
    on_t = on[0][0] if on else t0
    span = [p for p in P if on_t + 0.5e9 < p[0] < t_ov or t_ov_end + 1.5e9 < p[0] < t_off]
    # pairs while the host took a vCPU do not count (as in outputs_checks)
    steal = host_steal()
    took = [(a, b) for a, b in zip(P, P[1:]) if b[2] - a[2] > 1 and host_took(steal, a[0], b[0])]
    took_set = set(took)
    missed = sum(max(0, b[2] - a[2] - 1) for a, b in zip(span, span[1:])
                 if b[0] - a[0] < 1e9 and (a, b) not in took_set)
    gaps = [round((b[0] - a[0]) / 1e6, 1) for a, b in zip(P, P[1:]) if (a, b) not in took_set]
    log('  vrr: longest intervals of V (ms): %s (%d late frames while the host took a vCPU left out)'
        % (sorted(gaps)[-5:], len(took)))
    check(missed <= len(span) // 100 + 1,
          'vrr: V missed %d refreshes in %d frames with VRR on' % (missed, len(span)))
    check(max(gaps) < 500, 'vrr: V never stalled (longest interval %.1f ms)' % max(gaps))
    # the outputs as they were
    serial, _, _ = outputs_state()
    apply_outputs(serial, [(0, first, cur0[0])] + layout[1:])
    converge('vrr: the fixed mode back', 15, lambda c, u: core_monitors(c)[0] == u['mons'])


def monitor_index_check():
    x = app('X')
    end = time.monotonic() + 20
    while time.monotonic() < end and not (ev(win('X') + ' != null') is True):
        time.sleep(0.2)
    check(ev(win('X') + ' != null') is True, 'monitor index: window X mirrored in the shell')
    n_ui = ev('Main.layoutManager.monitors.length')
    other = os.path.join(R, 'index.cmd')
    os.mkfifo(other)
    spawn([os.path.join(B, 'rt-mirror-dump'), other, os.path.join(R, 'index.out')],
          'index.log', env=ENV)
    time.sleep(0.5)
    with open(other, 'w') as f:
        f.write('win X monitor 1\n')
        f.flush()
        end = time.monotonic() + 10
        c = None
        while time.monotonic() < end:
            c = core_state()
            w = c and [cw for cw in c['W'].values() if cw['title'] == 'X']
            if w and w[0]['mon'] == '1':
                break
            time.sleep(0.2)
        check(c and len(c['M']) == 2 and n_ui == 1,
              'monitor index: the core has 2 monitors, the shell %s' % n_ui)
        check(w and w[0]['mon'] == '1', 'monitor index: X on the core\'s monitor 1')
        time.sleep(1)
        f.write('quit\n')
    check(ev('global.display.list_all_windows().some(w => w.title == "X" && w.get_monitor() == 0)')
          is True, 'monitor index: the shell keeps X on its only monitor')
    m = re.findall(r'CRITICAL[^\n]*', core_log())
    check(not m, 'monitor index: no criticals: %s' % m[:2])
    x.terminate()


# ---- setup ----

# XDG_CURRENT_DESKTOP: a GNOME session's overrides apply (dynamic workspaces)
ENV = dict(os.environ, XDG_RUNTIME_DIR=RUN, WAYLAND_DISPLAY=DISPLAY,
           GSETTINGS_SCHEMA_DIR=schemas(), XDG_CURRENT_DESKTOP='GNOME')
ENV.pop('DISPLAY', None)
ENV['DBUS_SESSION_BUS_ADDRESS'] = bus(ENV)
UI_BUS = ENV['DBUS_SESSION_BUS_ADDRESS']
# an empty system bus (no logind: gnome-shell uses its dummy login manager);
# with --kms the core keeps the caller's, which has the (mocked) logind
SYSTEM_BUS = os.environ.get('DBUS_SYSTEM_BUS_ADDRESS')
ENV['DBUS_SYSTEM_BUS_ADDRESS'] = bus(ENV)

# the UI: the system gnome-shell on this build's libmutter (the private
# libraries and typelibs: run.sh --ui-libs)
if not os.path.realpath('/usr/lib/x86_64-linux-gnu/mutter-18/Meta-18.typelib').startswith(B):
    log('run in the container with --ui-libs (tools/verification/rt-test/run.sh)')
    sys.exit(2)
# all of them: the build's libraries find each other through $ORIGIN, which
# is wrong behind the links
libdirs = [os.path.join(B, d) for d in ('src', 'clutter/clutter', 'cogl/cogl',
                                        'cogl/cogl-pango', 'mtk/mtk')]
# a gnome-shell build in place of the image's (run.sh UI_SHELL_BUILD): its
# libraries' $ORIGIN does not lead to the mounted ones
if os.environ.get('UI_SHELL_BUILD'):
    libdirs.append('/usr/lib/gnome-shell')
    log('  the UI: gnome-shell from %s' % os.environ['UI_SHELL_BUILD'])
# MONITOR_SIZE: the virtual monitors' size (e.g. 3840x2160 for the 4K UI latency)
mon = '%s@%d' % (os.environ.get('MONITOR_SIZE', '1920x1080'), RATE)
# UI_WRAP: e.g. "gdb -batch -ex run -ex bt --args" (core.log has the trace)
ui_cmd = os.environ.get('UI_WRAP', '').split() + ['env', '-u', 'WAYLAND_DISPLAY', '-u', 'LD_PRELOAD',
          'DBUS_SESSION_BUS_ADDRESS=' + UI_BUS,
          'DBUS_SYSTEM_BUS_ADDRESS=' + ENV['DBUS_SYSTEM_BUS_ADDRESS'],
          'LD_LIBRARY_PATH=' + ':'.join(libdirs),
          # gnome-shell-rt: its theme node transitions' renders and its widgets'
          # paint states logged (shell_rt_checks)
          'MUTTER_RT_SHELL_DEBUG=' + ','.join(filter(None, [os.environ.get('MUTTER_RT_SHELL_DEBUG'),
                                                           'transitions', 'paint-states'])),
          '/usr/bin/gnome-shell', '--headless', '--wayland', '--no-x11', '--unsafe-mode',
          '--wayland-display=rt-ui',
          # the shell's animations, which it turns off on software rendering
          # (the container's): the cadence check
          '--force-animations']
# mutter-rt's changes to the shell's JS (data/rt-ui-shell): a mode extension
# of the UI
data = os.path.join(R, 'rt-ui-data')
mode = subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                    '..', '..', '..', 'data', 'rt-ui-shell',
                                                    'rt-ui-shell-data.py'), '', data],
                      capture_output=True, text=True, check=True).stdout.strip()
at = ui_cmd.index('/usr/bin/gnome-shell')
ui_cmd[at:at] = ['XDG_DATA_DIRS=%s:%s' % (data, os.environ.get('XDG_DATA_DIRS', '/usr/local/share:/usr/share'))]
ui_cmd += ['--mode=' + mode]
# UI_OWN_MONITORS=1: the UI's own virtual monitors (not the core's mirrored)
# (env's assignments after its options: "env A=1 -u X" runs a command "-u")
own_monitors = 1 if MONITOR_INDEX else 2 if os.environ.get('UI_OWN_MONITORS') == '1' else 0
if own_monitors:
    at = ui_cmd.index('DBUS_SESSION_BUS_ADDRESS=' + UI_BUS)
    ui_cmd[at:at] = ['MUTTER_RT_UI_MONITORS=0']
    ui_cmd += ['--virtual-monitor', mon] * own_monitors

core_env = dict(ENV, MUTTER_RT_UI_ANY_CLIENT='1', MUTTER_RT_UI_TIMEOUT_MS='10000',
                MUTTER_RT_UI_COMMAND=' '.join(ui_cmd), MUTTER_DEBUG='render')
core_env.pop('WAYLAND_DISPLAY')
if CLONES:
    CLONES_DUMP = os.path.join(R, 'frames')
    os.makedirs(CLONES_DUMP)
    core_env['MUTTER_RT_CORE_FRAME_DUMP'] = CLONES_DUMP
if KMS:
    if not SYSTEM_BUS:
        log('--kms: no DBUS_SYSTEM_BUS_ADDRESS with logind (run under meta-dbus-runner.py --kvm)')
        sys.exit(2)
    core_env['DBUS_SYSTEM_BUS_ADDRESS'] = SYSTEM_BUS
    core_args = []
    if VRR:
        core_env['LD_PRELOAD'] = os.path.join(B, 'vrr-shim.so')
else:
    core_args = ['--headless', '--virtual-monitor', mon, '--virtual-monitor', mon]
try:
    core = spawn(os.environ.get('CORE_WRAP', '').split() +
                 [M, '--mutter-plugin=' + os.path.join(B, 'src/compositor/plugins/librt.so'),
                  '--wayland', '--no-x11', '--wayland-display=' + DISPLAY] + core_args,
                 'core.log', env=core_env)

    if not check(wait_shell(90), 'the core started gnome-shell in the UI role'):
        # the totals line and status here: the ones after the try are not reached
        log('%d failed' % len(FAILED))
        raise SystemExit(1)
    UI_STARTS[0] = len(ui_pids())
    if MONITOR_INDEX:
        monitor_index_check()
        log('%d failed' % len(FAILED) if FAILED else 'all passed')
        sys.exit(1 if FAILED else 0)
    if CLONES:
        clones_check()
        log('%d failed' % len(FAILED) if FAILED else 'all passed')
        sys.exit(1 if FAILED else 0)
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
    r = req('A', 'w.maximize()', 'maximize',
            lambda c, u: ui_win(u, 'A')['maxh'] and ui_win(u, 'A')['maxv'] and
            ui_win(u, 'A')['frame'] == u['area'])
    if r:
        c, u = r
        check(ui_win(u, 'A')['frame'] == u['area'] and u['area'][1] > 0,
              'struts: the shell\'s panel is the core\'s work area (frame %s, work area %s)' %
              (ui_win(u, 'A')['frame'], u['area']))
    req('A', 'w.unmaximize()', 'unmaximize',
        lambda c, u: not ui_win(u, 'A')['maxh'])
    # the overview of the shell's start out of the way (a session's desktop)
    ev('Main.overview.hide()')
    converge('overview closed before fullscreen', 10, lambda c, u: not u['overview'])
    # a window of the UI's own, as the desktop icons' (a Wayland client of
    # the shell, maximized and kept at the bottom of its layer): the mirrors'
    # stacking leaves it there, under a fullscreen window, which then hides
    # the panel (and the dock) as in a stock session
    spawn_local_js = ('(() => { const L = new imports.gi.Gio.SubprocessLauncher({flags: 0});'
                      ' L.setenv("RT_CADENCE_TITLE", "local", true);'
                      ' global._rtLocalL = L;'
                      ' global._rtLocal = imports.gi.Meta.WaylandClient.new_subprocess('
                      '   global.context, L, [%s, "900"]);'
                      ' global._rtLocalP = global._rtLocal.get_subprocess();'
                      ' return true; })()' % json.dumps(os.path.join(B, 'rt-cadence')))
    ev(spawn_local_js)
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
           ' w.maximize(); w.lower(); return true; })()' % local)
        converge('the UI\'s window maximized at the bottom', 10,
                 lambda c, u: u['stack'][0] == '+local')
    r = req('C', 'w.make_fullscreen()', 'fullscreen',
            lambda c, u: ui_win(u, 'C')['fs'] and ui_win(u, 'C')['frame'] == u['mon0'])
    if r:
        r = converge('fullscreen: the monitor is in fullscreen, the panel hidden', 10,
                     lambda c, u: u['infs'][0] and not u['panel'])
        u = ui_state()
        check(u and u['stack'].index('+local') < u['stack'].index('C') if u and '+local' in u['stack']
              else False, 'fullscreen: the UI\'s own window stays under the mirrors: %s' % (u and u['stack']))
        if r is None and u:
            log('  inFullscreen %s, panel visible %s' % (u['infs'], u['panel']))
    # the UI's own window focused in the UI (the core's focus stays): when it
    # goes, mutter's default focus is the core's focus window, which the
    # core does not send again
    ev('(() => { const w = %s; w && w.focus(global.get_current_time()); return true; })()' % local)
    check(ev('(() => { const f = global.display.focus_window; return !!f && f.title == "local"; })()'),
          'the UI\'s own window takes the UI\'s focus')
    # the launcher kept (as by an extension that launched it): its copy of
    # the client's socket closed at the spawn, the client's death hangs it
    # up at once (not at the launcher's garbage collection, 7-10 s later),
    # and the UI's focus is the core's again (converge compares them)
    ev('global._rtLocalP && global._rtLocalP.force_exit()')
    converge('the UI\'s window gone with its client (launcher kept)', 5,
             lambda c, u: '+local' not in u['stack'])
    # once more: from the second time on the core's focus does not change
    # with the UI's own window (the first time it did), and nothing came
    # back to set the UI's (left at none)
    ev(spawn_local_js)
    if converge('a window of the UI\'s own again', 20,
                lambda c, u: '+local' in u['stack'] and ev(shown_js)) is not None:
        ev('(() => { const w = %s; w && w.focus(global.get_current_time()); return true; })()' % local)
        ev('global._rtLocalP && global._rtLocalP.force_exit()')
        converge('the UI\'s focused window gone again: the UI\'s focus is the core\'s', 5,
                 lambda c, u: '+local' not in u['stack'])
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
    closing_after_open()
    hold_low_check()
    ui_js_checks()
    shell_rt_checks()

    # ---- pointer: the core's input reaches the shell through its layer ----
    # (a remote desktop session on the core: relative motion to the top left
    # corner, then to the Activities button, a click toggles the overview).
    # Then the session ends and a new one starts, as when a remote desktop
    # client reconnects: the core's seat loses its pointer and keyboard (the
    # session's virtual devices go) and gets them back; the shell takes
    # input again (the core makes the old wl_pointer and wl_keyboard inert)
    import dbus
    sb = dbus.bus.BusConnection(ENV['DBUS_SESSION_BUS_ADDRESS'])
    rd = dbus.Interface(sb.get_object('org.gnome.Mutter.RemoteDesktop',
                                      '/org/gnome/Mutter/RemoteDesktop'),
                        'org.gnome.Mutter.RemoteDesktop')

    def rd_session():
        s = dbus.Interface(sb.get_object('org.gnome.Mutter.RemoteDesktop',
                                         rd.CreateSession()),
                           'org.gnome.Mutter.RemoteDesktop.Session')
        s.Start()
        return s

    session = rd_session()
    hot_corner_check(session)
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

    def key(code):
        session.NotifyKeyboardKeycode(code, True)
        time.sleep(0.05)
        session.NotifyKeyboardKeycode(code, False)

    # the session's virtual keyboard comes with its first key (its
    # device, the seat's keyboard): a Shift first, before the overview
    # (the first key in the overview: the third session below)
    key(42)    # KEY_LEFTSHIFT
    time.sleep(0.5)
    click()
    converge('pointer: a click on Activities opens the overview %s' % pos, 10,
             lambda c, u: u['overview'])
    time.sleep(1)
    click()
    converge('pointer: a second click closes it', 10, lambda c, u: not u['overview'])
    # the pointer off the panel (onto the desktop, the core's): the
    # button under its last position loses its hover (the dock's labels
    # stayed up otherwise)
    time.sleep(0.5)
    hover = 'Main.panel.statusArea.activities.hover'
    converge('pointer: Activities hovered after the clicks', 5, lambda c, u: ev(hover))
    session.NotifyPointerMotionRelative(400.0, 400.0)
    converge('pointer: off the panel, Activities not hovered', 5, lambda c, u: not ev(hover))
    session.Stop()
    time.sleep(1)
    session = rd_session()
    key(42)
    time.sleep(0.5)
    click()
    converge('pointer: a click after a new remote desktop session opens the overview', 10,
             lambda c, u: u['overview'])
    time.sleep(1)
    # the overview is modal: the core sends the keys to the shell's
    # wl_keyboard (the Super key would not tell: it is the overlay_key
    # event of the protocol). Opened here too, so that the check stands
    # on its own when the click did not reach the shell
    ev('Main.overview.show(), 1')
    converge('keyboard: the overview open for Escape', 10, lambda c, u: u['overview'])
    time.sleep(1)
    key(1)    # KEY_ESC
    converge('keyboard: Escape after a new session closes it', 10,
             lambda c, u: not u['overview'])
    session.Stop()
    # a session whose first key comes while the overview is open: its
    # virtual keyboard comes then, the shell has the keyboard's focus
    # (the core takes it again for the modal UI) and gets that key
    time.sleep(1)
    session = rd_session()
    time.sleep(0.5)
    click()
    converge('pointer: a click in a session without a keyboard yet opens the overview', 10,
             lambda c, u: u['overview'])
    time.sleep(1)
    key(1)    # KEY_ESC, the session's first key
    converge("keyboard: the session's first key, Escape, closes it", 10,
             lambda c, u: not u['overview'])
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

    # ---- KMS outputs: mode changes and hot plug ----
    if KMS:
        outputs_checks()
    if VRR:
        vrr_checks()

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

    m = re.findall(r'mutter-rt UI: lost the core|CRITICAL|Segmentation|assert', core_log())
    check(not m, 'no criticals or crashes in the logs: %s' % m[:5])
    # window clones drawn by the core (the default): a layer's
    # set never grows past what the overview shows (a clone outside the view
    # kept once filled the message: the UI lost the core)
    sets = [len(l.split()) for l in re.findall(r'layer \d+ clones:(.*)',
                                               open(os.path.join(R, 'core.log'), errors='replace').read())
            if 'none' not in l]
    check(max(sets, default=0) <= 40,
          'clones: at most 40 in a layer\'s set (%d sets, the largest %d)' % (len(sets), max(sets, default=0)))
finally:
    shown = os.path.join(R, 'core.log')
    if os.path.exists(shown):
        for line in open(shown, errors='replace').read().splitlines():
            if 'CRITICAL' in line or 'WARNING' in line and 'mutter-rt' in line:
                log('log: ' + line[:300])

log('%d failed' % len(FAILED) if FAILED else 'all passed')
sys.exit(1 if FAILED else 0)
