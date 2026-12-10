/*
 * mutter-rt: when a virtual monitor presents a frame
 * (clutter/clutter-virtual-vblank.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <glib.h>
#include <stdint.h>

#include "clutter/clutter-virtual-vblank.h"

#define INTERVAL_NS (1e9 / 60)
#define MS 1000000

/* a video player at the refresh rate, its swaps up to 3 ms off its clock
 * (stalls of its own, the host's load): every frame is presented when it is
 * swapped. A fixed grid showed them up to a refresh late, a limit without
 * tolerance would push every frame after a late one late. */
static void
virtual_vblank_player_on_time (void)
{
  const int64_t jitter_ms[] = { 0, 3, 0, -2, 3, -3, 0, 1, 3, 3, -3, 0, 2, -1, 0 };
  ClutterVirtualVblank vv = { 0 };
  int i, k;

  for (k = 0; k < 20; k++)
    for (i = 0; i < (int) G_N_ELEMENTS (jitter_ms); i++)
      {
        int64_t n = k * G_N_ELEMENTS (jitter_ms) + i;
        int64_t swap = 5000 * (int64_t) MS + (int64_t) (n * INTERVAL_NS) + jitter_ms[i] * MS;

        g_assert_cmpint (clutter_virtual_vblank_time (&vv, swap, INTERVAL_NS), ==, swap);
      }
}

/* a client drawing on every frame callback (sent when the compositor has
 * painted, about 1 ms after the swap): one frame per refresh, as a display
 * flips, not one every 2 ms (stock mutter on a virtual monitor) */
static void
virtual_vblank_callback_client_at_refresh (void)
{
  ClutterVirtualVblank vv = { 0 };
  int64_t now = 1000 * (int64_t) MS;
  int64_t first = 0, last = 0;
  int frames = 0;

  for (;;)
    {
      int64_t v = clutter_virtual_vblank_time (&vv, now, INTERVAL_NS);

      /* the frames presented within that second */
      if (v >= 2000 * (int64_t) MS)
        break;
      if (frames > 0)
        g_assert_cmpint (v - last, >=, (int64_t) (INTERVAL_NS / 2));
      if (frames == 0)
        first = v;
      last = v;
      frames++;
      /* the next frame: its callback at the presentation, drawn in 1 ms */
      now = MAX (now, v) + 1 * MS;
    }
  /* one second at 60 Hz: at most the frames the rate allows */
  g_assert_cmpint (frames, <=, 61);
  g_assert_cmpint (frames, >=, 59);
  /* past the first: a refresh apart exactly */
  g_assert_cmpint (last - first, >=, (int64_t) ((frames - 2) * INTERVAL_NS));
}

/* swaps back to back: never two within half a refresh, and the rate holds */
static void
virtual_vblank_burst (void)
{
  ClutterVirtualVblank vv = { 0 };
  int64_t now = 1000 * (int64_t) MS;
  int64_t v[10];
  int i;

  for (i = 0; i < 10; i++)
    v[i] = clutter_virtual_vblank_time (&vv, now, INTERVAL_NS);
  g_assert_cmpint (v[0], ==, now);
  for (i = 1; i < 10; i++)
    g_assert_cmpint (v[i] - v[i - 1], >=, (int64_t) (INTERVAL_NS / 2));
  /* ten frames: nine refreshes, less the half of one the tolerance gives */
  g_assert_cmpint (v[9] - v[0], >=, (int64_t) (8.5 * INTERVAL_NS) - 1);
}

/* after an idle second the next frame is presented at once */
static void
virtual_vblank_after_idle (void)
{
  ClutterVirtualVblank vv = { 0 };
  int64_t now = 1000 * (int64_t) MS;

  clutter_virtual_vblank_time (&vv, now, INTERVAL_NS);
  now += 1000 * (int64_t) MS;
  g_assert_cmpint (clutter_virtual_vblank_time (&vv, now, INTERVAL_NS), ==, now);
}

/* a player starting right after an animation at the limit, its frames
 * almost on time (less than half a refresh before the limit's): shown at
 * once from the first, and the backlog is paid back. With the limit alone
 * every frame stayed that much late (av_sync.sh: -6..-14 ms for good). */
static void
virtual_vblank_player_after_animation (void)
{
  ClutterVirtualVblank vv = { 0 };
  int64_t now = 1000 * (int64_t) MS;
  int64_t v = 0, swap;
  int i;

  /* the animation: drawn on every frame callback, at the limit */
  for (i = 0; i < 30; i++)
    {
      v = clutter_virtual_vblank_time (&vv, now, INTERVAL_NS);
      now = v + 1 * MS;
    }
  /* the player: 0.3 refresh before the next slot, then on its own clock */
  swap = v + (int64_t) (0.7 * INTERVAL_NS);
  for (i = 0; i < 120; i++)
    {
      int64_t t = swap + (int64_t) (i * INTERVAL_NS);

      g_assert_cmpint (clutter_virtual_vblank_time (&vv, t, INTERVAL_NS), ==, t);
    }
  /* paid back: the next frame on the player's clock is not early */
  g_assert_cmpfloat (clutter_virtual_vblank_earliest_ns (&vv, INTERVAL_NS), <=,
                     (double) (swap + (int64_t) (120 * INTERVAL_NS)));
}

/* a client that takes 0.75 refresh a frame, on frame callbacks: at most
 * 1 / (1 - PAYBACK) of the rate (68.6 fps at 60 Hz) */
static void
virtual_vblank_slow_client_bounded (void)
{
  ClutterVirtualVblank vv = { 0 };
  int64_t now = 1000 * (int64_t) MS;
  int frames = 0;

  for (;;)
    {
      int64_t v = clutter_virtual_vblank_time (&vv, now, INTERVAL_NS);

      if (v >= 2000 * (int64_t) MS)
        break;
      frames++;
      now = MAX (now, v) + (int64_t) (0.75 * INTERVAL_NS);
    }
  g_assert_cmpint (frames, <=, 70);
}

int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/virtual-vblank/player-on-time", virtual_vblank_player_on_time);
  g_test_add_func ("/virtual-vblank/callback-client-at-refresh", virtual_vblank_callback_client_at_refresh);
  g_test_add_func ("/virtual-vblank/burst", virtual_vblank_burst);
  g_test_add_func ("/virtual-vblank/after-idle", virtual_vblank_after_idle);
  g_test_add_func ("/virtual-vblank/player-after-animation", virtual_vblank_player_after_animation);
  g_test_add_func ("/virtual-vblank/slow-client-bounded", virtual_vblank_slow_client_bounded);
  return g_test_run ();
}
