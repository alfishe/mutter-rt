/*
 * mutter-rt: when a view without a display (a virtual monitor) presents a
 * frame (src/backends/meta-stage-view.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>
#include <math.h>
#include <stdint.h>

/* how early a frame may come after a late one, in refreshes */
#define CLUTTER_VIRTUAL_VBLANK_TOLERANCE 0.5
/* with a backlog, a frame less than this before its time is shown at once,
 * in refreshes */
#define CLUTTER_VIRTUAL_VBLANK_ALMOST 0.5
/* and what that pays back of the backlog at most, in refreshes */
#define CLUTTER_VIRTUAL_VBLANK_PAYBACK 0.125

typedef struct _ClutterVirtualVblank
{
  /* when the next frame is due at the rate; 0: none yet */
  double tat_ns;
  /* the last presentation */
  int64_t last_ns;
} ClutterVirtualVblank;

/* the last frame was held for the limit: the frames after it inherit a
 * backlog (more than a refresh between it and the next due time) */
static inline gboolean
clutter_virtual_vblank_has_backlog (const ClutterVirtualVblank *vv,
                                    double                      interval_ns)
{
  return vv->tat_ns != 0 &&
         vv->tat_ns - (double) vv->last_ns > interval_ns * 1.01;
}

/*
 * The presentation of a frame swapped at NOW_NS: now, unless that is above
 * the refresh rate. A rate limit (GCRA): a frame may come
 * CLUTTER_VIRTUAL_VBLANK_TOLERANCE refreshes before it is due.
 *
 * A stream at exactly the rate never pays back a backlog: a video player
 * that starts right after frames at the limit (an animation) stays that much
 * late, up to a refresh, for as long as it plays. So with a backlog a frame
 * almost on time (less than CLUTTER_VIRTUAL_VBLANK_ALMOST of a refresh
 * early) is shown at once and pays back up to CLUTTER_VIRTUAL_VBLANK_PAYBACK
 * of one. A client drawing on frame callbacks in under half a refresh is
 * still held at the rate exactly; one that takes half a refresh to a refresh
 * a frame can reach 1 / (1 - PAYBACK) of it (68 fps at 60 Hz).
 */
static inline int64_t
clutter_virtual_vblank_time (ClutterVirtualVblank *vv,
                             int64_t               now_ns,
                             double                interval_ns)
{
  double earliest = vv->tat_ns - CLUTTER_VIRTUAL_VBLANK_TOLERANCE * interval_ns;
  double early = earliest - (double) now_ns;
  int64_t vblank_ns;

  if (vv->tat_ns == 0 || early <= 0)
    {
      vblank_ns = now_ns;
      vv->tat_ns = MAX (vv->tat_ns, (double) now_ns) + interval_ns;
    }
  else if (early < CLUTTER_VIRTUAL_VBLANK_ALMOST * interval_ns &&
           clutter_virtual_vblank_has_backlog (vv, interval_ns))
    {
      vblank_ns = now_ns;
      vv->tat_ns += interval_ns -
                    MIN (early, CLUTTER_VIRTUAL_VBLANK_PAYBACK * interval_ns);
    }
  else
    {
      vblank_ns = (int64_t) ceil (earliest);
      vv->tat_ns += interval_ns;
    }
  vv->last_ns = vblank_ns;
  return vblank_ns;
}

/* the earliest the next frame can be presented */
static inline double
clutter_virtual_vblank_earliest_ns (const ClutterVirtualVblank *vv,
                                    double                      interval_ns)
{
  return vv->tat_ns - CLUTTER_VIRTUAL_VBLANK_TOLERANCE * interval_ns;
}

/* from when on a frame swapped is shown at once */
static inline double
clutter_virtual_vblank_at_once_from_ns (const ClutterVirtualVblank *vv,
                                        double                      interval_ns)
{
  double earliest = clutter_virtual_vblank_earliest_ns (vv, interval_ns);

  if (!clutter_virtual_vblank_has_backlog (vv, interval_ns))
    return earliest;
  return earliest - CLUTTER_VIRTUAL_VBLANK_ALMOST * interval_ns;
}
