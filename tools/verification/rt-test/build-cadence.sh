#!/bin/sh
# Builds rt-cadence, ui-bridge, gpu-burst, shm-pattern, shm-resize and rt-busy:  build-cadence.sh [BUILD_DIR]
# BUILD_DIR relative to the source root, default build-ct (the container's).
set -eu
cd "$(dirname "$0")"
D=../../../${1:-build-ct}
O=$D/rt-cadence.d
mkdir -p "$O"
P=/usr/share/wayland-protocols
for x in stable/presentation-time/presentation-time stable/viewporter/viewporter \
         stable/xdg-shell/xdg-shell staging/single-pixel-buffer/single-pixel-buffer-v1 \
         stable/linux-dmabuf/linux-dmabuf-v1; do
  n=$(basename $x)
  wayland-scanner client-header $P/$x.xml "$O/$n-client-protocol.h"
  wayland-scanner private-code $P/$x.xml "$O/$n-protocol.c"
done
cc -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -I"$O" ui-bridge.c "$O"/xdg-shell-protocol.c \
  "$O"/linux-dmabuf-v1-protocol.c \
  $(pkg-config --cflags --libs wayland-client wayland-cursor gio-2.0 gio-unix-2.0 libpipewire-0.3 libdrm) -o "$D/ui-bridge"
cc -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$O" rt-cadence.c "$O"/presentation-time-protocol.c "$O"/viewporter-protocol.c \
  "$O"/xdg-shell-protocol.c "$O"/single-pixel-buffer-v1-protocol.c \
  $(pkg-config --cflags --libs wayland-client) -o "$D/rt-cadence"
cc -O2 -g -Wall -Wextra -Wno-unused-parameter gpu-burst.c \
  $(pkg-config --cflags --libs egl glesv2 gbm) -lm -o "$D/gpu-burst"
cc -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$O" shm-pattern.c "$O"/xdg-shell-protocol.c \
  $(pkg-config --cflags --libs wayland-client) -o "$D/shm-pattern"
cc -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$O" shm-resize.c "$O"/xdg-shell-protocol.c \
  $(pkg-config --cflags --libs wayland-client) -o "$D/shm-resize"
cc -O2 -g -Wall -Wextra -Wno-unused-parameter rt-busy.c \
  $(pkg-config --cflags --libs wayland-client) -o "$D/rt-busy"
