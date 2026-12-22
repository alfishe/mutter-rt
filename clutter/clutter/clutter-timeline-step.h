/*
 * mutter-rt: the first step of a timeline.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>

/*
 * A timeline's first frame shows it at its start; the step to its second
 * frame is at most one refresh. The frame that starts an animation often
 * builds what it animates: gnome-shell's overview opening spends 28-42 ms in
 * it (offscreens for icons' shadows and the like, on NVIDIA half of it in the
 * driver). Counted in full, the second frame jumped two or three refreshes
 * into the animation; capped, the animation starts with even steps and ends
 * that much later.
 *
 * MSECS: the time since the first frame; REFRESH_MS: the frame clock's
 * refresh interval (0: unknown, no cap). Returns the step to take.
 */
static inline int64_t
clutter_timeline_first_step (int64_t msecs,
                             int64_t refresh_ms)
{
  if (refresh_ms > 0 && msecs > refresh_ms)
    return refresh_ms;
  return msecs;
}
