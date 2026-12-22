/*
 * mutter-rt: MetaWindowMirror (window-mirror.h).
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

#include "core/window-mirror.h"

#include "backends/meta-logical-monitor-private.h"
#include "backends/meta-monitor-manager-private.h"
#include "compositor/compositor-private.h"
#include "core/display-private.h"
#include "core/meta-window-config-private.h"
#include "core/stack.h"
#include "core/stack-tracker.h"
#include "core/workspace-private.h"
#include "meta/meta-workspace-manager.h"

struct _MetaWindowMirror
{
  MetaWindow parent;

  uint32_t core_id;
  gpointer proxy;
  MetaWindowMirrorState state;
};

G_DEFINE_TYPE (MetaWindowMirror, meta_window_mirror, META_TYPE_WINDOW)

static const MetaWindowMirrorBackend *mirror_backend;

typedef struct
{
  char *schema;
  uint32_t flags;
  int mode;
} UiKeybinding;

static GHashTable *ui_keybindings;   /* name -> UiKeybinding */

static void
ui_keybinding_free (gpointer data)
{
  UiKeybinding *kb = data;

  g_free (kb->schema);
  g_free (kb);
}
static int applying;
/* the state of the window being constructed (meta_window_mirror_new) */
static const MetaWindowMirrorState *constructing_state;
static uint32_t constructing_core_id;
static gpointer constructing_proxy;

/* ---- state ---- */

void
meta_window_mirror_state_clear (MetaWindowMirrorState *state)
{
  g_free (state->title);
  g_free (state->res_class);
  g_free (state->res_name);
  g_free (state->sandboxed_app_id);
  g_free (state->gtk_application_id);
  g_free (state->startup_id);
  g_free (state->gtk_unique_bus_name);
  g_free (state->gtk_application_object_path);
  g_free (state->gtk_window_object_path);
  g_free (state->gtk_app_menu_object_path);
  g_free (state->gtk_menubar_object_path);
  memset (state, 0, sizeof *state);
}

void
meta_window_mirror_state_copy (MetaWindowMirrorState       *dest,
                               const MetaWindowMirrorState *src)
{
  meta_window_mirror_state_clear (dest);
  *dest = *src;
  dest->title = g_strdup (src->title);
  dest->res_class = g_strdup (src->res_class);
  dest->res_name = g_strdup (src->res_name);
  dest->sandboxed_app_id = g_strdup (src->sandboxed_app_id);
  dest->gtk_application_id = g_strdup (src->gtk_application_id);
  dest->startup_id = g_strdup (src->startup_id);
  dest->gtk_unique_bus_name = g_strdup (src->gtk_unique_bus_name);
  dest->gtk_application_object_path = g_strdup (src->gtk_application_object_path);
  dest->gtk_window_object_path = g_strdup (src->gtk_window_object_path);
  dest->gtk_app_menu_object_path = g_strdup (src->gtk_app_menu_object_path);
  dest->gtk_menubar_object_path = g_strdup (src->gtk_menubar_object_path);
}

/* ---- the UI role ---- */

void
meta_window_mirror_set_backend (const MetaWindowMirrorBackend *backend)
{
  mirror_backend = backend;
  if (backend && backend->keybinding && ui_keybindings)
    {
      GHashTableIter iter;
      gpointer key, value;

      g_hash_table_iter_init (&iter, ui_keybindings);
      while (g_hash_table_iter_next (&iter, &key, &value))
        {
          UiKeybinding *kb = value;

          backend->keybinding (key, kb->schema, kb->flags, kb->mode);
        }
    }
}

/* ---- the UI role ---- */

static gboolean ui_role;
static MetaRtUiSwapHook swap_hook;
static gboolean below_pass;

void
meta_rt_ui_set_role (void)
{
  ui_role = TRUE;
}

gboolean
meta_rt_ui_role (void)
{
  return ui_role;
}

void
meta_rt_ui_set_swap_hook (MetaRtUiSwapHook hook)
{
  swap_hook = hook;
}

