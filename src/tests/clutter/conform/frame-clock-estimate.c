/*
 * mutter-rt: the transition estimate's samples
 * (clutter/clutter-frame-clock-estimate.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <glib.h>
#include <stdint.h>

#include "clutter/clutter-frame-clock-estimate.h"

/* a transition's first frames: the longest of the window, older ones out */
static void
frame_clock_estimate_transition_window (void)
{
  ClutterTransitionUpdates u = { 0 };
  const int64_t s = G_USEC_PER_SEC, window = 30 * G_USEC_PER_SEC;

  g_assert_cmpint (clutter_transition_updates_max (&u, 100 * s, window), ==, 0);
  /* the closing's first two frames, then the opening's */
  clutter_transition_updates_add (&u, 100 * s, 11500);
  clutter_transition_updates_add (&u, 100 * s + 16667, 9000);
  clutter_transition_updates_add (&u, 104 * s, 6000);
  g_assert_cmpint (clutter_transition_updates_max (&u, 105 * s, window), ==, 11500);
  /* 31 s later the closing's are out of the window */
  g_assert_cmpint (clutter_transition_updates_max (&u, 131 * s, window), ==, 6000);
  g_assert_cmpint (clutter_transition_updates_max (&u, 135 * s, window), ==, 0);
}

/* more samples than slots: the oldest go first */
static void
frame_clock_estimate_transition_ring (void)
{
  ClutterTransitionUpdates u = { 0 };
  const int64_t window = 30 * G_USEC_PER_SEC;
  int i;

  clutter_transition_updates_add (&u, 1000, 20000);
  for (i = 0; i < CLUTTER_FRAME_CLOCK_TRANSITION_SAMPLES - 1; i++)
    clutter_transition_updates_add (&u, 2000 + i, 3000);
  g_assert_cmpint (clutter_transition_updates_max (&u, 5000, window), ==, 20000);
  clutter_transition_updates_add (&u, 9000, 4000);
  g_assert_cmpint (clutter_transition_updates_max (&u, 9000, window), ==, 4000);
}

int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/frame-clock-estimate/transition-window", frame_clock_estimate_transition_window);
  g_test_add_func ("/frame-clock-estimate/transition-ring", frame_clock_estimate_transition_ring);
  return g_test_run ();
}
