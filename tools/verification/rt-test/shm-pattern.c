/*
 * shm-pattern: a fullscreen wl_shm client whose final picture is known, to
 * check that a compositor shows shm buffers right (shm_copy_test.py).
 *
 *   shm-pattern FULL PARTIAL OUT
 *
 * Three ARGB8888 buffers, one frame per frame callback. FULL frames repaint
 * everything (a pattern of x, y and the frame number), then PARTIAL frames
 * change one rectangle each (position and color from the frame number,
 * some overlapping) and damage only that rectangle: every buffer always
 * holds the whole picture, so a compositor that keeps per-buffer or
 * per-texture copies has to carry the damage of the frames it did not see
 * into them. Then the last picture is written to OUT (raw, rows of
 * width * 4 bytes, B G R A), "done W H" is printed, and the same picture is
 * committed again on every frame callback (damaging one pixel) until
 * SIGTERM: a recorder that joins later (a screen cast renegotiating its
 * format drops the frames before) still gets frames, and the buffers keep
 * getting small damage over what they hold.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"

#define N_BUFFERS 3

typedef struct
{
  struct wl_buffer *buffer;
  uint32_t *data;
  int busy;
} Buffer;

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wl_surface *surface;
static int width, height, configured, frame_due = 1;
static Buffer buffers[N_BUFFERS];
static uint32_t *truth;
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
  if (width > 0 && height > 0)
    configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = { xdg_surface_configure };

static void
toplevel_configure (void *data, struct xdg_toplevel *t, int32_t w, int32_t h,
                    struct wl_array *states)
{
  /* the first fullscreen size sticks: the picture is checked at it */
  if (w > 0 && h > 0 && !width)
    {
      width = w;
      height = h;
    }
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
  ((Buffer *) data)->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void
frame_done (void *data, struct wl_callback *cb, uint32_t time)
{
  wl_callback_destroy (cb);
  frame_due = 1;
}

static const struct wl_callback_listener frame_listener = { frame_done };

static uint32_t
full_pixel (int x, int y, int n)
{
  return 0xff000000u | ((uint32_t) ((x * 7 + y + n * 13) & 0xff) << 16) |
         ((uint32_t) ((y * 3 + n * 5) & 0xff) << 8) | ((uint32_t) ((x ^ y) + n) & 0xff);
}

/* frame N's rectangle (partial frames) */
static void
partial_rect (int n, int *x, int *y, int *w, int *h, uint32_t *color)
{
  uint32_t r = (uint32_t) n * 2654435761u;

  *w = 16 + (int) (r % 397);
  *h = 16 + (int) ((r >> 9) % 211);
  *x = (int) ((r >> 3) % (uint32_t) (width - *w));
  *y = (int) ((r >> 13) % (uint32_t) (height - *h));
  *color = 0xff000000u | (r & 0x00ffffffu);
}

static void
on_signal (int sig)
{
  stop = 1;
}

static int
make_buffers (void)
{
  int stride = width * 4, i, fd;
  size_t size = (size_t) stride * height;
  struct wl_shm_pool *pool;
  uint8_t *map;

  fd = memfd_create ("shm-pattern", MFD_CLOEXEC);
  if (fd < 0 || ftruncate (fd, (off_t) size * N_BUFFERS) < 0)
    return -1;
  map = mmap (NULL, size * N_BUFFERS, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED)
    return -1;
  pool = wl_shm_create_pool (shm, fd, (int32_t) (size * N_BUFFERS));
  for (i = 0; i < N_BUFFERS; i++)
    {
      buffers[i].data = (uint32_t *) (map + size * i);
      buffers[i].buffer = wl_shm_pool_create_buffer (pool, (int32_t) (size * i), width,
                                                     height, stride, WL_SHM_FORMAT_ARGB8888);
      wl_buffer_add_listener (buffers[i].buffer, &buffer_listener, &buffers[i]);
    }
  wl_shm_pool_destroy (pool);
  close (fd);
  truth = calloc ((size_t) width * height, 4);
  return truth ? 0 : -1;
}

