# mutter-rt

**Real-time GNOME. Stock mutter runs GNOME Shell's JavaScript and its
garbage collector on the same thread that composites your screen, so the
desktop is slow, janky and unpredictable whenever the shell does
something. mutter-rt takes the shell off that thread: compositing is real
time, fast and predictable, with the same Ubuntu GNOME desktop and the
same UX.**

| | Stock mutter | mutter-rt |
|---|---|---|
| Who runs on the compositor's thread | Compositing **and** gnome-shell's JavaScript, its GC, the overview, every extension | Compositing only, at real-time priority |
| A 17-50 ms GC or a 100 ms app grid build in the shell | Every window freezes for that long | Applications do not notice |
| Shell hangs or crashes | The whole desktop freezes or the session dies | Applications keep running; the shell restarts |
| Dropped frames, 240 Hz, 40 s | 3..33 | **0** |
| Missed refreshes, 240 Hz, 40 s | 5..67 | **1** (firmware, see below) |
| Frame timing jitter (presentation feedback p99) | 1.1..1.5 ms | **0.21..0.26 ms**, 5× tighter |
| Desktop | Ubuntu's GNOME Shell | The same Ubuntu GNOME Shell, unmodified, with its extensions |

mutter-rt is a fork of GNOME's
[mutter](https://gitlab.gnome.org/GNOME/mutter). gnome-shell runs in a
process of its own and draws the panel, dock, overview and popups as GPU
layers. The compositor (the *core*) has no JavaScript at all and puts
applications' frames on screen on time, whatever the shell is doing.

Status: v0.1.0, experimental. It is used for the headless desktop
sessions of the [unreal-rdp](https://github.com/alfishe/unreal-rdp)
server, on Ubuntu 24.04 LTS, with virtual monitors. KMS outputs work and
are tested on virtual KMS hardware in a VM; physical monitors still need
their checks, and X11 sessions are not covered yet.

Base: Ubuntu's mutter 46.2 for 24.04 LTS (`46.2-1ubuntu0.24.04.18`, with
its `debian/` and patches). The library keeps its name and ABI
(`libmutter-14`), so the system's gnome-shell 46 runs on top of it
unmodified.

## What you get

| | Why it matters | How |
|---|---|---|
| **The shell cannot stall your applications** | A GC, an overview animation, the app grid or a slow extension no longer freezes every window. | gnome-shell runs in its own process. Applications connect to a core compositor with no JavaScript at all. |
| **Applications survive a hung or crashed shell** | Shell stopped for 10 s, or killed: 0 missed refreshes, input keeps working. The core restarts the shell. | Input goes straight to the focused application. The shell draws only the panel, dock, overview and popups, into GPU layers that the core composes. |
| **Every frame at 240 Hz, on time** | High refresh rates deliver every frame, and applications and screen casting learn exactly when a frame was shown, so their own pacing works. | A real-time compositor thread (RTKit), microsecond vblank timers, one frame per vblank instead of triple buffering that discards frames. |
| **Same Ubuntu GNOME, same extensions** | Nothing to relearn or reconfigure. | The system's gnome-shell runs unmodified on a state mirror of the core's windows. |
| **Low overhead** | About 2 % of a CPU for the core, ~0 % for an idle shell. No copy of window content that stock does not make. | The shell's layers are DMA-BUFs filled on the GPU. Shared-memory client buffers are uploaded off the main thread. |
| **Every change switchable** | A/B against stock behaviour on the same machine, without rebuilding. | One environment variable per change. Off means stock mutter. |

## Why stock GNOME drops frames

In stock GNOME, one main thread runs everything: the Wayland protocol,
window management, the frame clock, painting, screen casting, and
gnome-shell's JavaScript (about 65,000 lines, loaded as mutter's plugin).
A garbage collection takes 17 to 50 ms, and building the app grid about
100 ms. During such a stall applications get no frame callbacks and no
output gets a new picture. At 60 Hz that is a few dropped frames. At
240 Hz, or in a remote desktop stream, it is a visible jerk whenever the
shell does anything.

## Benchmarks

Measured on a GTX 980 Ti with a 240 Hz virtual monitor, 40 s runs of an
application that draws every refresh (`tools/verification/rt-test`,
reproducible with `check.sh`):

