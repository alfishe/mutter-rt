#!/bin/sh
# A core without its X11 frames client lives on: a build's mutter run
# outside its build directory finds no frames client (an uninstalled build
# looks for ./src/frames/mutter-x11-frames), and meta_x11_display_init_frames_client
# handed the missing subprocess to g_subprocess_wait_async: SIGSEGV as soon
# as Xwayland was up (glib without its argument checks). Found running a
# build as a seat's display server (tools/verification/kms-panel).
# Headless, one virtual monitor, X11 on, in an empty directory, on a bus and
# runtime directory of its own; the core must still run after Xwayland
# started and the frames client failed.
#
# usage: tools/verification/rt-test/x11_frames_test.sh [BUILD]   (default build-o2)
# Prints PASS/FAIL lines, "all passed" or "N failed"; exit status 1 on a fail.
set -u
S=$(cd "$(dirname "$0")/../../.." && pwd)
B=$(cd "$S/${1:-build-o2}" 2>/dev/null && pwd) || B=$(cd "${1:-build-o2}" && pwd) || exit 2
FAILED=0
check() { if [ "$1" = 0 ]; then echo "PASS  $2"; else echo "FAIL  $2"; FAILED=$((FAILED + 1)); fi; }
W=$(mktemp -d "${TMPDIR:-/tmp}/x11-frames-test.XXXXXX")
trap 'rm -rf "$W"' EXIT
mkdir -m 700 "$W/run"
cd "$W" || exit 2
XDG_RUNTIME_DIR=$W/run GSETTINGS_SCHEMA_DIR=$B/schemas setsid dbus-run-session -- \
  "$B/src/mutter" --mutter-plugin="$B/src/compositor/plugins/libdefault.so" \
  --headless --wayland --wayland-display=x11-frames-test \
  --virtual-monitor 640x480 > "$W/core.log" 2>&1 &
S_PID=$!
i=0
while ! grep -q "frames client" "$W/core.log" && kill -0 $S_PID 2>/dev/null; do
  i=$((i + 1)); [ $i -lt 150 ] || break; sleep 0.1
done
sleep 2
grep -q "Could not launch X11 frames client" "$W/core.log"
check $? "Xwayland started and the frames client could not (the path under test ran)"
CORE=$(pgrep -s $S_PID -x mutter | head -1)
[ -n "$CORE" ] && ! grep -q "Segmentation fault" "$W/core.log"
check $? "the core lives on without its frames client"
kill -TERM $(pgrep -s $S_PID) 2>/dev/null
sleep 1
kill -KILL $(pgrep -s $S_PID) 2>/dev/null
if [ $FAILED = 0 ]; then echo "all passed"; else echo "$FAILED failed"; exit 1; fi