gboolean
meta_rt_ui_call_swap_hook (ClutterStageView *view,
                           CoglFramebuffer  *framebuffer,
                           const MtkRegion  *swap_region,
                           int64_t           frame_counter)
{
  return swap_hook && swap_hook (view, framebuffer, swap_region, frame_counter);
}

void
meta_rt_ui_set_below_pass (gboolean value)
{
  below_pass = value;
}

gboolean
meta_rt_ui_below_pass (void)
{
  return below_pass;
}

void
meta_window_mirror_keybinding_changed (const char *name,
                                       GSettings  *settings,
                                       uint32_t    flags,
                                       int         mode)
{
  g_autofree char *schema = NULL;

  if (!ui_role)
    return;
  if (!ui_keybindings)
    ui_keybindings = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                            ui_keybinding_free);
  if (settings)
    g_object_get (settings, "schema-id", &schema, NULL);
  if (mode < 0)
    {
      g_hash_table_remove (ui_keybindings, name);
    }
  else
    {
      UiKeybinding *kb = g_new0 (UiKeybinding, 1);

      kb->schema = g_strdup (schema);
      kb->flags = flags;
      kb->mode = mode;
      g_hash_table_replace (ui_keybindings, g_strdup (name), kb);
    }
  if (mirror_backend && mirror_backend->keybinding)
    mirror_backend->keybinding (name, schema, flags, mode);
}

const MetaWindowMirrorBackend *
meta_window_mirror_get_backend (void)
{
  return mirror_backend;
}

void
meta_window_mirror_begin_apply (void)
{
  applying++;
}

void
meta_window_mirror_end_apply (void)
{
  g_return_if_fail (applying > 0);
  applying--;
}

gboolean
meta_window_mirror_applying (void)
{
  return applying > 0;
}

gboolean
meta_window_mirror_ui_requests (void)
{
  return mirror_backend && applying == 0;
}

gboolean
meta_window_mirror_intercept (MetaWindow        *window,
                              MetaMirrorRequest  request,
                              int                a,
                              int                b,
                              int                c,
                              int                d)
{
  MetaWindowMirror *mirror;

  if (!META_IS_WINDOW_MIRROR (window))
    return FALSE;
  if (applying > 0)
    return FALSE;       /* the core's state: mutter's code runs */
  mirror = META_WINDOW_MIRROR (window);
  if (mirror_backend && mirror->proxy)
    mirror_backend->window_request (mirror->proxy, request, a, b, c, d);
  return TRUE;
}

/* ---- MetaWindow vfuncs ---- */

/* as a Wayland window: the display's list of windows, the stack tracker */
static void
mirror_manage (MetaWindow *window)
{
  meta_display_register_wayland_window (window->display, window);
  meta_stack_tracker_record_add (window->display->stack_tracker,
                                 window->stamp, 0);
}

static void
mirror_unmanage (MetaWindow *window)
{
  meta_stack_tracker_record_remove (window->display->stack_tracker,
                                    window->stamp, 0);
  meta_display_unregister_wayland_window (window->display, window);
}

static void
mirror_ping (MetaWindow *window,
             guint32     serial)
{
}

static void
mirror_delete (MetaWindow *window,
               guint32     timestamp)
{
  meta_window_mirror_intercept (window, META_MIRROR_REQUEST_CLOSE,
                                (int) timestamp, 0, 0, 0);
}

static void
mirror_kill (MetaWindow *window)
{
  meta_window_mirror_intercept (window, META_MIRROR_REQUEST_KILL, 0, 0, 0, 0);
}

static void
mirror_focus (MetaWindow *window,
              guint32     timestamp)
{
  if (applying > 0)
    meta_display_update_focus_window (window->display, window);
  else
    meta_window_mirror_intercept (window, META_MIRROR_REQUEST_FOCUS,
                                  (int) timestamp, 0, 0, 0);
}

