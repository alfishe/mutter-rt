#!/bin/sh
# Runs a command as root in a VM whose display hardware is vkms (virtual KMS
# outputs with vblank, hot plug and mode setting), with the host's file
# system read-only and BUILD writable:
#   tools/verification/kms-vm/vm.sh BUILD COMMAND...
# In the guest (guest.sh): a vkms device of OUTPUTS outputs made through
# configfs (the first CONNECTED of them connected, the rest for hot plug),
# a logind session for mutter (mocked on the system bus by
# src/tests/meta-dbus-runner.py, as mutter's own kvm tests), BUILD's private
# libraries and typelibs in place of the system's mutter-14 directory (for
# the system gnome-shell in the UI role), then COMMAND under the D-Bus runner,
# with KMS_VKMS (the device's name for vkms.sh) and KMS_VM_OUT (a directory
# on the guest's tmpfs, copied to BUILD/kms-vm-out at the end; shell_ui_test.py
# writes there).
# Needs virtme-ng (vng) and KVM; the kernel is the host's unless
# KMS_VM_KERNEL names another image (it must be readable by the user:
# distributions keep /boot root-only, make a copy). Its modules come from the
# host's /lib/modules, and vkms there must have its configfs interface
# (checked with Linux 7.0).
# Environment: KMS_VM_KERNEL, OUTPUTS (3), CONNECTED (2), KMS_VM_MEMORY (2G),
# KMS_VM_CPUS (4), KMS_VM_TIMEOUT (seconds, 600), and whatever COMMAND reads:
# the variables named in KMS_VM_PASS (comma separated) are passed into the
# guest.
set -eu
T=$(cd "$(dirname "$0")" && pwd)
S=$(cd "$T/../../.." && pwd)
B=$(cd "$1" && pwd); shift
K=${KMS_VM_KERNEL:-/boot/vmlinuz-$(uname -r)}
[ -r "$K" ] || { echo "kms-vm: kernel image $K not readable (KMS_VM_KERNEL)"; exit 2; }
# absolute: vng looks for the image's modules from its path (a relative one
# finds none, builds no initramfs and the guest panics mounting its root)
K=$(cd "$(dirname "$K")" && pwd)/$(basename "$K")
# vng splits its command at spaces: the command and the environment go in a
# file of their own, in BUILD (the guest sees it there)
J=$B/kms-vm.job
{
  echo "S='$S' B='$B' OUTPUTS='${OUTPUTS:-3}' CONNECTED='${CONNECTED:-2}'"
  for v in $(echo "${KMS_VM_PASS:-}" | tr , ' '); do
    eval "x=\${$v-}"; printf "%s='%s'; export %s\n" "$v" "$x" "$v"
  done
  printf 'set --'; for a in "$@"; do printf " '%s'" "$a"; done; echo
} > "$J"
# qemu serves the guest's files over 9p with a host descriptor per open
# file: a session (core, UI, buses) runs past the usual soft limit of 1024
# (EMFILE in the guest: "cannot stat shared object: Error 24")
ulimit -n "$(ulimit -Hn)"
exec timeout "${KMS_VM_TIMEOUT:-600}" vng --run "$K" --user root \
  --memory "${KMS_VM_MEMORY:-2G}" --cpus "${KMS_VM_CPUS:-4}" --rwdir "$B" \
  -- sh "$T/guest.sh" "$J"
