#!/bin/sh
# The gate: timing checks of the core, each one a bug found before.
#   check.sh MAIN_MUTTER [RATE]      (default 240 Hz; on a host under timeout)
# The main compositor runs as in a session (session-shell.sh): its main
# thread real time through the host's RTKit (MUTTER_RT_MAIN_REALTIME=0 for
# A/B). Without it, other work on a busy host (load 50+) preempts it and the
# missed refreshes are the host's, not the compositor's.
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
export MUTTER_RT_MAIN_REALTIME=${MUTTER_RT_MAIN_REALTIME:-1}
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
RT="real time"
[ "$MUTTER_RT_MAIN_REALTIME" = 1 ] || RT="not real time (MUTTER_RT_MAIN_REALTIME=$MUTTER_RT_MAIN_REALTIME)"
grep -q "main thread not real time" "$B/step1/main.log" && RT="not real time: $(grep -m1 -o 'main thread not real time.*' "$B/step1/main.log")"
echo "      the compositor's main thread: $RT"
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
