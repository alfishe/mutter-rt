#!/bin/sh
# The guest side of vm.sh (as root in the VM): guest.sh JOB_FILE
set -u
. "$1"
T=$S/tools/verification/kms-vm
sh "$T/vkms.sh" create rt "$OUTPUTS" "$CONNECTED" || exit 2
# QEMU's PS/2 mouse out of the way: under load it now and then reported a
# motion of its own and put the pointer into the hot corner (the overview
# opened again) or onto the second monitor (new windows opened there). The
# tests bring their own pointers
for d in /sys/bus/serio/drivers/psmouse/serio*; do
  [ -e "$d" ] && basename "$d" > /sys/bus/serio/drivers/psmouse/unbind
done
# sd-login (libsystemd) reads the session's state from /run (tmpfs in the
# guest): an active seat0 session "dummy" of root; the D-Bus side of it is
# the runner's mocked logind
mkdir -p /run/systemd/sessions
printf 'UID=0\nUSER=root\nACTIVE=1\nSTATE=active\nTYPE=wayland\nCLASS=user\nSEAT=seat0\n' \
  > /run/systemd/sessions/dummy
export XDG_SESSION_ID=dummy XDG_RUNTIME_DIR=/tmp/kms-vm-run HOME=/tmp/kms-vm-home
mkdir -p -m 700 "$XDG_RUNTIME_DIR" "$HOME"
# the build's libraries for the system gnome-shell (as rt-test/run.sh --ui-libs)
L=/tmp/ui-mutter-18; mkdir -p $L
for f in mtk/mtk/libmutter-mtk-18.so.0 mtk/mtk/Mtk-18.typelib \
         cogl/cogl/libmutter-cogl-18.so.0 cogl/cogl/Cogl-18.typelib \
         clutter/clutter/libmutter-clutter-18.so.0 clutter/clutter/Clutter-18.typelib \
         src/Meta-18.typelib; do
  ln -sf "$B/$f" $L/
done
mount --bind $L /usr/lib/x86_64-linux-gnu/mutter-18 || exit 2
# results on the guest's tmpfs (files written and read at once over 9p
# fail now and then: ENODATA), copied to BUILD/kms-vm-out at the end
export KMS_VKMS=rt KMS_VM_OUT=/tmp/kms-vm-out SHELL_UI_DIR=/tmp/kms-vm-out/shell-ui-test
mkdir -p $KMS_VM_OUT
# the time the host took from the vCPUs (steal, /proc/stat): "ns steal_ns"
# whenever it grows, so frame timing checks can leave out what the host
# did (shell_ui_test.py: host_took)
python3 -c '
import os, sys, time
tick = 1e9 / os.sysconf("SC_CLK_TCK")
last = -1
with open(sys.argv[1], "w", buffering=1) as f:
    while True:
        with open("/proc/stat") as st:
            v = int(st.readline().split()[8]) * tick
        if v != last:
            f.write("%d %d\n" % (time.monotonic_ns(), v))
            last = v
        time.sleep(0.005)
' $KMS_VM_OUT/steal.log & STEAL=$!
cd "$S"
# mutter 50's runner: no --kvm (its logind mock opens the devices itself
# when there is no host session), and no umockdev: the VM's devices are real
META_DBUS_RUNNER_DISABLE_UMOCKDEV=1 python3 src/tests/meta-dbus-runner.py -- "$@"
rc=$?
kill $STEAL 2>/dev/null
# the guest kernel's log (OOM kills, crashes of the processes in the VM)
dmesg > $KMS_VM_OUT/dmesg.log 2>&1
rm -rf "$B/kms-vm-out" && cp -r $KMS_VM_OUT "$B/kms-vm-out"
find "$B/kms-vm-out" -type s -delete -o -type p -delete
echo "kms-vm: exit status $rc"
exit $rc
