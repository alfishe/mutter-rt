#!/bin/sh
# Step 1 of the UI split: is an application on the main compositor untouched
# by its UI process drawing, stopping or dying?
# Runs in the test container (software GL) or on a host with a GPU: every
# daemon is private (own XDG_RUNTIME_DIR, D-Bus buses, PipeWire), nothing of
# the host's session is used, and every process started is stopped by PID at
# the end. On a host run it under timeout.
#   step1.sh MAIN_MUTTER RATE [ui|noui|synthetic:MS]
#   noui: no UI and no bridge; synthetic:MS: no UI, the bridge sends a full
#   screen frame every MS ms
# Main compositor: MAIN_MUTTER with mutter's default plugin (no JS), one
# virtual monitor at RATE, its own D-Bus session. UI process: gnome-shell on
# its own headless mutter and D-Bus session, 60 Hz; ui-bridge shows its
# monitor as a window on the main compositor. rt-cadence runs 40 s on the
# main compositor; the UI process is stopped (SIGSTOP) at 12 s, continued
# at 22 s and killed at 30 s. Results in BUILD_DIR/step1/.
set -eu
# a session (and process group) of its own: cleanup kills the group, so
# nothing it started survives it (D-Bus activated services included)
if [ "${RT_STEP1_SETSID:-}" != 1 ]; then
  RT_STEP1_SETSID=1 exec setsid -w sh "$0" "$@"