int
main (int argc, char **argv)
{
  struct wl_display *display;
  struct wl_registry *registry;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  int full, partial, n = 0, x, y;
  FILE *out;

  if (argc != 4)
    {
      fprintf (stderr, "usage: shm-pattern FULL PARTIAL OUT\n");
      return 2;
    }
  full = atoi (argv[1]);
  partial = atoi (argv[2]);
  signal (SIGTERM, on_signal);
  signal (SIGINT, on_signal);

  display = wl_display_connect (NULL);
  if (!display)
    {
      fprintf (stderr, "shm-pattern: no Wayland display\n");
      return 1;
    }
  registry = wl_display_get_registry (display);
  wl_registry_add_listener (registry, &registry_listener, NULL);
  wl_display_roundtrip (display);
  if (!compositor || !shm || !wm_base)
    {
      fprintf (stderr, "shm-pattern: missing globals\n");
      return 1;
    }
  xdg_wm_base_add_listener (wm_base, &wm_base_listener, NULL);
  surface = wl_compositor_create_surface (compositor);
  xdg_surface = xdg_wm_base_get_xdg_surface (wm_base, surface);
  xdg_surface_add_listener (xdg_surface, &xdg_surface_listener, NULL);
  toplevel = xdg_surface_get_toplevel (xdg_surface);
  xdg_toplevel_add_listener (toplevel, &toplevel_listener, NULL);
  xdg_toplevel_set_title (toplevel, "shm-pattern");
  xdg_toplevel_set_fullscreen (toplevel, NULL);
  wl_surface_commit (surface);
  while (!configured && !stop && wl_display_dispatch (display) >= 0)
    ;
  if (stop || make_buffers () < 0)
    return 1;

  while (!stop && n < full + partial)
    {
      Buffer *b = NULL;
      int i, rx, ry, rw, rh;
      uint32_t color;

      while (!stop && (!frame_due || !b))
        {
          for (i = 0; i < N_BUFFERS && !b; i++)
            {
              if (!buffers[i].busy)
                b = &buffers[i];
            }
          if (frame_due && b)
            break;
          b = NULL;
          if (wl_display_dispatch (display) < 0)
            return 1;
        }
      if (stop)
        break;

      if (n < full)
        {
          for (y = 0; y < height; y++)
            for (x = 0; x < width; x++)
              truth[(size_t) y * width + x] = full_pixel (x, y, n);
          memcpy (b->data, truth, (size_t) width * height * 4);
          wl_surface_damage_buffer (surface, 0, 0, width, height);
        }
      else
        {
          partial_rect (n, &rx, &ry, &rw, &rh, &color);
          for (y = ry; y < ry + rh; y++)
            for (x = rx; x < rx + rw; x++)
              truth[(size_t) y * width + x] = color;
          memcpy (b->data, truth, (size_t) width * height * 4);
          wl_surface_damage_buffer (surface, rx, ry, rw, rh);
        }
      wl_surface_attach (surface, b->buffer, 0, 0);
      wl_callback_add_listener (wl_surface_frame (surface), &frame_listener, NULL);
      wl_surface_commit (surface);
      b->busy = 1;
      frame_due = 0;
      n++;
      wl_display_flush (display);
    }

  out = fopen (argv[3], "wb");
  if (!out || fwrite (truth, 4, (size_t) width * height, out) != (size_t) width * height)
    {
      fprintf (stderr, "shm-pattern: cannot write %s\n", argv[3]);
      return 1;
    }
  fclose (out);
  printf ("done %d %d\n", width, height);
  fflush (stdout);
  while (!stop)
    {
      Buffer *b = NULL;
      int i;

      for (i = 0; i < N_BUFFERS && !b; i++)
        {
          if (!buffers[i].busy)
            b = &buffers[i];
        }
      if (frame_due && b)
        {
          memcpy (b->data, truth, (size_t) width * height * 4);
          wl_surface_damage_buffer (surface, 0, 0, 1, 1);
          wl_surface_attach (surface, b->buffer, 0, 0);
          wl_callback_add_listener (wl_surface_frame (surface), &frame_listener, NULL);
          wl_surface_commit (surface);
          b->busy = 1;
          frame_due = 0;
          wl_display_flush (display);
          continue;
        }
      if (wl_display_dispatch (display) < 0)
        break;
    }
  return 0;
}
