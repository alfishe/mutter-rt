#!/usr/bin/env python3
"""wl_shm buffers copied to the GPU off the main thread show the right
picture (src/wayland/meta-wayland-shm-copy.c).

    shm_copy_test.py BUILD [SIZE]

On the host (the GPU's Vulkan driver; not in the container), BUILD's
mutter headless with one virtual monitor of SIZE (3840x2160), once with the
copier (MUTTER_RT_SHM_COPY unset) and once without (=0, the stock upload):
shm-pattern (BUILD/shm-pattern, build-cadence.sh) draws 30 full frames and
300 partial ones fullscreen (each damaging one rectangle only, through
three buffers), writes its last picture, and the monitor is recorded once
through mutter's ScreenCast API and PipeWire (gst-launch-1.0 pipewiresrc).
Checks per run: the recorded frame equals the picture byte for byte (RGB),
no "shm copy failed"/CRITICAL in the core's log; with the copier the core
says it copies. Prints the main thread's CPU time per run (A/B). Private
runtime dir, D-Bus session, PipeWire and WirePlumber; everything started
is stopped at the end (also on errors and signals). Exit status 1 on
failure.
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
W, H = (int(v) for v in SIZE.split('x'))
R = os.path.join(BUILD, 'shm-copy-test')
PROCS = []
FAILED = []


def log(*a):
    print(*a, flush=True)


def check(ok, what):
    log(('PASS  ' if ok else 'FAIL  ') + what)
    if not ok:
        FAILED.append(what)


def spawn(argv, out, env, **kw):
    p = subprocess.Popen(argv, stdout=open(os.path.join(R, out), 'w'),
                         stderr=subprocess.STDOUT, env=env, **kw)
    PROCS.append(p)
    return p


def stop(p):
    if p.poll() is None:
        p.terminate()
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


def wait_for(pred, secs, what):
    end = time.monotonic() + secs
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(0.1)
    log('timeout: ' + what)
    return False


def main_thread_cpu(pid):
    try:
        return int(open('/proc/%d/task/%d/schedstat' % (pid, pid)).read().split()[0]) / 1e9
    except (FileNotFoundError, ProcessLookupError):
        return 0.0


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
    spawn(['pipewire'], name + '/pipewire.log', env)
    spawn(['wireplumber'], name + '/wireplumber.log', env)
    core = spawn([os.path.join(BUILD, 'src/mutter'),
                  '--mutter-plugin=' + os.path.join(BUILD, 'src/compositor/plugins/libdefault.so'),
                  '--headless', '--wayland', '--no-x11', '--wayland-display=shm-copy',
                  '--virtual-monitor', SIZE], name + '/core.log', env)
    core_log = os.path.join(d, 'core.log')
    if not wait_for(lambda: os.path.exists(os.path.join(d, 'run', 'shm-copy')), 20, 'core'):
        return
    cenv = dict(env, WAYLAND_DISPLAY='shm-copy')
    picture = os.path.join(d, 'picture.raw')
    cpu0 = main_thread_cpu(core.pid)
    t0 = time.monotonic()
    app = spawn([os.path.join(BUILD, 'shm-pattern'), '30', '300', picture],
                name + '/app.log', cenv)
    ok = wait_for(lambda: 'done' in open(os.path.join(d, 'app.log')).read(), 120,
                  'shm-pattern')
    cpu = main_thread_cpu(core.pid) - cpu0
    wall = time.monotonic() - t0
    if not ok:
        return
    time.sleep(1)  # the last copy and frame

    # one frame of the monitor
    import gi
    gi.require_version('Gio', '2.0')
    from gi.repository import Gio, GLib
    conn = Gio.DBusConnection.new_for_address_sync(
        env['DBUS_SESSION_BUS_ADDRESS'],
        Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

    def call(path, iface, method, args, reply):
        return conn.call_sync('org.gnome.Mutter.ScreenCast', path, iface, method, args,
                              GLib.VariantType(reply), 0, 10000, None).unpack()

    wait_for(lambda: conn.call_sync('org.freedesktop.DBus', '/org/freedesktop/DBus',
                                    'org.freedesktop.DBus', 'NameHasOwner',
                                    GLib.Variant('(s)', ('org.gnome.Mutter.ScreenCast',)),
                                    GLib.VariantType('(b)'), 0, 1000, None).unpack()[0],
             10, 'ScreenCast')
    session, = call('/org/gnome/Mutter/ScreenCast', 'org.gnome.Mutter.ScreenCast',
                    'CreateSession', GLib.Variant('(a{sv})', ({},)), '(o)')
    stream, = call(session, 'org.gnome.Mutter.ScreenCast.Session', 'RecordMonitor',
                   GLib.Variant('(sa{sv})', ('', {'cursor-mode': GLib.Variant('u', 0)})),
                   '(o)')
    node = []
    conn.signal_subscribe(None, 'org.gnome.Mutter.ScreenCast.Stream', 'PipeWireStreamAdded',
                          stream, None, 0, lambda *a: node.append(a[5].unpack()[0]))
    call(session, 'org.gnome.Mutter.ScreenCast.Session', 'Start', None, '()')
    ctx = GLib.MainContext.default()
    end = time.monotonic() + 10
    while not node and time.monotonic() < end:
        ctx.iteration(False)
        time.sleep(0.01)
    if not node:
        check(False, '%s: a PipeWire stream of the monitor' % name)
        return
    capture = os.path.join(d, 'capture.raw')
    r = subprocess.run(['timeout', '20', 'gst-launch-1.0', '-q', 'pipewiresrc',
                        'target-object=%d' % node[0], 'num-buffers=3', 'always-copy=true',
                        '!', 'videoconvert', '!', 'video/x-raw,format=BGRx',
                        '!', 'multifilesink', 'location=' + capture + '.%d'],
                       env=env, capture_output=True, text=True)
    call(session, 'org.gnome.Mutter.ScreenCast.Session', 'Stop', None, '()')
    frames = sorted((f for f in os.listdir(d) if f.startswith('capture.raw.')),
                    key=lambda f: int(f.rsplit('.', 1)[1]))
    if not frames:
        check(False, '%s: recorded the monitor (%s)' % (name, r.stderr.strip()[-200:]))
        return
    got = open(os.path.join(d, frames[-1]), 'rb').read()
    want = open(picture, 'rb').read()
    wl, gl = len(want), len(got)
    bad = 0
    first = None
    if gl == wl:
        for i in range(0, wl, 4):
            if got[i:i + 3] != want[i:i + 3]:
                bad += 1
                if first is None:
                    first = (i // 4 % W, i // 4 // W, want[i:i + 3].hex(), got[i:i + 3].hex())
    check(gl == wl and bad == 0,
          '%s: the shown picture is the client\'s (%s)' %
          (name, 'size %d, want %d' % (gl, wl) if gl != wl else
           '%d wrong pixels%s' % (bad, ', first at %d,%d want %s got %s' % first if first else '')))
    text = open(core_log, errors='replace').read()
    check('shm copy failed' not in text and 'CRITICAL' not in text,
          '%s: no copy failure or CRITICAL in the core\'s log' % name)
    if copier:
        check('mutter-rt: shm copy on ' in text, '%s: the core copies shm buffers on the GPU' % name)
    log('%s: main thread %.2f s CPU over %.1f s (330 frames, %s)' % (name, cpu, wall, SIZE))
    stop(app)
    stop(core)


shutil.rmtree(R, ignore_errors=True)
os.makedirs(R)
run('copy', True)
run('stock', False)
log('all passed' if not FAILED else 'failed (logs: %s)' % R)
sys.exit(1 if FAILED else 0)
