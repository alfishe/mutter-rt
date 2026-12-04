#!/bin/sh
# vkms devices through configfs (Linux 6.19+), in the VM only:
#   vkms.sh create NAME N [C] a device of N outputs: a CRTC with a primary
#                             plane, an encoder and a connector each; the
#                             first C connected (default all)
#   vkms.sh plug NAME I on|off   connector I connected or not (hot plug)
#   vkms.sh destroy NAME
# Prints the card of a new device. Exit status 2 on failure.
set -u
V=/sys/kernel/config/vkms
case $1 in
create)
  modprobe vkms create_default_dev=0 2>/dev/null
  [ -d $V ] || mount -t configfs none /sys/kernel/config 2>/dev/null
  [ -d $V ] || { echo "vkms.sh: no $V (vkms without configfs)"; exit 2; }
  D=$V/$2; mkdir "$D" || exit 2
  i=0
  while [ $i -lt "$3" ]; do
    mkdir "$D/crtcs/c$i" "$D/planes/p$i" "$D/encoders/e$i" "$D/connectors/n$i" || exit 2
    echo 1 > "$D/planes/p$i/type"   # primary
    ln -s "$D/crtcs/c$i" "$D/planes/p$i/possible_crtcs/"
    ln -s "$D/crtcs/c$i" "$D/encoders/e$i/possible_crtcs/"
    ln -s "$D/encoders/e$i" "$D/connectors/n$i/possible_encoders/"
    [ $i -lt "${4:-$3}" ] || echo 2 > "$D/connectors/n$i/status"
    i=$((i + 1))
  done
  echo 1 > "$D/enabled" || exit 2
  udevadm settle
  echo "vkms.sh: $2: $(ls -d /sys/devices/faux/$2/drm/card* | xargs -n1 basename), $3 outputs, ${4:-$3} connected"
  ;;
plug)
  # connector status: 1 connected, 2 disconnected
  s=2; [ "$4" = on ] && s=1
  echo $s > "$V/$2/connectors/n$3/status" || exit 2
  ;;
destroy)
  D=$V/$2
  echo 0 > "$D/enabled"
  for k in connectors encoders planes; do
    for x in "$D/$k"/*; do
      [ -d "$x" ] || continue
      find "$x" -maxdepth 2 -type l -delete
      rmdir "$x"
    done
  done
  rmdir "$D"/crtcs/* "$D"
  ;;
*) echo "usage: vkms.sh create NAME N | plug NAME I on|off | destroy NAME"; exit 2 ;;
esac
