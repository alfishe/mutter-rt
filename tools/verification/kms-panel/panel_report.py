#!/usr/bin/env python3
"""panel_report.py OUT: panel_test.sh's checks from what session.sh left."""
import glob, os, re, sys

O = sys.argv[1]
failed = 0


def check(ok, what, skip=False):
    global failed
    if skip:
        print('SKIP  ' + what + ' (stock: one process, no split)')
        return
    print(('PASS  ' if ok else 'FAIL  ') + what)
    failed += 0 if ok else 1


def read(name):
    try:
        return open(os.path.join(O, name), errors='replace').read()
    except OSError:
        return ''


facts = {}
runs = []
for line in read('facts').splitlines():
    p = line.split()
    if p and p[0] == 'run':
        runs.append((int(p[1]), p[2] if len(p) > 2 else ''))
    elif p:
        facts[p[0]] = ' '.join(p[1:])
log = read('mutter.log')
stock = facts.get('mode') == 'stock'

check(facts.get('session_active') == 'yes', 'the seat session became active on its VT')
check('Segmentation fault' not in log and facts.get('core_pid', 'none') != 'none',
      'the core ran (pid %s)%s' % (facts.get('core_pid'),
                                   ', crashed' if 'Segmentation fault' in log else ''))
check(facts.get('done') is not None or 'done' in read('facts'), 'the session ran to its end')
core_gpu = re.search(r'GPU (/dev/dri/card\d+) selected primary', log)
check(core_gpu is not None and 'using atomic mode setting' in log,
      'the core drives KMS: %s' % (core_gpu.group(1) if core_gpu else 'no card chosen'))
if stock:
    # the baseline: the distribution's libmutter mapped, not the installed one
    lib = facts.get('core_libmutter', '').split()
    check(len(lib) == 2 and os.environ.get('STOCK_LIBMUTTER_MD5') == lib[0],
          'stock: the core mapped the distribution\'s libmutter (%s)' % ' '.join(lib))
check(facts.get('core_sched') in ('RR', 'FF'),
      'the core\'s main thread real time (%s)' % facts.get('core_sched'), skip=stock)
starts = len(re.findall(r'mutter-rt: UI process started', log))
gone = len(re.findall(r'mutter-rt: UI process gone', log))
check(starts >= 1 and gone == 0, 'the UI started once and stayed (starts %d, gone %d)' % (starts, gone),
      skip=stock)
render = None
if core_gpu:
    card = os.path.basename(core_gpu.group(1))
    nodes = glob.glob('/sys/class/drm/%s/device/drm/renderD*' % card)
    render = '/dev/dri/' + os.path.basename(nodes[0]) if nodes else None
ui_gpu = re.search(r"GPU (\S+) selected primary: the mutter-rt core's", log)
check(render is not None and ui_gpu is not None and ui_gpu.group(1) == render,
      'the UI renders on the core\'s GPU (core %s, UI %s)' %
      (render, ui_gpu.group(1) if ui_gpu else 'its own choice'), skip=stock)

for n, mode in runs:
    summary = read('cad-%d.txt' % n)
    m = re.search(r'frames (\d+) presented (\d+) discarded (\d+) refresh_us ([\d.]+) \| '
                  r'missed refreshes (\d+)', summary)
    if not m:
        check(False, 'run %d (%s): rt-cadence summary' % (n, mode))
        continue
    frames, presented, discarded, refresh_us, missed = (int(m.group(1)), int(m.group(2)),
                                                        int(m.group(3)), float(m.group(4)),
                                                        int(m.group(5)))
    if n > 0:
        cur = re.search(r'Current mode[^\n]*\n[^\n]*?([0-9]+x[0-9]+@[0-9.]+)', read('show-%d.txt' % n))
        check(cur is not None and cur.group(1) == mode,
              'run %d: mode %s applied (current %s)' % (n, mode, cur.group(1) if cur else '?'))
    # the frames' refresh period at the end of the run: the mode's rate
    periods = [int(l.split()[3]) for l in read('cad-%d.log' % n).splitlines() if l.startswith('P ')]
    rate = float(mode.split('@')[1]) if '@' in mode else 0
    last = periods[-1] / 1000.0 if periods else 0
    check(rate > 0 and abs(last * rate / 1e6 - 1) < 0.01,
          'run %d (%s): frames paced by the mode (period %.1f us)' % (n, mode, last))
    check(presented > 0 and discarded <= (1 if n > 0 else 0),
          'run %d (%s): %d of %d frames presented, %d discarded (a mode change may replace one)' %
          (n, mode, presented, frames, discarded))
    check(missed <= 3 + (2 if n > 0 else 0),
          'run %d (%s): missed refreshes %d (<= %d)' % (n, mode, missed, 3 + (2 if n > 0 else 0)))

sid = facts.get('session_id')
if sid:
    import subprocess, time
    for _ in range(20):
        r = subprocess.run(['loginctl', 'show-session', sid, '-p', 'State', '--value'],
                           capture_output=True, text=True)
        if r.returncode != 0:
            break
        time.sleep(0.5)
    check(r.returncode != 0, 'the test session %s is gone (%s)' % (sid, r.stdout.strip() or 'gone'))

print('all passed' if failed == 0 else '%d failed' % failed)
sys.exit(1 if failed else 0)
