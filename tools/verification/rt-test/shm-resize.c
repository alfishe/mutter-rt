/*
 * shm-resize: a wl_shm window that resizes itself every frame, as a window
 * being resized interactively does: each frame a new buffer of the next
 * size (a new memfd, filled, attached, destroyed once released), so the
 * compositor imports a buffer it has never seen at every frame
 * (resize_test.py).
 *
 *   shm-resize SECONDS STEPS [MAX_W MAX_H]
 *
 * The size sweeps from a third of MAX (default 3840x2160) to MAX and back in
 * STEPS frames each way, one frame per frame callback. At the end
 * "done FRAMES" is printed and the client exits.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"

typedef struct
{
  struct wl_buffer *buffer;
} Buffer;

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static int configured, frame_due = 1;
static volatile sig_atomic_t stop;

static void
registry_global (void *data, struct wl_registry *registry, uint32_t name,
                 const char *interface, uint32_t version)
{
  if (strcmp (interface, wl_compositor_interface.name) == 0)
    compositor = wl_registry_bind (registry, name, &wl_compositor_interface, 4);
  else if (strcmp (interface, wl_shm_interface.name) == 0)
    shm = wl_registry_bind (registry, name, &wl_shm_interface, 1);
  else if (strcmp (interface, xdg_wm_base_interface.name) == 0)
    wm_base = wl_registry_bind (registry, name, &xdg_wm_base_interface, 1);
}

static void
registry_global_remove (void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
  registry_global, registry_global_remove,
};

static void
wm_base_ping (void *data, struct xdg_wm_base *base, uint32_t serial)
{
  xdg_wm_base_pong (base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

static void
xdg_surface_configure (void *data, struct xdg_surface *xs, uint32_t serial)
{
  xdg_surface_ack_configure (xs, serial);
  configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = { xdg_surface_configure };

static void
toplevel_configure (void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
                    struct wl_array *states)
{
}

static void
toplevel_close (void *data, struct xdg_toplevel *t)
{
  stop = 1;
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
  toplevel_configure, toplevel_close, toplevel_configure_bounds, toplevel_wm_capabilities,
};

static void
buffer_release (void *data, struct wl_buffer *wl_buffer)
{
  wl_buffer_destroy (wl_buffer);
  free (data);
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void
frame_done (void *data, struct wl_callback *cb, uint32_t time)
{
  wl_callback_destroy (cb);
  frame_due = 1;
}

static const struct wl_callback_listener frame_listener = { frame_done };

static void
on_signal (int sig)
{
  stop = 1;
}

/* a new buffer of W x H, filled with a color from N */
static struct wl_buffer *
new_buffer (int w, int h, int n)
{
  int stride = w * 4, fd, y, x;
  size_t size = (size_t) stride * h;
  struct wl_shm_pool *pool;
  uint32_t *map, color = 0xff000000u | ((uint32_t) n * 2654435761u >> 8);
  Buffer *b;

  fd = memfd_create ("shm-resize", MFD_CLOEXEC);
  if (fd < 0 || ftruncate (fd, (off_t) size) < 0)
    return NULL;
  map = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED)
    return NULL;
  for (y = 0; y < h; y++)
    for (x = 0; x < w; x++)
      map[(size_t) y * w + x] = color ^ (uint32_t) ((x >> 6) ^ (y >> 6)) * 0x010101u;
  munmap (map, size);
  pool = wl_shm_create_pool (shm, fd, (int32_t) size);
  b = calloc (1, sizeof *b);
  b->buffer = wl_shm_pool_create_buffer (pool, 0, w, h, stride, WL_SHM_FORMAT_XRGB8888);
  wl_buffer_add_listener (b->buffer, &buffer_listener, b);
  wl_shm_pool_destroy (pool);
  close (fd);
  return b->buffer;
}

static double
now_s (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

int
main (int argc, char **argv)
{
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  int steps, max_w = 3840, max_h = 2160, n = 0;
  double seconds, end;

  if (argc != 3 && argc != 5)
    {
      fprintf (stderr, "usage: shm-resize SECONDS STEPS [MAX_W MAX_H]\n");
      return 2;
    }
  seconds = atof (argv[1]);
  steps = atoi (argv[2]);
  if (argc == 5)
    {
      max_w = atoi (argv[3]);
      max_h = atoi (argv[4]);
    }
  if (steps < 1 || max_w < 3 || max_h < 3)
    return 2;
  signal (SIGTERM, on_signal);
  signal (SIGINT, on_signal);

  display = wl_display_connect (NULL);
  if (!display)
    {
      fprintf (stderr, "shm-resize: no Wayland display\n");
      return 1;
    }
  registry = wl_display_get_registry (display);
  wl_registry_add_listener (registry, &registry_listener, NULL);
  wl_display_roundtrip (display);
  if (!compositor || !shm || !wm_base)
    {
      fprintf (stderr, "shm-resize: missing globals\n");
      return 1;
    }
  xdg_wm_base_add_listener (wm_base, &wm_base_listener, NULL);
  surface = wl_compositor_create_surface (compositor);
  xdg_surface = xdg_wm_base_get_xdg_surface (wm_base, surface);
  xdg_surface_add_listener (xdg_surface, &xdg_surface_listener, NULL);
  toplevel = xdg_surface_get_toplevel (xdg_surface);
  xdg_toplevel_add_listener (toplevel, &toplevel_listener, NULL);
  xdg_toplevel_set_title (toplevel, "shm-resize");
  wl_surface_commit (surface);
  while (!configured && !stop && wl_display_dispatch (display) >= 0)
    ;

  end = now_s () + seconds;
  while (!stop && now_s () < end)
    {
      int phase = n % (2 * steps), k = phase < steps ? phase : 2 * steps - phase;
      int w = max_w / 3 + (max_w - max_w / 3) * k / steps;
      int h = max_h / 3 + (max_h - max_h / 3) * k / steps;
      struct wl_buffer *buffer;

      while (!stop && !frame_due)
        {
          if (wl_display_dispatch (display) < 0)
            return 1;
        }
      if (stop)
        break;
      buffer = new_buffer (w, h, n);
      if (!buffer)
        {
          fprintf (stderr, "shm-resize: no buffer of %dx%d\n", w, h);
          return 1;
        }
      wl_surface_attach (surface, buffer, 0, 0);
      wl_surface_damage_buffer (surface, 0, 0, w, h);
      wl_callback_add_listener (wl_surface_frame (surface), &frame_listener, NULL);
      wl_surface_commit (surface);
      frame_due = 0;
      n++;
      wl_display_flush (display);
    }
  printf ("done %d\n", n);
  fflush (stdout);
  return 0;
}
