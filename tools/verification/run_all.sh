#!/bin/sh
# Every mutter-rt check in a row, as before a commit; a line per step and the
# FAIL lines of each, logs in OUT (scratch/verification/).
#
#   build      build-ct (container, debug, tests), build-ct-rel (container,
#              release) and build-o2 (host, the real pipeline), and no
#              mutant or temporary marker left in their libmutter
#   conform    clutter's conformance tests (container)
#   mirror     tools/verification/mirror (container)
#   monitor index  shell-ui --monitor-index: a mirror on a monitor the UI
#              does not have (a KMS unplug's order, made certain)
#   clones     shell-ui --clones: window clones drawn by the core, live
#              while the UI is stopped
#   shell-ui   tools/verification/shell-ui with the GPU (SHELL_UI_RUNS
#              times, 3), without it (software rendering, wider
#              tolerances), on the release build, and at 144 Hz (the UI's
#              frames pipelined; the latency there is shown, not counted)
#   kms vm     tools/verification/shell-ui on KMS outputs in a VM
#              (tools/verification/kms-vm), with mode changes, hot plug
#              and VRR (KMS_VM_KERNEL: a readable kernel image)
#   check.sh   tools/verification/rt-test/check.sh on the host at 240 Hz
#   shm copy   tools/verification/rt-test/shm_copy_test.py (host)
#   resize     tools/verification/rt-test/resize_test.py (host): a window
#              resized every frame next to one drawing every refresh
#   session-shell  tools/verification/rt-test/session_shell_test.sh (host):
#              a session stopped leaves no data directory, no process;
#              again on the installed mutter-rt package when there is one
#   rttime     tools/verification/rt-test/rttime_test.sh (host)
#   x11 frames tools/verification/rt-test/x11_frames_test.sh (host): a core
#              without its X11 frames client lives on
#
# Run from anywhere on the test host (a GPU, docker, the builds configured:
# docs/rt-compositor.md). The shell-ui and host checks are timing
# sensitive: the load average is printed per step; on a busy host rerun a
# failing one alone. MARKERS: an extra extended regex of strings no build may
# contain (default: XXX_TMP).
#
# usage: tools/verification/run_all.sh
# env:   OUT (scratch/verification), SHELL_UI_RUNS (3), MARKERS, KMS_VM_KERNEL,
#        O2_IN_CONTAINER
set -u
cd "$(dirname "$0")/../.."
G=${OUT:-scratch/verification}
rm -rf "$G" && mkdir -p "$G"
RT=tools/verification/rt-test/run.sh
SUI=tools/verification/shell-ui/shell_ui_test.py
MARK=${MARKERS:-XXX_TMP}
step() { echo "### $1 $(date +%T) load $(cut -d' ' -f1 /proc/loadavg)"; }
# the result lines of a log: FAIL lines and the totals (a FAIL line may
# follow other output on its line: a VM's console mixes the guest's
# streams); a log with neither totals nor FAILs is a failure itself
sum() {
  grep -aoE "FAIL  .*|all passed|[0-9]+ failed$|^Ok:.*|^Fail:.*|^Timeout:.*" "$1" ||
    echo "FAIL no result in $1"
}

step build
for b in build-ct build-ct-rel; do
  nice $RT ninja -C $b > "$G/build-$b.log" 2>&1 || echo "FAIL build $b"
done
# build-o2 on the host; O2_IN_CONTAINER=1 builds it in the test container
# (a host without mutter's build dependencies; same distribution)
nice ${O2_IN_CONTAINER:+$RT} ninja -C build-o2 > "$G/build-o2.log" 2>&1 || echo "FAIL build build-o2"
for b in build-ct build-ct-rel build-o2; do
  n=$(strings $b/src/libmutter-18.so.0 | grep -cE "$MARK")
  [ "$n" -eq 0 ] || echo "FAIL $b: $n marker string(s) ($MARK) in libmutter"
done

# the test clients of the container's builds (mirror, shell-ui: next to
# the mutter binary a test runs)
for b in build-ct build-ct-rel; do
  { $RT sh tools/verification/mirror/build.sh $b &&
    $RT sh tools/verification/rt-test/build-cadence.sh $b; } > "$G/tools-$b.log" 2>&1 ||
    echo "FAIL build of the test clients ($b)"
done

step conform
timeout 1200 $RT sh -c "cd build-ct && meson test --no-rebuild --suite clutter/conform" > "$G/conform.log" 2>&1
sum "$G/conform.log"

step mirror
timeout 1200 $RT python3 tools/verification/mirror/mirror_test.py build-ct/src/mutter > "$G/mirror.log" 2>&1
sum "$G/mirror.log"

step "shell-ui monitor index"
timeout 600 $RT --ui-libs python3 $SUI build-ct/src/mutter --monitor-index > "$G/shell-ui-monidx.log" 2>&1
sum "$G/shell-ui-monidx.log"