static void
mirror_move_resize_internal (MetaWindow                *window,
                             MtkRectangle               unconstrained_rect,
                             MtkRectangle               constrained_rect,
                             MtkRectangle               temporary_rect,
                             int                        rel_x,
                             int                        rel_y,
                             MetaMoveResizeFlags        flags,
                             MetaMoveResizeResultFlags *result)
{
  MetaWindowMirror *mirror = META_WINDOW_MIRROR (window);
  const MetaWindowMirrorState *s = &mirror->state;
  MtkRectangle rect = meta_window_config_get_rect (window->config);

  /* The core's geometry, whatever mutter computed here: it decides. */
  if (s->frame_rect.x != rect.x || s->frame_rect.y != rect.y)
    *result |= META_MOVE_RESIZE_RESULT_MOVED;
  if (s->frame_rect.width != rect.width ||
      s->frame_rect.height != rect.height)
    *result |= META_MOVE_RESIZE_RESULT_RESIZED;
  if (flags & META_MOVE_RESIZE_STATE_CHANGED)
    *result |= META_MOVE_RESIZE_RESULT_STATE_CHANGED;
  meta_window_config_set_rect (window->config, s->frame_rect);
  if (!mtk_rectangle_equal (&window->buffer_rect, &s->buffer_rect))
    {
      window->buffer_rect = s->buffer_rect;
      /* A mirror's actor has no surface, so mutter counts it frozen and
       * syncs its geometry only on placement: the core decides the
       * geometry, every change of the buffer rect is one. (A window
       * fullscreen from the start keeps its frame rect when its first
       * buffer comes: its actor stayed 0x0, its clones had no size.) */
      if (window->known_to_compositor)
        meta_compositor_sync_window_geometry (window->display->compositor,
                                              window, TRUE);
    }
}

static gboolean
mirror_update_struts (MetaWindow *window)
{
  return FALSE;   /* the core's struts are its own */
}

static void
mirror_get_default_skip_hints (MetaWindow *window,
                               gboolean   *skip_taskbar_out,
                               gboolean   *skip_pager_out)
{
  MetaWindowMirror *mirror = META_WINDOW_MIRROR (window);

  *skip_taskbar_out = !!(mirror->state.flags & META_MIRROR_FLAG_SKIP_TASKBAR);
  *skip_pager_out = *skip_taskbar_out;
}

static pid_t
mirror_get_client_pid (MetaWindow *window)
{
  return META_WINDOW_MIRROR (window)->state.pid;
}

static void
mirror_update_main_monitor (MetaWindow                   *window,
                            MetaWindowUpdateMonitorFlags  flags)
{
  MetaWindowMirror *mirror = META_WINDOW_MIRROR (window);
  MetaContext *context = meta_display_get_context (window->display);
  MetaBackend *backend = meta_context_get_backend (context);
  MetaMonitorManager *monitor_manager =
    meta_backend_get_monitor_manager (backend);
  MetaLogicalMonitor *monitor = NULL;

  /* the UI's monitors follow the core's before the windows' indices do (a
   * monitor unplugged: a window still on it until the core moves it) */
  if (mirror->state.monitor >= 0 &&
      mirror->state.monitor <
      meta_monitor_manager_get_num_logical_monitors (monitor_manager))
    monitor = meta_monitor_manager_get_logical_monitor_from_number (monitor_manager,
                                                                     mirror->state.monitor);
  if (!monitor)
    monitor = meta_window_find_monitor_from_frame_rect (window);
  window->monitor = monitor;
}

static void
mirror_main_monitor_changed (MetaWindow               *window,
                             const MetaLogicalMonitor *old)
{
}

static gboolean
mirror_is_focusable (MetaWindow *window)
{
  return !!(META_WINDOW_MIRROR (window)->state.flags & META_MIRROR_FLAG_FOCUSABLE);
}

static gboolean
mirror_is_stackable (MetaWindow *window)
{
  return !window->override_redirect;
}

static gboolean
mirror_can_ping (MetaWindow *window)
{
  return FALSE;
}

static gboolean
mirror_are_updates_frozen (MetaWindow *window)
{
  return FALSE;
}

static gboolean
mirror_is_focus_async (MetaWindow *window)
{
  return FALSE;
}

static MetaStackLayer
mirror_calculate_layer (MetaWindow *window)
{
  return (MetaStackLayer) META_WINDOW_MIRROR (window)->state.layer;
}

static MetaWaylandSurface *
mirror_get_wayland_surface (MetaWindow *window)
{
  return NULL;
}