fi
M=$1 RATE=$2 MODE=${3:-ui}
# UI_PRIO=low: the UI process and the bridge at nice 19, software GL with 2 threads
LOW=""; [ "${UI_PRIO:-}" = low ] && LOW="env LP_NUM_THREADS=2 nice -n 19"
B=$(cd "$(dirname "$M")/.." && pwd)
R=$B/step1; rm -rf "$R"; mkdir -p "$R"
t() { python3 -c 'import time; print(time.monotonic_ns())'; }
if [ ! -f "$B/schemas/gschemas.compiled" ]; then
  mkdir -p "$B/schemas"
  cp /usr/share/glib-2.0/schemas/*.xml "$B/schemas/"
  cp "$B"/data/*.gschema.xml "$B/schemas/"
  glib-compile-schemas "$B/schemas"
fi

PIDS=""
cleanup() {
  for p in $PIDS; do kill -CONT $p 2>/dev/null; kill $p 2>/dev/null; done
  trap '' TERM; kill -TERM -$$ 2>/dev/null
  true
}
trap cleanup EXIT INT TERM
export XDG_RUNTIME_DIR=$R/run; mkdir -m 700 "$XDG_RUNTIME_DIR"
# a private bus: prints its address, records the daemon's PID
bus() {
  : > "$R/bus.a"
  # --nofork: the daemon and what it activates stay in this group
  dbus-daemon --session --nofork --print-address=3 3> "$R/bus.a" & PIDS="$PIDS $!"
  while [ ! -s "$R/bus.a" ]; do sleep 0.02; done
}
bus; MAIN_BUS=$(cat "$R/bus.a")
bus; UI_BUS=$(cat "$R/bus.a")
# an empty system bus (no logind: gnome-shell uses its dummy login manager)
bus; STUB_SYSTEM_BUS=$(cat "$R/bus.a"); export DBUS_SYSTEM_BUS_ADDRESS=$STUB_SYSTEM_BUS
# MUTTER_RT_MAIN_REALTIME=1: the main compositor asks the host's RTKit (on
# the real system bus) for a real-time main thread; the UI keeps the stub
MAIN_SYSTEM_BUS=$STUB_SYSTEM_BUS
[ "${MUTTER_RT_MAIN_REALTIME:-}" = 1 ] && MAIN_SYSTEM_BUS=unix:path=/run/dbus/system_bus_socket
bus; PW_BUS=$(cat "$R/bus.a")
DBUS_SESSION_BUS_ADDRESS=$PW_BUS pipewire > "$R/pipewire.log" 2>&1 & PW=$!; PIDS="$PIDS $PW"
sleep 0.5
DBUS_SESSION_BUS_ADDRESS=$PW_BUS wireplumber > "$R/wireplumber.log" 2>&1 & WP=$!; PIDS="$PIDS $WP"
sleep 0.5

DBUS_SESSION_BUS_ADDRESS=$MAIN_BUS DBUS_SYSTEM_BUS_ADDRESS=$MAIN_SYSTEM_BUS GSETTINGS_SCHEMA_DIR=$B/schemas \
  "$M" --mutter-plugin="$B/src/compositor/plugins/libdefault.so" --headless --wayland --no-x11 \
  --wayland-display=rt-main --virtual-monitor "1920x1080@$RATE" > "$R/main.log" 2>&1 & MAIN=$!; PIDS="$PIDS $MAIN"
UI=0
if [ "$MODE" = ui ]; then
  DBUS_SESSION_BUS_ADDRESS=$UI_BUS env -u MUTTER_RT_MAIN_REALTIME $LOW gnome-shell --headless --wayland --no-x11 --wayland-display=rt-ui \
    --virtual-monitor 1920x1080@60 > "$R/ui.log" 2>&1 &
  UI=$!; PIDS="$PIDS $UI"
fi
for i in $(seq 1 100); do
  [ -S "$XDG_RUNTIME_DIR/rt-main" ] && { [ "$MODE" != ui ] || [ -S "$XDG_RUNTIME_DIR/rt-ui" ]; } && break; sleep 0.1
done
sleep 3

if [ "$MODE" = ui ]; then
  WAYLAND_DISPLAY=rt-main $LOW "$B/ui-bridge" "$UI_BUS" Meta-0 45 "$R/bridge.log" > "$R/bridge.out" 2>&1 & BR=$!; PIDS="$PIDS $BR"
  # decorations that change: the overview opens and closes every second
  ( while sleep 1; do
      for v in true false; do
        DBUS_SESSION_BUS_ADDRESS=$UI_BUS timeout 2 gdbus call --session --dest org.gnome.Shell \
          --object-path /org/gnome/Shell --method org.freedesktop.DBus.Properties.Set \
          org.gnome.Shell OverviewActive "<$v>" > /dev/null 2>&1 || true
        sleep 0.5
      done
    done ) & OV=$!; PIDS="$PIDS $OV"
elif [ "${MODE#synthetic:}" != "$MODE" ]; then
  WAYLAND_DISPLAY=rt-main "$B/ui-bridge" "$MODE" - 45 "$R/bridge.log" > "$R/bridge.out" 2>&1 & BR=$!; PIDS="$PIDS $BR"
  OV=0
else
  BR=0 OV=0; : > "$R/bridge.log"
fi
sleep 2
echo "start $(t)" > "$R/events"
# GPU_BURST=PERIOD_MS:LAYERS: another GPU client drawing graphs in bursts
# (gpu-burst.c) on the GPU of the main compositor, for the whole run
rm -f "$R/burst.log"
if [ -n "${GPU_BURST:-}" ]; then
  "$B/gpu-burst" "${GPU_NODE:-/dev/dri/renderD128}" "${GPU_BURST%%:*}" 42 "${GPU_BURST#*:}" \
    "$R/burst.log" > "$R/burst.out" 2>&1 & GB=$!; PIDS="$PIDS $GB"
fi
# a short client first: the GL driver grows its pools at the first frames
# a process draws for a client (NVIDIA: new uncached pages, ~5 ms in the
# main thread, one missed refresh ~0.7 s in), once per process; the
# measured run is the steady state
WAYLAND_DISPLAY=rt-main "$B/rt-cadence" 3 "$R/warmup.log" > /dev/null 2>&1 || true
WAYLAND_DISPLAY=rt-main "$B/rt-cadence" 40 "$R/cadence.log" > "$R/cadence.out" & CA=$!; PIDS="$PIDS $CA"
sig() { [ "$UI" != 0 ] && kill -$1 $UI || true; }
sleep 12; echo "stop $(t)" >> "$R/events"; sig STOP
sleep 10; echo "cont $(t)" >> "$R/events"; sig CONT
sleep 8;  echo "kill $(t)" >> "$R/events"; sig KILL
pw-dump > "$R/pw-dump.json" 2>/dev/null || true
wait $CA
[ "$OV" != 0 ] && kill $OV 2>/dev/null || true
[ "$BR" != 0 ] && { kill $BR 2>/dev/null || true; wait $BR 2>/dev/null || true; }
kill $MAIN $WP $PW 2>/dev/null || true
cat "$R/cadence.out"; [ "$BR" != 0 ] && cat "$R/bridge.out"
python3 "$(dirname "$0")/step1_report.py" "$R"
