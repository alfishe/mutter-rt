#!/bin/sh
# Runs a command in the test container with the source tree mounted:
#   tools/verification/rt-test/run.sh [--gpu] [--ui-libs] COMMAND...
# The build directory is build-ct/ (separate from a host build). --gpu passes
# a GPU (RT_TEST_RENDER_NODE, default renderD128: the first; its render node, and its primary node for a headless mutter
# to find the render node through); with the
# NVIDIA driver on the host, also its devices and its user space (EGL, GBM,
# read-only from the host: it has to match the kernel module). --ui-libs
# puts build-ct's (UI_LIBS_BUILD's) private libraries and typelibs (clutter, cogl, mtk, Meta) in
# place of the system's mutter-18 directory, for the system gnome-shell on
# this build (gnome-shell finds them there through its RUNPATH and its
# compiled-in typelib directory, ahead of LD_LIBRARY_PATH/GI_TYPELIB_PATH).
# The environment stays outside except the tests' switches (CADENCE_*,
# UI_WRAP, UI_SHELL_BUILD, CORE_WRAP, UI_OWN_MONITORS, MONITOR_SIZE, CLUTTER_DEBUG, PHASE, PLUGIN, RATE, SEED, TIMING) and
# MUTTER_*: `CADENCE_DUMP=1 run.sh ... python3 shell_ui_test.py ...` works.
# RT_TEST_RTPRIO=1: the container may use real-time scheduling
# (CAP_SYS_NICE, RLIMIT_RTPRIO 99, RLIMIT_NICE 40: nice down to -20),
# e.g. CORE_WRAP="chrt -r 10" for a core at the priority rtkit gives a
# session's compositor (no rtkit in here).
# RT_TEST_HOST_RTKIT=1: the host's RTKit instead: the host's system bus
# socket (no AppArmor confinement: docker's profile denies D-Bus) and the
# host's process IDs (--pid=host; RTKit looks the threads it
# is asked about up in its /proc), e.g. for the core's RTKit requests
# (MUTTER_RT_MAIN_REALTIME=1, the UI's nice level). The host's system
# services see the container's clients then: give a UI a bus of its own.
set -eu
cd "$(dirname "$0")/../../.."
IMG=mutter-rt-test:26.04
docker image inspect $IMG > /dev/null 2>&1 || docker build -t $IMG tools/verification/rt-test
DEV=""
if [ "${1:-}" = --gpu ]; then
  shift
  # the node's group (the host's render group, unknown in the image)
  RN=${RT_TEST_RENDER_NODE:-renderD128}
  DEV="--device /dev/dri/$RN --group-add $(stat -c %g /dev/dri/$RN)"
  # a headless mutter finds the render node through the GPU's primary node
  # and udev's database (read-only; without them, a renderer without a GPU:
  # no dmabuf). Headless, mutter does no mode setting on it.
  CARD=$(ls /sys/class/drm/$RN/device/drm 2>/dev/null | grep '^card' | head -1)
  [ -n "$CARD" ] && DEV="$DEV --device /dev/dri/$CARD"
  [ -d /run/udev ] && DEV="$DEV -v /run/udev:/run/udev:ro"
  if [ -e /dev/nvidiactl ]; then
    for d in /dev/nvidia0 /dev/nvidiactl /dev/nvidia-modeset /dev/nvidia-uvm; do
      [ -e $d ] && DEV="$DEV --device $d"
    done
    LIB=/usr/lib/x86_64-linux-gnu
    for f in $LIB/libEGL_nvidia.so.* $LIB/libGLESv2_nvidia.so.* $LIB/libnvidia-*.so.* \
             $LIB/gbm/nvidia-drm_gbm.so /usr/share/glvnd/egl_vendor.d/10_nvidia.json \
             /usr/share/egl/egl_external_platform.d/*nvidia*.json; do
      [ -e "$f" ] && DEV="$DEV -v $f:$f:ro"
    done
  fi
fi
LIBS=""
if [ "${1:-}" = --ui-libs ]; then
  shift
  # links to the paths inside the container; UI_LIBS_BUILD: another build
  UB=${UI_LIBS_BUILD:-build-ct}
  L=$UB/ui-mutter-18
  rm -rf $L && mkdir -p $L
  for f in mtk/mtk/libmutter-mtk-18.so.0 mtk/mtk/Mtk-18.typelib \
           cogl/cogl/libmutter-cogl-18.so.0 cogl/cogl/Cogl-18.typelib \
           clutter/clutter/libmutter-clutter-18.so.0 clutter/clutter/Clutter-18.typelib \
           src/Meta-18.typelib; do
    ln -s /src/$UB/$f $L/
  done
  LIBS="-v $PWD/$L:/usr/lib/x86_64-linux-gnu/mutter-18:ro"
fi
# UI_SHELL_BUILD: a gnome-shell build directory on the host (gnome-shell-rt's
# build/): its binary, private libraries, typelibs and resources in place of
# the image's gnome-shell (the shell's JS is compiled into libshell). Its
# RUNPATH's $ORIGIN is wrong behind the mounts: shell_ui_test.py adds
# /usr/lib/gnome-shell to the UI's LD_LIBRARY_PATH.
if [ -n "${UI_SHELL_BUILD:-}" ]; then
  G=$(cd "$UI_SHELL_BUILD" && pwd)
  P=/usr/lib/gnome-shell
  D=/usr/share/gnome-shell
  for m in src/gnome-shell:/usr/bin/gnome-shell \
           src/libshell-18.so:$P/libshell-18.so src/st/libst-18.so:$P/libst-18.so \
           src/libgnome-shell-menu.so:$P/libgnome-shell-menu.so \
           subprojects/gvc/libgvc.so:$P/libgvc.so ?subprojects/shew/src/libshew-0.so:$P/libshew-0.so \
           src/Shell-18.typelib:$P/Shell-18.typelib src/st/St-18.typelib:$P/St-18.typelib \
           subprojects/gvc/Gvc-1.0.typelib:$P/Gvc-1.0.typelib \
           ?subprojects/shew/src/Shew-0.typelib:$P/girepository-1.0/Shew-0.typelib \
           data/gnome-shell-theme.gresource:$D/gnome-shell-theme.gresource \
           data/gnome-shell-dbus-interfaces.gresource:$D/gnome-shell-dbus-interfaces.gresource \
           data/gnome-shell-icons.gresource:$D/gnome-shell-icons.gresource \
           data/gnome-shell-osk-layouts.gresource:$D/gnome-shell-osk-layouts.gresource; do
    # ?: built only by some versions (gnome-shell 50 takes shew from the
    # system): the image's stays when the build has none
    case $m in \?*) m=${m#\?}; [ -e "$G/${m%%:*}" ] || continue ;; esac
    [ -e "$G/${m%%:*}" ] || { echo "UI_SHELL_BUILD: no $G/${m%%:*}" >&2; exit 2; }
    LIBS="$LIBS -v $G/${m%%:*}:${m#*:}:ro"
  done
fi
# the tests' switches (docker passes no environment of ours): the ones
# the verification scripts read, and MUTTER_* for the core and the UI
ENVS=""
for v in $(env | grep -oE '^(CADENCE_[A-Z_]*|UI_WRAP|UI_SHELL_BUILD|CORE_WRAP|UI_OWN_MONITORS|MONITOR_SIZE|CLUTTER_DEBUG|PHASE|PLUGIN|RATE|SEED|TIMING|LP_[A-Z_]*|MUTTER_[A-Z0-9_]*)=' | tr -d =); do
  ENVS="$ENVS -e $v"
done
RT=""
[ "${RT_TEST_RTPRIO:-}" = 1 ] && RT="--cap-add SYS_NICE --ulimit rtprio=99 --ulimit nice=40"
[ "${RT_TEST_HOST_RTKIT:-}" = 1 ] &&
  RT="$RT --pid=host --security-opt apparmor=unconfined -v /run/dbus/system_bus_socket:/run/dbus/system_bus_socket"
exec docker run --rm --init $RT $DEV $LIBS $ENVS --tmpfs /tmp:mode=1777 --tmpfs /run/user/1000:uid=1000,mode=700 \
  -e XDG_RUNTIME_DIR=/run/user/1000 -v "$PWD:/src" "$IMG" \
  sh -c 'mkdir -p /tmp/.X11-unix && chmod 1777 /tmp/.X11-unix && exec "$@"' sh "$@"