static gboolean
mirror_set_transient_for (MetaWindow *window,
                          MetaWindow *parent)
{
  return TRUE;
}

static void
mirror_force_restore_shortcuts (MetaWindow         *window,
                                ClutterInputDevice *source)
{
}

static gboolean
mirror_shortcuts_inhibited (MetaWindow         *window,
                            ClutterInputDevice *source)
{
  return FALSE;
}

/* ---- construction ---- */

static void
meta_window_mirror_constructed (GObject *object)
{
  MetaWindow *window = META_WINDOW (object);
  MetaWindowMirror *mirror = META_WINDOW_MIRROR (object);
  const MetaWindowMirrorState *s;

  g_assert (constructing_state);
  mirror->core_id = constructing_core_id;
  mirror->proxy = constructing_proxy;
  meta_window_mirror_state_copy (&mirror->state, constructing_state);
  s = &mirror->state;

  /* internally a Wayland window without a surface (the UI has no X11);
   * meta_window_get_client_type () gives the core's */
  window->client_type = META_WINDOW_CLIENT_TYPE_WAYLAND;
  window->override_redirect = !!(s->flags & META_MIRROR_FLAG_OVERRIDE_REDIRECT);
  window->type = (MetaWindowType) s->window_type;
  window->config = meta_window_config_new ();
  meta_window_config_set_rect (window->config, s->frame_rect);
  window->buffer_rect = s->buffer_rect;
  window->size_hints.x = s->frame_rect.x;
  window->size_hints.y = s->frame_rect.y;
  window->size_hints.width = s->frame_rect.width;
  window->size_hints.height = s->frame_rect.height;
  window->depth = 24;
  window->mapped = FALSE;
  window->hidden = TRUE;
  window->decorated = !!(s->flags & META_MIRROR_FLAG_DECORATED);
  window->net_wm_user_time_set = TRUE;
  window->net_wm_user_time = s->user_time;
  /* placed by the core */
  window->placed = TRUE;

  G_OBJECT_CLASS (meta_window_mirror_parent_class)->constructed (object);

}

/* mutter 50: the window class's own vfuncs (no default in MetaWindow). The
 * mirror's geometry is the core's; it saves what the window has, as
 * MetaWindowWayland does without pending configurations, and works in stage
 * coordinates (it has no client to speak a protocol scale to). */
static void
mirror_save_rect (MetaWindow *window)
{
  MtkRectangle rect = meta_window_config_get_rect (window->config);

  if (!meta_window_config_is_floating (window->config))
    return;
  if (!meta_window_config_is_maximized_horizontally (window->config))
    {
      window->saved_rect.x = rect.x;
      window->saved_rect.width = rect.width;
    }
  if (!meta_window_config_is_maximized_vertically (window->config))
    {
      window->saved_rect.y = rect.y;
      window->saved_rect.height = rect.height;
    }
}

static void
mirror_same_point (MetaWindow          *window,
                   int                  x,
                   int                  y,
                   int                 *out_x,
                   int                 *out_y,
                   MtkRoundingStrategy  rounding_strategy)
{
  if (out_x)
    *out_x = x;
  if (out_y)
    *out_y = y;
}

static void
mirror_same_size (MetaWindow *window,
                  int         w,
                  int         h,
                  int        *out_w,
                  int        *out_h)
{
  if (out_w)
    *out_w = w;
  if (out_h)
    *out_h = h;
}

static void
mirror_adjust_fullscreen_monitor_rect (MetaWindow   *window,
                                       MtkRectangle *monitor_rect)
{
}

static void
meta_window_mirror_finalize (GObject *object)
{
  meta_window_mirror_state_clear (&META_WINDOW_MIRROR (object)->state);
  G_OBJECT_CLASS (meta_window_mirror_parent_class)->finalize (object);
}

