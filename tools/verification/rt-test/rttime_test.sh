#!/bin/sh
# The real-time main thread over its budget is demoted, not killed
# (docs/rt-compositor.md; src/backends/native/meta-backend-native.c).
#
#   rttime_test.sh BUILD [SECONDS]
#
# On the host (RTKit on the system bus; not in the container): BUILD's
# mutter, headless, MUTTER_RT_MAIN_REALTIME=1 with a budget of 2 ms
# (MUTTER_RT_MAIN_RTTIME_SOFT_US), rt-cadence drawing on it for SECONDS
# (10) and rt-busy keeping its main loop busy once a second. Before the
# fix the soft limit was the hard one: a main loop busy for RTKit's
# RTTimeUSecMax (200 ms; a resize to 4K with windows) killed the session
# with SIGKILL. Checks: the core made its main thread real time,
# got demoted and made real time again at least twice, and is alive at the
# end. Private runtime dir and session bus; everything started is stopped
# by PID at the end (also on errors and signals). Exit status 1 on failure.
set -u
B=$(cd "${1:?BUILD}" && pwd)
SECS=${2:-10}
R=$B/rttime-test
rm -rf "$R"; mkdir -p "$R/run"; chmod 700 "$R/run"
PIDS=
cleanup() {
  trap - EXIT TERM INT HUP
  [ -z "$PIDS" ] || kill $PIDS 2>/dev/null
  sleep 0.5
  [ -z "$PIDS" ] || kill -9 $PIDS 2>/dev/null
}
trap cleanup EXIT
trap 'exit 1' TERM INT HUP

export XDG_RUNTIME_DIR=$R/run
unset DISPLAY WAYLAND_DISPLAY
dbus-daemon --session --fork --print-address=1 --print-pid=1 > "$R/bus" || exit 1
export DBUS_SESSION_BUS_ADDRESS=$(sed -n 1p "$R/bus")
PIDS="$PIDS $(sed -n 2p "$R/bus")"

MUTTER_RT_MAIN_REALTIME=1 MUTTER_RT_MAIN_RTTIME_SOFT_US=2000 \
  GSETTINGS_SCHEMA_DIR=$B/schemas \
  "$B/src/mutter" --mutter-plugin="$B/src/compositor/plugins/libdefault.so" --headless --wayland --no-x11 --wayland-display=rttime-test \
  --virtual-monitor 3840x2160 > "$R/core.log" 2>&1 &
CORE=$!
PIDS="$PIDS $CORE"
for i in $(seq 1 100); do [ -S "$R/run/rttime-test" ] && break; sleep 0.1; done
WAYLAND_DISPLAY=rttime-test "$B/rt-cadence" "$SECS" "$R/cadence.log" > "$R/app.out" 2>&1 &
PIDS="$PIDS $!"
# the main loop over its budget for certain: a burst of requests every
# second (rt-busy), run without sleeping (drawing alone rarely keeps a fast
# CPU busy for a scheduler tick)
WAYLAND_DISPLAY=rttime-test "$B/rt-busy" "$SECS" > "$R/busy.out" 2>&1 &
PIDS="$PIDS $!"
sleep $((SECS + 2))

FAIL=0
check() {
  if [ "$1" = 0 ]; then echo "PASS  $2"; else echo "FAIL  $2"; FAIL=1; fi
}
grep -q "Made the main thread real time scheduled" "$R/core.log"; check $? "the main thread is real time"
# twice: the kernel raises the soft limit after a SIGXCPU, the second time
# over budget was SIGKILL until the limit was set again on promotion
D=$(grep -c "busy past its real time budget" "$R/core.log")
P=$(grep -c "is real time again" "$R/core.log")
[ "$D" -ge 2 ]; check $? "over budget: demoted (SIGXCPU), $D times"
[ "$P" -ge 2 ]; check $? "made real time again, $P times"
kill -0 $CORE 2>/dev/null; check $? "the core is alive"
grep -E "budget|real time" "$R/core.log" | head -5
[ $FAIL = 0 ] && echo "all passed" || echo "failed (log: $R/core.log)"
exit $FAIL
