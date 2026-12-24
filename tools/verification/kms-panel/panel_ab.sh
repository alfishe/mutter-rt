#!/bin/sh
# mutter-rt against stock GNOME on a physical monitor: panel_test.sh's
# sessions, the split session (A) and the stock baseline (B), alternated
# (the order flips every round) at each load, on a host that is quiet
# enough: each session waits for the 1-minute load average to drop below
# GATE first (other users' work skews the comparison).
#
#   tools/verification/kms-panel/panel_ab.sh [A] [ROUNDS] [OUT]
#
# A: what panel_test.sh takes for the split session (default system, the
# installed mutter-rt packages); ROUNDS (default 3); OUT (default
# scratch/kms-panel-ab). LOADS="0 16" (panel_test.sh's LOAD per session),
# GATE=6, GATE_WAIT=14400 (seconds a session may wait for the gate, then
# the run stops), STOCK_ROOT as for panel_test.sh stock.
# Per session OUT/<arm>-l<load>-r<round>/ (panel_test.sh's results) and a
# line in OUT/sessions.txt: missed refreshes per run (rt-cadence), their
# kinds (rt-cadence/cadence_misses.py: present late = the compositor's),
# discarded frames, the host's load before and after. Then OUT/summary.txt:
# per arm and load the missed refreshes per session (median, each).
# TRACE=1 (panel_test.sh's) adds per session trace-report.txt
# (panel_trace.py: where each missed refresh was lost).
# Functional failures of a session are in its report.txt; the comparison
# counts sessions that ran to their end.
set -u
T=$(cd "$(dirname "$0")" && pwd)
S=$(cd "$T/../../.." && pwd)
A=${1:-system} ROUNDS=${2:-3}
O=${3:-$S/scratch/kms-panel-ab}
LOADS=${LOADS:-0 16} GATE=${GATE:-6} GATE_WAIT=${GATE_WAIT:-14400}
mkdir -p "$O"
: > "$O/sessions.txt"
load1() { cut -d' ' -f1 /proc/loadavg; }
gate() {
  w=0
  while :; do
    if awk -v l="$(load1)" -v g="$GATE" 'BEGIN { exit !(l < g) }'; then return 0; fi
    [ $w -lt "$GATE_WAIT" ] || return 1
    sleep 30; w=$((w + 30))
  done
}
r=1
while [ $r -le "$ROUNDS" ]; do
  if [ $((r % 2)) = 1 ]; then ARMS="split stock"; else ARMS="stock split"; fi
  for L in $LOADS; do
    for arm in $ARMS; do
      D=$O/$arm-l$L-r$r
      gate || { echo "the host stayed above load $GATE for ${GATE_WAIT}s: stopped" | tee -a "$O/sessions.txt"; exit 2; }
      before=$(load1)
      if [ $arm = stock ]; then what=stock; else what=$A; fi
      LOAD=$L timeout 400 sh "$T/panel_test.sh" "$what" 5 "$D" > "$O/$arm-l$L-r$r.txt" 2>&1
      after=$(load1)
      cp "$O/$arm-l$L-r$r.txt" "$D/report.txt" 2>/dev/null
      if [ -s "$D/trace.txt" ]; then
        for n in 0 1 2 3; do python3 "$T/panel_trace.py" "$D" $n; echo; done > "$D/trace-report.txt" 2>&1
      fi
      python3 - "$D" "$arm" "$L" "$r" "$before" "$after" "$S" >> "$O/sessions.txt" <<'EOF'
import os, re, subprocess, sys
D, arm, L, r, before, after, S = sys.argv[1:]
facts = open(os.path.join(D, 'facts')).read() if os.path.exists(os.path.join(D, 'facts')) else ''
ended = '\ndone' in '\n' + facts
missed, disc, kinds = [], 0, {}
for n in range(4):
    t = open(os.path.join(D, 'cad-%d.txt' % n)).read() if os.path.exists(os.path.join(D, 'cad-%d.txt' % n)) else ''
    m = re.search(r'discarded (\d+) refresh_us [\d.]+ \| missed refreshes (\d+)', t)
    if not m:
        ended = False
        continue
    disc += int(m.group(1)); missed.append(int(m.group(2)))
    out = subprocess.run(['python3', os.path.join(S, 'tools/verification/rt-test/cadence_misses.py'),
                          os.path.join(D, 'cad-%d.log' % n)], capture_output=True, text=True).stdout
    for k, v in re.findall(r"'([a-z ]+)': (\d+)", out.splitlines()[-1] if out else ''):
        kinds[k] = kinds.get(k, 0) + int(v)
print('%s load %s round %s ended %s missed %s total %d discarded %d kinds %s host_load %s %s' % (
    arm, L, r, 'yes' if ended else 'no', ','.join(map(str, missed)), sum(missed), disc,
    ','.join('%s=%d' % (k.replace(' ', '_'), v) for k, v in sorted(kinds.items())) or '-',
    before, after))
EOF
      tail -1 "$O/sessions.txt"
    done
  done
  r=$((r + 1))
done
python3 - "$O/sessions.txt" > "$O/summary.txt" <<'EOF'
import statistics, sys
by = {}
for line in open(sys.argv[1]):
    p = line.split()
    if len(p) < 12 or p[6] != 'yes':
        continue
    by.setdefault((int(p[2]), p[0]), []).append(int(p[10]))
print('missed refreshes per session (4 runs, 56 s): median, each')
for (load, arm), v in sorted(by.items()):
    print('load %-3d %-6s %5.1f   %s' % (load, arm, statistics.median(v), ' '.join(map(str, v))))
EOF
cat "$O/summary.txt"
