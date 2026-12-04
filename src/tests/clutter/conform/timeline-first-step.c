/*
 * mutter-rt: the first step of a timeline (clutter/clutter-timeline-step.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <glib.h>
#include <stdint.h>

#include "clutter/clutter-timeline-step.h"

/* the overview's opening at 60 Hz: its first frame took 45 ms */
static void
timeline_first_step_capped (void)
{
  g_assert_cmpint (clutter_timeline_first_step (45, 17), ==, 17);
  g_assert_cmpint (clutter_timeline_first_step (75, 7), ==, 7);
}

/* a first frame within its refresh: the step as it is */
static void
timeline_first_step_within (void)
{
  g_assert_cmpint (clutter_timeline_first_step (16, 17), ==, 16);
  g_assert_cmpint (clutter_timeline_first_step (17, 17), ==, 17);
}

/* no refresh known: no cap */
static void
timeline_first_step_no_refresh (void)
{
  g_assert_cmpint (clutter_timeline_first_step (45, 0), ==, 45);
}

int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/timeline-first-step/capped", timeline_first_step_capped);
  g_test_add_func ("/timeline-first-step/within", timeline_first_step_within);
  g_test_add_func ("/timeline-first-step/no-refresh", timeline_first_step_no_refresh);
  return g_test_run ();
}
