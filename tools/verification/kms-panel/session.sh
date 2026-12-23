#!/bin/sh
# session.sh OUT SOURCE RT_CADENCE: panel_test.sh's side in the seat
# session (its own session bus): the split session on KMS (PANEL_MODE=stock:
# stock gnome-shell), rt-cadence runs and mode changes; facts for
# panel_report.py in OUT/facts.
set -u
O=$1 S=$2 CAD=$3
F=$O/facts
: > "$F"
echo "session_id $XDG_SESSION_ID" >> "$F"
echo "mode ${PANEL_MODE:-split}" >> "$F"
for i in $(seq 50); do
  [ "$(loginctl show-session "$XDG_SESSION_ID" -p Active --value)" = yes ] && break
  sleep 0.2
done
echo "session_active $(loginctl show-session "$XDG_SESSION_ID" -p Active --value)" >> "$F"
export XDG_RUNTIME_DIR=$O/run WAYLAND_DISPLAY=mutter-rt-panel
mkdir -m 700 "$XDG_RUNTIME_DIR"
if [ "${PANEL_MODE:-split}" = stock ]; then
  CORE_EXE=gnome-shell
  setsid gnome-shell --display-server --wayland --wayland-display=$WAYLAND_DISPLAY \
    > "$O/mutter.log" 2>&1 &
else
  CORE_EXE=mutter
  MUTTER_RT_MAIN_REALTIME=1 setsid sh "$S/tools/verification/rt-test/session-shell.sh" \
    --display-server --wayland --wayland-display=$WAYLAND_DISPLAY > "$O/mutter.log" 2>&1 &
fi
W=$!
for i in $(seq 100); do [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] && break; sleep 0.2; done
sleep 6
CORE=$(pgrep -s $W -f -- "--display-server" | while read -r p; do
         case "$(readlink /proc/$p/exe)" in (*/$CORE_EXE) echo $p;; esac; done | head -1)
echo "core_pid ${CORE:-none}" >> "$F"
# which libmutter the core mapped (stock: the distribution's, bind mounted)
grep -m1 -o '/[^ ]*libmutter-[0-9]*\.so[^ ]*' "/proc/${CORE:-0}/maps" 2>/dev/null |
  xargs -r md5sum | sed 's/^/core_libmutter /' >> "$F"
echo "core_sched $(ps -L -o cls= -p "${CORE:-0}" | head -1 | tr -d ' ')" >> "$F"
gdctl show --modes > "$O/modes.txt" 2>&1
CONN=$(grep -m1 -o 'Monitor [^ ]*' "$O/modes.txt" | cut -d' ' -f2)
FIRST=$(grep -A2 'Current mode' "$O/modes.txt" | grep -oE '[0-9]+x[0-9]+@[0-9.]+' | head -1)
[ -n "$FIRST" ] || FIRST=$(grep -oE '[0-9]+x[0-9]+@[0-9.]+' "$O/modes.txt" | head -1)
SIZE=${FIRST%@*}
RATE2=$(grep -oE "${SIZE}@[0-9.]+" "$O/modes.txt" | grep -vx "$FIRST" | head -1)
SIZE2=$(grep -oE '[0-9]+x[0-9]+@[0-9.]+' "$O/modes.txt" | grep -v "^${SIZE}@" | head -1)
echo "connector $CONN" >> "$F"
echo "load ${LOAD:-0} kms_priority ${MUTTER_DEBUG_KMS_SCHEDULING_PRIORITY:-default}" >> "$F"
BUSY=
i=0
while [ "$i" -lt "${LOAD:-0}" ]; do
  sh -c 'while :; do :; done' & BUSY="$BUSY $!"
  i=$((i + 1))
done
timeout 30 "$CAD" 20 "$O/cad-0.log" > "$O/cad-0.txt" 2>&1
echo "run 0 $FIRST" >> "$F"
n=1
for M in $RATE2 $SIZE2 $FIRST; do
  ( sleep 2; gdctl set --logical-monitor --primary --monitor "$CONN" --mode "$M" > "$O/set-$n.txt" 2>&1 ) &
  timeout 25 "$CAD" 12 "$O/cad-$n.log" > "$O/cad-$n.txt" 2>&1
  gdctl show > "$O/show-$n.txt" 2>&1
  echo "run $n $M" >> "$F"
  n=$((n + 1))
done
[ -n "$BUSY" ] && kill $BUSY 2>/dev/null
kill -TERM -- -$W 2>/dev/null
sleep 2
kill -KILL -- -$W 2>/dev/null
echo "done" >> "$F"
