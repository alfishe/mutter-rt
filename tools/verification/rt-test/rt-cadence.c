/*
 * rt-cadence: a Wayland client that measures whether every refresh shows a
 * new frame of it. Works with any compositor that has xdg-shell,
 * wp_presentation, wp_viewporter and wp_single_pixel_buffer_v1.
 *
 *   rt-cadence SECONDS [LOG]
 *
 * One frame per frame callback: a single-pixel buffer whose color is the
 * frame number (0xRRGGBB = n & 0xffffff), scaled to 256x256 by a viewport,
 * so the screencast pixels carry the frame number and nothing is rendered.
 * Every commit asks for presentation feedback.
 *
 * LOG lines, CLOCK_MONOTONIC ns (wp_presentation's clock is checked):
 *   C n commit_ns callback_ns
 *   P n presented_ns refresh_ns msc flags arrived_ns
 *                            (arrived: when the feedback reached the client)
 *   D n                      (discarded: replaced before it was shown)
 * RT_CADENCE_TITLE sets the window title (default rt-cadence). The size
 * follows the compositor's configure (maximized, fullscreen); close ends
 * the run.
 * At the end a summary on stdout:
 *   frames, presented, discarded, MSC steps > 1 (missed refreshes),
 *   commit->presented p50/p99/max, callback gaps > 1.5 refresh periods.
 */
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "presentation-time-client-protocol.h"
#include "single-pixel-buffer-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define SIZE 256
#define MAX_FRAMES (1 << 20)

static struct wl_compositor *compositor;
static struct xdg_wm_base *wm_base;
static struct wp_presentation *presentation;
static struct wp_viewporter *viewporter;
static struct wp_single_pixel_buffer_manager_v1 *pixels;
static struct wl_surface *surface;
static uint32_t clock_id = UINT32_MAX;
static int configured;
static FILE *log_file;

typedef struct
{
  uint32_t n;
  int64_t commit;
  int64_t callback;
  int64_t presented; /* 0: not yet, -1: discarded */
  uint64_t msc;
  uint32_t refresh;
} Frame;

static Frame *frames;
static uint32_t n_frames;
static int64_t end_at;
static volatile sig_atomic_t running = 1;

/* SIGTERM/SIGINT end the run like its end time: the log is complete.
 * libwayland retries poll on EINTR, so the handler wakes the loop through
 * a pipe. */
static int stop_pipe[2] = { -1, -1 };

static void
stop_cb (int sig)
{
  running = 0;
  (void) !write (stop_pipe[1], "x", 1);
}

/* wl_display_dispatch that also returns when stop_pipe is written */
static int
dispatch (struct wl_display *display)
{
  struct pollfd fds[2] = {
    { .fd = wl_display_get_fd (display), .events = POLLIN },
    { .fd = stop_pipe[0], .events = POLLIN },
  };

  while (wl_display_prepare_read (display) != 0)
    if (wl_display_dispatch_pending (display) < 0)
      return -1;
  wl_display_flush (display);
  if (poll (fds, 2, -1) < 0)
    {
      wl_display_cancel_read (display);
      return errno == EINTR ? 0 : -1;
    }
  if (fds[0].revents)
    {
      if (wl_display_read_events (display) < 0)
        return -1;
    }
  else
    {
      wl_display_cancel_read (display);
    }
  return wl_display_dispatch_pending (display);
}

