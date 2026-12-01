#!/bin/sh
# Builds rt-mirror-dump (and rt-cadence etc. through ../rt-test):
#   build.sh [BUILD_DIR]     (relative to the source root, default build-ct)
set -eu
cd "$(dirname "$0")"
D=../../../${1:-build-ct}
O=$D/mirror.d
mkdir -p "$O"
X=../../../src/wayland/protocol/mutter-rt-ui.xml
wayland-scanner client-header $X "$O/mutter-rt-ui-client-protocol.h"
wayland-scanner private-code $X "$O/mutter-rt-ui-protocol.c"
cc -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$O" rt-mirror-dump.c "$O/mutter-rt-ui-protocol.c" \
  $(pkg-config --cflags --libs wayland-client) -o "$D/rt-mirror-dump"
sh ../rt-test/build-cadence.sh "${1:-build-ct}"