| | Discarded frames | Missed refreshes | Presentation feedback p99 |
|---|---|---|---|
| stock mutter: GLib timer, triple buffering | 3..33 | 5..67 | 1.1..1.5 ms |
| mutter-rt, real-time main thread | **0** | **1** | **0.21..0.26 ms** |

- *Discarded*: frames the application drew that never reached the
  screen. *Missed*: refreshes with no new picture. Either one is a visible
  hitch.
- With the shell drawing, then stopped (SIGSTOP) for 10 s, continued and
  killed: no application frame discarded, and no missed refresh while the
  shell was stopped, continued or killed. In stock GNOME a stopped shell
  freezes the whole desktop.
- The single miss left per run is firmware, not the compositor. That
  host's SMIs freeze every CPU for ~1.6 ms every 500 ms
  (`rt-test/smi-gap.c` measures them on yours).
- In an unreal-rdp session with the Ubuntu shell (panel, dock, desktop
  icons, overview with live window clones) and a 30 fps application, the
  core takes about 2 % of a CPU and the shell about 0 %.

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
  The UI also gets the motion behind the pointer's position, so the hot
  corner works as in a stock session (pushed against or flicked into).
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
- **Blocking KMS commits on a single monitor.** With one active CRTC the
  KMS thread programs the hardware itself, at its real-time priority,
  instead of leaving it to a kernel worker that waits for a CPU (on a
  loaded laptop panel, GNOME 50 port: missed refreshes 40 instead of 75
  per 56 s, idle 12 instead of 16). More monitors and VRR keep the
  nonblocking commits.
- **wl_shm off the main thread.** Shared-memory buffers of clients are
  copied to the GPU on a worker thread, not in the commit on the main
  thread.
- **The shell's JS, where it costs frames.** A mutter-rt extension in the
  UI process only (`data/rt-ui-shell`); each of its changes checks the
  shell code it touches and leaves the shell as it is when that differs.
- **UI pacing.** The core paces the UI's frames. Above 90 Hz they are
  pipelined with a flip queue, so the shell's animations keep up at high
  refresh rates.

## Design rule

- **Applications are hard real time.** Their windows, content and input
  are never delayed by anything the shell does or fails to do: not a slow
  script, not a GC, not a hung or crashed shell. Every output gets a new
  picture every refresh, and an application's buffer reaches the screen
  (or the screen cast) in the next refresh after its commit.
- **The shell is best effort.** The panel, dock, overview, notifications
  and window effects keep GNOME's look and behaviour. While the shell is
  busy, only they wait.

## Works best together

| Project | Role |
|---|---|
| [unreal-rdp](https://github.com/alfishe/unreal-rdp) | The RDP server for GNOME on Wayland (Linux) |
| [unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client) | The RDP client, `urdpc` (macOS, Linux, Windows) |
| [mutter-rt](https://github.com/alfishe/mutter-rt) | Real-time GNOME compositor: GNOME Shell's JavaScript and GC can no longer cost applications a frame (Linux) |
| [gnome-shell-rt](https://github.com/alfishe/gnome-shell-rt) | gnome-shell 46 with cheaper UI frames for mutter-rt's split session (optional; the stock shell works) |
| [panthor](https://github.com/alfishe/panthor) | The Mali GPU driver of RK3588's vendor kernel without its page faults when a compositor ends (Orange Pi 5 Plus and similar boards) |

unreal-rdp runs its desktop sessions on mutter-rt and streams every frame
the applications draw, whatever the shell is doing. urdpc shows those
frames on its display's refresh, with the server's monitor matched to it.

Installing the server side on Ubuntu 24.04 LTS, with or without mutter-rt:
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md).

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

- Native KMS outputs (several monitors, hot plug, mode changes, VRR) are
  tested on virtual KMS hardware in a VM so far; checks on physical
  high-refresh and VRR monitors are still to come.
- Ubuntu 24.04 (mutter 46) only. A port to 26.04 LTS (GNOME 50) is
  planned.
- Opening the overview still costs about 15 ms of the shell's JS at 4K
  before its first frame. Decorations are best effort by design.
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