static void
meta_window_mirror_class_init (MetaWindowMirrorClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  MetaWindowClass *window_class = META_WINDOW_CLASS (klass);

  object_class->constructed = meta_window_mirror_constructed;
  object_class->finalize = meta_window_mirror_finalize;

  window_class->manage = mirror_manage;
  window_class->unmanage = mirror_unmanage;
  window_class->ping = mirror_ping;
  window_class->delete = mirror_delete;
  window_class->kill = mirror_kill;
  window_class->focus = mirror_focus;
  window_class->move_resize_internal = mirror_move_resize_internal;
  window_class->update_struts = mirror_update_struts;
  window_class->get_default_skip_hints = mirror_get_default_skip_hints;
  window_class->get_client_pid = mirror_get_client_pid;
  window_class->update_main_monitor = mirror_update_main_monitor;
  window_class->main_monitor_changed = mirror_main_monitor_changed;
  window_class->force_restore_shortcuts = mirror_force_restore_shortcuts;
  window_class->shortcuts_inhibited = mirror_shortcuts_inhibited;
  window_class->is_focusable = mirror_is_focusable;
  window_class->is_stackable = mirror_is_stackable;
  window_class->can_ping = mirror_can_ping;
  window_class->are_updates_frozen = mirror_are_updates_frozen;
  window_class->is_focus_async = mirror_is_focus_async;
  window_class->calculate_layer = mirror_calculate_layer;
  window_class->get_wayland_surface = mirror_get_wayland_surface;
  window_class->set_transient_for = mirror_set_transient_for;
  window_class->save_rect = mirror_save_rect;
  window_class->stage_to_protocol = mirror_same_point;
  window_class->protocol_to_stage = mirror_same_point;
  window_class->stage_to_protocol_size = mirror_same_size;
  window_class->protocol_to_stage_size = mirror_same_size;
  window_class->adjust_fullscreen_monitor_rect = mirror_adjust_fullscreen_monitor_rect;
}

static void
meta_window_mirror_init (MetaWindowMirror *mirror)
{
}

/* ---- applying the core's state ---- */

#define CHANGED(field) (g_strcmp0 (old.field, s->field) != 0)
#define FLAG(st, f) (((st).flags & (f)) != 0)

