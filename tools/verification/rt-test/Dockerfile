# Test environment for mutter-rt: Ubuntu 26.04 with mutter's build and test
# dependencies. No host devices: GL is Mesa's llvmpipe unless a GPU is passed.
FROM ubuntu:26.04
ENV DEBIAN_FRONTEND=noninteractive
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources \
 && apt-get update \
 && apt-get build-dep -y mutter \
 && apt-get install -y --no-install-recommends \
      python3-dbusmock dbus dbus-x11 xvfb xwayland xauth \
      mesa-utils libgl1-mesa-dri libegl-mesa0 \
      pipewire wireplumber gnome-settings-daemon-common gsettings-desktop-schemas \
      ccache git ninja-build meson \
 && rm -rf /var/lib/apt/lists/*
# the UI process of the split (step 1): gnome-shell and PipeWire
RUN apt-get update \
 && apt-get install -y --no-install-recommends gnome-shell libpipewire-0.3-dev python3 procps gdb \
 && rm -rf /var/lib/apt/lists/*
# the image has user ubuntu with uid 1000
RUN dpkg -l gnome-shell libmutter-18-0 | tail -2
USER ubuntu
WORKDIR /src
