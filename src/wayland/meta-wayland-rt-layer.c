/*
 * mutter-rt: the layer role of the UI's surfaces (meta-wayland-rt-layer.h).
 *
 * The below layer's actor sits in a background group at the bottom of the
 * window group (mutter keeps backgrounds below the windows); the above
 * layer's actor is a child of the stage between the window group and the
 * top window group (override redirect windows: X11 menus stay on top).
 *
 * MUTTER_DEBUG=render: the presentation time of every core frame that shows
 * a new buffer of the layer, when the buffer was committed and when the
 * core's frame that took it was painted ("mutter-rt: layer M above|below
 * shown at T, committed at C, painted at P, dmabuf|shm|other", µs,
 * CLOCK_MONOTONIC, the buffer's type last):
 * the UI's frames as the user sees them, and how long they took to show
 * (tools/verification/shell-ui).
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

#include "wayland/meta-wayland-rt-layer.h"

#include "backends/meta-logical-monitor.h"
#include "backends/meta-monitor-manager-private.h"
#include "compositor/compositor-private.h"
#include "compositor/meta-surface-actor.h"
#include "core/display-private.h"
#include "meta/meta-background-group.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface-private.h"

struct _MetaWaylandRtLayer
{
  MetaWaylandActorSurface parent;

  int monitor;
  MetaRtLayerPosition position;
  ClutterActor *holder;          /* the below layer's background group */
  gulong monitors_changed_id;

  /* MUTTER_DEBUG=render */
  gulong after_paint_id;
  gulong presented_id;
  gboolean fresh;                /* a new buffer, not painted yet */
  int64_t fresh_commit_us;       /* when it was committed */
  MetaWaylandBufferType fresh_type;
  gboolean painted_fresh;        /* painted in the frame not presented yet */
  int64_t painted_commit_us;
  int64_t painted_us;
  MetaWaylandBufferType painted_type;
};

G_DEFINE_TYPE (MetaWaylandRtLayer, meta_wayland_rt_layer,
               META_TYPE_WAYLAND_ACTOR_SURFACE)

static MetaBackend *
layer_backend (MetaWaylandRtLayer *layer)
{
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer));
  MetaContext *context =
    meta_wayland_compositor_get_context (surface->compositor);

  return meta_context_get_backend (context);
}

static MetaDisplay *
layer_display (MetaWaylandRtLayer *layer)
{
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer));

  return meta_context_get_display (meta_wayland_compositor_get_context (surface->compositor));
}

MetaLogicalMonitor *
meta_wayland_rt_layer_get_logical_monitor (MetaWaylandRtLayer *layer)
{
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (layer_backend (layer));
  GList *monitors =
    meta_monitor_manager_get_logical_monitors (monitor_manager);

  return g_list_nth_data (monitors, layer->monitor);
}

MetaRtLayerPosition
meta_wayland_rt_layer_get_position (MetaWaylandRtLayer *layer)
{
  return layer->position;
}

static void
place_actor (MetaWaylandRtLayer *layer)
{
  MetaSurfaceActor *surface_actor =
    meta_wayland_actor_surface_get_actor (META_WAYLAND_ACTOR_SURFACE (layer));
  MetaLogicalMonitor *logical_monitor =
    meta_wayland_rt_layer_get_logical_monitor (layer);
  ClutterActor *actor = CLUTTER_ACTOR (surface_actor);
  MtkRectangle rect;

  if (!surface_actor)
    return;
  if (!logical_monitor)
    {
      clutter_actor_hide (actor);
      return;
    }
  rect = meta_logical_monitor_get_layout (logical_monitor);
  clutter_actor_set_position (actor, rect.x, rect.y);
  clutter_actor_show (actor);
}

static void
monitors_changed_cb (MetaMonitorManager *monitor_manager,
                     MetaWaylandRtLayer *layer)
{
  place_actor (layer);
}

static gboolean
on_layer_view (MetaWaylandRtLayer *layer,
               ClutterStageView   *view)
{
  MetaLogicalMonitor *logical_monitor =
    meta_wayland_rt_layer_get_logical_monitor (layer);
  MtkRectangle view_rect, rect;

  if (!logical_monitor)
    return FALSE;
  clutter_stage_view_get_layout (view, &view_rect);
  rect = meta_logical_monitor_get_layout (logical_monitor);
  return mtk_rectangle_overlap (&view_rect, &rect);
}

static void
after_paint_cb (ClutterStage       *stage,
                ClutterStageView   *view,
                ClutterFrame       *frame,
                MetaWaylandRtLayer *layer)
{
  if (layer->fresh && on_layer_view (layer, view))
    {
      layer->fresh = FALSE;
      layer->painted_fresh = TRUE;
      layer->painted_commit_us = layer->fresh_commit_us;
      layer->painted_type = layer->fresh_type;
      layer->painted_us = g_get_monotonic_time ();
    }
}

static void
presented_cb (ClutterStage       *stage,
              ClutterStageView   *view,
              ClutterFrameInfo   *frame_info,
              MetaWaylandRtLayer *layer)
{
  if (!layer->painted_fresh || !on_layer_view (layer, view))
    return;
  layer->painted_fresh = FALSE;
  meta_topic (META_DEBUG_RENDER, "mutter-rt: layer %d %s shown at %" G_GINT64_FORMAT
              ", committed at %" G_GINT64_FORMAT ", painted at %" G_GINT64_FORMAT
              ", %s",
              layer->monitor, layer->position == META_RT_LAYER_BELOW ? "below" : "above",
              frame_info->presentation_time, layer->painted_commit_us,
              layer->painted_us,
              layer->painted_type == META_WAYLAND_BUFFER_TYPE_DMA_BUF ? "dmabuf" :
              layer->painted_type == META_WAYLAND_BUFFER_TYPE_SHM ? "shm" : "other");
}

