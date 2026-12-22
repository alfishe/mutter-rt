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
 * Window clones (mutter_rt_layer_v1.set_clones): an above layer's clones are drawn by an actor
 * just below the layer's, each window's current buffer at the clone's
 * place, unpremultiplied and opaque where it is not fully transparent (the
 * UI's pixels there are the backdrop times one minus the clone's alpha).
 * A window's new buffer redraws its clones at once, whatever the UI does.
 * MUTTER_DEBUG=render: "mutter-rt: layer M clones shown at T, painted at P,
 * window W" for each core frame that showed a new buffer of a cloned window,
 * and "mutter-rt: layer M clones: ID@X,Y ..." (or none) for each set of
 * clones applied.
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

#include <math.h>

#include "backends/meta-logical-monitor-private.h"
#include "backends/meta-monitor-manager-private.h"
#include "compositor/compositor-private.h"
#include "compositor/meta-surface-actor.h"
#include "core/display-private.h"
#include "core/window-private.h"
#include "meta/meta-background-group.h"
#include "compositor/meta-window-actor-private.h"
#include "meta/meta-multi-texture.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface-private.h"

/* ---- window clones under an above layer ---- */

typedef struct
{
  uint32_t id;
  float x1, y1, x2, y2;
  int cx1, cy1, cx2, cy2;
} RtClonePlace;

/* a window the clones show */
typedef struct
{
  MetaWindow *window;            /* weak */
  MetaWindowActor *actor;        /* weak */
  gulong damaged_id;
  uint64_t damage_count;
  uint64_t painted_count;        /* damage_count when last painted */
} RtCloneWindow;

#define META_TYPE_RT_CLONES (meta_rt_clones_get_type ())
G_DECLARE_FINAL_TYPE (MetaRtClones, meta_rt_clones, META, RT_CLONES, ClutterActor)

struct _MetaRtClones
{
  ClutterActor parent;

  MetaDisplay *display;
  GArray *places;                /* RtClonePlace */
  GPtrArray *windows;            /* RtCloneWindow, one per id in places */
  CoglPipeline *template;
  /* MUTTER_DEBUG=render */
  gboolean painted_fresh;
  uint32_t fresh_id;
  int64_t painted_us;
};

G_DEFINE_TYPE (MetaRtClones, meta_rt_clones, CLUTTER_TYPE_ACTOR)

static void
clone_window_free (RtCloneWindow *w)
{
  if (w->actor)
    {
      g_clear_signal_handler (&w->damaged_id, w->actor);
      g_object_remove_weak_pointer (G_OBJECT (w->actor), (gpointer *) &w->actor);
    }
  if (w->window)
    g_object_remove_weak_pointer (G_OBJECT (w->window), (gpointer *) &w->window);
  g_free (w);
}

/* the region of the clones of the window behind ACTOR */
static void
queue_window_redraw (MetaRtClones    *clones,
                     MetaWindowActor *actor)
{
  guint i, j;

  for (i = 0; i < clones->windows->len; i++)
    {
      RtCloneWindow *w = g_ptr_array_index (clones->windows, i);

      if (w->actor != actor)
        continue;
      for (j = 0; j < clones->places->len; j++)
        {
          RtClonePlace *p = &g_array_index (clones->places, RtClonePlace, j);
          MtkRectangle r;

          if (!w->window || p->id != (uint32_t) w->window->id)
            continue;
          r.x = MAX (p->cx1, (int) floorf (p->x1));
          r.y = MAX (p->cy1, (int) floorf (p->y1));
          r.width = MIN (p->cx2, (int) ceilf (p->x2)) - r.x;
          r.height = MIN (p->cy2, (int) ceilf (p->y2)) - r.y;
          if (r.width > 0 && r.height > 0)
            clutter_actor_queue_redraw_with_clip (CLUTTER_ACTOR (clones), &r);
        }
    }
}

static void
clone_window_damaged_cb (MetaWindowActor *actor,
                         MetaRtClones    *clones)
{
  guint i;

  for (i = 0; i < clones->windows->len; i++)
    {
      RtCloneWindow *w = g_ptr_array_index (clones->windows, i);

      if (w->actor == actor)
        w->damage_count++;
    }
  queue_window_redraw (clones, actor);
}

static RtCloneWindow *
clone_window (MetaRtClones *clones,
              uint32_t      id)
{
  guint i;

  for (i = 0; i < clones->windows->len; i++)
    {
      RtCloneWindow *w = g_ptr_array_index (clones->windows, i);

      if (w->window && (uint32_t) w->window->id == id)
        return w;
    }
  return NULL;
}

