/*
 * mutter-rt: which update durations feed a frame clock's render time
 * estimate.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

/*
 * The estimate is the longest update of the last second or so: a single
 * frame over the budget (the refresh, two when frames are pipelined) keeps
 * every frame after it starting that much early, though starting early would
 * not have made that frame fit. The UI's overview builds itself in its first
 * frame (33-45 ms at 4K, the rest 4-6 ms): its frames then waited about
 * 10 ms each for the core through the whole transition. With SKIP_LONE, a
 * frame over the budget counts only when the frame before it was over too:
 * frames that stay heavy still raise the estimate.
 *
 * Returns whether UPDATE_US counts; LAST_OVER keeps the state between frames.
 */
static inline gboolean
clutter_frame_clock_estimate_takes (gboolean  skip_lone,
                                    int64_t   update_us,
                                    int64_t   budget_us,
                                    gboolean *last_over)
{
  gboolean over = update_us > budget_us;
  gboolean takes = !skip_lone || !over || *last_over;

  *last_over = over;
  return takes;
}