static int64_t
now_ns (void)
{
  struct timespec ts;
  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void
registry_global (void *data, struct wl_registry *registry, uint32_t name,
                 const char *interface, uint32_t version)
{
  if (strcmp (interface, wl_compositor_interface.name) == 0)
    compositor = wl_registry_bind (registry, name, &wl_compositor_interface, 4);
  else if (strcmp (interface, xdg_wm_base_interface.name) == 0)
    wm_base = wl_registry_bind (registry, name, &xdg_wm_base_interface, 1);
  else if (strcmp (interface, wp_presentation_interface.name) == 0)
    presentation = wl_registry_bind (registry, name, &wp_presentation_interface, 1);
  else if (strcmp (interface, wp_viewporter_interface.name) == 0)
    viewporter = wl_registry_bind (registry, name, &wp_viewporter_interface, 1);
  else if (strcmp (interface, wp_single_pixel_buffer_manager_v1_interface.name) == 0)
    pixels = wl_registry_bind (registry, name,
                               &wp_single_pixel_buffer_manager_v1_interface, 1);
}

static void
registry_global_remove (void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
  registry_global, registry_global_remove,
};

static void
presentation_clock_id (void *data, struct wp_presentation *p, uint32_t clk)
{
  clock_id = clk;
}

static const struct wp_presentation_listener presentation_listener = {
  presentation_clock_id,
};

static void
wm_base_ping (void *data, struct xdg_wm_base *base, uint32_t serial)
{
  xdg_wm_base_pong (base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

/* the size the compositor asks for (maximized, fullscreen), else SIZE:
 * the viewport's destination, applied with the next frame's commit */
static struct wp_viewport *viewport;
static int32_t pending_w, pending_h;

static void
xdg_surface_configure (void *data, struct xdg_surface *xs, uint32_t serial)
{
  xdg_surface_ack_configure (xs, serial);
  if (viewport)
    wp_viewport_set_destination (viewport, pending_w > 0 ? pending_w : SIZE,
                                 pending_h > 0 ? pending_h : SIZE);
  configured = 1;
}

static void
toplevel_configure (void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
                    struct wl_array *states)
{
  pending_w = w;
  pending_h = h;
}

static void
toplevel_close (void *data, struct xdg_toplevel *t)
{
  running = 0;
}

static void
toplevel_configure_bounds (void *data, struct xdg_toplevel *t, int32_t w, int32_t h)
{
}

static void
toplevel_wm_capabilities (void *data, struct xdg_toplevel *t, struct wl_array *caps)
{
}

static const struct xdg_toplevel_listener toplevel_listener = {
  toplevel_configure, toplevel_close, toplevel_configure_bounds,
  toplevel_wm_capabilities,
};

static const struct xdg_surface_listener xdg_surface_listener = {
  xdg_surface_configure,
};

static void
feedback_sync_output (void *data, struct wp_presentation_feedback *fb,
                      struct wl_output *output)
{
}

static void
feedback_presented (void *data, struct wp_presentation_feedback *fb,
                    uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec,
                    uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo,
                    uint32_t flags)
{
  Frame *f = data;
  f->presented = (int64_t) (((uint64_t) tv_sec_hi << 32) | tv_sec_lo) * 1000000000
                 + tv_nsec;
  f->refresh = refresh;
  f->msc = ((uint64_t) seq_hi << 32) | seq_lo;
  if (log_file)
    fprintf (log_file, "P %u %lld %u %llu %u %lld\n", f->n, (long long) f->presented,
             refresh, (unsigned long long) f->msc, flags, (long long) now_ns ());
  wp_presentation_feedback_destroy (fb);
}

static void
feedback_discarded (void *data, struct wp_presentation_feedback *fb)
{
  Frame *f = data;
  f->presented = -1;
  if (log_file)
    fprintf (log_file, "D %u\n", f->n);
  wp_presentation_feedback_destroy (fb);
}

static const struct wp_presentation_feedback_listener feedback_listener = {
  feedback_sync_output, feedback_presented, feedback_discarded,
};

static void draw (int64_t callback_at);

static void
frame_done (void *data, struct wl_callback *cb, uint32_t time)
{
  wl_callback_destroy (cb);
  if (now_ns () >= end_at)
    {
      running = 0;
      return;
    }
  draw (now_ns ());
}

static const struct wl_callback_listener frame_listener = { frame_done };

static void
draw (int64_t callback_at)
{
  uint32_t n = n_frames;
  Frame *f;
  struct wl_buffer *buffer;
  uint32_t rgb = n & 0xffffff;
  /* the value of an 8 bit channel spread over 32 bits, as the protocol wants */
  uint32_t r = ((rgb >> 16) & 0xff) * 0x01010101u;
  uint32_t g = ((rgb >> 8) & 0xff) * 0x01010101u;
  uint32_t b = (rgb & 0xff) * 0x01010101u;

  if (n_frames >= MAX_FRAMES)
    {
      running = 0;
      return;
    }
  f = &frames[n_frames++];
  f->n = n;
  f->callback = callback_at;

  buffer = wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer (pixels, r, g, b,
                                                                       UINT32_MAX);
  wl_surface_attach (surface, buffer, 0, 0);
  wl_surface_damage_buffer (surface, 0, 0, 1, 1);
  wl_callback_add_listener (wl_surface_frame (surface), &frame_listener, NULL);
  wp_presentation_feedback_add_listener (wp_presentation_feedback (presentation, surface),
                                         &feedback_listener, f);
  f->commit = now_ns ();
  wl_surface_commit (surface);
  /* the compositor holds its own reference to the buffer content */
  wl_buffer_destroy (buffer);
  if (log_file)
    fprintf (log_file, "C %u %lld %lld\n", n, (long long) f->commit,
             (long long) callback_at);
}

static int
cmp64 (const void *a, const void *b)
{
  int64_t x = *(const int64_t *) a, y = *(const int64_t *) b;
  return x < y ? -1 : x > y;
}

static void
summary (void)
{
  int64_t *lat = calloc (n_frames, sizeof *lat);
  uint32_t n_lat = 0, presented = 0, discarded = 0, missed = 0, cb_gaps = 0;
  uint64_t last_msc = 0, worst_msc_step = 0;
  uint32_t refresh = 0;
  uint32_t i;

  for (i = 0; i < n_frames; i++)
    if (frames[i].presented > 0 && frames[i].refresh)
      refresh = frames[i].refresh;
  for (i = 0; i < n_frames; i++)
    {
      Frame *f = &frames[i];
      if (f->presented == -1)
        discarded++;
      if (f->presented <= 0)
        continue;
      presented++;
      lat[n_lat++] = f->presented - f->commit;
      if (last_msc && f->msc > last_msc + 1)
        {
          missed += (uint32_t) (f->msc - last_msc - 1);
          if (f->msc - last_msc > worst_msc_step)
            worst_msc_step = f->msc - last_msc;
        }
      last_msc = f->msc;
    }
  for (i = 2; i < n_frames && refresh; i++)
    if (frames[i].callback - frames[i - 1].callback > refresh * 3 / 2)
      cb_gaps++;
  qsort (lat, n_lat, sizeof *lat, cmp64);
  printf ("frames %u presented %u discarded %u refresh_us %.1f | missed refreshes %u "
          "(worst step %llu) | callback gaps > 1.5 periods %u | commit->presented ms "
          "p50 %.2f p99 %.2f max %.2f\n",
          n_frames, presented, discarded, refresh / 1000.0, missed,
          (unsigned long long) worst_msc_step, cb_gaps,
          n_lat ? lat[n_lat / 2] / 1e6 : 0, n_lat ? lat[n_lat * 99 / 100] / 1e6 : 0,
          n_lat ? lat[n_lat - 1] / 1e6 : 0);
  free (lat);
}

int
main (int argc, char **argv)
{
  struct wl_display *display;
  struct xdg_surface *xs;
  struct xdg_toplevel *toplevel;
  double seconds;

  if (argc < 2)
    {
      fprintf (stderr, "usage: rt-cadence SECONDS [LOG]\n");
      return 2;
    }
  seconds = atof (argv[1]);
  {
    struct sigaction sa = { .sa_handler = stop_cb };

    if (pipe (stop_pipe) < 0)
      return 1;
    sigaction (SIGTERM, &sa, NULL);
    sigaction (SIGINT, &sa, NULL);
  }
  if (argc > 2 && !(log_file = fopen (argv[2], "w")))
    {
      fprintf (stderr, "rt-cadence: %s: %s\n", argv[2], strerror (errno));
      return 1;
    }
  frames = calloc (MAX_FRAMES, sizeof *frames);
  display = wl_display_connect (NULL);
  if (!display)
    {
      fprintf (stderr, "rt-cadence: no Wayland display\n");
      return 1;
    }
  wl_registry_add_listener (wl_display_get_registry (display), &registry_listener, NULL);
  wl_display_roundtrip (display);
  if (!compositor || !wm_base || !presentation || !viewporter || !pixels)
    {
      fprintf (stderr, "rt-cadence: compositor lacks a needed global\n");
      return 1;
    }
  wp_presentation_add_listener (presentation, &presentation_listener, NULL);
  xdg_wm_base_add_listener (wm_base, &wm_base_listener, NULL);
  wl_display_roundtrip (display);
  if (clock_id != CLOCK_MONOTONIC)
    fprintf (stderr, "rt-cadence: presentation clock %u, not CLOCK_MONOTONIC\n", clock_id);

  surface = wl_compositor_create_surface (compositor);
  viewport = wp_viewporter_get_viewport (viewporter, surface);
  wp_viewport_set_destination (viewport, SIZE, SIZE);
  xs = xdg_wm_base_get_xdg_surface (wm_base, surface);
  xdg_surface_add_listener (xs, &xdg_surface_listener, NULL);
  toplevel = xdg_surface_get_toplevel (xs);
  xdg_toplevel_add_listener (toplevel, &toplevel_listener, NULL);
  /* RT_CADENCE_TITLE: to tell several apart (rt-mirror tests) */
  xdg_toplevel_set_title (toplevel, getenv ("RT_CADENCE_TITLE") ? getenv ("RT_CADENCE_TITLE") : "rt-cadence");
  xdg_toplevel_set_app_id (toplevel, "org.mutter_rt.Cadence");
  wl_surface_commit (surface);
  while (!configured && wl_display_dispatch (display) != -1)
    ;

  end_at = now_ns () + (int64_t) (seconds * 1e9);
  draw (now_ns ());
  while (running && dispatch (display) != -1)
    ;
  /* the feedback of the last frames */
  wl_display_roundtrip (display);
  if (log_file)
    fclose (log_file);
  summary ();
  return 0;
}