step "shell-ui clones"
timeout 600 $RT --gpu --ui-libs python3 $SUI build-ct/src/mutter --clones > "$G/shell-ui-clones.log" 2>&1
sum "$G/shell-ui-clones.log"

i=1
while [ $i -le "${SHELL_UI_RUNS:-3}" ]; do
  step "shell-ui gpu $i"
  timeout 1200 $RT --gpu --ui-libs python3 $SUI build-ct/src/mutter > "$G/shell-ui-gpu$i.log" 2>&1
  sum "$G/shell-ui-gpu$i.log"
  i=$((i + 1))
done
step "shell-ui no gpu"
timeout 1500 $RT --ui-libs python3 $SUI build-ct/src/mutter > "$G/shell-ui-sw.log" 2>&1
sum "$G/shell-ui-sw.log"
step "shell-ui release"
UI_LIBS_BUILD=build-ct-rel timeout 1200 $RT --gpu --ui-libs python3 $SUI build-ct-rel/src/mutter \
  > "$G/shell-ui-rel.log" 2>&1
sum "$G/shell-ui-rel.log"

# 144 Hz: the UI's frames pipelined (the default above 90 Hz). Gated on
# the cadence and on no frame presented by the deferred timeout; the latency
# to half the frames (a refresh more when pipelined, 15-18 ms) is shown,
# not counted.
step "shell-ui 144 Hz (gate: all but latency)"
timeout 1200 $RT --gpu --ui-libs python3 $SUI build-ct/src/mutter --rate 144 \
  > "$G/shell-ui-144.log" 2>&1
grep -aE "^FAIL" "$G/shell-ui-144.log" | grep -a "latency" | sed 's/^FAIL/info/'
grep -aE "^FAIL" "$G/shell-ui-144.log" | grep -av "latency"
grep -aqE "^(PASS|FAIL).*by the timeout" "$G/shell-ui-144.log" ||
  echo "FAIL shell-ui 144: no timeout check in the log"

# KMS outputs in a VM (vkms): the shell-ui checks with the core on KMS,
# mode changes, hot plug and VRR (kms-vm/vm.sh). Needs a kernel image the
# user can read: KMS_VM_KERNEL (/boot is root-only on Ubuntu)
step "shell-ui kms vm"
if [ -r "${KMS_VM_KERNEL:-/boot/vmlinuz-$(uname -r)}" ]; then
  sh tools/verification/kms-vm/build.sh build-o2 > "$G/kms-vm-build.log" 2>&1 ||
    echo "FAIL kms-vm build (kms-vm-build.log)"
  KMS_VM_TIMEOUT=1000 timeout 1100 sh tools/verification/kms-vm/vm.sh build-o2 \
    python3 $SUI build-o2/src/mutter --vrr > "$G/shell-ui-kms.log" 2>&1
  sum "$G/shell-ui-kms.log"
else
  echo "SKIP shell-ui kms vm: no readable kernel image (KMS_VM_KERNEL)"
fi

step "check.sh 240 (host)"
timeout 900 sh tools/verification/rt-test/check.sh build-o2/src/mutter 240 > "$G/check.log" 2>&1
grep -E "^(PASS|FAIL)" "$G/check.log"
step "shm copy (host)"
sh tools/verification/rt-test/build-cadence.sh build-o2 > "$G/tools-o2.log" 2>&1 ||
  echo "FAIL build of the test clients (build-o2)"
# both check the wl_shm copy engine: skipped in a tree without it
if [ -f src/wayland/meta-wayland-shm-copy.c ]; then
  timeout 900 python3 tools/verification/rt-test/shm_copy_test.py build-o2 > "$G/shm.log" 2>&1
  sum "$G/shm.log"
  step "resize (host)"
  timeout 300 python3 tools/verification/rt-test/resize_test.py build-o2 > "$G/resize.log" 2>&1
  sum "$G/resize.log"
else
  echo "SKIP shm copy, resize: no wl_shm copy engine in this tree (src/wayland/meta-wayland-shm-copy.c)"
fi
step "session-shell (host)"
TMPDIR=$G timeout 300 sh tools/verification/rt-test/session_shell_test.sh build-o2 > "$G/session-shell.log" 2>&1
sum "$G/session-shell.log"
if ls /usr/lib/*/mutter-18/plugins/librt.so > /dev/null 2>&1; then
  step "session-shell (installed package)"
  TMPDIR=$G timeout 300 sh tools/verification/rt-test/session_shell_test.sh system > "$G/session-shell-pkg.log" 2>&1
  sum "$G/session-shell-pkg.log"
fi
step "rttime (host)"
timeout 300 sh tools/verification/rt-test/rttime_test.sh build-o2 > "$G/rttime.log" 2>&1
sum "$G/rttime.log"
step "x11 frames (host)"
timeout 120 sh tools/verification/rt-test/x11_frames_test.sh build-o2 > "$G/x11-frames.log" 2>&1
sum "$G/x11-frames.log"
step done
echo "logs: $G"
