#!/bin/sh
# session-shell.sh: a desktop session on the split compositor, standing in
# for "gnome-shell" in a remote desktop server's headless session (put a
# link named gnome-shell to this script first on the server's PATH). The
# server starts "gnome-shell --headless --wayland --no-x11
# --wayland-display=NAME [--mode=M]" on its session bus; this runs
# (docs/user/README.md):
#   - the session's compositor, the core: mutter-rt with the rt plugin, no
#     JS, on NAME and the server's bus (ScreenCast, RemoteDesktop for the
#     server); applications run here;
#   - the UI process, which the core starts (MUTTER_RT_UI_COMMAND) and
#     restarts: the system gnome-shell (mode M) in the UI role, on the
#     session's bus (its org.gnome.Mutter.* names queue behind the core's);
#     it mirrors the core's windows, shows its panel and
#     overview as layers of the core and gets their input from the core;
#     applications it launches go to NAME (MUTTER_RT_APP_WAYLAND_DISPLAY).
# The UI gnome-shell must load mutter-rt's libmutter: MUTTER_RT_UI_LIBDIR
# is put first in its LD_LIBRARY_PATH; GI typelibs and private libraries
# found through gnome-shell's RUNPATH must be mutter-rt's too (a private
# mount namespace binding them, set up by whoever starts the server).
# Environment:
#   MUTTER_RT_BUILD        build dir (default: build-o2 next to tools/)
#   MUTTER_RT_UI_LIBDIR    libdir for the UI gnome-shell (default: none)
#   MUTTER_RT_SPLIT=0      A/B: plain gnome-shell, no split
#   MUTTER_RT_SPLIT=bridge A/B: phase 1, the core with its default plugin,
#                          the UI on a compositor of its own, shown by
#                          ui-bridge as the desktop layer
#   MUTTER_RT_MAIN_REALTIME  as for mutter-rt (default 1 here)
#   MUTTER_RT_UI_BRIDGE_LOG  ui-bridge's per-frame log (its LOG argument)
#   MUTTER_RT_UI_JS=0      the UI without mutter-rt's changes to the shell's
#                          JS (data/rt-ui-shell)
#   MUTTER_RT_UI_ARGS      more arguments for the UI gnome-shell (e.g.
#                          --unsafe-mode: org.gnome.Shell.Eval for tests)
set -u
T=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
B=${MUTTER_RT_BUILD:-$T/../../../build-o2}
SPLIT=${MUTTER_RT_SPLIT:-1}
SHELL_BIN=/usr/bin/gnome-shell

if [ "$SPLIT" = 0 ]; then
  exec env ${MUTTER_RT_UI_LIBDIR:+LD_LIBRARY_PATH=$MUTTER_RT_UI_LIBDIR} $SHELL_BIN "$@"
fi

NAME= MODE=
set -- "$@" --end--
while [ "$1" != --end-- ]; do
  case $1 in
    --wayland-display=*) NAME=${1#*=}; set -- "$@" "$1" ;;
    --mode=*) MODE=${1#*=} ;;
    *) set -- "$@" "$1" ;;
  esac
  shift
done
shift
[ -n "$NAME" ] || { echo "session-shell: no --wayland-display" >&2; exit 2; }

# mutter-rt's changes to the shell's JS for the UI (data/rt-ui-shell): its
# extension as a mode extension, from a data directory of the session's;
# MUTTER_RT_UI_JS=0: none, the shell as it is
UI_ENV= UI_MODE=$MODE D=
# the session's data directory goes with it (a killed wrapper's: the
# debug-runs cleanup), and so does the UI's own display socket: the UI dies
# by SIGKILL with the core (PR_SET_PDEATHSIG) and cannot remove it. Its lock
# is held while the UI lives: taken first (up to 2 s), the files go only
# once nothing serves them.
drop_data() {
  case $D in
    */mutter-rt-ui-data-?*) rm -rf -- "$D" ;;
  esac
  U=${XDG_RUNTIME_DIR:-/tmp}/$NAME-ui
  if [ -e "$U.lock" ] && command -v flock > /dev/null; then
    flock -w 2 "$U.lock" rm -f -- "$U" "$U.lock" 2>/dev/null
  fi
}
if [ "${MUTTER_RT_UI_JS:-1}" != 0 ]; then
  D=${XDG_RUNTIME_DIR:-/tmp}/mutter-rt-ui-data-$NAME
  if UI_MODE=$(python3 "$T/../../../data/rt-ui-shell/rt-ui-shell-data.py" "$MODE" "$D"); then
    UI_ENV="XDG_DATA_DIRS=$D:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
  else
    UI_MODE=$MODE
  fi