static void
layer_get_into_stage (MetaWaylandRtLayer *layer)
{
  MetaDisplay *display = layer_display (layer);
  MetaSurfaceActor *surface_actor =
    meta_wayland_actor_surface_get_actor (META_WAYLAND_ACTOR_SURFACE (layer));
  ClutterActor *actor = CLUTTER_ACTOR (surface_actor);
  ClutterActor *stage = meta_get_stage_for_display (display);
  ClutterActor *window_group = meta_get_window_group_for_display (display);
  ClutterActor *top_window_group = meta_get_top_window_group_for_display (display);

  if (layer->position == META_RT_LAYER_BELOW)
    {
      layer->holder = meta_background_group_new ();
      clutter_actor_add_child (layer->holder, actor);
      clutter_actor_insert_child_below (window_group, layer->holder, NULL);
      clutter_actor_set_reactive (actor, FALSE);
    }
  else
    {
      clutter_actor_insert_child_below (stage, actor, top_window_group);
      clutter_actor_set_reactive (actor, TRUE);
    }
  place_actor (layer);
}

gboolean
meta_wayland_rt_layer_assign (MetaWaylandSurface  *surface,
                              int                  monitor,
                              MetaRtLayerPosition  position)
{
  MetaWaylandRtLayer *layer;
  MetaMonitorManager *monitor_manager;

  if (!meta_wayland_surface_assign_role (surface, META_TYPE_WAYLAND_RT_LAYER, NULL))
    return FALSE;
  layer = META_WAYLAND_RT_LAYER (surface->role);
  layer->monitor = monitor;
  layer->position = position;
  layer_get_into_stage (layer);
  monitor_manager = meta_backend_get_monitor_manager (layer_backend (layer));
  layer->monitors_changed_id =
    g_signal_connect (monitor_manager, "monitors-changed-internal",
                      G_CALLBACK (monitors_changed_cb), layer);
  if (meta_is_topic_enabled (META_DEBUG_RENDER))
    {
      ClutterActor *stage = meta_get_stage_for_display (layer_display (layer));

      layer->after_paint_id =
        g_signal_connect (stage, "after-paint", G_CALLBACK (after_paint_cb), layer);
      layer->presented_id =
        g_signal_connect (stage, "presented", G_CALLBACK (presented_cb), layer);
    }
  return TRUE;
}

static void
layer_apply_state (MetaWaylandSurfaceRole  *surface_role,
                   MetaWaylandSurfaceState *pending)
{
  MetaWaylandSurfaceRoleClass *surface_role_class =
    META_WAYLAND_SURFACE_ROLE_CLASS (meta_wayland_rt_layer_parent_class);
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (surface_role);
  MetaWaylandRtLayer *layer = META_WAYLAND_RT_LAYER (surface_role);

  if (pending->newly_attached && pending->buffer)
    {
      layer->fresh = TRUE;
      layer->fresh_commit_us = g_get_monotonic_time ();
      /* attached (meta_wayland_surface_apply_state): its type is known */
      layer->fresh_type = pending->buffer->type;
    }
  /* frame callbacks: right away, the UI paces itself */
  meta_wayland_compositor_add_frame_callback_surface (surface->compositor,
                                                      surface);
  surface_role_class->apply_state (surface_role, pending);
}

static int
layer_get_geometry_scale (MetaWaylandActorSurface *actor_surface)
{
  return 1;
}

static void
layer_dispose (GObject *object)
{
  MetaWaylandRtLayer *layer = META_WAYLAND_RT_LAYER (object);
  MetaSurfaceActor *surface_actor =
    meta_wayland_actor_surface_get_actor (META_WAYLAND_ACTOR_SURFACE (layer));

  if (layer->monitors_changed_id)
    {
      MetaMonitorManager *monitor_manager =
        meta_backend_get_monitor_manager (layer_backend (layer));

      g_clear_signal_handler (&layer->monitors_changed_id, monitor_manager);
    }
  if (layer->after_paint_id || layer->presented_id)
    {
      ClutterActor *stage = meta_get_stage_for_display (layer_display (layer));

      g_clear_signal_handler (&layer->after_paint_id, stage);
      g_clear_signal_handler (&layer->presented_id, stage);
    }
  /* the actor surface's handlers go first: unmapping the actor updates
   * the surface's outputs, which needs the role (being cleared) */
  if (surface_actor)
    g_object_ref (surface_actor);
  G_OBJECT_CLASS (meta_wayland_rt_layer_parent_class)->dispose (object);
  if (surface_actor)
    {
      ClutterActor *parent = clutter_actor_get_parent (CLUTTER_ACTOR (surface_actor));

      if (parent)
        clutter_actor_remove_child (parent, CLUTTER_ACTOR (surface_actor));
      g_object_unref (surface_actor);
    }
  if (layer->holder)
    g_clear_pointer (&layer->holder, clutter_actor_destroy);
}

static void
meta_wayland_rt_layer_init (MetaWaylandRtLayer *layer)
{
}

static void
meta_wayland_rt_layer_class_init (MetaWaylandRtLayerClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  MetaWaylandSurfaceRoleClass *surface_role_class =
    META_WAYLAND_SURFACE_ROLE_CLASS (klass);
  MetaWaylandActorSurfaceClass *actor_surface_class =
    META_WAYLAND_ACTOR_SURFACE_CLASS (klass);

  object_class->dispose = layer_dispose;
  surface_role_class->apply_state = layer_apply_state;
  actor_surface_class->get_geometry_scale = layer_get_geometry_scale;
}
