# mutter-rt user guide

mutter-rt is experimental. The tested setup is the one below: Ubuntu
24.04, a headless desktop session of the unreal-rdp server, with a
virtual monitor. Nothing here replaces the system's mutter: the build
stays in its directory, and only the remote sessions that you point at it
use it.

unreal-rdp itself, and the client, on Ubuntu 24.04 LTS:
[install-ubuntu-24.04.md](https://github.com/alfishe/unreal-rdp/blob/main/docs/user/install-ubuntu-24.04.md). The server is
[unreal-rdp](https://github.com/alfishe/unreal-rdp), the client
[unreal-rdp-client](https://github.com/alfishe/unreal-rdp-client).

## Build

On Ubuntu 24.04 with `deb-src` lines enabled:

```sh
sudo apt build-dep mutter
meson setup build-o2 -Dbuildtype=debugoptimized -Dtests=false -Dprofiler=false -Dinstalled_tests=false
ninja -C build-o2
```

`tools/verification/rt-test/session-shell.sh` expects the build in
`build-o2` next to `tools/` (`MUTTER_RT_BUILD` points elsewhere).

`debian/` is Ubuntu's packaging, kept as it was. Building and installing
mutter-rt as packages, which would replace the system's mutter, has not
been tested.

## Run a split session under unreal-rdp

unreal-rdp's `--session headless` starts `gnome-shell --headless --wayland
--no-x11 --wayland-display=NAME` on the session's bus.
`session-shell.sh` stands in for that gnome-shell. It runs the core
(mutter-rt with the rt plugin) on NAME, and the core starts the system's
gnome-shell as its UI process.

The UI process is the system's `/usr/bin/gnome-shell`, but it must load
mutter-rt's libraries and GObject typelibs instead of the system's. Those
live in `/usr/lib/x86_64-linux-gnu/mutter-14` and are found through
gnome-shell's RUNPATH. A private mount namespace binds a directory with
mutter-rt's files over that path, for the server and its sessions only.

1. Prepare a directory with links to the build's libraries and typelibs:

   ```sh
   B=$PWD/build-o2; L=$PWD/scratch/libdir; mkdir -p $L
   for f in $B/src/libmutter-14.so.0 $B/src/Meta-14.typelib \
            $B/clutter/clutter/libmutter-clutter-14.so.0 $B/clutter/clutter/Clutter-14.typelib \
            $B/clutter/clutter/Cally-14.typelib \
            $B/cogl/cogl/libmutter-cogl-14.so.0 $B/cogl/cogl/Cogl-14.typelib \
            $B/cogl/cogl-pango/libmutter-cogl-pango-14.so.0 $B/cogl/cogl-pango/CoglPango-14.typelib \
            $B/mtk/mtk/libmutter-mtk-14.so.0 $B/mtk/mtk/Mtk-14.typelib; do
     ln -sf $f $L/
   done
   ```

2. Prepare a directory whose `gnome-shell` is `session-shell.sh`:

   ```sh
   W=$PWD/scratch/shell-rt; mkdir -p $W
   ln -sf $PWD/tools/verification/rt-test/session-shell.sh $W/gnome-shell
   ```

3. Start the server in a private mount namespace, with that directory
   first on its PATH. This needs root for the mount only. The server
   itself runs as the user:

   ```sh
   sudo -E unshare -m --propagation private sh -c "
     mount --bind $L /usr/lib/x86_64-linux-gnu/mutter-14 &&
     exec setpriv --reuid=$(id -u) --regid=$(id -g) --init-groups \
       env PATH=$W:\$PATH MUTTER_RT_UI_LIBDIR=$L \
       /path/to/unreal-rdp --session headless --port 3390 \
         --cert ~/.config/unreal-rdp/tls.crt --key ~/.config/unreal-rdp/tls.key"
   ```

Connect with an RDP client as usual. The desktop is the Ubuntu shell
(panel, dock, desktop icons, overview), with applications on the core.
`MUTTER_RT_SPLIT=0` in the server's environment runs the plain
gnome-shell instead, on the same libraries, for comparison.

## Switches

All are environment variables of the core (the server's environment
reaches it through `session-shell.sh`). Unset means the default.

### Core timing

| Variable | Default | |
|---|---|---|
| `MUTTER_RT_VIRTUAL_VBLANK=0` | on | Off: virtual monitors without mutter-rt's virtual vblank (stock behaviour). |
| `MUTTER_RT_VBLANK_GRID=1` | presented when done, at most the refresh rate | Virtual monitors present on a fixed refresh grid instead (shows a video player's frames up to a refresh late: sound ahead of the picture). |
| `MUTTER_RT_VBLANK_TIMER=glib` | timerfd | The stock millisecond GLib timeout instead of the microsecond timerfd. |
| `MUTTER_DEBUG_TRIPLE_BUFFERING=auto\|always` | double on virtual monitors | Force a buffering mode everywhere (Ubuntu's switch). |
| `MUTTER_RT_MAIN_REALTIME=1` | 1 in `session-shell.sh`, else off | The main thread real time through RTKit, one priority below the KMS thread. |
| `MUTTER_RT_MAIN_RTTIME_SOFT_US=N` | half of RTKit's limit | CPU time a real-time thread may use without sleeping. Past it, SIGXCPU puts it on normal scheduling for a second. |
| `MUTTER_RT_SHM_COPY=0` | on | Off: wl_shm buffers are uploaded on the main thread, as in stock. |

### Split session

| Variable | Default | |
|---|---|---|
| `MUTTER_RT_SPLIT=0` | split | `session-shell.sh`: run plain gnome-shell, no split. `bridge`: the first prototype (the UI on its own compositor, shown by `ui-bridge`). |
| `MUTTER_RT_UI_COMMAND` | set by `session-shell.sh` | The command the core runs as its UI process. Unset: no UI protocol, stock. |
| `MUTTER_RT_UI_ARGS` | | More arguments for the UI's gnome-shell (for example `--unsafe-mode` for tests). |
| `MUTTER_RT_UI_LIBDIR` | | Put first in the UI's `LD_LIBRARY_PATH`. |
| `MUTTER_RT_UI_TIMEOUT_MS=N` | 10000 | A UI that has not answered a ping for this long is killed and restarted (0: never). Restarts back off from 250 ms to 8 s. |
| `MUTTER_RT_UI_LAYER_DMABUF=0` | DMA-BUF | The UI's layers as wl_shm buffers read back on the CPU. |
| `MUTTER_RT_UI_PACING=virtual` | core-paced | The UI's frames on its own virtual vblank instead of the core's pacing. |
| `MUTTER_RT_UI_CORE_LEAD=US` | 1000 | How long before the core's frame the UI's frame is due, µs. |
| `MUTTER_RT_UI_PIPELINE=0\|1` | above 90 Hz | Pipeline the UI's frames: never, always, or automatically above 90 Hz. |
| `MUTTER_RT_UI_FLIP_QUEUE=0` | on | Off: no flip queue for pipelined UI frames. |
| `MUTTER_RT_UI_LAYERS=0` | on | Off: the UI's layers are not shown (tests). |
| `MUTTER_RT_UI_MONITORS=0` | mirrored | The UI keeps its own monitors instead of mirroring the core's (tests). |
| `MUTTER_RT_BUILD=DIR` | `build-o2` | `session-shell.sh`: the build to run. |
| `MUTTER_RT_UI_BRIDGE_LOG=FILE` | | `bridge` mode: `ui-bridge`'s per-frame log. |

### The UI's rendering and the shell's JS

| Variable | Default | |
|---|---|---|
| `MUTTER_RT_UI_LONE_OVERRUN=1` | off | On: a lone UI frame over the budget leaves the UI's render time estimate as it was (lower latency, more frames shown twice). |
| `MUTTER_RT_TIMELINE_FIRST_STEP=0` | on | Off: a UI animation's first step follows the clock, as in stock (the frame that builds the overview jumps it). |
| `MUTTER_RT_FBO_POOL=0` | on | Off: every offscreen gets a new FBO, as in stock. |
| `MUTTER_RT_TEXTURE_POOL=0` | on | Off: every texture gets a new GL texture, as in stock. |
| `MUTTER_RT_UI_JS=0` | on | `session-shell.sh`: the UI without mutter-rt's changes to the shell's JS (`data/rt-ui-shell`). |
| `MUTTER_RT_UI_DEFER_OVERVIEW_TEARDOWN=0` | on | Off: the overview's views are destroyed in the closing's last frame, as in stock (and none are kept). |
| `MUTTER_RT_UI_KEEP_OVERVIEW_VIEWS=0` | on | Off: every opening of the overview builds its views anew, as in stock. |
| `MUTTER_RT_UI_KEEP_THUMBNAILS=0` | on | Off: the workspace thumbnails are built at every opening and destroyed at every closing, as in stock. |
| `MUTTER_RT_UI_DEFER_HIDE_DONE=0` | on | Off: the overview's closing ends (hides the overview, emits `hidden`) in the frame that completes its animation, as in stock. |

mutter-rt's changes to the shell's JS are an extension, `mutter-rt-ui@mutter-rt`,
loaded only into the UI process: `session-shell.sh` gives the UI a data
directory where the session mode (e.g. `ubuntu`) has the extension among
its mode extensions (for the built-in `user` mode: a mode `mutter-rt-user`
on top of it). Each change checks every shell function it wraps or relies
on: it must be there, take the same arguments and still have the steps the
change works with (other edits to it do not matter); when any check fails,
that change is not installed and the shell runs as it is (a warning in the
log). The
extension's state: `Main.extensionManager.lookup('mutter-rt-ui@mutter-rt').stateObj.patches`.

`MUTTER_RT_APP_WAYLAND_DISPLAY`, `MUTTER_RT_CORE_SOCKET` and
`MUTTER_RT_UI_ANY_CLIENT` are set internally or by the tests.

## Verification

The tests are in `tools/verification/`:

| Path | Checks |
|---|---|
| `rt-test/check.sh MUTTER [RATE]` | The gate: an application measured with `rt-cadence` for 40 s, without and with the UI drawing, stopped, continued and killed. No discarded frame, presentation feedback p99 < 500 µs, at most 3 missed refreshes without the UI, at most 1 per phase with the UI stopped or killed. |
| `mirror/` | The state mirror: what a UI client sees matches the core. |
| `shell-ui/shell_ui_test.py` | gnome-shell as the UI process: windows, stacking, focus and workspaces match the core; the shell's requests act on the core; the panel's struts; the overview opens and animates a frame every refresh. |
| `rt-test/shm_copy_test.py` | wl_shm copy off the main thread. |
| `rt-test/resize_test.py` | A window resized every frame (wl_shm) does not take refreshes from the others; the copy stays on the GPU. |
| `rt-test/rttime_test.sh` | The real-time budget drops to normal scheduling instead of the session being killed. |
| `run_all.sh` | All of the above in a row, with the builds and clutter's conformance tests. |

The timing checks need a GPU and a quiet host. Several run in a container
(`rt-test/Dockerfile`, `rt-test/run.sh`). Hosts with periodic SMIs show
regular single misses that are the firmware, not the compositor:
`rt-test/smi-gap.c` measures them.
