#!/bin/sh
# One timing run (inside the test container): a headless mutter with one
# virtual monitor, rt-cadence on it.
#   cadence.sh MUTTER RATE SECONDS [LOG]     e.g. cadence.sh build-ct/src/mutter 240 10
set -eu
M=$1 RATE=$2 SECS=$3 LOG=${4:-}
export WAYLAND_DISPLAY=rt-test-$$
# the build's own schemas beside the system ones
B=$(cd "$(dirname "$M")/.." && pwd)
if [ ! -f "$B/schemas/gschemas.compiled" ]; then
  mkdir -p "$B/schemas"
  cp /usr/share/glib-2.0/schemas/*.xml "$B"/data/*.gschema.xml "$B/schemas/"
  glib-compile-schemas "$B/schemas"
fi
export GSETTINGS_SCHEMA_DIR="$B/schemas"
dbus-run-session -- sh -c "
  $M --mutter-plugin=$(cd $(dirname $M) && pwd)/compositor/plugins/libdefault.so --headless --wayland --no-x11 --wayland-display=$WAYLAND_DISPLAY --virtual-monitor 1920x1080@$RATE > /tmp/mutter-$$.log 2>&1 &
  MP=\$!
  for i in \$(seq 1 50); do [ -S \$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY ] && break; sleep 0.1; done
  build-ct/rt-cadence $SECS $LOG
  kill \$MP; wait \$MP 2>/dev/null || true
"
