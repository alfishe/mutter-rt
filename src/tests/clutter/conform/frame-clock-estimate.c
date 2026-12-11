/*
 * mutter-rt: which update durations feed the render time estimate
 * (clutter/clutter-frame-clock-estimate.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <glib.h>
#include <stdint.h>

#include "clutter/clutter-frame-clock-estimate.h"

/* the longest update that counted, as the frame clock's short-term max */
static int64_t
longest_counted (gboolean       skip_lone,
                 const int64_t *updates,
                 int            n,
                 int64_t        budget_us)
{
  gboolean last_over = FALSE;
  int64_t longest = 0;
  int i;

  for (i = 0; i < n; i++)
    if (clutter_frame_clock_estimate_takes (skip_lone, updates[i], budget_us, &last_over))
      longest = MAX (longest, updates[i]);
  return longest;
}

/* the overview at 4K, 60 Hz: its first frame builds it (measured 33-45 ms),
 * the rest take 4-6 ms */
static void
frame_clock_estimate_lone_overrun (void)
{
  const int64_t opening[] = { 43200, 6300, 3700, 3800, 3900, 4100, 3700, 3200 };

  g_assert_cmpint (longest_counted (TRUE, opening, G_N_ELEMENTS (opening), 16667), ==, 6300);
  /* stock: the build frame sets the estimate */
  g_assert_cmpint (longest_counted (FALSE, opening, G_N_ELEMENTS (opening), 16667), ==, 43200);
}

/* frames that stay over the budget raise it: from the second one on */
static void
frame_clock_estimate_sustained_overrun (void)
{
  const int64_t heavy[] = { 5000, 20000, 21000, 19000, 5000 };

  g_assert_cmpint (longest_counted (TRUE, heavy, G_N_ELEMENTS (heavy), 16667), ==, 21000);
}

/* pipelined (two refreshes of budget): a 25 ms frame at 60 Hz is within it */
static void
frame_clock_estimate_pipelined_budget (void)
{
  const int64_t frames[] = { 4000, 25000, 4000 };

  g_assert_cmpint (longest_counted (TRUE, frames, G_N_ELEMENTS (frames), 2 * 16667), ==, 25000);
}

/* a lone overrun after one that counted: the state follows each frame */
static void
frame_clock_estimate_overruns_apart (void)
{
  const int64_t frames[] = { 30000, 4000, 30000, 4000, 30000, 30000 };
  const int64_t two_lone[] = { 30000, 4000, 30000, 4000 };

  g_assert_cmpint (longest_counted (TRUE, two_lone, G_N_ELEMENTS (two_lone), 16667), ==, 4000);
  g_assert_cmpint (longest_counted (TRUE, frames, G_N_ELEMENTS (frames), 16667), ==, 30000);
}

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
  g_test_add_func ("/frame-clock-estimate/lone-overrun", frame_clock_estimate_lone_overrun);
  g_test_add_func ("/frame-clock-estimate/sustained-overrun", frame_clock_estimate_sustained_overrun);
  g_test_add_func ("/frame-clock-estimate/pipelined-budget", frame_clock_estimate_pipelined_budget);
  g_test_add_func ("/frame-clock-estimate/overruns-apart", frame_clock_estimate_overruns_apart);
  g_test_add_func ("/frame-clock-estimate/transition-window", frame_clock_estimate_transition_window);
  g_test_add_func ("/frame-clock-estimate/transition-ring", frame_clock_estimate_transition_ring);
  return g_test_run ();
}