static void
apply_state (MetaWindowMirror            *mirror,
             const MetaWindowMirrorState *old_state,
             gboolean                     initial)
{
  MetaWindow *window = META_WINDOW (mirror);
  const MetaWindowMirrorState *s = &mirror->state;
  MetaWindowMirrorState old = *old_state;
  MetaWorkspaceManager *workspace_manager = window->display->workspace_manager;
  uint32_t features = META_MIRROR_FLAG_DECORATED | META_MIRROR_FLAG_RESIZEABLE |
                      META_MIRROR_FLAG_CAN_MINIMIZE | META_MIRROR_FLAG_CAN_MAXIMIZE |
                      META_MIRROR_FLAG_CAN_CLOSE | META_MIRROR_FLAG_CAN_MOVE |
                      META_MIRROR_FLAG_CAN_FULLSCREEN | META_MIRROR_FLAG_SKIP_TASKBAR |
                      META_MIRROR_FLAG_SKIP_FROM_WINDOW_LIST |
                      META_MIRROR_FLAG_CLIENT_DECORATED;
  MetaMaximizeFlags max_old, max_new;
  MtkRectangle rect;

  meta_window_mirror_begin_apply ();

  if (CHANGED (title))
    meta_window_set_title (window, s->title);
  if (CHANGED (res_class) || CHANGED (res_name))
    meta_window_set_wm_class (window, s->res_class, s->res_name);
  if (CHANGED (gtk_application_id) || CHANGED (gtk_unique_bus_name) ||
      CHANGED (gtk_app_menu_object_path) || CHANGED (gtk_menubar_object_path) ||
      CHANGED (gtk_application_object_path) || CHANGED (gtk_window_object_path))
    meta_window_set_gtk_dbus_properties (window,
                                         s->gtk_application_id,
                                         s->gtk_unique_bus_name,
                                         s->gtk_app_menu_object_path,
                                         s->gtk_menubar_object_path,
                                         s->gtk_application_object_path,
                                         s->gtk_window_object_path);
  if (CHANGED (sandboxed_app_id))
    {
      g_free (window->sandboxed_app_id);
      window->sandboxed_app_id = g_strdup (s->sandboxed_app_id);
    }
  if (CHANGED (startup_id))
    {
      g_free (window->startup_id);
      window->startup_id = g_strdup (s->startup_id);
    }
  if (old.pid != s->pid)
    window->client_pid = s->pid;
  if (old.window_type != s->window_type)
    meta_window_set_type (window, (MetaWindowType) s->window_type);
  if (old.transient_for != s->transient_for)
    meta_window_set_transient_for (window,
                                   s->transient_for ?
                                   meta_display_get_window_from_id (window->display,
                                                                    s->transient_for) :
                                   NULL);
  if (old.user_time != s->user_time)
    meta_window_set_user_time (window, s->user_time);
  if ((old.flags ^ s->flags) & features)
    meta_window_recalc_features (window);
  if (old.layer != s->layer)
    meta_window_update_layer (window);

  if (FLAG (old, META_MIRROR_FLAG_URGENT) != FLAG (*s, META_MIRROR_FLAG_URGENT))
    meta_window_set_urgent (window, FLAG (*s, META_MIRROR_FLAG_URGENT));
  if (FLAG (old, META_MIRROR_FLAG_DEMANDS_ATTENTION) !=
      FLAG (*s, META_MIRROR_FLAG_DEMANDS_ATTENTION))
    {
      if (FLAG (*s, META_MIRROR_FLAG_DEMANDS_ATTENTION))
        meta_window_set_demands_attention (window);
      else
        meta_window_unset_demands_attention (window);
    }

  if (FLAG (*s, META_MIRROR_FLAG_ON_ALL_WORKSPACES) != window->on_all_workspaces_requested)
    {
      if (FLAG (*s, META_MIRROR_FLAG_ON_ALL_WORKSPACES))
        meta_window_stick (window);
      else
        meta_window_unstick (window);
    }
  if (!window->on_all_workspaces && s->workspace >= 0 &&
      (!window->workspace || meta_workspace_index (window->workspace) != s->workspace) &&
      s->workspace < meta_workspace_manager_get_n_workspaces (workspace_manager))
    meta_window_change_workspace_by_index (window, s->workspace, FALSE);
  if (FLAG (*s, META_MIRROR_FLAG_ABOVE) != window->wm_state_above)
    {
      if (FLAG (*s, META_MIRROR_FLAG_ABOVE))
        meta_window_make_above (window);
      else
        meta_window_unmake_above (window);
    }

  if (FLAG (*s, META_MIRROR_FLAG_MINIMIZED) != window->minimized)
    {
      if (FLAG (*s, META_MIRROR_FLAG_MINIMIZED))
        meta_window_minimize (window);
      else
        meta_window_unminimize (window);
    }
  if (FLAG (*s, META_MIRROR_FLAG_FULLSCREEN) != meta_window_is_fullscreen (window))
    {
      if (FLAG (*s, META_MIRROR_FLAG_FULLSCREEN))
        meta_window_make_fullscreen (window);
      else
        meta_window_unmake_fullscreen (window);
    }
  max_old = meta_window_get_maximize_flags (window);
  max_new = (FLAG (*s, META_MIRROR_FLAG_MAXIMIZED_H) ? META_MAXIMIZE_HORIZONTAL : 0) |
            (FLAG (*s, META_MIRROR_FLAG_MAXIMIZED_V) ? META_MAXIMIZE_VERTICAL : 0);
  if (max_old & ~max_new)
    meta_window_set_unmaximize_flags (window, max_old & ~max_new);
  if (max_new & ~max_old)
    meta_window_set_maximize_flags (window, max_new & ~max_old);

  if (initial || FLAG (old, META_MIRROR_FLAG_MAPPED) != FLAG (*s, META_MIRROR_FLAG_MAPPED))
    meta_window_queue (window, META_QUEUE_CALC_SHOWING);

  rect = meta_window_config_get_rect (window->config);
  if (!mtk_rectangle_equal (&rect, &s->frame_rect) ||
      !mtk_rectangle_equal (&window->buffer_rect, &s->buffer_rect) ||
      old.monitor != s->monitor)
    meta_window_move_resize_internal (window,
                                      META_MOVE_RESIZE_MOVE_ACTION |
                                      META_MOVE_RESIZE_RESIZE_ACTION |
                                      META_MOVE_RESIZE_FORCE_UPDATE_MONITOR,
                                      META_PLACE_FLAG_NONE,
                                      s->frame_rect,
                                      NULL);

  meta_window_mirror_end_apply ();
}

