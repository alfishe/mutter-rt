/*
 * mutter-rt: the actor of a mirror window in the UI role.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include "config.h"

#include "compositor/meta-window-actor-mirror.h"

struct _MetaWindowActorMirror
{
  MetaWindowActor parent;
};

G_DEFINE_TYPE (MetaWindowActorMirror, meta_window_actor_mirror,
               META_TYPE_WINDOW_ACTOR)

static void
frame_complete (MetaWindowActor  *actor,
                ClutterFrameInfo *frame_info,
                int64_t           presentation_time)
{
}

static MetaSurfaceActor *
get_scanout_candidate (MetaWindowActor *actor)
{
  return NULL;
}

static void
assign_surface_actor (MetaWindowActor  *actor,
                      MetaSurfaceActor *surface_actor)
{
  g_warn_if_reached ();
}

static void
queue_frame_drawn (MetaWindowActor *actor,
                   gboolean         skip_sync_delay)
{
}

static void
before_paint (MetaWindowActor  *actor,
              ClutterStageView *stage_view,
              ClutterFrame     *frame)
{
}

static void
after_paint (MetaWindowActor  *actor,
             ClutterStageView *stage_view,
             ClutterFrame     *frame)
{
}

static void
queue_destroy (MetaWindowActor *actor)
{
}

static void
set_frozen (MetaWindowActor *actor,
            gboolean         frozen)
{
}

static void
update_regions (MetaWindowActor *actor)
{
}

static gboolean
can_freeze_commits (MetaWindowActor *actor)
{
  return FALSE;
}

static void
sync_geometry (MetaWindowActor *actor)
{
  /* position and size: meta_window_actor_sync_actor_geometry, from the
   * window's buffer rect (the core's) */
}

static gboolean
is_single_surface_actor (MetaWindowActor *actor)
{
  return FALSE;
}

/* The core draws the window: a mirror paints only in clones (the shell's
 * overview, alt-tab), with the content the core sends (2d). */
static void
mirror_paint (ClutterActor        *actor,
              ClutterPaintContext *paint_context)
{
  if (!clutter_actor_is_in_clone_paint (actor))
    return;
  CLUTTER_ACTOR_CLASS (meta_window_actor_mirror_parent_class)->paint (actor,
                                                                      paint_context);
}

static gboolean
mirror_get_paint_volume (ClutterActor       *actor,
                         ClutterPaintVolume *volume)
{
  return clutter_paint_volume_set_from_allocation (volume, actor);
}

static void
meta_window_actor_mirror_class_init (MetaWindowActorMirrorClass *klass)
{
  MetaWindowActorClass *window_actor_class = META_WINDOW_ACTOR_CLASS (klass);
  ClutterActorClass *actor_class = CLUTTER_ACTOR_CLASS (klass);

  actor_class->paint = mirror_paint;
  actor_class->get_paint_volume = mirror_get_paint_volume;

  window_actor_class->frame_complete = frame_complete;
  window_actor_class->get_scanout_candidate = get_scanout_candidate;
  window_actor_class->assign_surface_actor = assign_surface_actor;
  window_actor_class->queue_frame_drawn = queue_frame_drawn;
  window_actor_class->before_paint = before_paint;
  window_actor_class->after_paint = after_paint;
  window_actor_class->queue_destroy = queue_destroy;
  window_actor_class->set_frozen = set_frozen;
  window_actor_class->update_regions = update_regions;
  window_actor_class->can_freeze_commits = can_freeze_commits;
  window_actor_class->sync_geometry = sync_geometry;
  window_actor_class->is_single_surface_actor = is_single_surface_actor;
}

static void
meta_window_actor_mirror_init (MetaWindowActorMirror *self)
{
}
