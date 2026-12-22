/* Keeps the compositor's main loop busy on purpose: every second a burst of
 * wl_region.add requests, each a rectangle of its own (a grid, the region
 * never used), into a new region. Each one costs the compositor a pass over
 * the region so far, so late in a burst every read of its socket (a few
 * hundred requests) keeps the main thread on the CPU for milliseconds
 * without sleeping, however slowly this client writes (on a loaded
 * machine): past any real-time budget of a few ms (rttime_test.sh).
 *
 *   rt-busy SECONDS [REQUESTS_PER_BURST (10000)]
 *
 * WAYLAND_DISPLAY names the compositor. Prints one line per burst: the
 * microseconds from the first request queued to the compositor's reply to
 * the roundtrip after the last. Exit status 1 if the connection fails.
 */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

static struct wl_compositor *compositor;

static void
global_add (void *data, struct wl_registry *registry, uint32_t name,
            const char *interface, uint32_t version)
{
  if (strcmp (interface, wl_compositor_interface.name) == 0)
    compositor = wl_registry_bind (registry, name, &wl_compositor_interface, 1);
}

static void
global_remove (void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
  global_add, global_remove,
};

static long long
now_us (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

/* the client's buffer is bounded: flush, waiting for the socket to drain */
static int
flush_all (struct wl_display *display)
{
  struct pollfd pfd = { .fd = wl_display_get_fd (display), .events = POLLOUT };

  while (wl_display_flush (display) < 0)
    {
      if (errno != EAGAIN)
        return -1;
      if (poll (&pfd, 1, 5000) <= 0)
        return -1;
    }
  return 0;
}

int
main (int argc, char **argv)
{
  struct wl_display *display;
  struct wl_registry *registry;
  int seconds = argc > 1 ? atoi (argv[1]) : 10;
  int requests = argc > 2 ? atoi (argv[2]) : 10000;
  long long end;

  display = wl_display_connect (NULL);
  if (!display)
    {
      fprintf (stderr, "rt-busy: no compositor\n");
      return 1;
    }
  registry = wl_display_get_registry (display);
  wl_registry_add_listener (registry, &registry_listener, NULL);
  wl_display_roundtrip (display);
  if (!compositor)
    {
      fprintf (stderr, "rt-busy: no wl_compositor\n");
      return 1;
    }

  end = now_us () + seconds * 1000000LL;
  while (now_us () < end)
    {
      long long t0 = now_us ();
      struct wl_region *region = wl_compositor_create_region (compositor);
      int i;

      for (i = 0; i < requests; i++)
        {
          /* 100 per row: rows of their own, a band each in the region */
          wl_region_add (region, (i % 100) * 8, (i / 100) * 8, 4, 4);
          if (i % 1000 == 999 && flush_all (display) < 0)
            return 1;
        }
      wl_region_destroy (region);
      if (flush_all (display) < 0 || wl_display_roundtrip (display) < 0)
        return 1;
      printf ("burst %lld us\n", now_us () - t0);
      fflush (stdout);
      {
        struct timespec ts = { 1, 0 };

        nanosleep (&ts, NULL);
      }
    }
  wl_display_disconnect (display);
  return 0;
}