MetaWindow *
meta_window_mirror_new (MetaDisplay                 *display,
                        uint32_t                     core_id,
                        gpointer                     proxy,
                        const MetaWindowMirrorState *state)
{
  MetaWindowMirrorState none = { 0 };
  MetaWindow *window;

  none.monitor = -1;
  none.workspace = -1;
  meta_window_mirror_begin_apply ();
  constructing_state = state;
  constructing_core_id = core_id;
  constructing_proxy = proxy;
  window = g_initable_new (META_TYPE_WINDOW_MIRROR, NULL, NULL,
                           "display", display,
                           "effect", META_COMP_EFFECT_CREATE,
                           NULL);
  constructing_state = NULL;
  constructing_proxy = NULL;
  /* the state as changes against a window without any (strings and flags
   * through mutter's setters: meta_window_constructed resets the fields) */
  none.window_type = state->window_type;
  none.pid = state->pid;
  none.layer = state->layer;
  none.user_time = state->user_time;
  none.flags = state->flags & (META_MIRROR_FLAG_OVERRIDE_REDIRECT);
  apply_state (META_WINDOW_MIRROR (window), &none, TRUE);
  meta_window_mirror_end_apply ();
  /* mutter 50: the window's kind announces it (as the shell surface and the
   * X11 window do), with its whole state: the shell's window tracker finds
   * the window's application by its class then */
  meta_display_notify_window_created (display, window);
  return window;
}

void
meta_window_mirror_apply (MetaWindow                  *window,
                          const MetaWindowMirrorState *state)
{
  MetaWindowMirror *mirror = META_WINDOW_MIRROR (window);
  MetaWindowMirrorState old = { 0 };

  meta_window_mirror_state_copy (&old, &mirror->state);
  meta_window_mirror_state_copy (&mirror->state, state);
  apply_state (mirror, &old, FALSE);
  meta_window_mirror_state_clear (&old);
}

void
meta_window_mirror_drop_proxy (MetaWindow *window)
{
  META_WINDOW_MIRROR (window)->proxy = NULL;
}

uint32_t
meta_window_mirror_get_core_id (MetaWindow *window)
{
  if (META_IS_WINDOW_MIRROR (window))
    return META_WINDOW_MIRROR (window)->core_id;
  /* being constructed: meta_window_constructed asks before the subclass
   * has seen its state */
  return constructing_core_id;
}

const MetaWindowMirrorState *
meta_window_mirror_get_state (MetaWindow *window)
{
  return &META_WINDOW_MIRROR (window)->state;
}

void
meta_window_mirror_override_features (MetaWindow *window)
{
  const MetaWindowMirrorState *s = &META_WINDOW_MIRROR (window)->state;

  window->decorated = FLAG (*s, META_MIRROR_FLAG_DECORATED);
  window->has_resize_func = FLAG (*s, META_MIRROR_FLAG_RESIZEABLE);
  window->has_minimize_func = FLAG (*s, META_MIRROR_FLAG_CAN_MINIMIZE);
  window->has_maximize_func = FLAG (*s, META_MIRROR_FLAG_CAN_MAXIMIZE);
  window->has_close_func = FLAG (*s, META_MIRROR_FLAG_CAN_CLOSE);
  window->has_move_func = FLAG (*s, META_MIRROR_FLAG_CAN_MOVE);
  window->has_fullscreen_func = FLAG (*s, META_MIRROR_FLAG_CAN_FULLSCREEN);
  window->skip_taskbar = FLAG (*s, META_MIRROR_FLAG_SKIP_TASKBAR);
  window->skip_from_window_list = FLAG (*s, META_MIRROR_FLAG_SKIP_FROM_WINDOW_LIST);
}

gboolean
meta_window_mirror_is_mapped (MetaWindow *window)
{
  return FLAG (META_WINDOW_MIRROR (window)->state, META_MIRROR_FLAG_MAPPED);
}