static void
meta_rt_clones_set (MetaRtClones       *clones,
                    const RtClonePlace *places,
                    int                 n)
{
  g_autoptr (GList) all = NULL;
  GPtrArray *old = clones->windows;
  GList *l;
  int i;

  g_array_set_size (clones->places, 0);
  g_array_append_vals (clones->places, places, n);
  clones->windows = g_ptr_array_new_with_free_func ((GDestroyNotify) clone_window_free);
  all = meta_display_list_all_windows (clones->display);
  for (i = 0; i < n; i++)
    {
      RtCloneWindow *w;
      guint k;

      if (clone_window (clones, places[i].id))
        continue;
      /* kept from before: its counts go on */
      for (k = 0; k < old->len; k++)
        {
          w = g_ptr_array_index (old, k);
          if (w && w->window && (uint32_t) w->window->id == places[i].id)
            {
              g_ptr_array_add (clones->windows, g_ptr_array_steal_index (old, k));
              break;
            }
        }
      if (clone_window (clones, places[i].id))
        continue;
      for (l = all; l; l = l->next)
        {
          MetaWindow *window = l->data;

          if ((uint32_t) window->id != places[i].id)
            continue;
          w = g_new0 (RtCloneWindow, 1);
          w->window = window;
          g_object_add_weak_pointer (G_OBJECT (window), (gpointer *) &w->window);
          w->actor = meta_window_actor_from_window (window);
          if (w->actor)
            {
              g_object_add_weak_pointer (G_OBJECT (w->actor), (gpointer *) &w->actor);
              w->damaged_id = g_signal_connect (w->actor, "damaged",
                                                G_CALLBACK (clone_window_damaged_cb),
                                                clones);
            }
          g_ptr_array_add (clones->windows, w);
          break;
        }
    }
  g_ptr_array_unref (old);
  if (n > 0)
    clutter_actor_show (CLUTTER_ACTOR (clones));
  else
    clutter_actor_hide (CLUTTER_ACTOR (clones));
  clutter_actor_queue_redraw (CLUTTER_ACTOR (clones));
}

static CoglPipeline *
clones_template (MetaRtClones *clones,
                 CoglContext  *ctx)
{
  g_autoptr (CoglSnippet) snippet = NULL;

  if (clones->template)
    return clones->template;
  clones->template = cogl_pipeline_new (ctx);
  cogl_pipeline_set_layer_filters (clones->template, 0,
                                   COGL_PIPELINE_FILTER_LINEAR,
                                   COGL_PIPELINE_FILTER_LINEAR);
  cogl_pipeline_set_layer_wrap_mode (clones->template, 0,
                                     COGL_PIPELINE_WRAP_MODE_CLAMP_TO_EDGE);
  /* the UI left the backdrop times one minus alpha: the colour unpremultiplied,
   * opaque, completes it */
  snippet = cogl_snippet_new (COGL_SNIPPET_HOOK_FRAGMENT, NULL,
                              "if (cogl_color_out.a < 0.5 / 255.0) discard;\n"
                              "cogl_color_out = vec4 (cogl_color_out.rgb / cogl_color_out.a, 1.0);\n");
  cogl_pipeline_add_snippet (clones->template, snippet);
  return clones->template;
}

static void
meta_rt_clones_paint (ClutterActor        *actor,
                      ClutterPaintContext *paint_context)
{
  MetaRtClones *clones = META_RT_CLONES (actor);
  CoglFramebuffer *fb = clutter_paint_context_get_framebuffer (paint_context);
  CoglPipeline *template = clones_template (clones, cogl_framebuffer_get_context (fb));
  guint i;

  for (i = 0; i < clones->places->len; i++)
    {
      RtClonePlace *p = &g_array_index (clones->places, RtClonePlace, i);
      RtCloneWindow *w = clone_window (clones, p->id);
      MetaWaylandSurface *surface;
      MetaMultiTexture *texture;
      g_autoptr (CoglPipeline) pipeline = NULL;

      if (!w)
        continue;
      surface = meta_window_get_wayland_surface (w->window);
      texture = surface ? meta_wayland_surface_get_texture (surface) : NULL;
      if (!texture || !meta_multi_texture_is_simple (texture))
        continue;
      pipeline = cogl_pipeline_copy (template);
      cogl_pipeline_set_layer_texture (pipeline, 0, meta_multi_texture_get_plane (texture, 0));
      cogl_framebuffer_push_rectangle_clip (fb, p->cx1, p->cy1, p->cx2, p->cy2);
      cogl_framebuffer_draw_textured_rectangle (fb, pipeline, p->x1, p->y1, p->x2, p->y2,
                                                0, 0, 1, 1);
      cogl_framebuffer_pop_clip (fb);
      if (w->painted_count != w->damage_count)
        {
          w->painted_count = w->damage_count;
          clones->painted_fresh = TRUE;
          clones->fresh_id = p->id;
          clones->painted_us = g_get_monotonic_time ();
        }
    }
}

static gboolean
meta_rt_clones_get_paint_volume (ClutterActor       *actor,
                                 ClutterPaintVolume *volume)
{
  return clutter_paint_volume_set_from_allocation (volume, actor);
}

