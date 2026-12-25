/*
 * mutter-rt: the core's side of the UI process (docs/rt-compositor.md,
 * phase 2).
 *
 * The state mirror is diff based: a snapshot of every window (WinState)
 * and of the display (workspaces, stack, focus, monitors) is compared with
 * what the UI was last sent, and only the differences go out, closed by
 * done. Signals of the core only schedule a flush (once per main loop
 * iteration); a slow timer flushes too, so a change without a signal is
 * late, never lost. Writing never blocks: a UI that does not read fills
 * its socket and libwayland disconnects it; the supervisor then kills the
 * process and starts a new one, which gets the whole state.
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

#include "wayland/meta-wayland-rt-ui.h"
#include "wayland/meta-wayland-rt-ui-client.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <glib/gstdio.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "backends/meta-backend-private.h"
#include "backends/meta-logical-monitor-private.h"
#include "backends/meta-monitor-manager-private.h"
#include "backends/meta-monitor-private.h"
#include "core/display-private.h"
#include "core/meta-workspace-manager-private.h"
#include "core/stack.h"
#include "core/window-private.h"
#ifdef HAVE_XWAYLAND
#include "x11/window-x11-private.h"
#endif
#include "core/workspace-private.h"
#include "compositor/meta-window-actor-private.h"
#include "core/keybindings-private.h"
#include "meta/meta-wayland-client.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-client-private.h"
#include "wayland/meta-wayland-dma-buf.h"
#include "wayland/meta-wayland-input.h"
#include "wayland/meta-wayland-rt-layer.h"
#include "wayland/meta-wayland-seat.h"
#include "wayland/meta-wayland-single-pixel-buffer.h"
#include "wayland/meta-wayland-surface-private.h"
#include "wayland/meta-wayland-filter-manager.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-versions.h"

#include "mutter-rt-ui-server-protocol.h"

/* the full diff without any signal, and the UI's ping, ms */
#define SAFETY_FLUSH_MS 1000
/* a UI that has not answered a ping for this long is killed and restarted
 * (MUTTER_RT_UI_TIMEOUT_MS, 0: never) */
#define UI_TIMEOUT_MS 10000
/* until its first answer: a UI starting up runs its JS on the main loop
 * for seconds, more on a loaded machine; killed for that, the next one
 * would start just as slowly */
#define UI_STARTUP_TIMEOUT_MS 60000
/* a modal state the core set itself (keybinding, overlay_key,
 * window_menu) ends after this long without the UI's set_modal */
#define IMPLICIT_MODAL_MS 1000
/* restart delays of the UI process, ms: doubled up to the maximum, reset
 * after a UI ran this long */
#define RESTART_MIN_MS 250
#define RESTART_MAX_MS 8000
/* a UI killed (hung, or its connection gone) is restarted once it has
 * exited: until then it holds its display's socket and the next one could
 * not start. Restarted anyway after this long (a process stuck in the
 * kernel). */
#define KILL_WAIT_MS 5000
#define RESTART_RESET_MS 30000

typedef struct
{
  char *title;
  char *res_class;
  char *res_name;
  char *sandboxed_app_id;
  char *gtk_application_id;
  char *startup_id;
  char *gtk[5];
  uint32_t window_type;
  uint32_t client_type;
  int32_t pid;
  uint32_t layer;
  MtkRectangle frame;
  MtkRectangle buffer;
  int32_t workspace;
  int32_t monitor;
  uint32_t flags;
  uint32_t transient_for;
  uint32_t user_time;
} WinState;

typedef struct _RtUi RtUi;
typedef struct _RtMirror RtMirror;

typedef struct
{
  RtMirror *mirror;
  MetaWindow *window;            /* NULL once removed (inert) */
  struct wl_resource *resource;
  WinState sent;
  gboolean dirty;
} RtWin;

struct _RtMirror
{
  RtUi *ui;
  struct wl_resource *resource;
  GHashTable *windows;           /* MetaWindow -> RtWin */
  GList *removed;                /* RtWin, inert, until the client destroys */
  gboolean initial_sent;
  /* the display as last sent */
  GArray *stack;                 /* uint32_t ids */
  uint32_t focus;
  uint32_t n_workspaces;
  uint32_t active_workspace;
  gboolean monitors_dirty;
  uint32_t serial;
  /* the watchdog: last ping sent, last pong, when the oldest unanswered
   * ping was sent */
  uint32_t ping_serial;
  uint32_t pong_serial;
  gint64 unanswered_since_us;
  gboolean answered;
};

struct _RtUi
{
  MetaWaylandCompositor *compositor;
  MetaContext *context;
  MetaDisplay *display;
  GList *mirrors;
  guint flush_id;
  guint safety_id;
  gulong display_handlers[5];
  gulong workspace_handlers[4];
  gulong monitors_handler;
  /* the struts the UI set, applied to every workspace (new ones too) */
  GArray *struts;                /* MetaStrut */

  /* the UI process */
  char **command;
  MetaWaylandClient *client;
  GSubprocess *process;
  GCancellable *wait_cancellable;
  gulong client_destroyed_id;
  guint restart_id;
  guint kill_wait_id;
  int restart_delay_ms;
  int timeout_ms;
  gint64 started_us;
  gboolean shutting_down;

  /* phase 2c-2e: the UI's mutter_rt_ui_v1 the events go to (the last
   * one that asked for layers, input or content) */
  struct wl_resource *ui_resource;
  GList *layers;                 /* RtLayer */
  MetaWaylandEventHandler *modal_handler;
  guint implicit_modal_id;
  GHashTable *keybindings;       /* name -> GUINT (keybinding_mode) */
  gulong overlay_key_id;
  GHashTable *content;           /* window id -> RtContent */
  guint content_flush_id;

  /* the pointer's last position; its focus changed since the last motion */
  graphene_point_t pointer_pos;
  gboolean pointer_entered;
};

static void schedule_flush (RtUi *ui);
static void start_ui (RtUi *ui);
static void ui_phase2_drop (RtUi *ui);
static void overlay_key_cb (MetaDisplay *display,
                            RtUi        *ui);

/* mutter 50 dropped meta_window_is_client_decorated (): the same test, the
 * mirror's CLIENT_DECORATED flag */
static gboolean
window_client_decorated (MetaWindow *window)
{
#ifdef HAVE_XWAYLAND
  if (window->client_type == META_WINDOW_CLIENT_TYPE_X11)
    return !meta_window_x11_is_ssd (window);
#endif
  return window->client_type == META_WINDOW_CLIENT_TYPE_WAYLAND;
}

static uint32_t
window_id (MetaWindow *window)
{
  return window ? (uint32_t) window->id : 0;
}

static gboolean
window_mirrored (MetaWindow *window)
{
  return !window->unmanaging && !window->withdrawn;
}

/* ---- snapshots ---- */

static void
win_state_clear (WinState *s)
{
  int i;

  g_free (s->title);
  g_free (s->res_class);
  g_free (s->res_name);
  g_free (s->sandboxed_app_id);
  g_free (s->gtk_application_id);
  g_free (s->startup_id);
  for (i = 0; i < 5; i++)
    g_free (s->gtk[i]);
  memset (s, 0, sizeof *s);
}

