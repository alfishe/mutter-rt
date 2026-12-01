# mutter-rt

A fork of GNOME's [mutter](https://gitlab.gnome.org/GNOME/mutter) in
which compositing gets the main thread to itself, at the refresh rate of
every output (240 Hz and above). GNOME's UI (gnome-shell's JavaScript,
garbage collection, St widgets, the panel, the overview, extensions) runs
in a process of its own, so nothing it does can delay an application's
frame.

Status: v0.1.0, experimental. It is used for the headless desktop
sessions of the [unreal-rdp](https://github.com/alfishe/unreal-rdp)
server, on Ubuntu 24.04 LTS, with virtual monitors. Physical monitors
(KMS) and X11 sessions are not covered yet.

Base: Ubuntu's mutter 46.2 for 24.04 LTS (`46.2-1ubuntu0.24.04.18`, with
its `debian/` and patches). The library keeps its name and ABI
(`libmutter-14`), so the system's gnome-shell 46 runs on top of it
unmodified.

## Works best together

mutter-rt is one of three projects:

| Project | Role |
|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server for GNOME on Wayland (Linux) |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The RDP client, `urdpc` (macOS, Linux, Windows) |
| [mutter-rt](https://github.com/alfishe/mutter-rt) | The compositor for the server's headless sessions: applications keep every frame while GNOME's UI stalls (Linux) |

Today mutter-rt runs the headless desktop sessions of unreal-rdp. The
server streams a desktop in which GNOME's UI cannot delay an application's
frame. urdpc on the other end shows those frames on its display's refresh,
with the server's monitor matched to that refresh.

Installing the server side on Ubuntu 24.04 LTS (the only supported
release for now), with or without mutter-rt:
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md).

## The problem

In stock GNOME, one main thread runs everything: the Wayland protocol,
window management, the frame clock, painting, screen casting, and
gnome-shell's JavaScript (about 65,000 lines, loaded as mutter's plugin).
A garbage collection takes 17 to 50 ms, and building the app grid about
100 ms. During such a stall applications get no frame callbacks and no
output gets a new picture. At 60 Hz that is a few dropped frames. At
240 Hz, or in a remote desktop stream, it is a visible jerk whenever the
shell does anything.

## Goals

Two classes of pictures:

- **Applications are hard real time.** Their windows, content and input
  must not be delayed by anything GNOME's UI does or fails to do: not a
  slow script, not a GC, not a hung or crashed UI process. Every output
  gets a new picture every refresh, and an application's buffer reaches
  the screen (or the screen cast) in the next refresh after its commit.
- **Desktop decorations are best effort.** The panel, dock, overview,
  notifications and window effects may drop frames or freeze while the
  UI stalls. They keep GNOME's look and behaviour.

Every part can be switched off at run time with an environment variable.
Off means stock mutter behaviour.

## How it works

- **Split compositor.** The session's compositor (the *core*) runs
  mutter-rt with a small C plugin and no JavaScript. Applications connect
  to it. The core starts and supervises the *UI process*: the system's
  gnome-shell in a UI role, connected to the core over a private Wayland
  protocol (`src/wayland/protocol/mutter-rt-ui.xml`).
- **State mirror.** The UI process sees the core's windows as mirror
  windows, built from mutter's own `MetaWindow`, so gnome-shell's
  JavaScript reads window state synchronously, as it always has.
  Requests (minimize, maximize, move, workspaces, activate) go to the
  core, and the result comes back as state. The core never waits for the
  UI.
- **Layers in DMA-BUFs.** The UI renders its stage without the windows
  into two layers per monitor: below the windows (background) and above
  them (panel, dock, popups, notifications, overview). The layers are
  DMA-BUFs filled on the GPU: no copy through the CPU. Window content
  goes to the UI only while a clone shows it (overview, previews), as the
  core's own DMA-BUFs.
- **Input without the UI on the path.** Keys and pointer go to the
  focused application directly. Only events on the UI's reactive areas,
  and the shell's key bindings, are delivered to the UI.
- **A stopped UI stops only the decorations.** When the UI process is
  stopped, crashes or stops answering, applications keep their frames
  and input. The core restarts the UI.
- **Precise virtual vblank.** Virtual monitors present on a timerfd with
  microsecond deadlines instead of a millisecond GLib timeout. They are
  double buffered: one frame per vblank, so triple buffering no longer
  discards frames at high refresh rates.
- **Real-time main thread.** Through RTKit, with a soft CPU-time budget
  that drops back to normal scheduling instead of the hard limit killing
  the session.
- **wl_shm off the main thread.** Shared-memory buffers of clients are
  copied to the GPU on a worker thread, not in the commit on the main
  thread.
- **UI pacing.** The core paces the UI's frames. Above 90 Hz they are
  pipelined with a flip queue, so the shell's animations keep up at high
  refresh rates.

## Results

Measured on the test host (GTX 980 Ti, a 240 Hz virtual monitor, 40 s
runs, `tools/verification/rt-test`):

| | Discarded frames | Missed refreshes | Presentation feedback p99 |
|---|---|---|---|
| stock: GLib timer, triple buffering | 3..33 | 5..67 | 1.1..1.5 ms |
| mutter-rt, real-time main thread | 0 | 1 | 0.21..0.26 ms |

With the UI process drawing, then stopped with SIGSTOP for 10 s,
continued and killed: no application frame discarded, and no missed
refreshes while the UI was stopped, continued or killed. The few misses
left on that host are firmware SMIs, which freeze every CPU for ~1.6 ms
every 500 ms.

In an unreal-rdp session with the Ubuntu shell (panel, dock, desktop
icons, overview with live window clones) and a 30 fps application, the
core takes about 2 % of a CPU and the UI about 0 %.

## Compared with stock GNOME

- Stock gnome-shell runs its JavaScript on the compositor's thread.
  mutter-rt moves it into another process, where gnome-shell runs
  unchanged, with its extensions.
- Stock mutter paces virtual monitors with millisecond GLib timers and
  triple buffering. mutter-rt uses microsecond timers and one frame per
  vblank.
- Stock mutter uploads wl_shm buffers on the main thread at commit.
  mutter-rt copies them off the main thread.
- The cost is an extra process and the layer handover. The rule is no copy
  of window content that stock does not make.

## Build and use

See [docs/user](docs/user/README.md): building on Ubuntu 24.04, running a
split session under unreal-rdp, every switch, and the verification
suite.

```sh
sudo apt build-dep mutter          # with deb-src enabled
meson setup build-o2 -Dbuildtype=debugoptimized -Dtests=false -Dprofiler=false -Dinstalled_tests=false
ninja -C build-o2
```

## Limits

- Virtual (headless) monitors only so far. Native KMS outputs, several
  monitors, mode changes and VRR come next.
- Ubuntu 24.04 (mutter 46) only. A port to 26.04 LTS (GNOME 50) is
  planned.
- Some overview and zoom animations are not yet smooth. Decorations are
  best effort by design.
- Extensions that reach deep into the compositor may need a shim.
- Not meant for upstreaming. Ubuntu's security updates of mutter have to
  be rebased onto the fork.

## Credits

mutter is developed by the GNOME project and its contributors
(https://gitlab.gnome.org/GNOME/mutter), and packaged for Ubuntu by the
Debian and Ubuntu maintainers (`debian/`). mutter-rt changes the
compositor's scheduling and adds the UI split on top of it. Upstream
mutter's developer documentation is in [doc/](doc/).

## License

GPL-2.0-or-later, as mutter (see [COPYING](COPYING)).