static void
meta_rt_clones_dispose (GObject *object)
{
  MetaRtClones *clones = META_RT_CLONES (object);

  g_clear_pointer (&clones->windows, g_ptr_array_unref);
  g_clear_pointer (&clones->places, g_array_unref);
  g_clear_object (&clones->template);
  G_OBJECT_CLASS (meta_rt_clones_parent_class)->dispose (object);
}

static void
meta_rt_clones_init (MetaRtClones *clones)
{
  clones->places = g_array_new (FALSE, FALSE, sizeof (RtClonePlace));
  clones->windows = g_ptr_array_new_with_free_func ((GDestroyNotify) clone_window_free);
}

static void
meta_rt_clones_class_init (MetaRtClonesClass *klass)
{
  ClutterActorClass *actor_class = CLUTTER_ACTOR_CLASS (klass);

  G_OBJECT_CLASS (klass)->dispose = meta_rt_clones_dispose;
  actor_class->paint = meta_rt_clones_paint;
  actor_class->get_paint_volume = meta_rt_clones_get_paint_volume;
}

/* ---- the layer role ---- */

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

  /* window clones (above layers) */
  MetaRtClones *clones;
  GArray *pending_clones;        /* RtClonePlace, for the next commit */
  gboolean clones_pending;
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
  if (layer->clones)
    {
      clutter_actor_set_position (CLUTTER_ACTOR (layer->clones), rect.x, rect.y);
      clutter_actor_set_size (CLUTTER_ACTOR (layer->clones), rect.width, rect.height);
    }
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
  if (layer->clones && layer->clones->painted_fresh && on_layer_view (layer, view))
    {
      layer->clones->painted_fresh = FALSE;
      meta_topic (META_DEBUG_RENDER, "mutter-rt: layer %d clones shown at %" G_GINT64_FORMAT
                  ", painted at %" G_GINT64_FORMAT ", window %u",
                  layer->monitor, frame_info->presentation_time,
                  layer->clones->painted_us, layer->clones->fresh_id);
    }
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
  ClutterActor *stage = CLUTTER_ACTOR (meta_compositor_get_stage (display->compositor));
  ClutterActor *window_group = meta_compositor_get_window_group (display->compositor);
  ClutterActor *top_window_group = meta_compositor_get_top_window_group (display->compositor);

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
      layer->clones = g_object_new (META_TYPE_RT_CLONES, NULL);
      layer->clones->display = display;
      clutter_actor_hide (CLUTTER_ACTOR (layer->clones));
      clutter_actor_insert_child_below (stage, CLUTTER_ACTOR (layer->clones), actor);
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
      ClutterActor *stage = CLUTTER_ACTOR (meta_compositor_get_stage (layer_display (layer)->compositor));

      layer->after_paint_id =
        g_signal_connect (stage, "after-paint", G_CALLBACK (after_paint_cb), layer);
      layer->presented_id =
        g_signal_connect (stage, "presented", G_CALLBACK (presented_cb), layer);
    }
  return TRUE;
}

void
meta_wayland_rt_layer_set_clones (MetaWaylandRtLayer *layer,
                                  const int32_t      *values,
                                  int                 n)
{
  int i;

  if (!layer->pending_clones)
    layer->pending_clones = g_array_new (FALSE, FALSE, sizeof (RtClonePlace));
  g_array_set_size (layer->pending_clones, 0);
  for (i = 0; i < n; i++)
    {
      const int32_t *v = values + 9 * i;
      RtClonePlace p = {
        .id = (uint32_t) v[0],
        .x1 = v[1] / 256.f, .y1 = v[2] / 256.f,
        .x2 = v[3] / 256.f, .y2 = v[4] / 256.f,
        .cx1 = v[5], .cy1 = v[6], .cx2 = v[7], .cy2 = v[8],
      };

      g_array_append_val (layer->pending_clones, p);
    }
  layer->clones_pending = TRUE;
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
  if (layer->clones_pending && layer->clones)
    {
      layer->clones_pending = FALSE;
      if (meta_is_topic_enabled (META_DEBUG_RENDER))
        {
          g_autoptr (GString) ids = g_string_new (NULL);
          guint i;

          for (i = 0; i < layer->pending_clones->len; i++)
            {
              RtClonePlace *p = &g_array_index (layer->pending_clones, RtClonePlace, i);

              g_string_append_printf (ids, " %u@%.0f,%.0f", p->id, p->x1, p->y1);
            }
          meta_topic (META_DEBUG_RENDER, "mutter-rt: layer %d clones:%s", layer->monitor,
                      ids->len ? ids->str : " none");
        }
      meta_rt_clones_set (layer->clones,
                          (RtClonePlace *) layer->pending_clones->data,
                          (int) layer->pending_clones->len);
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
      ClutterActor *stage = CLUTTER_ACTOR (meta_compositor_get_stage (layer_display (layer)->compositor));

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
  if (layer->clones)
    {
      clutter_actor_destroy (CLUTTER_ACTOR (layer->clones));
      layer->clones = NULL;
    }
  g_clear_pointer (&layer->pending_clones, g_array_unref);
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