static uint32_t
window_flags (MetaWindow *window)
{
  uint32_t f = 0;

  if (window->minimized)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_MINIMIZED;
  if (meta_window_get_maximize_flags (window) & META_MAXIMIZE_HORIZONTAL)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_MAXIMIZED_HORIZONTALLY;
  if (meta_window_get_maximize_flags (window) & META_MAXIMIZE_VERTICAL)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_MAXIMIZED_VERTICALLY;
  if (meta_window_is_fullscreen (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_FULLSCREEN;
  if (window->wm_state_above)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_ABOVE;
  if (window->on_all_workspaces)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_ON_ALL_WORKSPACES;
  if (meta_window_is_skip_taskbar (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_SKIP_TASKBAR;
  if (window->urgent)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_URGENT;
  if (window->wm_state_demands_attention)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_DEMANDS_ATTENTION;
  if (window->decorated)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_DECORATED;
  if (meta_window_allows_resize (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_RESIZEABLE;
  if (meta_window_can_minimize (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_CAN_MINIMIZE;
  if (meta_window_can_maximize (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_CAN_MAXIMIZE;
  if (meta_window_can_close (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_CAN_CLOSE;
  if (meta_window_allows_move (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_CAN_MOVE;
  if (window->skip_from_window_list)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_SKIP_FROM_WINDOW_LIST;
  if (window->override_redirect)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_OVERRIDE_REDIRECT;
  if (window_client_decorated (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_CLIENT_DECORATED;
  if (meta_window_is_focusable (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_FOCUSABLE;
  if (window->mapped)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_MAPPED;
  if (meta_window_appears_focused (window))
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_APPEARS_FOCUSED;
  if (window->has_fullscreen_func)
    f |= MUTTER_RT_MIRROR_WINDOW_V1_FLAGS_CAN_FULLSCREEN;

  return f;
}

static void
win_state_take (WinState   *s,
                MetaWindow *window)
{
  MetaWindow *parent = meta_window_get_transient_for (window);

  s->title = g_strdup (window->title);
  s->res_class = g_strdup (window->res_class);
  s->res_name = g_strdup (window->res_name);
  s->sandboxed_app_id = g_strdup (meta_window_get_sandboxed_app_id (window));
  s->gtk_application_id = g_strdup (window->gtk_application_id);
  s->startup_id = g_strdup (window->startup_id);
  s->gtk[0] = g_strdup (window->gtk_unique_bus_name);
  s->gtk[1] = g_strdup (window->gtk_application_object_path);
  s->gtk[2] = g_strdup (window->gtk_window_object_path);
  s->gtk[3] = g_strdup (window->gtk_app_menu_object_path);
  s->gtk[4] = g_strdup (window->gtk_menubar_object_path);
  s->window_type = window->type;
  s->client_type = window->client_type;
  s->pid = meta_window_get_pid (window);
  s->layer = window->layer;
  meta_window_get_frame_rect (window, &s->frame);
  meta_window_get_buffer_rect (window, &s->buffer);
  s->workspace = window->workspace ? meta_workspace_index (window->workspace) : -1;
  s->monitor = window->monitor ? window->monitor->number : -1;
  s->flags = window_flags (window);
  s->transient_for = window_id (parent);
  s->user_time = window->net_wm_user_time;
}

static gboolean
str_differs (const char *a,
             const char *b)
{
  return g_strcmp0 (a, b) != 0;
}

static gboolean
rect_differs (const MtkRectangle *a,
              const MtkRectangle *b)
{
  return !mtk_rectangle_equal (a, b);
}

/* Sends what differs between old and new (everything with all); new
 * replaces old. TRUE if anything was sent. */
static gboolean
send_win_diff (struct wl_resource *r,
               WinState           *old,
               WinState           *new,
               gboolean            all)
{
  int i;
  gboolean gtk = all;
  gboolean sent = FALSE;

#define SEND(cond, call) do { if (all || (cond)) { call; sent = TRUE; } } while (0)

  SEND (str_differs (old->title, new->title),
        mutter_rt_mirror_window_v1_send_title (r, new->title));
  SEND (str_differs (old->res_class, new->res_class) ||
        str_differs (old->res_name, new->res_name),
        mutter_rt_mirror_window_v1_send_wm_class (r, new->res_class, new->res_name));
  SEND (str_differs (old->sandboxed_app_id, new->sandboxed_app_id) ||
        str_differs (old->gtk_application_id, new->gtk_application_id) ||
        str_differs (old->startup_id, new->startup_id),
        mutter_rt_mirror_window_v1_send_app_ids (r, new->sandboxed_app_id,
                                                 new->gtk_application_id,
                                                 new->startup_id));
  for (i = 0; i < 5 && !gtk; i++)
    gtk = str_differs (old->gtk[i], new->gtk[i]);
  SEND (gtk,
        mutter_rt_mirror_window_v1_send_gtk (r, new->gtk[0], new->gtk[1],
                                             new->gtk[2], new->gtk[3],
                                             new->gtk[4]));
  SEND (old->window_type != new->window_type ||
        old->client_type != new->client_type || old->pid != new->pid ||
        old->layer != new->layer,
        mutter_rt_mirror_window_v1_send_kind (r, new->window_type,
                                              new->client_type, new->pid,
                                              new->layer));
  SEND (rect_differs (&old->frame, &new->frame),
        mutter_rt_mirror_window_v1_send_frame_rect (r, new->frame.x, new->frame.y,
                                                    new->frame.width,
                                                    new->frame.height));
  SEND (rect_differs (&old->buffer, &new->buffer),
        mutter_rt_mirror_window_v1_send_buffer_rect (r, new->buffer.x,
                                                     new->buffer.y,
                                                     new->buffer.width,
                                                     new->buffer.height));
  SEND (old->workspace != new->workspace || old->monitor != new->monitor,
        mutter_rt_mirror_window_v1_send_place (r, new->workspace, new->monitor));
  SEND (old->flags != new->flags,
        mutter_rt_mirror_window_v1_send_flags (r, new->flags));
  SEND (old->transient_for != new->transient_for,
        mutter_rt_mirror_window_v1_send_transient_for (r, new->transient_for));
  SEND (old->user_time != new->user_time,
        mutter_rt_mirror_window_v1_send_user_time (r, new->user_time));
#undef SEND

  win_state_clear (old);
  *old = *new;
  return sent;
}

/* ---- window requests ---- */

static MetaWindow *
req_window (struct wl_resource *resource)
{
  RtWin *win = wl_resource_get_user_data (resource);

  return win ? win->window : NULL;
}

static void
win_destroy (struct wl_client   *client,
             struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
win_activate (struct wl_client   *client,
              struct wl_resource *resource,
              uint32_t            timestamp)
{
  MetaWindow *w = req_window (resource);

  if (w)
    meta_window_activate (w, timestamp);
}

static void
win_focus (struct wl_client   *client,
           struct wl_resource *resource,
           uint32_t            timestamp)
{
  MetaWindow *w = req_window (resource);

  if (w)
    meta_window_focus (w, timestamp);
}

static void
win_change_workspace (struct wl_client   *client,
                      struct wl_resource *resource,
                      uint32_t            index)
{
  MetaWindow *w = req_window (resource);

  if (w && index < (uint32_t) meta_workspace_manager_get_n_workspaces (w->display->workspace_manager))
    meta_window_change_workspace_by_index (w, (int) index, FALSE);
}

static void
win_set_minimized (struct wl_client   *client,
                   struct wl_resource *resource,
                   uint32_t            minimized)
{
  MetaWindow *w = req_window (resource);

  if (!w)
    return;
  if (minimized)
    meta_window_minimize (w);
  else
    meta_window_unminimize (w);
}

static MetaMaximizeFlags
maximize_flags (uint32_t directions)
{
  MetaMaximizeFlags flags = 0;

  if (directions & MUTTER_RT_MIRROR_WINDOW_V1_MAXIMIZE_HORIZONTAL)
    flags |= META_MAXIMIZE_HORIZONTAL;
  if (directions & MUTTER_RT_MIRROR_WINDOW_V1_MAXIMIZE_VERTICAL)
    flags |= META_MAXIMIZE_VERTICAL;
  return flags;
}

static void
win_maximize (struct wl_client   *client,
              struct wl_resource *resource,
              uint32_t            directions)
{
  MetaWindow *w = req_window (resource);

  if (w && maximize_flags (directions))
    meta_window_set_maximize_flags (w, maximize_flags (directions));
}

static void
win_unmaximize (struct wl_client   *client,
                struct wl_resource *resource,
                uint32_t            directions)
{
  MetaWindow *w = req_window (resource);

  if (w && maximize_flags (directions))
    meta_window_set_unmaximize_flags (w, maximize_flags (directions));
}

static void
win_set_fullscreen (struct wl_client   *client,
                    struct wl_resource *resource,
                    uint32_t            fullscreen)
{
  MetaWindow *w = req_window (resource);

  if (!w)
    return;
  if (fullscreen)
    meta_window_make_fullscreen (w);
  else
    meta_window_unmake_fullscreen (w);
}

static void
win_set_above (struct wl_client   *client,
               struct wl_resource *resource,
               uint32_t            above)
{
  MetaWindow *w = req_window (resource);

  if (!w)
    return;
  if (above)
    meta_window_make_above (w);
  else
    meta_window_unmake_above (w);
}

static void
win_set_on_all_workspaces (struct wl_client   *client,
                           struct wl_resource *resource,
                           uint32_t            on_all)
{
  MetaWindow *w = req_window (resource);

  if (!w)
    return;
  if (on_all)
    meta_window_stick (w);
  else
    meta_window_unstick (w);
}

static void
win_close (struct wl_client   *client,
           struct wl_resource *resource,
           uint32_t            timestamp)
{
  MetaWindow *w = req_window (resource);

  if (w)
    meta_window_delete (w, timestamp);
}

static void
win_kill (struct wl_client   *client,
          struct wl_resource *resource)
{
  MetaWindow *w = req_window (resource);

  if (w)
    meta_window_kill (w);
}

static void
win_move_frame (struct wl_client   *client,
                struct wl_resource *resource,
                int32_t             x,
                int32_t             y)
{
  MetaWindow *w = req_window (resource);

  if (w)
    meta_window_move_frame (w, TRUE, x, y);
}

static void
win_move_resize_frame (struct wl_client   *client,
                       struct wl_resource *resource,
                       int32_t             x,
                       int32_t             y,
                       int32_t             width,
                       int32_t             height)
{
  MetaWindow *w = req_window (resource);

  if (w && width > 0 && height > 0)
    meta_window_move_resize_frame (w, TRUE, x, y, width, height);
}

static void
win_raise (struct wl_client   *client,
           struct wl_resource *resource)
{
  MetaWindow *w = req_window (resource);

  if (w)
    meta_window_raise (w);
}

static void
win_lower (struct wl_client   *client,
           struct wl_resource *resource)
{
  MetaWindow *w = req_window (resource);

  if (w)
    meta_window_lower (w);
}

static void
win_move_to_monitor (struct wl_client   *client,
                     struct wl_resource *resource,
                     int32_t             monitor)
{
  MetaWindow *w = req_window (resource);
  MetaBackend *backend;
  MetaMonitorManager *monitor_manager;

  if (!w || monitor < 0)
    return;
  backend = meta_context_get_backend (meta_display_get_context (w->display));
  monitor_manager = meta_backend_get_monitor_manager (backend);
  if (monitor < meta_monitor_manager_get_num_logical_monitors (monitor_manager))
    meta_window_move_to_monitor (w, monitor);
}

static const struct mutter_rt_mirror_window_v1_interface win_interface = {
  win_destroy,
  win_activate,
  win_focus,
  win_change_workspace,
  win_set_minimized,
  win_maximize,
  win_unmaximize,
  win_set_fullscreen,
  win_set_above,
  win_set_on_all_workspaces,
  win_close,
  win_kill,
  win_move_frame,
  win_move_resize_frame,
  win_raise,
  win_lower,
  win_move_to_monitor,
};

static void
rt_win_free (RtWin *win)
{
  win_state_clear (&win->sent);
  g_free (win);
}

static void
win_resource_destroyed (struct wl_resource *resource)
{
  RtWin *win = wl_resource_get_user_data (resource);

  if (!win)
    return;
  win->resource = NULL;
  if (win->window)
    {
      /* the UI gave up a live window: it is not mirrored to this client
       * any more (only a broken client does this) */
      g_hash_table_remove (win->mirror->windows, win->window);
    }
  else
    {
      win->mirror->removed = g_list_remove (win->mirror->removed, win);
      rt_win_free (win);
    }
}

/* ---- the mirror ---- */

static RtWin *
mirror_add_window (RtMirror   *mirror,
                   MetaWindow *window)
{
  struct wl_client *client = wl_resource_get_client (mirror->resource);
  RtWin *win;
  WinState now = { 0 };

  win = g_new0 (RtWin, 1);
  win->mirror = mirror;
  win->window = window;
  win->resource = wl_resource_create (client,
                                      &mutter_rt_mirror_window_v1_interface,
                                      wl_resource_get_version (mirror->resource),
                                      0);
  if (!win->resource)
    {
      g_free (win);
      wl_client_post_no_memory (client);
      return NULL;
    }
  wl_resource_set_implementation (win->resource, &win_interface, win,
                                  win_resource_destroyed);
  g_hash_table_insert (mirror->windows, window, win);

  mutter_rt_mirror_v1_send_window (mirror->resource, win->resource,
                                   window_id (window));
  win_state_take (&now, window);
  send_win_diff (win->resource, &win->sent, &now, TRUE);
  return win;
}

/* The window leaves the mirror: removed is sent now (the MetaWindow may be
 * gone by the next flush), the object stays inert until the UI destroys it. */
static gboolean
mirror_drop_window (RtMirror   *mirror,
                    MetaWindow *window)
{
  RtWin *win = g_hash_table_lookup (mirror->windows, window);

  if (!win)
    return FALSE;
  g_hash_table_steal (mirror->windows, window);
  win->window = NULL;
  if (win->resource)
    {
      mutter_rt_mirror_window_v1_send_removed (win->resource);
      mirror->removed = g_list_prepend (mirror->removed, win);
    }
  else
    {
      rt_win_free (win);
    }
  return TRUE;
}

static void
mirror_send_monitors (RtMirror *mirror)
{
  MetaBackend *backend = meta_context_get_backend (mirror->ui->context);
  MetaMonitorManager *monitor_manager = meta_backend_get_monitor_manager (backend);
  GList *l;

  mutter_rt_mirror_v1_send_monitors_reset (mirror->resource);
  for (l = meta_monitor_manager_get_logical_monitors (monitor_manager); l; l = l->next)
    {
      MetaLogicalMonitor *lm = l->data;
      MtkRectangle rect = meta_logical_monitor_get_layout (lm);
      GList *monitors = meta_logical_monitor_get_monitors (lm);
      MetaMonitor *monitor = monitors ? monitors->data : NULL;
      MetaMonitorMode *mode = monitor ? meta_monitor_get_current_mode (monitor) : NULL;
      uint32_t refresh = mode ? (uint32_t) (meta_monitor_mode_get_refresh_rate (mode) * 1000.f + .5f) : 0;

      mutter_rt_mirror_v1_send_monitor (mirror->resource, rect.x, rect.y,
                                        rect.width, rect.height,
                                        wl_fixed_from_double (meta_logical_monitor_get_scale (lm)),
                                        refresh,
                                        meta_logical_monitor_is_primary (lm) ? 1 : 0,
                                        monitor ? meta_monitor_get_connector (monitor) : "");
    }
}

static void
mirror_flush (RtMirror *mirror)
{
  RtUi *ui = mirror->ui;
  MetaDisplay *display = ui->display;
  MetaWorkspaceManager *wm = display->workspace_manager;
  g_autoptr (GList) windows = NULL;
  g_autoptr (GList) stacked = NULL;
  g_autoptr (GArray) stack = NULL;
  GHashTableIter iter;
  gpointer key, value;
  GList *l;
  GList *k;
  gboolean changed = !mirror->initial_sent;
  uint32_t n_workspaces, active, focus;

  if (mirror->monitors_dirty || !mirror->initial_sent)
    {
      mirror_send_monitors (mirror);
      mirror->monitors_dirty = FALSE;
      changed = TRUE;
    }

  n_workspaces = (uint32_t) meta_workspace_manager_get_n_workspaces (wm);
  active = (uint32_t) meta_workspace_manager_get_active_workspace_index (wm);
  if (!mirror->initial_sent || n_workspaces != mirror->n_workspaces ||
      active != mirror->active_workspace)
    {
      mutter_rt_mirror_v1_send_workspaces (mirror->resource, n_workspaces, active);
      mirror->n_workspaces = n_workspaces;
      mirror->active_workspace = active;
      changed = TRUE;
    }

  /* windows gone (withdrawn; unmanaged ones left at unmanaging) */
  {
    g_autoptr (GPtrArray) gone = g_ptr_array_new ();
    unsigned i;

    g_hash_table_iter_init (&iter, mirror->windows);
    while (g_hash_table_iter_next (&iter, &key, &value))
      if (!window_mirrored (key))
        g_ptr_array_add (gone, key);
    for (i = 0; i < gone->len; i++)
      changed |= mirror_drop_window (mirror, gone->pdata[i]);
  }

  /* windows new and changed */
  windows = meta_display_list_all_windows (display);
  for (l = windows; l; l = l->next)
    {
      MetaWindow *window = l->data;
      RtWin *win;
      WinState now = { 0 };

      if (!window_mirrored (window))
        continue;
      win = g_hash_table_lookup (mirror->windows, window);
      if (!win)
        {
          if (mirror_add_window (mirror, window))
            changed = TRUE;
          continue;
        }
      if (!win->resource)
        continue;
      win_state_take (&now, window);
      if (send_win_diff (win->resource, &win->sent, &now, FALSE))
        changed = TRUE;
    }

  /* stack, bottom to top, mirrored windows only */
  stack = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  stacked = meta_stack_list_windows (display->stack, NULL);
  for (k = stacked; k; k = k->next)
    {
      MetaWindow *window = k->data;
      uint32_t id;

      if (!g_hash_table_contains (mirror->windows, window))
        continue;
      id = window_id (window);
      g_array_append_val (stack, id);
    }
  if (!mirror->initial_sent || stack->len != mirror->stack->len ||
      memcmp (stack->data, mirror->stack->data, stack->len * sizeof (uint32_t)) != 0)
    {
      struct wl_array a;

      wl_array_init (&a);
      if (stack->len)
        {
          void *p = wl_array_add (&a, stack->len * sizeof (uint32_t));

          memcpy (p, stack->data, stack->len * sizeof (uint32_t));
        }
      mutter_rt_mirror_v1_send_stack (mirror->resource, &a);
      wl_array_release (&a);
      g_array_set_size (mirror->stack, 0);
      g_array_append_vals (mirror->stack, stack->data, stack->len);
      changed = TRUE;
    }

  focus = display->focus_window &&
          g_hash_table_contains (mirror->windows, display->focus_window) ?
          window_id (display->focus_window) : 0;
  if (!mirror->initial_sent || focus != mirror->focus)
    {
      mutter_rt_mirror_v1_send_focus (mirror->resource, focus);
      mirror->focus = focus;
      changed = TRUE;
    }

  if (changed)
    mutter_rt_mirror_v1_send_done (mirror->resource, ++mirror->serial);
  mirror->initial_sent = TRUE;
}

static gboolean
flush_cb (gpointer user_data)
{
  RtUi *ui = user_data;
  GList *l;

  ui->flush_id = 0;
  for (l = ui->mirrors; l; l = l->next)
    mirror_flush (l->data);
  return G_SOURCE_REMOVE;
}

static void
schedule_flush (RtUi *ui)
{
  if (ui->flush_id || !ui->mirrors)
    return;
  ui->flush_id = g_idle_add_full (G_PRIORITY_DEFAULT, flush_cb, ui, NULL);
  g_source_set_name_by_id (ui->flush_id, "[mutter-rt] mirror flush");
}

static void drop_ui (RtUi *ui);
static void schedule_restart (RtUi *ui);
static void kill_ui (RtUi *ui);

static gboolean
safety_cb (gpointer user_data)
{
  RtUi *ui = user_data;
  gint64 now = g_get_monotonic_time ();
  GList *l;

  for (l = ui->mirrors; l; l = l->next)
    {
      RtMirror *mirror = l->data;
      struct wl_client *client = wl_resource_get_client (mirror->resource);
      int limit_ms = mirror->answered ? ui->timeout_ms
                                      : MAX (ui->timeout_ms, UI_STARTUP_TIMEOUT_MS);

      if (ui->timeout_ms > 0 && mirror->pong_serial != mirror->ping_serial &&
          now - mirror->unanswered_since_us > (gint64) limit_ms * 1000)
        {
          g_message ("mutter-rt: the UI has not answered for %d ms%s", limit_ms,
                     mirror->answered ? "" : " (starting up)");
          if (ui->client && meta_wayland_client_matches (ui->client, client))
            kill_ui (ui);
          else
            {
              wl_client_destroy (client);
            }
          return G_SOURCE_CONTINUE;  /* the list changed */
        }
      if (mirror->pong_serial == mirror->ping_serial)
        mirror->unanswered_since_us = now;
      mutter_rt_mirror_v1_send_ping (mirror->resource, ++mirror->ping_serial);
    }
  schedule_flush (ui);
  return G_SOURCE_CONTINUE;
}

/* ---- signals of the core: they only schedule a flush ---- */

static void
any_change (gpointer user_data)
{
  schedule_flush (user_data);
}

static void
window_signal_cb (MetaWindow *window,
                  gpointer    user_data)
{
  schedule_flush (user_data);
}

/* mutter 50: a window's monitor change is the display's signal */
static void
window_entered_monitor_cb (MetaDisplay *display,
                           int          monitor,
                           MetaWindow  *window,
                           gpointer     user_data)
{
  schedule_flush (user_data);
}

static void
window_notify_cb (GObject    *object,
                  GParamSpec *pspec,
                  gpointer    user_data)
{
  schedule_flush (user_data);
}

static void
window_unmanaging_cb (MetaWindow *window,
                      gpointer    user_data)
{
  RtUi *ui = user_data;
  GList *l;

  for (l = ui->mirrors; l; l = l->next)
    mirror_drop_window (l->data, window);
  schedule_flush (ui);
}

static void
watch_window (RtUi       *ui,
              MetaWindow *window)
{
  /* the signals without arguments; the others have their own callbacks */
  static const char * const signals[] = {
    "position-changed", "size-changed", "workspace-changed",
    "unmanaged", "shown", "raised", "focus",
  };
  unsigned i;

  if (g_object_get_data (G_OBJECT (window), "mutter-rt-ui-watched"))
    return;
  g_object_set_data (G_OBJECT (window), "mutter-rt-ui-watched", GINT_TO_POINTER (1));
  g_signal_connect (window, "notify", G_CALLBACK (window_notify_cb), ui);
  g_signal_connect (window, "unmanaging", G_CALLBACK (window_unmanaging_cb), ui);
  for (i = 0; i < G_N_ELEMENTS (signals); i++)
    g_signal_connect (window, signals[i], G_CALLBACK (window_signal_cb), ui);
}

static void
window_created_cb (MetaDisplay *display,
                   MetaWindow  *window,
                   gpointer     user_data)
{
  watch_window (user_data, window);
  schedule_flush (user_data);
}

static void
display_notify_cb (GObject    *object,
                   GParamSpec *pspec,
                   gpointer    user_data)
{
  schedule_flush (user_data);
}

static void
monitors_changed_cb (MetaMonitorManager *monitor_manager,
                     gpointer            user_data)
{
  RtUi *ui = user_data;
  GList *l;

  for (l = ui->mirrors; l; l = l->next)
    ((RtMirror *) l->data)->monitors_dirty = TRUE;
  schedule_flush (ui);
}

static void
apply_struts (RtUi          *ui,
              MetaWorkspace *workspace)
{
  GSList *list = NULL;
  unsigned i;

  if (!ui->struts)
    return;
  for (i = 0; i < ui->struts->len; i++)
    list = g_slist_prepend (list, g_memdup2 (&g_array_index (ui->struts, MetaStrut, i),
                                             sizeof (MetaStrut)));
  list = g_slist_reverse (list);
  meta_workspace_set_builtin_struts (workspace, list);
  g_slist_free_full (list, g_free);
}

static void
workspace_added_cb (MetaWorkspaceManager *wm,
                    int                   index,
                    gpointer              user_data)
{
  RtUi *ui = user_data;
  MetaWorkspace *workspace = meta_workspace_manager_get_workspace_by_index (wm, index);

  if (workspace)
    apply_struts (ui, workspace);
  schedule_flush (ui);
}

static void
watch_display (RtUi *ui)
{
  MetaDisplay *display;
  MetaWorkspaceManager *wm;
  MetaBackend *backend;
  g_autoptr (GList) windows = NULL;
  GList *l;

  if (ui->display)
    return;
  display = meta_context_get_display (ui->context);
  ui->display = display;
  wm = display->workspace_manager;

  ui->display_handlers[0] =
    g_signal_connect (display, "window-created", G_CALLBACK (window_created_cb), ui);
  ui->display_handlers[1] =
    g_signal_connect_swapped (display, "restacked", G_CALLBACK (any_change), ui);
  ui->display_handlers[2] =
    g_signal_connect (display, "notify::focus-window", G_CALLBACK (display_notify_cb), ui);
  ui->display_handlers[3] =
    g_signal_connect_swapped (display, "workareas-changed", G_CALLBACK (any_change), ui);
  ui->display_handlers[4] =
    g_signal_connect (display, "window-entered-monitor",
                      G_CALLBACK (window_entered_monitor_cb), ui);
  ui->workspace_handlers[0] =
    g_signal_connect (wm, "workspace-added", G_CALLBACK (workspace_added_cb), ui);
  ui->workspace_handlers[1] =
    g_signal_connect_swapped (wm, "workspace-removed", G_CALLBACK (any_change), ui);
  ui->workspace_handlers[2] =
    g_signal_connect_swapped (wm, "active-workspace-changed", G_CALLBACK (any_change), ui);
  ui->workspace_handlers[3] =
    g_signal_connect_swapped (wm, "workspaces-reordered", G_CALLBACK (any_change), ui);
  backend = meta_context_get_backend (ui->context);
  ui->monitors_handler =
    g_signal_connect (meta_backend_get_monitor_manager (backend),
                      "monitors-changed-internal",
                      G_CALLBACK (monitors_changed_cb), ui);

  windows = meta_display_list_all_windows (display);
  for (l = windows; l; l = l->next)
    watch_window (ui, l->data);

  ui->overlay_key_id =
    g_signal_connect (display, "overlay-key", G_CALLBACK (overlay_key_cb), ui);

  ui->safety_id = g_timeout_add (SAFETY_FLUSH_MS, safety_cb, ui);
  g_source_set_name_by_id (ui->safety_id, "[mutter-rt] mirror safety flush");
}

/* ---- mirror requests ---- */

static void
mirror_destroy_req (struct wl_client   *client,
                    struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static MetaWorkspace *
req_workspace (RtMirror *mirror,
               uint32_t  index)
{
  MetaWorkspaceManager *wm = mirror->ui->display->workspace_manager;

  if (index >= (uint32_t) meta_workspace_manager_get_n_workspaces (wm))
    return NULL;
  return meta_workspace_manager_get_workspace_by_index (wm, (int) index);
}

static void
mirror_pong (struct wl_client   *client,
             struct wl_resource *resource,
             uint32_t            serial)
{
  RtMirror *mirror = wl_resource_get_user_data (resource);

  mirror->answered = TRUE;
  mirror->pong_serial = serial;
  if (serial != mirror->ping_serial)
    mirror->unanswered_since_us = g_get_monotonic_time ();
}

static void
mirror_activate_workspace (struct wl_client   *client,
                           struct wl_resource *resource,
                           uint32_t            index,
                           uint32_t            timestamp)
{
  RtMirror *mirror = wl_resource_get_user_data (resource);
  MetaWorkspace *workspace = req_workspace (mirror, index);

  if (workspace)
    meta_workspace_activate (workspace, timestamp);
}

static void
mirror_append_workspace (struct wl_client   *client,
                         struct wl_resource *resource,
                         uint32_t            timestamp)
{
  RtMirror *mirror = wl_resource_get_user_data (resource);

  meta_workspace_manager_append_new_workspace (mirror->ui->display->workspace_manager,
                                               FALSE, timestamp);
}

static void
mirror_remove_workspace (struct wl_client   *client,
                         struct wl_resource *resource,
                         uint32_t            index,
                         uint32_t            timestamp)
{
  RtMirror *mirror = wl_resource_get_user_data (resource);
  MetaWorkspace *workspace = req_workspace (mirror, index);
  MetaWorkspaceManager *wm = mirror->ui->display->workspace_manager;

  if (workspace && meta_workspace_manager_get_n_workspaces (wm) > 1)
    meta_workspace_manager_remove_workspace (wm, workspace, timestamp);
}

static void
mirror_reorder_workspace (struct wl_client   *client,
                          struct wl_resource *resource,
                          uint32_t            index,
                          uint32_t            new_index)
{
  RtMirror *mirror = wl_resource_get_user_data (resource);
  MetaWorkspace *workspace = req_workspace (mirror, index);
  MetaWorkspaceManager *wm = mirror->ui->display->workspace_manager;

  if (workspace && new_index < (uint32_t) meta_workspace_manager_get_n_workspaces (wm))
    meta_workspace_manager_reorder_workspace (wm, workspace, (int) new_index);
}

static void
mirror_set_struts (struct wl_client   *client,
                   struct wl_resource *resource,
                   struct wl_array    *struts)
{
  RtMirror *mirror = wl_resource_get_user_data (resource);
  RtUi *ui = mirror->ui;
  const int32_t *v = struts->data;
  size_t n = struts->size / (5 * sizeof (int32_t));
  GList *l;
  size_t i;

  if (struts->size % (5 * sizeof (int32_t)) != 0)
    return;
  if (!ui->struts)
    ui->struts = g_array_new (FALSE, FALSE, sizeof (MetaStrut));
  g_array_set_size (ui->struts, 0);
  for (i = 0; i < n; i++)
    {
      MetaStrut s = {
        .rect = { v[5 * i], v[5 * i + 1], v[5 * i + 2], v[5 * i + 3] },
        .side = (MetaSide) v[5 * i + 4],
      };

      if (s.side != META_SIDE_LEFT && s.side != META_SIDE_RIGHT &&
          s.side != META_SIDE_TOP && s.side != META_SIDE_BOTTOM)
        continue;
      if (s.rect.width <= 0 || s.rect.height <= 0)
        continue;
      g_array_append_val (ui->struts, s);
    }
  for (l = meta_workspace_manager_get_workspaces (ui->display->workspace_manager); l; l = l->next)
    apply_struts (ui, l->data);
}

static const struct mutter_rt_mirror_v1_interface mirror_interface = {
  mirror_destroy_req,
  mirror_pong,
  mirror_activate_workspace,
  mirror_append_workspace,
  mirror_remove_workspace,
  mirror_reorder_workspace,
  mirror_set_struts,
};

static void
rt_win_detach (gpointer data)
{
  RtWin *win = data;

  win->window = NULL;
  if (win->resource)
    wl_resource_set_user_data (win->resource, NULL);
  rt_win_free (win);
}

static void
mirror_resource_destroyed (struct wl_resource *resource)
{
  RtMirror *mirror = wl_resource_get_user_data (resource);
  GList *l;

  mirror->ui->mirrors = g_list_remove (mirror->ui->mirrors, mirror);
  for (l = mirror->removed; l; l = l->next)
    rt_win_detach (l->data);
  g_list_free (mirror->removed);
  g_hash_table_destroy (mirror->windows);
  g_array_free (mirror->stack, TRUE);
  g_free (mirror);
}

/* ---- layers (2c) ---- */

typedef struct
{
  RtUi *ui;
  struct wl_resource *resource;
  MetaWaylandSurface *surface;   /* NULL once destroyed */
  struct wl_listener surface_destroy;
} RtLayer;

static void
rt_layer_surface_destroyed (struct wl_listener *listener,
                            void               *data)
{
  RtLayer *layer = wl_container_of (listener, layer, surface_destroy);

  wl_list_remove (&layer->surface_destroy.link);
  wl_list_init (&layer->surface_destroy.link);
  layer->surface = NULL;
}

static void
rt_layer_resource_destroyed (struct wl_resource *resource)
{
  RtLayer *layer = wl_resource_get_user_data (resource);

  layer->ui->layers = g_list_remove (layer->ui->layers, layer);
  wl_list_remove (&layer->surface_destroy.link);
  g_free (layer);
}

static void
layer_destroy_req (struct wl_client   *client,
                   struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
layer_set_clones_req (struct wl_client   *client,
                      struct wl_resource *resource,
                      struct wl_array    *clones)
{
  RtLayer *layer = wl_resource_get_user_data (resource);

  if (clones->size % (9 * sizeof (int32_t)) != 0)
    {
      wl_resource_post_error (resource, WL_DISPLAY_ERROR_INVALID_METHOD,
                              "set_clones: nine int32 per clone");
      return;
    }
  if (!layer->surface || !META_IS_WAYLAND_RT_LAYER (layer->surface->role))
    return;
  meta_wayland_rt_layer_set_clones (META_WAYLAND_RT_LAYER (layer->surface->role),
                                    clones->data,
                                    (int) (clones->size / (9 * sizeof (int32_t))));
}

static const struct mutter_rt_layer_v1_interface layer_interface = {
  layer_destroy_req,
  layer_set_clones_req,
};

static void
ui_get_layer (struct wl_client   *client,
              struct wl_resource *resource,
              uint32_t            id,
              struct wl_resource *surface_resource,
              uint32_t            monitor,
              uint32_t            position)
{
  RtUi *ui = wl_resource_get_user_data (resource);
  MetaWaylandSurface *surface = wl_resource_get_user_data (surface_resource);
  RtLayer *layer;

  ui->ui_resource = resource;
  if (!meta_wayland_rt_layer_assign (surface, (int) monitor,
                                     position ? META_RT_LAYER_ABOVE : META_RT_LAYER_BELOW))
    {
      wl_resource_post_error (resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                              "wl_surface@%d already has a role",
                              wl_resource_get_id (surface_resource));
      return;
    }
  layer = g_new0 (RtLayer, 1);
  layer->ui = ui;
  layer->surface = surface;
  layer->resource = wl_resource_create (client, &mutter_rt_layer_v1_interface,
                                        wl_resource_get_version (resource), id);
  layer->surface_destroy.notify = rt_layer_surface_destroyed;
  wl_resource_add_destroy_listener (surface_resource, &layer->surface_destroy);
  wl_resource_set_implementation (layer->resource, &layer_interface, layer,
                                  rt_layer_resource_destroyed);
  ui->layers = g_list_prepend (ui->layers, layer);
}

/* the UI's above layer on the monitor at x, y (any above layer if none
 * there) */
static MetaWaylandSurface *
above_layer_at (RtUi  *ui,
                float  x,
                float  y)
{
  MetaWaylandSurface *any = NULL;
  GList *l;

  for (l = ui->layers; l; l = l->next)
    {
      RtLayer *layer = l->data;
      MetaWaylandRtLayer *role;
      MetaLogicalMonitor *logical_monitor;
      MtkRectangle rect;

      if (!layer->surface || !META_IS_WAYLAND_RT_LAYER (layer->surface->role))
        continue;
      role = META_WAYLAND_RT_LAYER (layer->surface->role);
      if (meta_wayland_rt_layer_get_position (role) != META_RT_LAYER_ABOVE)
        continue;
      any = layer->surface;
      logical_monitor = meta_wayland_rt_layer_get_logical_monitor (role);
      if (!logical_monitor)
        continue;
      rect = meta_logical_monitor_get_layout (logical_monitor);
      if (x >= rect.x && x < rect.x + rect.width &&
          y >= rect.y && y < rect.y + rect.height)
        return layer->surface;
    }
  return any;
}

/* ---- modal (2e) ---- */

static MetaWaylandSurface *
modal_get_focus_surface (MetaWaylandEventHandler *handler,
                         ClutterFocus            *focus,
                         gpointer                 user_data)
{
  RtUi *ui = user_data;
  MetaBackend *backend = meta_context_get_backend (ui->compositor->context);
  ClutterSprite *sprite =
    clutter_backend_get_pointer_sprite (meta_backend_get_clutter_backend (backend),
                                        CLUTTER_STAGE (meta_backend_get_stage (backend)));
  graphene_point_t point = { 0, 0 };
  MetaWaylandSurface *surface;

  if (sprite)
    clutter_sprite_get_coords (sprite, &point);
  surface = above_layer_at (ui, point.x, point.y);
  if (!surface)
    return meta_wayland_event_handler_chain_up_get_focus_surface (handler,
                                                                  focus);
  return surface;
}

static void
modal_focus (MetaWaylandEventHandler *handler,
             ClutterFocus            *focus,
             MetaWaylandSurface      *surface,
             gpointer                 user_data)
{
  meta_wayland_event_handler_chain_up_focus (handler, focus, surface);
}

static const MetaWaylandEventInterface modal_event_interface = {
  modal_get_focus_surface,
  modal_focus,
};

static void
set_modal (RtUi     *ui,
           gboolean  modal)
{
  MetaWaylandInput *input =
    meta_wayland_seat_get_input (ui->compositor->seat);

  g_clear_handle_id (&ui->implicit_modal_id, g_source_remove);
  if (modal && !ui->modal_handler)
    {
      ui->modal_handler =
        meta_wayland_input_attach_event_handler (input, &modal_event_interface,
                                                 FALSE, ui);
      meta_topic (META_DEBUG_WAYLAND, "mutter-rt: the UI is modal");
    }
  else if (!modal && ui->modal_handler)
    {
      meta_wayland_input_detach_event_handler (input, ui->modal_handler);
      ui->modal_handler = NULL;
      meta_topic (META_DEBUG_WAYLAND, "mutter-rt: the UI is not modal");
    }
}

/* A keyboard that comes while the UI is modal (a remote desktop session's
 * virtual keyboard comes with its first key) gets the seat's focus window
 * (meta_wayland_keyboard_enable), not the UI's layer: its keys, the first
 * one too, would go to that window. Its focus is taken again through the
 * event handlers, the modal one first. */
static void
device_added_cb (ClutterSeat        *seat,
                 ClutterInputDevice *device,
                 RtUi               *ui)
{
  MetaWaylandSeat *wayland_seat = ui->compositor->seat;
  MetaBackend *backend = meta_context_get_backend (ui->compositor->context);
  ClutterKeyFocus *key_focus;

  if (!ui->modal_handler ||
      clutter_input_device_get_device_type (device) != CLUTTER_KEYBOARD_DEVICE ||
      !meta_wayland_seat_has_keyboard (wayland_seat))
    return;
  key_focus =
    clutter_backend_get_key_focus (meta_backend_get_clutter_backend (backend),
                                   CLUTTER_STAGE (meta_backend_get_stage (backend)));
  if (key_focus)
    meta_wayland_input_invalidate_focus (meta_wayland_seat_get_input (wayland_seat),
                                         CLUTTER_FOCUS (key_focus));
}

static gboolean
implicit_modal_timeout_cb (gpointer user_data)
{
  RtUi *ui = user_data;

  ui->implicit_modal_id = 0;
  g_message ("mutter-rt: the UI did not answer a modal event, input back to windows");
  set_modal (ui, FALSE);
  return G_SOURCE_REMOVE;
}

/* before an event the UI answers with set_modal: input goes to it at
 * once (the key may be released before its answer) */
static void
implicit_modal (RtUi *ui)
{
  set_modal (ui, TRUE);
  ui->implicit_modal_id = g_timeout_add (IMPLICIT_MODAL_MS,
                                         implicit_modal_timeout_cb, ui);
}

static void
ui_set_modal (struct wl_client   *client,
              struct wl_resource *resource,
              uint32_t            modal)
{
  RtUi *ui = wl_resource_get_user_data (resource);

  ui->ui_resource = resource;
  set_modal (ui, modal != 0);
}

static RtUi *
rt_ui_from_compositor (MetaWaylandCompositor *compositor)
{
  return compositor ?
    g_object_get_data (G_OBJECT (compositor), "mutter-rt-ui") : NULL;
}

gboolean
meta_wayland_rt_ui_is_modal (MetaWaylandCompositor *compositor)
{
  RtUi *ui = rt_ui_from_compositor (compositor);

  return ui && ui->modal_handler;
}

/* The motion behind the pointer's position, for the shell's barriers: its
 * hot corner takes a motion across the barrier or pushed against it, and
 * wl_pointer tells the UI neither where a pointer that comes onto its layer
 * came from nor how far it was pushed against the screen's edge. */
void
meta_wayland_rt_ui_pointer_motion (MetaWaylandCompositor *compositor,
                                   MetaWaylandSurface    *focus_surface,
                                   const ClutterEvent    *event)
{
  RtUi *ui = rt_ui_from_compositor (compositor);
  graphene_point_t from;
  double dx, dy, dx_constrained, dy_constrained;
  gboolean entered, held = FALSE;
  float x, y;

  if (!ui)
    return;
  from = ui->pointer_pos;
  entered = ui->pointer_entered;
  clutter_event_get_coords (event, &x, &y);
  ui->pointer_pos = GRAPHENE_POINT_INIT (x, y);
  if (clutter_event_type (event) != CLUTTER_MOTION)
    return;
  ui->pointer_entered = FALSE;
  if (!ui->ui_resource || !focus_surface || !focus_surface->resource ||
      wl_resource_get_client (focus_surface->resource) !=
      wl_resource_get_client (ui->ui_resource) ||
      wl_resource_get_version (ui->ui_resource) <
      MUTTER_RT_UI_V1_POINTER_ORIGIN_SINCE_VERSION)
    return;

  if (clutter_event_get_relative_motion (event, &dx, &dy, NULL, NULL,
                                         &dx_constrained, &dy_constrained))
    {
      held = (ABS (dx - dx_constrained) > 0.01 ||
              ABS (dy - dy_constrained) > 0.01);
    }
  else
    {
      dx = x - from.x;
      dy = y - from.y;
    }
  if (!entered && !held)
    return;
  mutter_rt_ui_v1_send_pointer_origin (ui->ui_resource,
                                       wl_fixed_from_double (from.x),
                                       wl_fixed_from_double (from.y),
                                       wl_fixed_from_double (dx),
                                       wl_fixed_from_double (dy));
}

void
meta_wayland_rt_ui_pointer_focus_changed (MetaWaylandCompositor *compositor)
{
  RtUi *ui = rt_ui_from_compositor (compositor);

  if (ui)
    ui->pointer_entered = TRUE;
}

/* ---- keybindings (2e) ---- */

static void
forward_keybinding (MetaDisplay           *display,
                    MetaWindow            *window,
                    const ClutterEvent    *event,
                    MetaKeyBinding        *binding,
                    gpointer               user_data)
{
  RtUi *ui = user_data;
  MetaWaylandKeyboard *keyboard = ui->compositor->seat->keyboard;
  const struct wl_array *pressed;
  struct wl_array keys;

  if (!ui->ui_resource)
    return;
  wl_array_init (&keys);
  pressed = meta_wayland_keyboard_get_pressed_keys (keyboard);
  if (pressed->size)
    memcpy (wl_array_add (&keys, pressed->size), pressed->data, pressed->size);
  mutter_rt_ui_v1_send_keybinding (ui->ui_resource,
                                   meta_key_binding_get_name (binding),
                                   clutter_event_get_time ((ClutterEvent *) event),
                                   window_id (display->focus_window),
                                   &keys);
  wl_array_release (&keys);
  implicit_modal (ui);
  wl_client_flush (wl_resource_get_client (ui->ui_resource));
}

static void
drop_keybinding (RtUi       *ui,
                 const char *name,
                 uint32_t    mode)
{
  if (mode == MUTTER_RT_UI_V1_KEYBINDING_MODE_OVERRIDE)
    meta_keybindings_set_custom_handler (name, NULL, NULL, NULL);
  else
    meta_display_remove_keybinding (ui->display, name);
}

static void
ui_add_keybinding (struct wl_client   *client,
                   struct wl_resource *resource,
                   const char         *name,
                   const char         *schema,
                   uint32_t            flags,
                   uint32_t            mode)
{
  RtUi *ui = wl_resource_get_user_data (resource);
  gpointer old;

  ui->ui_resource = resource;
  watch_display (ui);
  if (g_hash_table_lookup_extended (ui->keybindings, name, NULL, &old))
    {
      drop_keybinding (ui, name, GPOINTER_TO_UINT (old));
      g_hash_table_remove (ui->keybindings, name);
    }
  if (mode == MUTTER_RT_UI_V1_KEYBINDING_MODE_OVERRIDE)
    {
      if (!meta_keybindings_set_custom_handler (name, forward_keybinding, ui, NULL))
        {
          meta_topic (META_DEBUG_KEYBINDINGS,
                      "mutter-rt: the UI overrides unknown binding %s", name);
          return;
        }
    }
  else
    {
      GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
      g_autoptr (GSettingsSchema) settings_schema = NULL;
      g_autoptr (GSettings) settings = NULL;

      if (schema && source)
        settings_schema = g_settings_schema_source_lookup (source, schema, TRUE);
      if (!settings_schema || !g_settings_schema_has_key (settings_schema, name))
        {
          g_message ("mutter-rt: the UI's keybinding %s: no key in schema %s",
                     name, schema ? schema : "(none)");
          return;
        }
      settings = g_settings_new_full (settings_schema, NULL, NULL);
      if (meta_display_add_keybinding (ui->display, name, settings,
                                       (MetaKeyBindingFlags) flags,
                                       forward_keybinding, ui, NULL) ==
          META_KEYBINDING_ACTION_NONE)
        return;
    }
  g_hash_table_insert (ui->keybindings, g_strdup (name), GUINT_TO_POINTER (mode));
}

static void
ui_remove_keybinding (struct wl_client   *client,
                      struct wl_resource *resource,
                      const char         *name)
{
  RtUi *ui = wl_resource_get_user_data (resource);
  gpointer mode;

  if (!g_hash_table_lookup_extended (ui->keybindings, name, NULL, &mode))
    return;
  drop_keybinding (ui, name, GPOINTER_TO_UINT (mode));
  g_hash_table_remove (ui->keybindings, name);
}

static void
overlay_key_cb (MetaDisplay *display,
                RtUi        *ui)
{
  if (!ui->ui_resource)
    return;
  mutter_rt_ui_v1_send_overlay_key (ui->ui_resource,
                                    meta_display_get_current_time_roundtrip (display));
  implicit_modal (ui);
  wl_client_flush (wl_resource_get_client (ui->ui_resource));
}

gboolean
meta_wayland_rt_ui_show_window_menu (MetaDisplay *display,
                                     MetaWindow  *window,
                                     int          menu,
                                     int          x,
                                     int          y)
{
  MetaContext *context = meta_display_get_context (display);
  RtUi *ui = rt_ui_from_compositor (meta_context_get_wayland_compositor (context));

  if (!ui || !ui->ui_resource || !window_mirrored (window))
    return FALSE;
  mutter_rt_ui_v1_send_window_menu (ui->ui_resource, window_id (window),
                                    (uint32_t) menu, x, y);
  implicit_modal (ui);
  wl_client_flush (wl_resource_get_client (ui->ui_resource));
  return TRUE;
}

/* ---- window content (2d) ---- */

typedef struct
{
  RtUi *ui;
  uint32_t id;
  MetaWindow *window;
  MetaWindowActor *actor;
  gulong damaged_id;
  gulong unmanaged_id;
  gboolean dirty;
} RtContent;

static void
rt_content_free (RtContent *content)
{
  if (content->actor)
    {
      g_clear_signal_handler (&content->damaged_id, content->actor);
      g_object_remove_weak_pointer (G_OBJECT (content->actor),
                                    (gpointer *) &content->actor);
    }
  if (content->window)
    g_clear_signal_handler (&content->unmanaged_id, content->window);
  g_free (content);
}

static int
memfd_with (const void *data,
            size_t      size)
{
  int fd = memfd_create ("mutter-rt-content", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  void *map;

  if (fd < 0)
    return -1;
  if (ftruncate (fd, (off_t) size) < 0)
    goto fail;
  map = mmap (NULL, size, PROT_WRITE, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED)
    goto fail;
  memcpy (map, data, size);
  munmap (map, size);
  fcntl (fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
  return fd;

fail:
  close (fd);
  return -1;
}

static gboolean
send_shm_content (RtContent         *content,
                  MetaWaylandBuffer *buffer)
{
  struct wl_shm_buffer *shm = buffer->resource ?
    wl_shm_buffer_get (buffer->resource) : NULL;
  uint32_t format;
  int width, height, stride, fd;

  if (!shm)
    return FALSE;
  format = wl_shm_buffer_get_format (shm);
  if (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888)
    return FALSE;
  width = wl_shm_buffer_get_width (shm);
  height = wl_shm_buffer_get_height (shm);
  stride = wl_shm_buffer_get_stride (shm);
  wl_shm_buffer_begin_access (shm);
  fd = memfd_with (wl_shm_buffer_get_data (shm), (size_t) stride * height);
  wl_shm_buffer_end_access (shm);
  if (fd < 0)
    return FALSE;
  mutter_rt_ui_v1_send_content_shm (content->ui->ui_resource, content->id, fd,
                                    width, height, stride, format);
  close (fd);
  return TRUE;
}

/* any other buffer: read back from the surface's texture */
static gboolean
send_texture_content (RtContent          *content,
                      MetaWaylandSurface *surface)
{
  MetaMultiTexture *texture = meta_wayland_surface_get_texture (surface);
  CoglTexture *plane;
  g_autofree uint8_t *data = NULL;
  int width, height, stride, fd;

  if (!texture || !meta_multi_texture_is_simple (texture))
    return FALSE;
  plane = meta_multi_texture_get_plane (texture, 0);
  width = cogl_texture_get_width (plane);
  height = cogl_texture_get_height (plane);
  stride = width * 4;
  data = g_malloc ((size_t) stride * height);
  if (!cogl_texture_get_data (plane, COGL_PIXEL_FORMAT_BGRA_8888_PRE, stride, data))
    return FALSE;
  fd = memfd_with (data, (size_t) stride * height);
  if (fd < 0)
    return FALSE;
  mutter_rt_ui_v1_send_content_shm (content->ui->ui_resource, content->id, fd,
                                    width, height, stride, WL_SHM_FORMAT_ARGB8888);
  close (fd);
  return TRUE;
}

static void
send_content (RtContent *content)
{
  struct wl_resource *resource = content->ui->ui_resource;
  MetaWaylandSurface *surface;
  MetaWaylandBuffer *buffer;

  content->dirty = FALSE;
  if (!resource || !content->window)
    return;
  surface = meta_window_get_wayland_surface (content->window);
  buffer = surface ? meta_wayland_surface_get_buffer (surface) : NULL;
  if (!buffer)
    goto none;

  switch (buffer->type)
    {
    case META_WAYLAND_BUFFER_TYPE_SINGLE_PIXEL:
      {
        /* the buffer's own copy: a client may destroy the wl_buffer once
         * committed (rt-cadence does), and the colour is no GPU readback */
        MetaWaylandSinglePixelBuffer *spb = buffer->single_pixel.single_pixel_buffer;
        uint32_t r, g, b, a;

        if (!spb)
          goto none;
        meta_wayland_single_pixel_buffer_get_color (spb, &r, &g, &b, &a);
        mutter_rt_ui_v1_send_content_color (resource, content->id, r, g, b, a);
        return;
      }
    case META_WAYLAND_BUFFER_TYPE_DMA_BUF:
      {
        MetaWaylandDmaBufBuffer *dma_buf = meta_wayland_dma_buf_from_buffer (buffer);
        int fds[4], width, height, n, i;
        uint32_t offsets[4], strides[4], format;
        uint64_t modifier;

        if (!dma_buf)
          goto none;
        n = meta_wayland_dma_buf_get_planes (dma_buf, &width, &height, &format,
                                             &modifier, fds, offsets, strides);
        if (n == 0)
          goto none;
        for (i = 0; i < n; i++)
          mutter_rt_ui_v1_send_content_dmabuf_plane (resource, fds[i],
                                                     offsets[i], strides[i]);
        mutter_rt_ui_v1_send_content_dmabuf (resource, content->id, width, height,
                                             format, (uint32_t) (modifier >> 32),
                                             (uint32_t) (modifier & 0xffffffff));
        return;
      }
    case META_WAYLAND_BUFFER_TYPE_SHM:
      if (send_shm_content (content, buffer))
        return;
      G_GNUC_FALLTHROUGH;
    default:
      if (send_texture_content (content, surface))
        return;
      break;
    }

none:
  mutter_rt_ui_v1_send_content_none (resource, content->id);
}

static gboolean
content_flush_cb (gpointer user_data)
{
  RtUi *ui = user_data;
  GHashTableIter iter;
  gpointer value;

  ui->content_flush_id = 0;
  g_hash_table_iter_init (&iter, ui->content);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      RtContent *content = value;

      if (content->dirty)
        send_content (content);
    }
  if (ui->ui_resource)
    wl_client_flush (wl_resource_get_client (ui->ui_resource));
  return G_SOURCE_REMOVE;
}

static void
content_damaged_cb (MetaWindowActor *actor,
                    RtContent       *content)
{
  RtUi *ui = content->ui;

  content->dirty = TRUE;
  if (!ui->content_flush_id)
    {
      ui->content_flush_id = g_idle_add_full (G_PRIORITY_DEFAULT_IDLE,
                                              content_flush_cb, ui, NULL);
      g_source_set_name_by_id (ui->content_flush_id, "[mutter-rt] content flush");
    }
}

static void
content_unmanaged_cb (MetaWindow *window,
                      RtContent  *content)
{
  g_clear_signal_handler (&content->unmanaged_id, window);
  content->window = NULL;
}

static MetaWindow *
find_window (RtUi     *ui,
             uint32_t  id)
{
  g_autoptr (GList) windows = meta_display_list_all_windows (ui->display);
  GList *l;

  for (l = windows; l; l = l->next)
    {
      if (window_id (l->data) == id)
        return l->data;
    }
  return NULL;
}

static void
ui_subscribe_content (struct wl_client   *client,
                      struct wl_resource *resource,
                      uint32_t            id)
{
  RtUi *ui = wl_resource_get_user_data (resource);
  MetaWindow *window;
  RtContent *content;

  ui->ui_resource = resource;
  watch_display (ui);
  if (g_hash_table_contains (ui->content, GUINT_TO_POINTER (id)))
    return;
  content = g_new0 (RtContent, 1);
  content->ui = ui;
  content->id = id;
  g_hash_table_insert (ui->content, GUINT_TO_POINTER (id), content);
  window = find_window (ui, id);
  if (window)
    {
      content->window = window;
      content->unmanaged_id = g_signal_connect (window, "unmanaged",
                                                G_CALLBACK (content_unmanaged_cb),
                                                content);
      content->actor = meta_window_actor_from_window (window);
      if (content->actor)
        {
          g_object_add_weak_pointer (G_OBJECT (content->actor),
                                     (gpointer *) &content->actor);
          content->damaged_id = g_signal_connect (content->actor, "damaged",
                                                  G_CALLBACK (content_damaged_cb),
                                                  content);
        }
    }
  send_content (content);
}

static void
ui_unsubscribe_content (struct wl_client   *client,
                        struct wl_resource *resource,
                        uint32_t            id)
{
  RtUi *ui = wl_resource_get_user_data (resource);

  g_hash_table_remove (ui->content, GUINT_TO_POINTER (id));
}

/* the UI is gone: input back to the windows, mutter's own bindings, no
 * content */
static void
ui_phase2_drop (RtUi *ui)
{
  GHashTableIter iter;
  gpointer key, value;

  set_modal (ui, FALSE);
  g_hash_table_iter_init (&iter, ui->keybindings);
  while (g_hash_table_iter_next (&iter, &key, &value))
    drop_keybinding (ui, key, GPOINTER_TO_UINT (value));
  g_hash_table_remove_all (ui->keybindings);
  g_hash_table_remove_all (ui->content);
  g_clear_handle_id (&ui->content_flush_id, g_source_remove);
}

static void
ui_resource_destroyed (struct wl_resource *resource)
{
  RtUi *ui = wl_resource_get_user_data (resource);

  if (ui->ui_resource != resource)
    return;
  ui->ui_resource = NULL;
  ui_phase2_drop (ui);
}

/* ---- the global ---- */

static void
ui_destroy_req (struct wl_client   *client,
                struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
ui_get_mirror (struct wl_client   *client,
               struct wl_resource *resource,
               uint32_t            id)
{
  RtUi *ui = wl_resource_get_user_data (resource);
  RtMirror *mirror;

  watch_display (ui);
  mirror = g_new0 (RtMirror, 1);
  mirror->ui = ui;
  mirror->resource = wl_resource_create (client, &mutter_rt_mirror_v1_interface,
                                         wl_resource_get_version (resource), id);
  if (!mirror->resource)
    {
      g_free (mirror);
      wl_client_post_no_memory (client);
      return;
    }
  mirror->windows = g_hash_table_new_full (NULL, NULL, NULL, rt_win_detach);
  mirror->stack = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  mirror->unanswered_since_us = g_get_monotonic_time ();
  wl_resource_set_implementation (mirror->resource, &mirror_interface, mirror,
                                  mirror_resource_destroyed);
  ui->mirrors = g_list_prepend (ui->mirrors, mirror);
  /* the whole state at once, not after the next iteration */
  mirror_flush (mirror);
}

static const struct mutter_rt_ui_v1_interface ui_interface = {
  ui_destroy_req,
  ui_get_mirror,
  ui_get_layer,
  ui_set_modal,
  ui_add_keybinding,
  ui_remove_keybinding,
  ui_subscribe_content,
  ui_unsubscribe_content,
};

static void
bind_rt_ui (struct wl_client *client,
            void             *user_data,
            uint32_t          version,
            uint32_t          id)
{
  struct wl_resource *resource;

  resource = wl_resource_create (client, &mutter_rt_ui_v1_interface, version, id);
  wl_resource_set_implementation (resource, &ui_interface, user_data,
                                  ui_resource_destroyed);
}

static MetaWaylandAccess
rt_ui_filter (const struct wl_client *client,
              const struct wl_global *global,
              gpointer                user_data)
{
  RtUi *ui = user_data;

  if (g_strcmp0 (g_getenv ("MUTTER_RT_UI_ANY_CLIENT"), "1") == 0)
    return META_WAYLAND_ACCESS_ALLOWED;  /* tests: rt-mirror-dump from a shell */
  if (ui->client && meta_wayland_client_matches (ui->client, client))
    return META_WAYLAND_ACCESS_ALLOWED;
  return META_WAYLAND_ACCESS_DENIED;
}

/* ---- the UI process ---- */

static gboolean
restart_cb (gpointer user_data)
{
  RtUi *ui = user_data;

  ui->restart_id = 0;
  start_ui (ui);
  return G_SOURCE_REMOVE;
}

/* The UI renders on the core's GPU: its buffers are the core's to show. On
 * its own the UI's headless backend picks a GPU by udev rules for headless
 * sessions (a remote desktop server's: the GPU that encodes), and on a
 * machine with two GPUs a core on the other one's outputs (a laptop's panel
 * on the integrated GPU) dropped the UI's connection within a second of
 * every start. The core's render node, the one its linux-dmabuf feedback
 * names, goes to the UI as MUTTER_RT_UI_MAIN_DEVICE=MAJOR:MINOR. */
static void
set_ui_main_device (RtUi                *ui,
                    GSubprocessLauncher *launcher)
{
  MetaWaylandCompositor *compositor = meta_context_get_wayland_compositor (ui->context);
  g_autofree char *value = NULL;
  dev_t device;

  g_subprocess_launcher_unsetenv (launcher, "MUTTER_RT_UI_MAIN_DEVICE");
  if (!compositor || !compositor->dma_buf_manager)
    return;
  device = meta_wayland_dma_buf_manager_get_main_device (compositor->dma_buf_manager);
  if (!device)
    return;
  value = g_strdup_printf ("%u:%u", major (device), minor (device));
  g_subprocess_launcher_setenv (launcher, "MUTTER_RT_UI_MAIN_DEVICE", value, TRUE);
}

static void
schedule_restart (RtUi *ui)
{
  if (ui->shutting_down || ui->restart_id)
    return;
  if (g_get_monotonic_time () - ui->started_us > RESTART_RESET_MS * 1000)
    ui->restart_delay_ms = RESTART_MIN_MS;
  meta_topic (META_DEBUG_WAYLAND, "mutter-rt: UI process gone, restart in %d ms",
              ui->restart_delay_ms);
  g_message ("mutter-rt: UI process gone, restarting in %d ms", ui->restart_delay_ms);
  ui->restart_id = g_timeout_add (ui->restart_delay_ms, restart_cb, ui);
  ui->restart_delay_ms = MIN (ui->restart_delay_ms * 2, RESTART_MAX_MS);
}

static void
drop_ui (RtUi *ui)
{
  g_clear_handle_id (&ui->kill_wait_id, g_source_remove);
  if (ui->wait_cancellable)
    {
      g_cancellable_cancel (ui->wait_cancellable);
      g_clear_object (&ui->wait_cancellable);
    }
  if (ui->process)
    {
      /* stopped or hung: it is not coming back */
      g_subprocess_send_signal (ui->process, SIGKILL);
      g_clear_object (&ui->process);
    }
  if (ui->client)
    {
      g_clear_signal_handler (&ui->client_destroyed_id, ui->client);
      g_clear_object (&ui->client);
    }
}

static void
process_exited_cb (GObject      *source,
                   GAsyncResult *result,
                   gpointer      user_data)
{
  RtUi *ui = user_data;
  g_autoptr (GError) error = NULL;

  if (!g_subprocess_wait_finish (G_SUBPROCESS (source), result, &error) &&
      g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  if ((GSubprocess *) source != ui->process)
    return;
  drop_ui (ui);
  schedule_restart (ui);
}

static gboolean
kill_wait_cb (gpointer user_data)
{
  RtUi *ui = user_data;

  ui->kill_wait_id = 0;
  g_message ("mutter-rt: the killed UI has not exited in %d ms", KILL_WAIT_MS);
  drop_ui (ui);
  schedule_restart (ui);
  return G_SOURCE_REMOVE;
}

/* the UI is not coming back: kill it, start a new one once it has exited
 * (process_exited_cb) */
static void
kill_ui (RtUi *ui)
{
  if (!ui->process)
    {
      drop_ui (ui);
      schedule_restart (ui);
      return;
    }
  g_subprocess_send_signal (ui->process, SIGKILL);
  if (ui->client)
    {
      g_clear_signal_handler (&ui->client_destroyed_id, ui->client);
      g_clear_object (&ui->client);
    }
  if (!ui->kill_wait_id)
    ui->kill_wait_id = g_timeout_add (KILL_WAIT_MS, kill_wait_cb, ui);
}

static void
client_destroyed_cb (MetaWaylandClient *client,
                     gpointer           user_data)
{
  RtUi *ui = user_data;

  /* disconnected (or its socket full): kill it and start a new one */
  kill_ui (ui);
}

static void
ui_child_setup (gpointer user_data)
{
#ifdef __linux__
  /* the UI dies with the core, even when the core is killed */
  prctl (PR_SET_PDEATHSIG, SIGKILL);
#endif
}

/*
 * The UI process paints the shell's layers, and its animations (overview,
 * window effects) need their frames on time too. At nice 0 against a
 * loaded machine its paints came late: the core waits for no UI frame,
 * but in the split every UI frame needs the UI and then the core to run,
 * each behind the load, where stock gnome-shell needs one process. Its
 * main thread gets nice UI_NICE through RTKit (as stock mutter's KMS
 * thread its nice level); threads it creates later inherit it. Below the
 * core's real-time main thread, so applications' frames still come first.
 * Asked right after the spawn (the UI has hardly any threads yet), without
 * blocking the core; without RTKit the UI runs at nice 0.
 */
#define UI_NICE -10

static void
ui_priority_cb (GObject      *source,
                GAsyncResult *result,
                gpointer      user_data)
{
  g_autoptr (GVariant) reply = NULL;
  g_autoptr (GError) error = NULL;

  reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &error);
  if (!reply)
    g_message ("mutter-rt: UI process (pid %d) at normal priority: RTKit: %s",
               GPOINTER_TO_INT (user_data), error->message);
  else
    g_message ("mutter-rt: UI process (pid %d) at nice %d",
               GPOINTER_TO_INT (user_data), UI_NICE);
}

static void
raise_ui_priority (pid_t pid)
{
  g_autoptr (GDBusConnection) system_bus = NULL;
  g_autoptr (GError) error = NULL;

  system_bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
  if (!system_bus)
    {
      g_message ("mutter-rt: UI process at normal priority: %s", error->message);
      return;
    }
  g_dbus_connection_call (system_bus,
                          "org.freedesktop.RealtimeKit1",
                          "/org/freedesktop/RealtimeKit1",
                          "org.freedesktop.RealtimeKit1",
                          "MakeThreadHighPriorityWithPID",
                          g_variant_new ("(tti)", (guint64) pid, (guint64) pid,
                                         (gint32) UI_NICE),
                          NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL,
                          ui_priority_cb, GINT_TO_POINTER (pid));
}

static void
start_ui (RtUi *ui)
{
  g_autoptr (GSubprocessLauncher) launcher = NULL;
  g_autoptr (GError) error = NULL;
  int fd;

  /* the pid is not known before the spawn; nothing here needs it */
  ui->client = meta_wayland_client_new_create (ui->context, 0, &error);
  if (!ui->client)
    goto failed;
  fd = meta_wayland_client_take_client_fd (ui->client);
  if (fd < 0)
    goto failed;
  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_NONE);
  g_subprocess_launcher_take_fd (launcher, fd, 3);
  g_subprocess_launcher_setenv (launcher, "MUTTER_RT_CORE_SOCKET", "3", TRUE);
  g_subprocess_launcher_unsetenv (launcher, "MUTTER_RT_UI_COMMAND");
  set_ui_main_device (ui, launcher);
  g_subprocess_launcher_set_child_setup (launcher, ui_child_setup, NULL, NULL);
  ui->process = g_subprocess_launcher_spawnv (launcher,
                                              (const char * const *) ui->command,
                                              &error);
  if (!ui->process)
    goto failed;
  ui->client_destroyed_id =
    g_signal_connect (ui->client, "client-destroyed",
                      G_CALLBACK (client_destroyed_cb), ui);
  ui->wait_cancellable = g_cancellable_new ();
  g_subprocess_wait_async (ui->process, ui->wait_cancellable, process_exited_cb, ui);
  ui->started_us = g_get_monotonic_time ();
  g_message ("mutter-rt: UI process started (pid %s)",
             g_subprocess_get_identifier (ui->process));
  raise_ui_priority ((pid_t) g_ascii_strtoll (g_subprocess_get_identifier (ui->process),
                                              NULL, 10));
  return;

failed:
  g_warning ("mutter-rt: cannot start the UI process: %s",
             error ? error->message : "?");
  drop_ui (ui);
  schedule_restart (ui);
}

static void
context_started_cb (MetaContext *context,
                    gpointer     user_data)
{
  RtUi *ui = user_data;

  watch_display (ui);
  if (ui->command)
    start_ui (ui);
}

static void
prepare_shutdown_cb (MetaContext *context,
                     gpointer     user_data)
{
  RtUi *ui = user_data;

  ui->shutting_down = TRUE;
  g_clear_handle_id (&ui->restart_id, g_source_remove);
  drop_ui (ui);
}

/*
 * MUTTER_RT_CORE_FRAME_DUMP=DIR (tests): when DIR/request exists, the next
 * frame the core paints on a view is written to DIR/frame-N.ppm (N counts
 * from 1; the view's layout in a comment) and DIR/request removed. The
 * core's own pixels, before any encoder: the UI's clones checked against
 * the core's (tools/verification/shell-ui/clone_pixels.py).
 */
static void
frame_dump_after_paint_cb (ClutterStage     *stage,
                           ClutterStageView *view,
                           ClutterFrame     *frame,
                           gpointer          user_data)
{
  const char *dir = user_data;
  static int n;
  g_autofree char *request = g_build_filename (dir, "request", NULL);
  g_autofree char *name = NULL;
  g_autofree char *tmp = NULL;
  g_autofree uint8_t *rgba = NULL;
  g_autoptr (GString) ppm = NULL;
  CoglFramebuffer *fb;
  MtkRectangle rect;
  int width, height, i;

  if (!g_file_test (request, G_FILE_TEST_EXISTS))
    return;
  fb = clutter_stage_view_get_framebuffer (view);
  width = cogl_framebuffer_get_width (fb);
  height = cogl_framebuffer_get_height (fb);
  rgba = g_malloc ((size_t) width * height * 4);
  if (!cogl_framebuffer_read_pixels (fb, 0, 0, width, height,
                                     COGL_PIXEL_FORMAT_RGBA_8888_PRE, rgba))
    return;
  clutter_stage_view_get_layout (view, &rect);
  ppm = g_string_sized_new ((size_t) width * height * 3 + 64);
  g_string_append_printf (ppm, "P6\n# view %d %d %d %d\n%d %d\n255\n",
                          rect.x, rect.y, rect.width, rect.height, width, height);
  for (i = 0; i < width * height; i++)
    g_string_append_len (ppm, (const char *) rgba + 4 * i, 3);
  name = g_strdup_printf ("%s/frame-%d.ppm", dir, ++n);
  tmp = g_strdup_printf ("%s.tmp", name);
  if (g_file_set_contents (tmp, ppm->str, (gssize) ppm->len, NULL))
    g_rename (tmp, name);
  g_unlink (request);
}

static void
frame_dump_started_cb (MetaContext *context,
                       gpointer     user_data)
{
  MetaBackend *backend = meta_context_get_backend (context);

  g_signal_connect (meta_backend_get_stage (backend), "after-paint",
                    G_CALLBACK (frame_dump_after_paint_cb),
                    g_strdup (g_getenv ("MUTTER_RT_CORE_FRAME_DUMP")));
}

void
meta_wayland_rt_ui_init (MetaWaylandCompositor *compositor)
{
  MetaWaylandFilterManager *filter_manager =
    meta_wayland_compositor_get_filter_manager (compositor);
  struct wl_global *global;
  const char *command = g_getenv ("MUTTER_RT_UI_COMMAND");
  RtUi *ui;

  /* the UI role: a client of the core, not a core */
  if (meta_wayland_rt_ui_client_init (compositor))
    return;

  ui = g_new0 (RtUi, 1);
  ui->compositor = compositor;
  ui->context = meta_wayland_compositor_get_context (compositor);
  ui->restart_delay_ms = RESTART_MIN_MS;
  ui->timeout_ms = UI_TIMEOUT_MS;
  ui->keybindings = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  ui->content = g_hash_table_new_full (NULL, NULL, NULL,
                                       (GDestroyNotify) rt_content_free);
  if (g_getenv ("MUTTER_RT_UI_TIMEOUT_MS"))
    ui->timeout_ms = atoi (g_getenv ("MUTTER_RT_UI_TIMEOUT_MS"));
  if (command && *command)
    {
      g_autoptr (GError) error = NULL;

      if (!g_shell_parse_argv (command, NULL, &ui->command, &error))
        g_warning ("mutter-rt: MUTTER_RT_UI_COMMAND: %s", error->message);
    }

  global = wl_global_create (compositor->wayland_display,
                             &mutter_rt_ui_v1_interface,
                             META_MUTTER_RT_UI_VERSION, ui, bind_rt_ui);
  meta_wayland_filter_manager_add_global (filter_manager, global,
                                          rt_ui_filter, ui);

  /* after the Wayland seat's own handler: it enables the keyboard */
  g_signal_connect_after (clutter_backend_get_default_seat (clutter_get_default_backend ()),
                          "device-added", G_CALLBACK (device_added_cb), ui);
  g_signal_connect (ui->context, "started", G_CALLBACK (context_started_cb), ui);
  g_signal_connect (ui->context, "prepare-shutdown", G_CALLBACK (prepare_shutdown_cb), ui);
  if (g_getenv ("MUTTER_RT_CORE_FRAME_DUMP"))
    g_signal_connect (ui->context, "started", G_CALLBACK (frame_dump_started_cb), NULL);
  /* lives as long as the compositor */
  g_object_set_data_full (G_OBJECT (compositor), "mutter-rt-ui", ui, NULL);
}
