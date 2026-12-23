#!/bin/sh
# session-shell.sh's session ends clean: a session (core and UI, headless,
# one virtual monitor) in a runtime dir of its own on a bus of its own,
# stopped with SIGTERM to every process of it at once, as a remote desktop
# server stops it; then its UI data directory (mutter-rt-ui-data-NAME) and
# the UI's display socket (NAME-ui, its lock) are gone and neither its core
# nor its UI is left (what the test's bus activated is the bus's, stopped and
# unmounted at the end). Run on the test host (a GPU, build-o2).
#
# usage: tools/verification/rt-test/session_shell_test.sh [BUILD | system]
# system: the installed mutter-rt package (session-shell.sh without a build).
# Prints PASS/FAIL lines, "all passed" or "N failed"; exit status 1 on a fail.
set -u
cd "$(dirname "$0")/../../.."
if [ "${1:-}" = system ]; then
  # no build there: session-shell.sh takes /usr/bin/mutter and its rt plugin
  B=/nonexistent-mutter-rt-build CORE=/usr/bin/mutter
else
  B=$(cd "${1:-build-o2}" && pwd) CORE=$B/src/mutter
fi
# absolute: a relative XDG_RUNTIME_DIR is no runtime dir to Wayland (the core
# cannot create its socket); run_all.sh passes a relative TMPDIR
W=$(cd "$(mktemp -d "${TMPDIR:-/tmp}/session-shell-test.XXXXXX")" && pwd)
chmod 700 "$W"
NAME=rt-session-test
FAILED=0
check() { if [ "$1" = 0 ]; then echo "PASS  $2"; else echo "FAIL  $2"; FAILED=$((FAILED + 1)); fi; }

XDG_RUNTIME_DIR=$W MUTTER_RT_BUILD=$B setsid dbus-run-session -- \
  sh tools/verification/rt-test/session-shell.sh --headless --wayland --no-x11 \
  --wayland-display=$NAME --virtual-monitor 800x600 > "$W/session.log" 2>&1 &
S=$!
i=0
while [ ! -d "$W/mutter-rt-ui-data-$NAME" ] || ! grep -q "UI process started" "$W/session.log"; do
  i=$((i + 1))
  [ $i -lt 300 ] || break
  sleep 0.1
done
[ -d "$W/mutter-rt-ui-data-$NAME" ]; check $? "the session's UI data directory while it runs"
grep -q "UI process started" "$W/session.log"; check $? "the core started the UI"
sleep 1
[ -S "$W/$NAME-ui" ]; check $? "the UI's display socket while it runs"
# the core gives the UI's main thread its nice level through RTKit (when
# the host has RTKit; otherwise the core says so and this is skipped)
UI=$(pgrep -s "$S" -f -- "--wayland-display=$NAME-ui" | head -1)
if grep -q "UI process (pid [0-9]*) at normal priority" "$W/session.log"; then
  echo "SKIP  the UI's nice level: $(grep -o "at normal priority.*" "$W/session.log" | head -1)"
else
  [ -n "$UI" ] && [ "$(ps -o ni= -p "$UI" | tr -d ' ')" = -10 ] &&
    grep -q "UI process (pid $UI) at nice -10" "$W/session.log"
  check $? "the UI process at nice -10 (pid $UI: $(ps -o ni= -p "${UI:-0}" | tr -d ' '))"
fi
# the UI renders on the core's GPU, whatever udev rules prefer for headless
# sessions (the core passes its render node: MUTTER_RT_UI_MAIN_DEVICE); the
# core's choice is the first one logged. No GPU (software rendering): skipped
# (a build's core with the installed UI libraries: skipped)
CORE_GPU=$(grep -m1 -o "GPU [^ ]* selected primary" "$W/session.log" | cut -d' ' -f2)
UI_GPU=$(grep -o "GPU [^ ]* selected primary: the mutter-rt core's" "$W/session.log" | head -1 | cut -d' ' -f2)
CORE_PID=$(pgrep -s "$S" -f -- "--wayland-display=$NAME( |$)" | while read -r p; do
             case "$(readlink /proc/$p/exe)" in */mutter) echo $p;; esac; done | head -1)
lib() { grep -m1 -o '/[^ ]*libmutter-18\.so[^ ]*' "/proc/$1/maps" 2>/dev/null; }
if [ -z "$CORE_GPU" ]; then
  echo "SKIP  the UI on the core's GPU: no GPU"
elif [ -n "$UI" ] && [ -n "$CORE_PID" ] && [ "$(lib "$UI")" != "$(lib "$CORE_PID")" ]; then
  echo "SKIP  the UI on the core's GPU: the UI runs $(lib "$UI"), the core $(lib "$CORE_PID")"
else
  [ "$UI_GPU" = "$CORE_GPU" ]; check $? "the UI renders on the core's GPU (core $CORE_GPU, UI ${UI_GPU:-its own choice})"
fi
# every process of the session at once, as the server stops the session it
# started (the wrapper, the core and the UI among them)
WRAP=$(pgrep -s "$S" -f "^sh tools/verification/rt-test/session-shell.sh" | head -1)
[ -n "$WRAP" ] && kill -TERM $(pgrep -s "$S")
i=0
while pgrep -s "$S" -f "$CORE|gnome-shell" > /dev/null && [ $i -lt 100 ]; do
  i=$((i + 1)); sleep 0.1
done
[ -n "$WRAP" ]; check $? "the session's wrapper found and stopped"
sleep 0.5
[ ! -e "$W/mutter-rt-ui-data-$NAME" ]; check $? "the UI data directory is gone with the session"
[ ! -e "$W/$NAME-ui" ] && [ ! -e "$W/$NAME-ui.lock" ]; check $? "the UI's display socket and lock are gone"
LEFT=$(pgrep -s "$S" -f "$CORE|gnome-shell" | tr '\n' ' ')
[ -z "$LEFT" ]; check $? "neither core nor UI left: $LEFT"
# the rest of the test's own process session (the bus and what it
# activated), and their mounts in its runtime dir
REST=$(pgrep -s "$S" | tr '\n' ' ')
[ -n "$REST" ] && kill -TERM $REST 2>/dev/null
sleep 1
REST=$(pgrep -s "$S" | tr '\n' ' ')
[ -n "$REST" ] && kill -KILL $REST 2>/dev/null
wait $S 2>/dev/null
for m in $(awk -v w="$(readlink -f "$W")" 'index($2, w "/") == 1 {print $2}' /proc/mounts); do
  fusermount -u "$m" 2>/dev/null || umount "$m" 2>/dev/null
done
rm -rf -- "$W"
if [ $FAILED = 0 ]; then echo "all passed"; else echo "$FAILED failed"; exit 1; fi
