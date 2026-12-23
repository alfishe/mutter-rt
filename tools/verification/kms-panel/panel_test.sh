#!/bin/sh
# mutter-rt on a physical monitor: the split session (session-shell.sh: the
# real-time core on KMS, the GNOME UI in its own process) as the display
# server of a real seat session, on a free virtual terminal, then back.
#
#   tools/verification/kms-panel/panel_test.sh [BUILD | system | stock] [VT] [OUT]
#
# BUILD (default build-o2) or system (the installed mutter-rt packages); VT:
# the virtual terminal for the session (default 5, must be free); OUT: the
# results directory (default BUILD/kms-panel, scratch/kms-panel or
# scratch/kms-panel-stock).
# stock: the baseline, stock gnome-shell on the distribution's mutter as
# one process, same runs and load. STOCK_ROOT (default scratch/stock-root)
# holds the distribution's packages unpacked (dpkg-deb -x of libmutter,
# gir1.2-mutter, mutter-common-bin, gnome-shell, gnome-shell-common): each
# of its files that is installed is bind mounted over the installed one in
# the test session only; the system stays as it is. The split session's
# checks (real-time main thread, the UI process) do not apply there.
# Needs: a monitor connected, passwordless sudo (systemd-run, chvt), RTKit.
# The desktop on the current VT stays logged in; the test switches to VT and
# back to it at the end, also when it fails or is interrupted.
#
# A transient unit with PAM's "login" stack makes a seat0 session of the
# invoking user on VT (session.sh runs in it with a session bus and a runtime
# directory of its own). In it: rt-cadence (tools/verification/rt-test) on
# the core in the monitor's current mode, then in another refresh rate of the
# same size, another size, and the first mode again (gdctl).
# Checks: the core on KMS, its main thread real time; the UI never restarted
# and on the core's GPU (two-GPU machines: the UI's headless backend chose
# by udev rules for headless sessions); every mode applied and the frames
# paced by it; no frame discarded; at most 3 missed refreshes a run.
# LOAD=N: N busy loops (nice 0) on the host while rt-cadence runs; for A/B,
# MUTTER_DEBUG_KMS_SCHEDULING_PRIORITY (mutter's own debug setting) reaches
# the core.
# Prints PASS/FAIL lines, "all passed" or "N failed"; exit status 1 on a fail.
set -u
T=$(cd "$(dirname "$0")" && pwd)
S=$(cd "$T/../../.." && pwd)
ARG=${1:-build-o2} VT=${2:-5}
BINDS=
if [ "$ARG" = stock ]; then
  BUILD=; O=${3:-$S/scratch/kms-panel-stock}
  R=$(cd "${STOCK_ROOT:-$S/scratch/stock-root}" 2>/dev/null && pwd) ||
    { echo "no STOCK_ROOT (the distribution's packages unpacked)" >&2; exit 2; }
  [ -f "$R/usr/bin/gnome-shell" ] && ls "$R"/usr/lib/*/libmutter-*.so.0.0.0 > /dev/null 2>&1 ||
    { echo "$R: no gnome-shell or libmutter in it" >&2; exit 2; }
  BINDS=$(cd "$R" && find . -type f | sed 's|^\.||' | while read -r f; do
            [ -f "$f" ] && printf ' -p BindReadOnlyPaths=%s:%s' "$R$f" "$f"; done)
  STOCK_LIBMUTTER_MD5=$(md5sum "$R"/usr/lib/*/libmutter-*.so.0.0.0 | cut -d' ' -f1)
  export STOCK_LIBMUTTER_MD5
elif [ "$ARG" = system ]; then
  BUILD=; O=${3:-$S/scratch/kms-panel}
else
  if [ -d "$S/$ARG" ]; then BUILD=$(cd "$S/$ARG" && pwd); else BUILD=$(cd "$ARG" && pwd) || exit 2; fi
  O=${3:-$BUILD/kms-panel}
fi
CAD=$(ls "${BUILD:-$S/build-o2}"/rt-cadence "$S"/build*/rt-cadence 2>/dev/null | head -1)
[ -x "$CAD" ] || { echo "no rt-cadence (tools/verification/rt-test/build-cadence.sh)" >&2; exit 2; }
[ -z "$(ls /dev/tty$VT 2>/dev/null)" ] && { echo "no /dev/tty$VT" >&2; exit 2; }
if loginctl list-sessions --no-legend | awk '{print $1}' | while read -r s; do
     [ "$(loginctl show-session "$s" -p VTNr --value)" = "$VT" ] && echo busy; done | grep -q busy; then
  echo "VT $VT has a session: pick a free one" >&2; exit 2
fi
# a getty there (logind starts one when a switch lands on an empty VT)
# holds the terminal: the session could not take it
if systemctl is-active -q "getty@tty$VT" || systemctl is-active -q "autovt@tty$VT"; then
  echo "VT $VT has a getty: pick another, or stop getty@tty$VT if nobody uses it" >&2; exit 2
fi
rm -rf "$O"; mkdir -p "$O"
BACK=$(sed 's/tty//' /sys/class/tty/tty0/active)
UNIT=mutter-rt-kms-panel-$$
# what the session's buses activated outlives them (the accessibility bus's
# daemon): the session goes as a whole
back() {
  sudo chvt "$BACK"
  sudo systemctl stop "$UNIT" 2>/dev/null
  sudo systemctl reset-failed "$UNIT" 2>/dev/null
  ID=$(sed -n 's/^session_id //p' "$O/facts" 2>/dev/null)
  [ -n "$ID" ] && sudo systemctl stop "session-$ID.scope" 2>/dev/null
  true
}
trap back EXIT
trap 'exit 1' INT TERM
sudo systemd-run --quiet --unit="$UNIT" -p PAMName=login -p User="$(id -un)" -p TTYPath=/dev/tty$VT \
  -p StandardInput=tty -p StandardOutput=file:"$O/unit.log" -p StandardError=file:"$O/unit.log" \
  -p TTYReset=yes -p TTYVHangup=yes -p RuntimeMaxSec=300 \
  -E XDG_SESSION_TYPE=wayland -E XDG_SESSION_CLASS=user \
  -E MUTTER_RT_BUILD="${BUILD:-/nonexistent-mutter-rt-build}" -E LOAD="${LOAD:-0}" \
  -E PANEL_MODE="$([ "$ARG" = stock ] && echo stock || echo split)" $BINDS \
  ${MUTTER_DEBUG_KMS_SCHEDULING_PRIORITY:+-E MUTTER_DEBUG_KMS_SCHEDULING_PRIORITY=$MUTTER_DEBUG_KMS_SCHEDULING_PRIORITY} \
  /usr/bin/dbus-run-session -- /bin/sh "$T/session.sh" "$O" "$S" "$CAD" ||
  { echo "systemd-run failed" >&2; exit 2; }
# switch only to the test's own session: an empty VT would get a getty
i=0
while ! grep -q '^session_id ' "$O/facts" 2>/dev/null; do
  i=$((i + 1))
  if [ $i -gt 100 ] || ! systemctl is-active -q "$UNIT"; then
    echo "the test session did not start (unit.log, journalctl -u $UNIT)" >&2
    exit 2
  fi
  sleep 0.1
done
sudo chvt "$VT"
while systemctl is-active -q "$UNIT"; do sleep 1; done
back; trap - EXIT
python3 "$T/panel_report.py" "$O"