fi

if [ "$SPLIT" != bridge ]; then
  # The UI is on the session's bus: applications reach the shell's
  # services (portals, org.gnome.Shell) as in a stock session; its
  # org.gnome.Mutter.* names queue behind the core's (no --replace).
  MUTTER_RT_UI_COMMAND="env -u WAYLAND_DISPLAY -u MUTTER_RT_MAIN_REALTIME -u GSETTINGS_SCHEMA_DIR \
${MUTTER_RT_UI_LIBDIR:+LD_LIBRARY_PATH=$MUTTER_RT_UI_LIBDIR} \
MUTTER_RT_APP_WAYLAND_DISPLAY=$NAME $UI_ENV $SHELL_BIN --headless --wayland --no-x11 \
--wayland-display=$NAME-ui${UI_MODE:+ --mode=$UI_MODE}${MUTTER_RT_UI_ARGS:+ $MUTTER_RT_UI_ARGS}"
  MUTTER_RT_MAIN_REALTIME=${MUTTER_RT_MAIN_REALTIME:-1} GSETTINGS_SCHEMA_DIR=$B/schemas \
    MUTTER_RT_UI_COMMAND=$MUTTER_RT_UI_COMMAND \
    "$B/src/mutter" --mutter-plugin="$B/src/compositor/plugins/librt.so" "$@" &
  MAIN=$!
  trap 'kill $MAIN 2>/dev/null' TERM INT HUP
  wait $MAIN
  STATUS=$?
  kill $MAIN 2>/dev/null
  if [ "$(ps -o pgid= -p $$ | tr -d ' ')" = "$$" ]; then
    trap '' TERM; kill -TERM -$$ 2>/dev/null
  fi
  drop_data
  exit $STATUS
fi

MUTTER_RT_MAIN_REALTIME=${MUTTER_RT_MAIN_REALTIME:-1} GSETTINGS_SCHEMA_DIR=$B/schemas \
  "$B/src/mutter" --mutter-plugin="$B/src/compositor/plugins/libdefault.so" "$@" &
MAIN=$!
UI=
stop() {
  kill $MAIN ${UI:+$UI} 2>/dev/null
  # leader of its process group (started alone): what D-Bus activated too
  if [ "$(ps -o pgid= -p $$ | tr -d ' ')" = "$$" ]; then
    trap '' TERM; kill -TERM -$$ 2>/dev/null
  fi
}
trap stop TERM INT HUP

i=0
while [ ! -S "$XDG_RUNTIME_DIR/$NAME" ]; do
  kill -0 $MAIN 2>/dev/null || exit 1
  i=$((i + 1)); [ $i -lt 200 ] || { stop; exit 1; }
  sleep 0.05
done

# The UI's own session bus. Its dbus-daemon starts D-Bus activated
# applications with WAYLAND_DISPLAY=NAME: they belong to the session too.
WAYLAND_DISPLAY=$NAME UI_LIBDIR=${MUTTER_RT_UI_LIBDIR:-} SHELL_BIN=$SHELL_BIN MODE=$MODE \
  BRIDGE=$B/ui-bridge BRIDGE_LOG=${MUTTER_RT_UI_BRIDGE_LOG:-} dbus-run-session -- sh -c '
  env -u WAYLAND_DISPLAY -u MUTTER_RT_MAIN_REALTIME ${UI_LIBDIR:+LD_LIBRARY_PATH=$UI_LIBDIR} \
    MUTTER_RT_APP_WAYLAND_DISPLAY="$WAYLAND_DISPLAY" \
    "$SHELL_BIN" --headless --wayland --no-x11 --unsafe-mode \
    --wayland-display="$WAYLAND_DISPLAY-ui" ${MODE:+--mode=$MODE} &
  S=$!
  trap "kill \$S \${BR:-} 2>/dev/null" TERM INT HUP
  i=0
  until gdbus introspect --session -d org.gnome.Mutter.RemoteDesktop \
          -o /org/gnome/Mutter/RemoteDesktop > /dev/null 2>&1; do
    kill -0 $S 2>/dev/null || exit 1
    i=$((i + 1)); [ $i -lt 300 ] || { kill $S; exit 1; }
    sleep 0.1
  done
  "$BRIDGE" "$DBUS_SESSION_BUS_ADDRESS" virtual 0 $BRIDGE_LOG & BR=$!
  wait $BR
  kill $S 2>/dev/null
  wait
' &
UI=$!
wait $MAIN
STATUS=$?
stop
wait
drop_data
exit $STATUS
