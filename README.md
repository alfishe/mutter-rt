# mutter-rt for Ubuntu 26.04 LTS (GNOME 50)

**Branch `ubuntu-26.04`: the port of mutter-rt to Ubuntu 26.04's mutter
50.1. Stock mutter runs GNOME Shell's JavaScript and its garbage collector
on the thread that composites the screen, so every window waits whenever
the shell does something. mutter-rt takes the shell off that thread:
applications are composited in real time, the shell's panel, dock and
overview are drawn by a process of their own.**

The main branch (`realtime`) is mutter-rt for Ubuntu 24.04 LTS (mutter
46); its [README](https://github.com/alfishe/mutter-rt) explains the
design in full. This branch carries the same design, ported to mutter 50
commit by commit, each change measured against stock 50.1 or the previous
commit on the same machine before it went in.

Status: experimental, work in progress. Used and tested for headless
sessions with virtual monitors under the
[unreal-rdp](https://github.com/alfishe/unreal-rdp) server. KMS outputs
are tested on virtual KMS hardware in a VM, and on a laptop's built-in
panel (Intel GPU, NVIDIA as the second GPU): the split session as a seat's
display server, refresh rate and size changes.

Base: Ubuntu's mutter `50.1-0ubuntu2.6` for 26.04 LTS, with its `debian/`
and patches. The library keeps its name and ABI (`libmutter-18`), so the
system's gnome-shell 50 runs on top of it unmodified.
[gnome-shell-rt](https://github.com/alfishe/gnome-shell-rt), branch
`ubuntu-26.04`, is the optional shell with cheaper UI frames.

## What is ported

| Change | Effect, measured against the commit before (or stock 50.1) |
|---|---|
| Real-time main thread through RTKit (`MUTTER_RT_MAIN_REALTIME=1`, opt-in while the shell's JS runs in that process; the split session turns it on) | 240 Hz virtual monitor, 16 busy loops, 40 s: refreshes lost to the compositor 5-6 instead of 119-262 |
| GNOME UI in its own process: the core composites applications without JavaScript, gnome-shell mirrors its windows and hands over its layers as DMA-BUFs | Applications under load: 2-13 missed refreshes instead of 70-84 with stock gnome-shell |
| The core gives the UI process nice -10 through RTKit | The overview's animations under load: 30-32 frames per transition instead of 11-19 (stock gnome-shell: 13-20) |
| wl_shm buffers copied to the GPU on a worker thread (Vulkan) | Main thread CPU for 330 frames of a 4K shm client: 0.41-0.45 s instead of 1.03-1.06 s |
| Pools of released FBOs and textures in cogl | First paint of the overview 2.2-2.4 ms instead of 2.9-3.1 ms (NVIDIA) |
| No depth-stencil on buffers that are only blitted; old views of virtual monitors freed on a mode change | GPU memory of the UI process at 4K: 392-397 MiB instead of 684-717 MiB |
| A write fence on screen cast DMA-BUFs for consumers without explicit sync | Remote desktop capture to encoded frame: 4.0-4.8 ms instead of 7.3-7.9 ms (NVIDIA) |
| Blocking atomic commits when one CRTC is active (more CRTCs, VRR: upstream's nonblocking commits) | Laptop panel, 56 s sessions: missed refreshes idle 12 instead of 16, with 16 busy loops 40 instead of 75 (earlier series 23-30 instead of 160); commit to presentation p50 25-27 ms instead of 29-49 |

Measured on a laptop with an i7-11850H, Intel UHD and an NVIDIA T1200,
with `tools/verification`.

Not ported: the 46 branch's virtual vblank (stock 50 already paces
virtual monitors at their refresh rate, an A/B showed no gain) and its
environment switches for A/B (this branch is compared build against
build).

## Open

- The UI's nice level costs the applications a little CPU share: under
  extreme load an application missed 33 of 5760 refreshes on average
  instead of 22 (stock gnome-shell: about 1000).
- A physical monitor is checked on one laptop panel at 60 and 48 Hz; VRR
  and external monitors are not checked yet. Missed refreshes of a
  60/48 Hz test client per 56 s session (four runs, mode changes between
  them; median of three sessions, alternated, host load about 5):

  | Extra load | mutter-rt split session | stock GNOME 50.1 |
  |---|---|---|
  | none | 20 | 21 |
  | 16 busy loops | 63 | 170 |

  Nearly all of them are the compositor's (the client committed in time).
  On this panel the split session is as good as stock GNOME when the
  host is idle, not better; under load it misses about a third as many.
  A kernel trace of the idle misses (`panel_test.sh` with `TRACE=1`,
  `panel_trace.py`) finds them outside the compositor, the same in both:
  the i915 commit work starting 1-3 ms after the compositor's commit (which
  came in time), a frame's render taking 2.5 ms instead of 0.3, the client
  committing after the compositor composed the refresh, mode changes.
  Panel self refresh waits are microseconds; keeping the CPUs out of deep
  idle states changed nothing.
  The worst of them, the commit work waiting for a CPU, is gone with a
  single monitor: the commit then programs the hardware on the
  compositor's real-time thread, which waits in the ioctl until the flip
  (about 1 ms per frame). The table above is from before that change.
  Keeping the GPU at its highest frequency halves the idle misses too but
  costs power and adds nothing on top of it; a larger deadline margin
  (+3 ms) helps as much and adds 3 ms of latency.
- GNOME 50 has no X11 session (mutter 50 has no X11 backend); X11
  applications run under Xwayland as in stock GNOME.
- Not meant for upstreaming. Ubuntu's security updates of mutter have to
  be rebased onto the fork.

## Packages

The tree builds Ubuntu's packages as they are (Ubuntu's patches are applied
in it), version `50.1-0ubuntu2.6+rt4`, in place of the system's mutter
packages. On Ubuntu 26.04 with deb-src enabled:

```sh
sudo apt build-dep mutter && sudo apt install dpkg-dev fakeroot
DEB_BUILD_OPTIONS=nocheck dpkg-buildpackage -b -uc -us
sudo apt install ../gir1.2-mutter-18_*+rt*_amd64.deb ../libmutter-18-0_*+rt*_amd64.deb \
    ../mutter-common_*+rt*_all.deb ../mutter-common-bin_*+rt*_amd64.deb ../mutter_*+rt*_amd64.deb
sudo apt-mark hold gir1.2-mutter-18 libmutter-18-0 mutter-common mutter-common-bin mutter
```

Hold them: Ubuntu's mutter updates have higher versions and would replace
them. The console desktop runs on them as on stock mutter (one process, the
real-time main thread off). The split session's wrapper, standing in for
`gnome-shell` on a remote desktop server's PATH, is
`tools/verification/rt-test/session-shell.sh` (its header lists its
settings): without a build directory it runs the installed packages. The
whole server side is in unreal-rdp's
[install-ubuntu-26.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-26.04.md).

## Build

For development, on Ubuntu 26.04 with deb-src enabled:

```sh
sudo apt build-dep mutter
meson setup build -Dbuildtype=debugoptimized
ninja -C build
```

`tools/verification/run_all.sh` runs the verification suite (conformance, mirror, shell UI, cadence, KMS in a
VM, wl_shm copy, session). On a machine with a monitor,
`tools/verification/kms-panel/panel_test.sh [BUILD | system | stock]` runs the split
session (or stock GNOME from the distribution's packages, bind mounted in the test session only) as the
display server of a seat session on a free virtual terminal and switches back (its header lists what it
checks); `panel_ab.sh` alternates the two at several loads, each session waiting for a quiet host.

## Works best together

| Project | Role |
|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server for GNOME on Wayland (Linux) |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The RDP client, `urdpc` (macOS, Linux, Windows) |
| [gnome-shell-rt](https://github.com/alfishe/gnome-shell-rt) | gnome-shell with cheaper UI frames for mutter-rt's split session (optional) |

## Credits

mutter is developed by the GNOME project and its contributors
(https://gitlab.gnome.org/GNOME/mutter), and packaged for Ubuntu by the
Debian and Ubuntu maintainers (`debian/`). Upstream mutter's README is
[README.mutter.md](README.mutter.md), its developer documentation is in
[doc/](doc/).

## License

GPL-2.0-or-later, as mutter (see [COPYING](COPYING)).
