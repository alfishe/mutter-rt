#!/bin/sh
# Builds what the KMS tests in the VM need into BUILD (a host build: the
# guest runs the host's libraries): vrr-shim.so, and rt-mirror-dump,
# rt-cadence etc. through ../mirror/build.sh.
#   tools/verification/kms-vm/build.sh [BUILD_DIR]   (relative to the source
#                                                     root, default build-o2)
set -eu
cd "$(dirname "$0")"
D=../../../${1:-build-o2}
cc -shared -fPIC -O2 -g -Wall -Wextra vrr-shim.c $(pkg-config --cflags --libs libdrm) -ldl \
  -o "$D/vrr-shim.so"
sh ../mirror/build.sh "${1:-build-o2}"
