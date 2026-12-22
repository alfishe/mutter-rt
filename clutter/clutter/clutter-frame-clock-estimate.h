/*
 * mutter-rt: which update durations feed a frame clock's render time
 * estimate.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

/*
 * The first frames of a transition (the frames right after a timeline was
 * added) are its heaviest: the overview's closing 9-12 ms at 4K against
 * 2 ms for the live previews it draws while it stays open. The estimate
 * falls to those cheap frames within a second or two, and the closing's
 * first frames then start too late for the core's frame (shown twice).
 * The frame clock keeps the update durations of transitions' first frames
 * of the last WINDOW and starts such frames by their longest.
 */
#define CLUTTER_FRAME_CLOCK_TRANSITION_SAMPLES 64

typedef struct _ClutterTransitionUpdates
{
  int64_t time_us[CLUTTER_FRAME_CLOCK_TRANSITION_SAMPLES];
  int64_t update_us[CLUTTER_FRAME_CLOCK_TRANSITION_SAMPLES];
  int next;
  int n;
} ClutterTransitionUpdates;

/* the oldest sample goes when all are taken */
static inline void
clutter_transition_updates_add (ClutterTransitionUpdates *updates,
                                int64_t                   time_us,
                                int64_t                   update_us)
{
  updates->time_us[updates->next] = time_us;
  updates->update_us[updates->next] = update_us;
  updates->next = (updates->next + 1) % CLUTTER_FRAME_CLOCK_TRANSITION_SAMPLES;
  if (updates->n < CLUTTER_FRAME_CLOCK_TRANSITION_SAMPLES)
    updates->n++;
}

/* the longest update of the samples within WINDOW_US before NOW_US; 0: none */
static inline int64_t
clutter_transition_updates_max (const ClutterTransitionUpdates *updates,
                                int64_t                         now_us,
                                int64_t                         window_us)
{
  int64_t longest = 0;
  int i;

  for (i = 0; i < updates->n; i++)
    if (now_us - updates->time_us[i] <= window_us)
      longest = MAX (longest, updates->update_us[i]);
  return longest;
}
