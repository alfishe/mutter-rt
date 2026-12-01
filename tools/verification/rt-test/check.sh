#!/bin/sh
# The gate: timing checks of the core, each one a bug found before.
#   check.sh MAIN_MUTTER [RATE]      (default 240 Hz; on a host under timeout)
# 1. virtual vblank, no UI: no application frame discarded (triple buffering
#    on a virtual output split client commits), presentation feedback p99
#    under 500 us after the vblank (a GLib ms timer was 1.2 ms late), at most
#    3 missed refreshes in 40 s.
# 2. UI process drawing, stopped, continued, killed: nothing discarded; while
#    the UI is stopped or killed at most 1 missed refresh per phase.
# Prints one line per check and PASS/FAIL; exit status 1 on any failure.
set -u
M=$1 RATE=${2:-240}
T=$(dirname "$0")
B=$(cd "$(dirname "$M")/.." && pwd)
FAIL=0
verdict() { if [ "$1" = 0 ]; then echo "PASS  $2"; else echo "FAIL  $2"; FAIL=1; fi; }

sh "$T/step1.sh" "$M" "$RATE" noui > "$B/check-noui.out" 2>&1
python3 - "$B/step1/cadence.log" > "$B/check.res" <<'EOF'
import sys
P = []; D = 0
for l in open(sys.argv[1]):
    p = l.split()
    if p[0] == 'P':
        P.append((int(p[2]), int(p[4]), int(p[6])))
    elif p[0] == 'D':
        D += 1
P.sort()
missed = sum(max(0, b[1] - a[1] - 1) for a, b in zip(P, P[1:]))
d = sorted(a - t for t, _, a in P)
print(D, d[int(.99 * (len(d) - 1))] // 1000, missed)
EOF
read D P99 MISSED < "$B/check.res"
verdict $([ "$D" = 0 ] && echo 0 || echo 1) "no UI: discarded frames $D (must be 0)"
verdict $([ "$P99" -lt 500 ] && echo 0 || echo 1) "no UI: feedback delay p99 ${P99} us (< 500)"
verdict $([ "$MISSED" -le 3 ] && echo 0 || echo 1) "no UI: missed refreshes $MISSED in 40 s (<= 3)"

sh "$T/step1.sh" "$M" "$RATE" ui > "$B/check-ui.out" 2>&1
D=$(grep -c '^D ' "$B/step1/cadence.log")
verdict $([ "$D" = 0 ] && echo 0 || echo 1) "UI: discarded frames $D (must be 0)"
for phase in "UI stopped" "UI killed"; do
  N=$(grep "^$phase " "$B/check-ui.out" | awk '{print $4}')
  verdict $([ -n "$N" ] && [ "$N" -le 1 ] && echo 0 || echo 1) "UI: $phase, missed refreshes ${N:-?} (<= 1)"
done
exit $FAIL
