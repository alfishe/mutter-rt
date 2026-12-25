/*
 * mutter-rt: the UI role (meta-wayland-rt-ui-client.h). A client of the
 * core's mutter-rt-ui protocol: applies the core's state, batch by batch,
 * to MetaWindowMirror windows and the workspaces, and sends the shell's
 * requests to the core.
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

#include "wayland/meta-wayland-rt-ui-client.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <math.h>
#include <string.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <wayland-client.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-egl.h"
#include "backends/meta-logical-monitor-private.h"
#include "backends/meta-renderer.h"
#include "backends/meta-monitor-manager-private.h"
#include "backends/meta-stage-view-private.h"
#include "backends/meta-virtual-monitor.h"
#include "clutter/clutter-mutter.h"
#include "clutter/clutter-seat-private.h"
#include "cogl/winsys/cogl-winsys-egl.h"
#include "common/meta-cogl-drm-formats.h"
#ifdef HAVE_NATIVE_BACKEND
#include "backends/native/meta-drm-buffer.h"
#include "backends/native/meta-render-device.h"
#include "backends/native/meta-renderer-native-private.h"
#endif
#include "compositor/compositor-private.h"
#include "compositor/meta-window-actor-private.h"
#include "core/display-private.h"
#include "core/meta-context-private.h"
#include "core/meta-workspace-manager-private.h"
#include "core/stack.h"
#include "core/window-mirror.h"
#include "core/workspace-private.h"
#include "wayland/meta-wayland-private.h"

#include "linux-dmabuf-v1-client-protocol.h"
#include "mutter-rt-ui-client-protocol.h"

typedef struct _Client Client;
typedef struct _Layer Layer;

typedef struct
{
  int x, y, width, height;
  int refresh_mhz;
} CoreMonitor;

/* a buffer of a layer (or the cursor): wl_shm, filled by reading the
 * UI's pixels back, or a dmabuf, filled by a blit on the GPU */
typedef struct
{
  Layer *layer;
  struct wl_buffer *buffer;
  uint8_t *data;                 /* wl_shm */
  size_t size;
  CoglDmaBufHandle *dmabuf;      /* or a dmabuf */
  int width, height, stride;
  gboolean busy;
  MtkRegion *stale;              /* what changed since it was last filled */
} ShmBuf;

#define LAYER_BUFFERS 3

/* the most clones a layer passes to the core (9 int32 each in one message) */
#define MAX_CLONES 100

/* where a window clone's content lands in an above layer (the core draws it):
 * layer pixels, the clip in whole pixels */
typedef struct
{
  uint32_t id;
  float x1, y1, x2, y2;
  int cx1, cy1, cx2, cy2;
} ClonePlacement;

/* the UI's pixels on a monitor of the core (2c) */
struct _Layer
{
  Client *client;
  int monitor;
  int position;                  /* MUTTER_RT_UI_V1_LAYER_POSITION_* */
  MtkRectangle rect;             /* the logical monitor, layout coordinates */
  struct wl_surface *surface;
  struct mutter_rt_layer_v1 *layer;
  ShmBuf *bufs[LAYER_BUFFERS];
  int64_t waiting_since_us;  /* a frame waits for a free buffer (debug log) */
  MtkRegion *pending;            /* damage not shown yet (no free buffer) */
  CoglFramebuffer *source;       /* what pending damage is copied from */
  MtkRegion *input;              /* the input region sent last */
  gboolean attached;
  CoglOffscreen *offscreen;      /* the below layer's: the window group */
  /* the flip queue (core paced): one frame at the core at a time */
  gboolean in_flight;            /* a frame committed, the core has not taken it */
  int64_t queued_counter;        /* a frame done meanwhile (-1: none) */
  ShmBuf *queued;                /* its pixels, if a buffer was free */
  MtkRegion *queued_damage;
  /* window clones the core draws, ClonePlacement */
  GArray *painting;              /* painted in the frame being drawn */
  GArray *clones;                /* in the layer's pixels as of the last frame */
  GArray *queued_clones;         /* the queued frame's */
  GArray *sent_clones;           /* as the core has them */
  GArray *next_clones;           /* what the next commit carries (NULL: clones) */
};

typedef struct
{
  Client *client;
  struct mutter_rt_mirror_window_v1 *proxy;
  uint32_t id;
  MetaWindowMirrorState state;
  gboolean changed;
  gboolean removed;
  MetaWindow *window;
  gulong unmanaged_id;
} Win;

struct _Client
{
  MetaContext *context;
  int fd;
  int frame_fence_fd;         /* the last layer copy's fence (fence_or_finish) */
  struct wl_display *display;
  struct wl_registry *registry;
  struct mutter_rt_ui_v1 *ui;
  struct mutter_rt_mirror_v1 *mirror;
  guint source_id;

  GHashTable *windows;        /* core id -> Win */
  GPtrArray *order;           /* Win, in order of arrival (new ones) */
  GArray *stack;              /* core ids, bottom to top */
  gboolean stack_changed;
  uint32_t focus;
  gboolean focus_changed;
  uint32_t n_workspaces;
  uint32_t active_workspace;
  gboolean workspaces_changed;
  GArray *struts_sent;        /* int[5] per strut */
  uint32_t batches;

  /* phase 2c-2e */
  struct wl_compositor *wl_compositor;
  struct wl_shm *shm;
  struct zwp_linux_dmabuf_v1 *linux_dmabuf;
  gboolean layer_dmabuf;      /* layers in dmabufs (else wl_shm) */
  struct wl_seat *seat;
  struct wl_pointer *pointer;
  struct wl_keyboard *keyboard;
  gboolean keyboard_fresh;    /* no key event on it yet */
  GArray *core_monitors;      /* CoreMonitor, as applied */
  GArray *new_monitors;       /* CoreMonitor, the batch's */
  gboolean monitors_received;
  GPtrArray *virtual_monitors;  /* MetaVirtualMonitor */
  GPtrArray *layers;          /* Layer */
  gboolean below_dirty;
  gboolean modal;
  guint modal_answer_id;
  ClutterVirtualInputDevice *vpointer;
  ClutterVirtualInputDevice *vkeyboard;
  GArray *pressed;            /* evdev codes pressed on vkeyboard */
  Layer *pointer_layer;
  uint32_t pointer_serial;
  double scroll_dx, scroll_dy;
  gboolean scroll_stop_x, scroll_stop_y;
  ClutterScrollSource scroll_source;
  struct wl_surface *cursor_surface;
  ShmBuf *cursor_buf;
  GHashTable *subscribed;     /* core ids */
  /* dmabuf planes of the next content_dmabuf */
  int dmabuf_fds[4];
  uint32_t dmabuf_offsets[4];
  uint32_t dmabuf_strides[4];
  int n_dmabuf_planes;

  /* Workspace changes the UI made itself (and asked the core for): the
   * core's workspaces apply again from the batch after the core has
   * handled them all (a wl_display.sync after each request: its callback
   * comes before the batch with the change). */
  int ws_pending;
  int ws_acked;

  int64_t held_since_us;      /* animating since (hold_low_until) */
};

static Client *the_client;

static void
flush (Client *c)
{
  if (c->display)
    wl_display_flush (c->display);
}

/* ---- requests (MetaWindowMirrorBackend) ---- */

static void
backend_window_request (gpointer          proxy,
                        MetaMirrorRequest request,
                        int               a,
                        int               b,
                        int               cc,
                        int               d)
{
  Win *win = proxy;
  struct mutter_rt_mirror_window_v1 *p = win->proxy;

  if (!p || win->removed)
    return;
  switch (request)
    {
    case META_MIRROR_REQUEST_ACTIVATE:
      mutter_rt_mirror_window_v1_activate (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_FOCUS:
      /* the core's focus already: it sends no change back, so the UI's
       * focus is set here (else it stays where mutter left it: none after
       * a focused window of the UI's own was unmanaged) */
      if (win->id == win->client->focus && win->window &&
          !win->window->unmanaging &&
          win->window->display->focus_window != win->window)
        meta_display_update_focus_window (win->window->display, win->window);
      mutter_rt_mirror_window_v1_focus (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_WORKSPACE:
      if (a >= 0)
        mutter_rt_mirror_window_v1_change_workspace (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_MINIMIZE:
      mutter_rt_mirror_window_v1_set_minimized (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_MAXIMIZE:
      mutter_rt_mirror_window_v1_maximize (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_UNMAXIMIZE:
      mutter_rt_mirror_window_v1_unmaximize (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_FULLSCREEN:
      mutter_rt_mirror_window_v1_set_fullscreen (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_ABOVE:
      mutter_rt_mirror_window_v1_set_above (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_STICK:
      mutter_rt_mirror_window_v1_set_on_all_workspaces (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_CLOSE:
      mutter_rt_mirror_window_v1_close (p, (uint32_t) a);
      break;
    case META_MIRROR_REQUEST_KILL:
      mutter_rt_mirror_window_v1_kill (p);
      break;
    case META_MIRROR_REQUEST_MOVE:
      mutter_rt_mirror_window_v1_move_frame (p, a, b);
      break;
    case META_MIRROR_REQUEST_MOVE_RESIZE:
      mutter_rt_mirror_window_v1_move_resize_frame (p, a, b, cc, d);
      break;
    case META_MIRROR_REQUEST_RAISE:
      mutter_rt_mirror_window_v1_raise (p);
      break;
    case META_MIRROR_REQUEST_LOWER:
      mutter_rt_mirror_window_v1_lower (p);
      break;
    case META_MIRROR_REQUEST_MONITOR:
      mutter_rt_mirror_window_v1_move_to_monitor (p, a);
      break;
    }
  flush (win->client);
}

static void
backend_workspace_activate (int      index,
                            uint32_t timestamp)
{
  if (!the_client || !the_client->mirror || index < 0)
    return;
  mutter_rt_mirror_v1_activate_workspace (the_client->mirror, (uint32_t) index,
                                          timestamp);
  flush (the_client);
}

static void
ws_sync_done (void               *data,
              struct wl_callback *callback,
              uint32_t            serial)
{
  Client *c = data;

  c->ws_acked++;
  wl_callback_destroy (callback);
}

static const struct wl_callback_listener ws_sync_listener = {
  .done = ws_sync_done,
};

/* after a workspace request the UI has done itself too */
static void
ws_local_change (Client *c)
{
  struct wl_callback *callback = wl_display_sync (c->display);

  wl_callback_add_listener (callback, &ws_sync_listener, c);
  c->ws_pending++;
}

static void
backend_workspace_append (uint32_t timestamp)
{
  if (!the_client || !the_client->mirror)
    return;
  mutter_rt_mirror_v1_append_workspace (the_client->mirror, timestamp);
  ws_local_change (the_client);
  flush (the_client);
}

static void
backend_workspace_remove (int      index,
                          uint32_t timestamp)
{
  if (!the_client || !the_client->mirror || index < 0)
    return;
  mutter_rt_mirror_v1_remove_workspace (the_client->mirror, (uint32_t) index,
                                        timestamp);
  ws_local_change (the_client);
  flush (the_client);
}

static void
backend_workspace_reorder (int index,
                           int new_index)
{
  if (!the_client || !the_client->mirror || index < 0 || new_index < 0)
    return;
  mutter_rt_mirror_v1_reorder_workspace (the_client->mirror, (uint32_t) index,
                                         (uint32_t) new_index);
  ws_local_change (the_client);
  flush (the_client);
}

static void
backend_set_struts (GSList *struts)
{
  Client *c = the_client;
  g_autoptr (GArray) now = g_array_new (FALSE, FALSE, sizeof (int32_t));
  struct wl_array array;
  GSList *l;

  if (!c || !c->mirror)
    return;
  for (l = struts; l; l = l->next)
    {
      MetaStrut *strut = l->data;
      int32_t v[5] = { strut->rect.x, strut->rect.y,
                       strut->rect.width, strut->rect.height,
                       (int32_t) strut->side };

      g_array_append_vals (now, v, 5);
    }
  /* the shell sets the same struts on every workspace: send changes only */
  if (c->struts_sent && c->struts_sent->len == now->len &&
      memcmp (c->struts_sent->data, now->data, now->len * sizeof (int32_t)) == 0)
    return;
  g_clear_pointer (&c->struts_sent, g_array_unref);
  c->struts_sent = g_array_ref (now);
  wl_array_init (&array);
  if (now->len)
    {
      void *p = wl_array_add (&array, now->len * sizeof (int32_t));

      memcpy (p, now->data, now->len * sizeof (int32_t));
    }
  mutter_rt_mirror_v1_set_struts (c->mirror, &array);
  wl_array_release (&array);
  flush (c);
}

static void
backend_keybinding (const char *name,
                    const char *schema,
                    uint32_t    flags,
                    int         mode)
{
  Client *c = the_client;

  if (!c || !c->ui)
    return;
  if (mode < 0)
    mutter_rt_ui_v1_remove_keybinding (c->ui, name);
  else
    mutter_rt_ui_v1_add_keybinding (c->ui, name, schema, flags, (uint32_t) mode);
  flush (c);
}

static const MetaWindowMirrorBackend mirror_backend = {
  .window_request = backend_window_request,
  .workspace_activate = backend_workspace_activate,
  .workspace_append = backend_workspace_append,
  .workspace_remove = backend_workspace_remove,
  .workspace_reorder = backend_workspace_reorder,
  .set_struts = backend_set_struts,
  .keybinding = backend_keybinding,
};

/* ---- window events ---- */

static void
set_str (char       **field,
         const char  *value,
         Win         *win)
{
  if (g_strcmp0 (*field, value) == 0)
    return;
  g_free (*field);
  *field = g_strdup (value);
  win->changed = TRUE;
}

#define SET(field, value) \
  G_STMT_START { \
    if (win->state.field != (value)) \
      { \
        win->state.field = (value); \
        win->changed = TRUE; \
      } \
  } G_STMT_END

static void
w_title (void *data, struct mutter_rt_mirror_window_v1 *p, const char *title)
{
  Win *win = data;

  set_str (&win->state.title, title, win);
}

static void
w_wm_class (void *data, struct mutter_rt_mirror_window_v1 *p,
            const char *res_class, const char *res_name)
{
  Win *win = data;

  set_str (&win->state.res_class, res_class, win);
  set_str (&win->state.res_name, res_name, win);
}

static void
w_app_ids (void *data, struct mutter_rt_mirror_window_v1 *p,
           const char *sandboxed_app_id, const char *gtk_application_id,
           const char *startup_id)
{
  Win *win = data;

  set_str (&win->state.sandboxed_app_id, sandboxed_app_id, win);
  set_str (&win->state.gtk_application_id, gtk_application_id, win);
  set_str (&win->state.startup_id, startup_id, win);
}

static void
w_gtk (void *data, struct mutter_rt_mirror_window_v1 *p,
       const char *unique_bus_name, const char *application_object_path,
       const char *window_object_path, const char *app_menu_object_path,
       const char *menubar_object_path)
{
  Win *win = data;

  set_str (&win->state.gtk_unique_bus_name, unique_bus_name, win);
  set_str (&win->state.gtk_application_object_path, application_object_path, win);
  set_str (&win->state.gtk_window_object_path, window_object_path, win);
  set_str (&win->state.gtk_app_menu_object_path, app_menu_object_path, win);
  set_str (&win->state.gtk_menubar_object_path, menubar_object_path, win);
}

static void
w_kind (void *data, struct mutter_rt_mirror_window_v1 *p,
        uint32_t window_type, uint32_t client_type, int32_t pid, uint32_t layer)
{
  Win *win = data;

  SET (window_type, window_type);
  SET (client_type, client_type);
  SET (pid, pid);
  SET (layer, layer);
}

static void
w_frame_rect (void *data, struct mutter_rt_mirror_window_v1 *p,
              int32_t x, int32_t y, int32_t width, int32_t height)
{
  Win *win = data;

  SET (frame_rect.x, x);
  SET (frame_rect.y, y);
  SET (frame_rect.width, width);
  SET (frame_rect.height, height);
}

static void
w_buffer_rect (void *data, struct mutter_rt_mirror_window_v1 *p,
               int32_t x, int32_t y, int32_t width, int32_t height)
{
  Win *win = data;

  SET (buffer_rect.x, x);
  SET (buffer_rect.y, y);
  SET (buffer_rect.width, width);
  SET (buffer_rect.height, height);
}

static void
w_place (void *data, struct mutter_rt_mirror_window_v1 *p,
         int32_t workspace, int32_t monitor)
{
  Win *win = data;

  SET (workspace, workspace);
  SET (monitor, monitor);
}

static void
w_flags (void *data, struct mutter_rt_mirror_window_v1 *p, uint32_t flags)
{
  Win *win = data;

  SET (flags, flags);
}

static void
w_transient_for (void *data, struct mutter_rt_mirror_window_v1 *p,
                 uint32_t window_id)
{
  Win *win = data;

  SET (transient_for, window_id);
}

static void
w_user_time (void *data, struct mutter_rt_mirror_window_v1 *p,
             uint32_t user_time)
{
  Win *win = data;

  SET (user_time, user_time);
}

static void
w_removed (void *data, struct mutter_rt_mirror_window_v1 *p)
{
  Win *win = data;

  win->removed = TRUE;
  win->changed = TRUE;
}

static const struct mutter_rt_mirror_window_v1_listener window_listener = {
  .title = w_title,
  .wm_class = w_wm_class,
  .app_ids = w_app_ids,
  .gtk = w_gtk,
  .kind = w_kind,
  .frame_rect = w_frame_rect,
  .buffer_rect = w_buffer_rect,
  .place = w_place,
  .flags = w_flags,
  .transient_for = w_transient_for,
  .user_time = w_user_time,
  .removed = w_removed,
};

static void
win_unmanaged_cb (MetaWindow *window,
                  Win        *win)
{
  g_clear_signal_handler (&win->unmanaged_id, window);
  win->window = NULL;
}

static void
win_free (Win *win)
{
  if (win->window)
    {
      meta_window_mirror_drop_proxy (win->window);
      g_clear_signal_handler (&win->unmanaged_id, win->window);
    }
  if (win->proxy)
    mutter_rt_mirror_window_v1_destroy (win->proxy);
  meta_window_mirror_state_clear (&win->state);
  g_free (win);
}

/* ---- mirror events ---- */

static void
m_monitors_reset (void *data, struct mutter_rt_mirror_v1 *m)
{
  Client *c = data;

  g_array_set_size (c->new_monitors, 0);
  c->monitors_received = TRUE;
}

static void
m_monitor (void *data, struct mutter_rt_mirror_v1 *m,
           int32_t x, int32_t y, int32_t width, int32_t height,
           wl_fixed_t scale, uint32_t refresh_mhz, uint32_t primary,
           const char *connector)
{
  Client *c = data;
  CoreMonitor monitor = { x, y, width, height, (int) refresh_mhz };

  /* the UI's monitors: virtual ones like the core's (apply_monitors);
   * windows refer to them by index */
  g_array_append_val (c->new_monitors, monitor);
}

static void apply_monitors (Client *c);

static void
m_workspaces (void *data, struct mutter_rt_mirror_v1 *m,
              uint32_t count, uint32_t active)
{
  Client *c = data;

  c->n_workspaces = count;
  c->active_workspace = active;
  c->workspaces_changed = TRUE;
}

static void
m_window (void *data, struct mutter_rt_mirror_v1 *m,
          struct mutter_rt_mirror_window_v1 *proxy, uint32_t window_id)
{
  Client *c = data;
  Win *win = g_new0 (Win, 1);

  win->client = c;
  win->proxy = proxy;
  win->id = window_id;
  win->state.workspace = -1;
  win->state.monitor = -1;
  win->changed = TRUE;
  mutter_rt_mirror_window_v1_add_listener (proxy, &window_listener, win);
  g_hash_table_replace (c->windows, GUINT_TO_POINTER (window_id), win);
  g_ptr_array_add (c->order, win);
}

static void
m_stack (void *data, struct mutter_rt_mirror_v1 *m, struct wl_array *ids)
{
  Client *c = data;

  g_array_set_size (c->stack, 0);
  g_array_append_vals (c->stack, ids->data, ids->size / sizeof (uint32_t));
  c->stack_changed = TRUE;
}

static void
m_focus (void *data, struct mutter_rt_mirror_v1 *m, uint32_t window_id)
{
  Client *c = data;

  c->focus = window_id;
  c->focus_changed = TRUE;
}

static MetaDisplay *
client_display (Client *c)
{
  return meta_context_get_display (c->context);
}

/* the core's stacking order, where it differs. Among the mirrors only: the
 * UI's own windows (desktop icons, which keep themselves at the bottom of
 * their layer) stay where they are, the mirrors take the core's order in
 * the places mirrors have. Putting the mirrors at positions 0..n put the
 * desktop icons' maximized window above a fullscreen one, which then did
 * not count (check_fullscreen_func: obscured), and panel and dock stayed. */
static void
apply_stack (Client *c)
{
  MetaDisplay *display = client_display (c);
  g_autoptr (GList) now = meta_stack_list_windows (display->stack, NULL);
  g_autoptr (GPtrArray) order = g_ptr_array_new ();
  GList *l;
  gboolean same = TRUE;
  guint i, next = 0;

  /* the core's mirrors, bottom to top */
  for (i = 0; i < c->stack->len; i++)
    {
      Win *win = g_hash_table_lookup (c->windows,
                                      GUINT_TO_POINTER (g_array_index (c->stack, uint32_t, i)));

      if (win && win->window && !win->window->unmanaging &&
          g_list_find (now, win->window))
        g_ptr_array_add (order, win->window);
    }
  c->stack_changed = FALSE;
  for (l = now; l && same; l = l->next)
    {
      MetaWindow *w = l->data;

      if (w->unmanaging || !META_IS_WINDOW_MIRROR (w) ||
          !g_ptr_array_find (order, w, NULL))
        continue;
      if (next >= order->len || order->pdata[next] != w)
        same = FALSE;
      next++;
    }
  if (same)
    return;

  /* the UI's stack with the mirrors' places filled in the core's order */
  next = 0;
  for (l = now; l; l = l->next)
    {
      MetaWindow *w = l->data;

      if (!w->unmanaging && META_IS_WINDOW_MIRROR (w) &&
          g_ptr_array_find (order, w, NULL))
        l->data = order->pdata[next++];
    }
  meta_stack_freeze (display->stack);
  i = 0;
  for (l = now; l; l = l->next)
    {
      MetaWindow *w = l->data;

      if (!w->unmanaging)
        meta_window_set_stack_position (w, i++);
    }
  meta_stack_thaw (display->stack);
}

static void
apply_batch (Client *c)
{
  MetaDisplay *display = client_display (c);
  MetaWorkspaceManager *wm = display->workspace_manager;
  uint32_t now = meta_display_get_current_time_roundtrip (display);
  GHashTableIter iter;
  gpointer value;
  GList *removed = NULL, *l;
  guint i;

  gboolean ws_settled;

  /* the core has handled every workspace request of the UI: this batch
   * has their results */
  ws_settled = c->ws_pending == c->ws_acked;
  c->ws_pending -= c->ws_acked;
  c->ws_acked = 0;

  if (c->monitors_received)
    {
      c->monitors_received = FALSE;
      if (c->new_monitors->len != c->core_monitors->len ||
          memcmp (c->new_monitors->data, c->core_monitors->data,
                  c->new_monitors->len * sizeof (CoreMonitor)) != 0)
        {
          g_array_set_size (c->core_monitors, 0);
          g_array_append_vals (c->core_monitors, c->new_monitors->data,
                               c->new_monitors->len);
          apply_monitors (c);
        }
    }

  meta_window_mirror_begin_apply ();

  if (ws_settled && c->n_workspaces > 0 &&
      meta_workspace_manager_get_n_workspaces (wm) != (int) c->n_workspaces)
    meta_workspace_manager_update_num_workspaces (wm, now, (int) c->n_workspaces);

  /* removed windows */
  g_hash_table_iter_init (&iter, c->windows);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    {
      Win *win = value;

      if (win->removed)
        {
          removed = g_list_prepend (removed, win);
          g_hash_table_iter_steal (&iter);
        }
    }
  for (l = removed; l; l = l->next)
    {
      Win *win = l->data;

      if (g_hash_table_remove (c->subscribed, GUINT_TO_POINTER (win->id)))
        mutter_rt_ui_v1_unsubscribe_content (c->ui, win->id);
      if (win->window && !win->window->unmanaging)
        {
          MetaWindow *window = win->window;

          meta_window_mirror_drop_proxy (window);
          meta_window_unmanage (window, now);
        }
      g_ptr_array_remove (c->order, win);
      win_free (win);
    }
  g_list_free (removed);

  /* new windows, without their parents first (a parent may be new too) */
  for (i = 0; i < c->order->len; i++)
    {
      Win *win = g_ptr_array_index (c->order, i);
      MetaWindowMirrorState s = win->state;

      if (win->window)
        continue;
      s.transient_for = 0;
      win->window = meta_window_mirror_new (display, win->id, win, &s);
      win->unmanaged_id = g_signal_connect (win->window, "unmanaged",
                                            G_CALLBACK (win_unmanaged_cb), win);
      win->changed = TRUE;  /* its transient parent, now there */
    }
  /* changed windows */
  for (i = 0; i < c->order->len; i++)
    {
      Win *win = g_ptr_array_index (c->order, i);

      if (!win->changed || !win->window)
        continue;
      win->changed = FALSE;
      meta_window_mirror_apply (win->window, &win->state);
    }

  if (ws_settled && c->n_workspaces > 0)
    {
      MetaWorkspace *ws =
        meta_workspace_manager_get_workspace_by_index (wm, (int) c->active_workspace);

      if (ws && ws != wm->active_workspace)
        meta_workspace_activate (ws, now);
    }
  c->workspaces_changed = FALSE;

  /* stacking last but focus: mutter's code here (a workspace switch, an
   * unmanaged window) may have restacked */
  apply_stack (c);

  /* focus last: workspace switches and unmanaging focus windows of their
   * own; the core's choice wins */
  if (c->focus_changed || c->focus != (display->focus_window ?
                                       meta_window_mirror_get_core_id (display->focus_window) : 0))
    {
      Win *win = c->focus ?
        g_hash_table_lookup (c->windows, GUINT_TO_POINTER (c->focus)) : NULL;
      MetaWindow *window = win && win->window && !win->window->unmanaging ?
        win->window : NULL;

      if (display->focus_window != window)
        meta_display_update_focus_window (display, window);
      c->focus_changed = FALSE;
    }

  meta_window_mirror_end_apply ();
}

static void
m_done (void *data, struct mutter_rt_mirror_v1 *m, uint32_t serial)
{
  Client *c = data;

  apply_batch (c);
  c->batches++;
}

static void
m_ping (void *data, struct mutter_rt_mirror_v1 *m, uint32_t serial)
{
  Client *c = data;

  mutter_rt_mirror_v1_pong (m, serial);
  flush (c);
}

static const struct mutter_rt_mirror_v1_listener mirror_listener = {
  .monitors_reset = m_monitors_reset,
  .monitor = m_monitor,
  .workspaces = m_workspaces,
  .window = m_window,
  .stack = m_stack,
  .focus = m_focus,
  .done = m_done,
  .ping = m_ping,
};

/* ---- monitors (2c) ---- */

static void
apply_monitors (Client *c)
{
  MetaBackend *backend = meta_context_get_backend (c->context);
  MetaMonitorManager *monitor_manager = meta_backend_get_monitor_manager (backend);
  guint i;

  if (g_strcmp0 (g_getenv ("MUTTER_RT_UI_MONITORS"), "0") == 0)
    return;  /* tests: the UI's own --virtual-monitor */
  for (i = 0; i < c->core_monitors->len; i++)
    {
      CoreMonitor *m = &g_array_index (c->core_monitors, CoreMonitor, i);
      float rate = m->refresh_mhz > 0 ? m->refresh_mhz / 1000.0f : 60.0f;

      if (i < c->virtual_monitors->len)
        {
          g_autolist (MetaVirtualModeInfo) mode_infos =
            g_list_append (NULL, meta_virtual_mode_info_new (m->width, m->height,
                                                             rate));

          meta_virtual_monitor_set_modes (g_ptr_array_index (c->virtual_monitors, i),
                                          mode_infos);
        }
      else
        {
          g_autoptr (MetaVirtualMonitorInfo) info = NULL;
          g_autoptr (GError) error = NULL;
          g_autofree char *serial = g_strdup_printf ("0x%.6x", i + 1);
          MetaVirtualMonitor *virtual_monitor;

          info = meta_virtual_monitor_info_new_simple (m->width, m->height, rate,
                                                       "MetaVendor",
                                                       "mutter-rt core monitor",
                                                       serial);
          virtual_monitor =
            meta_monitor_manager_create_virtual_monitor (monitor_manager, info, &error);
          if (!virtual_monitor)
            {
              g_warning ("mutter-rt UI: no virtual monitor %dx%d: %s",
                         m->width, m->height, error->message);
              break;
            }
          g_ptr_array_add (c->virtual_monitors, virtual_monitor);
        }
    }
  while (c->virtual_monitors->len > c->core_monitors->len)
    g_ptr_array_remove_index (c->virtual_monitors, c->virtual_monitors->len - 1);
  meta_monitor_manager_reload (monitor_manager);
}

/* ---- shm buffers ---- */

static void layer_deliver (Layer           *layer,
                           CoglFramebuffer *source,
                           const MtkRegion *damage);

static void
shm_buf_release (void             *data,
                 struct wl_buffer *buffer)
{
  ShmBuf *b = data;

  b->busy = FALSE;
  if (b->layer && b->layer->waiting_since_us)
    {
      meta_topic (META_DEBUG_RENDER,
                  "mutter-rt UI: layer %d: a buffer back after %" G_GINT64_FORMAT " µs",
                  b->layer->monitor,
                  g_get_monotonic_time () - b->layer->waiting_since_us);
      b->layer->waiting_since_us = 0;
    }
  /* (with a frame at the core, the queue commits the rest when it is taken) */
  if (b->layer && b->layer->source && !mtk_region_is_empty (b->layer->pending) &&
      !b->layer->in_flight)
    layer_deliver (b->layer, b->layer->source, NULL);
}

static const struct wl_buffer_listener shm_buf_listener = {
  shm_buf_release,
};

static ShmBuf *
shm_buf_new (Client *c,
             Layer  *layer,
             int     width,
             int     height)
{
  ShmBuf *b;
  struct wl_shm_pool *pool;
  int fd;

  fd = memfd_create ("mutter-rt-ui", MFD_CLOEXEC);
  if (fd < 0)
    return NULL;
  b = g_new0 (ShmBuf, 1);
  b->layer = layer;
  b->width = width;
  b->height = height;
  b->stride = width * 4;
  b->size = (size_t) b->stride * height;
  if (ftruncate (fd, (off_t) b->size) < 0)
    goto fail;
  b->data = mmap (NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (b->data == MAP_FAILED)
    goto fail;
  pool = wl_shm_create_pool (c->shm, fd, (int32_t) b->size);
  b->buffer = wl_shm_pool_create_buffer (pool, 0, width, height, b->stride,
                                         WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy (pool);
  close (fd);
  wl_buffer_add_listener (b->buffer, &shm_buf_listener, b);
  b->stale = mtk_region_create_rectangle (&(MtkRectangle) { 0, 0, width, height });
  return b;

fail:
  close (fd);
  g_free (b);
  return NULL;
}

#ifdef HAVE_NATIVE_BACKEND
/* the modifiers the GPU renders to for DRM_FORMAT (not external-only) */
static GArray *
render_modifiers (MetaBackend *backend,
                  uint32_t     drm_format)
{
  CoglContext *ctx =
    clutter_backend_get_cogl_context (meta_backend_get_clutter_backend (backend));
  EGLDisplay egl_display = cogl_context_get_egl_display (ctx);
  MetaEgl *egl = meta_backend_get_egl (backend);
  GArray *modifiers = g_array_new (FALSE, FALSE, sizeof (uint64_t));
  g_autofree EGLuint64KHR *all = NULL;
  g_autofree EGLBoolean *external_only = NULL;
  EGLint n = 0, i;

  if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, drm_format, 0,
                                         NULL, NULL, &n, NULL) || n == 0)
    return modifiers;
  all = g_new (EGLuint64KHR, n);
  external_only = g_new (EGLBoolean, n);
  if (!meta_egl_query_dma_buf_modifiers (egl, egl_display, drm_format, n,
                                         all, external_only, &n, NULL))
    return modifiers;
  for (i = 0; i < n; i++)
    {
      if (!external_only[i])
        g_array_append_val (modifiers, all[i]);
    }
  return modifiers;
}

/* a WIDTH x HEIGHT dmabuf of FORMAT the GPU renders to, in one of
 * MODIFIERS (none: the implicit one); its modifier in *MODIFIER */
static CoglDmaBufHandle *
render_dma_buf_new (MetaBackend         *backend,
                    const MetaFormatInfo *format,
                    GArray              *modifiers,
                    int                  width,
                    int                  height,
                    uint64_t            *modifier,
                    GError             **error)
{
  CoglContext *ctx =
    clutter_backend_get_cogl_context (meta_backend_get_clutter_backend (backend));
  CoglRenderer *renderer = cogl_context_get_renderer (ctx);
  CoglRendererEGL *renderer_egl = cogl_renderer_get_winsys_data (renderer);
  MetaRendererNativeGpuData *gpu_data = renderer_egl->platform;
  g_autoptr (MetaDrmBuffer) buffer = NULL;
  CoglFramebuffer *fb;
  CoglDmaBufHandle *handle;
  int n_planes, i;
  int *fds;
  uint32_t *strides, *offsets;
  uint64_t *plane_modifiers = NULL;

  if (!META_IS_RENDERER_NATIVE (meta_backend_get_renderer (backend)))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "no native renderer");
      return NULL;
    }
  buffer = meta_render_device_allocate_dma_buf (gpu_data->render_device,
                                                width, height, format->drm_format,
                                                (uint64_t *) modifiers->data,
                                                modifiers->len,
                                                META_DRM_BUFFER_FLAG_NONE, error);
  if (!buffer)
    return NULL;
  *modifier = modifiers->len ? meta_drm_buffer_get_modifier (buffer)
                             : DRM_FORMAT_MOD_INVALID;
  n_planes = meta_drm_buffer_get_n_planes (buffer);
  fds = g_newa (int, n_planes);
  strides = g_newa (uint32_t, n_planes);
  offsets = g_newa (uint32_t, n_planes);
  if (modifiers->len)
    plane_modifiers = g_newa (uint64_t, n_planes);
  for (i = 0; i < n_planes; i++)
    {
      fds[i] = meta_drm_buffer_export_fd_for_plane (buffer, i, error);
      if (fds[i] == -1)
        {
          while (i-- > 0)
            close (fds[i]);
          return NULL;
        }
      strides[i] = meta_drm_buffer_get_stride_for_plane (buffer, i);
      offsets[i] = meta_drm_buffer_get_offset_for_plane (buffer, i);
      if (plane_modifiers)
        plane_modifiers[i] = *modifier;
    }
  fb = meta_renderer_native_create_dma_buf_framebuffer (gpu_data->renderer_native,
                                                        width, height,
                                                        format->drm_format,
                                                        n_planes, fds,
                                                        strides, offsets,
                                                        plane_modifiers,
                                                        FALSE /* blitted to (layer_fill) */,
                                                        error);
  if (!fb)
    {
      for (i = 0; i < n_planes; i++)
        close (fds[i]);
      return NULL;
    }
  handle = cogl_dma_buf_handle_new (fb, width, height,
                                    format->drm_format, *modifier,
                                    n_planes, fds, strides, offsets,
                                    meta_drm_buffer_get_bpp (buffer),
                                    g_object_ref (buffer), g_object_unref);
  g_object_unref (fb);
  return handle;
}
#endif

/* a layer's buffer in a dmabuf the UI's GPU writes and the core's reads,
 * ARGB premultiplied as wl_shm's: in a modifier the GPU renders to, else
 * the implicit one; NULL if neither can be made */
static ShmBuf *
dmabuf_buf_new (Client *c,
                Layer  *layer,
                int     width,
                int     height)
{
#ifdef HAVE_NATIVE_BACKEND
  MetaBackend *backend = meta_context_get_backend (c->context);
  const MetaFormatInfo *format =
    meta_format_info_from_cogl_format (COGL_PIXEL_FORMAT_BGRA_8888_PRE);
  g_autoptr (GArray) modifiers = render_modifiers (backend, format->drm_format);
  uint64_t modifier = DRM_FORMAT_MOD_INVALID;
  struct zwp_linux_buffer_params_v1 *params;
  g_autoptr (GError) error = NULL;
  CoglDmaBufHandle *handle = NULL;
  ShmBuf *b;

  if (modifiers->len)
    handle = render_dma_buf_new (backend, format, modifiers, width, height,
                                 &modifier, &error);
  if (!handle)
    {
      g_array_set_size (modifiers, 0);
      g_clear_error (&error);
      handle = render_dma_buf_new (backend, format, modifiers, width, height,
                                   &modifier, &error);
    }
  if (!handle)
    {
      g_warning ("mutter-rt UI: no dmabuf for a layer (%s), wl_shm instead",
                 error ? error->message : "?");
      return NULL;
    }
  b = g_new0 (ShmBuf, 1);
  b->layer = layer;
  b->dmabuf = handle;
  b->width = width;
  b->height = height;
  b->stride = cogl_dma_buf_handle_get_stride (handle, 0);
  params = zwp_linux_dmabuf_v1_create_params (c->linux_dmabuf);
  for (int plane = 0; plane < cogl_dma_buf_handle_get_n_planes (handle); plane++)
    zwp_linux_buffer_params_v1_add (params,
                                    cogl_dma_buf_handle_get_fd (handle, plane),
                                    (uint32_t) plane,
                                    (uint32_t) cogl_dma_buf_handle_get_offset (handle, plane),
                                    (uint32_t) cogl_dma_buf_handle_get_stride (handle, plane),
                                    (uint32_t) (modifier >> 32),
                                    (uint32_t) (modifier & 0xffffffff));
  b->buffer = zwp_linux_buffer_params_v1_create_immed (params, width, height,
                                                       format->drm_format, 0);
  zwp_linux_buffer_params_v1_destroy (params);
  wl_buffer_add_listener (b->buffer, &shm_buf_listener, b);
  b->stale = mtk_region_create_rectangle (&(MtkRectangle) { 0, 0, width, height });
  return b;
#else
  return NULL;
#endif
}

/* a new buffer for LAYER: a dmabuf if the core takes them (and they can
 * be made here), else wl_shm */
static ShmBuf *
layer_buf_new (Client *c,
               Layer  *layer)
{
  ShmBuf *b = NULL;

  if (c->layer_dmabuf)
    {
      b = dmabuf_buf_new (c, layer, layer->rect.width, layer->rect.height);
      if (!b)
        c->layer_dmabuf = FALSE;
    }
  if (!b)
    b = shm_buf_new (c, layer, layer->rect.width, layer->rect.height);
  return b;
}

static void
shm_buf_free (ShmBuf *b)
{
  if (!b)
    return;
  wl_buffer_destroy (b->buffer);
  if (b->dmabuf)
    cogl_dma_buf_handle_free (b->dmabuf);
  else
    munmap (b->data, b->size);
  g_clear_pointer (&b->stale, mtk_region_unref);
  g_free (b);
}

/* The blit into DMABUF (framebuffer DST) done before the core reads it.
 * The fence of the work so far goes into the dma-buf's reservation as a
 * write: the core, as stock mutter does for any client's dma-buf, applies
 * the commit once the buffer is readable (meta_wayland_dma_buf_create_source),
 * on any driver. The UI's thread goes on at once; a glFinish here waited
 * for the whole frame's rendering, each view in turn (at 144 Hz on an
 * integrated GPU two views no longer fit a refresh). Without a sync file
 * or the import (kernel < 6.0): finish. */
static void
fence_or_finish (CoglContext      *ctx,
                 CoglDmaBufHandle *dmabuf,
                 CoglFramebuffer  *dst)
{
  g_autofd int sync_fd = -1;
  int n_planes, i;

  cogl_framebuffer_flush (dst);
  sync_fd = cogl_context_get_latest_sync_fd (ctx);
  if (sync_fd < 0)
    {
      cogl_framebuffer_finish (dst);
      return;
    }
  n_planes = cogl_dma_buf_handle_get_n_planes (dmabuf);
  for (i = 0; i < n_planes; i++)
    {
      struct dma_buf_import_sync_file import = {
        .flags = DMA_BUF_SYNC_WRITE,
        .fd = sync_fd,
      };
      int ret;

      do
        ret = ioctl (cogl_dma_buf_handle_get_fd (dmabuf, i),
                     DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import);
      while (ret == -1 && errno == EINTR);
      if (ret != 0)
        {
          cogl_framebuffer_finish (dst);
          return;
        }
    }
  /* when it signals: the frame's ready time (ui_swap_hook) */
  if (the_client)
    {
      g_clear_fd (&the_client->frame_fence_fd, NULL);
      the_client->frame_fence_fd = g_steal_fd (&sync_fd);
    }
}

/* REGION of SOURCE (framebuffer coordinates) into B */
static void
copy_region (CoglFramebuffer *source,
             ShmBuf          *b,
             const MtkRegion *region)
{
  CoglContext *ctx = cogl_framebuffer_get_context (source);
  g_autoptr (MtkRegion) clipped = mtk_region_copy (region);
  int n, i;

  mtk_region_intersect_rectangle (clipped,
                                  &(MtkRectangle) { 0, 0, b->width, b->height });
  n = mtk_region_num_rectangles (clipped);
  if (n > 16)
    {
      MtkRectangle extents = mtk_region_get_extents (clipped);

      g_clear_pointer (&clipped, mtk_region_unref);
      clipped = mtk_region_create_rectangle (&extents);
      n = 1;
    }
  if (b->dmabuf)
    {
      CoglFramebuffer *dst = cogl_dma_buf_handle_get_framebuffer (b->dmabuf);

      for (i = 0; i < n; i++)
        {
          MtkRectangle r = mtk_region_get_rectangle (clipped, i);
          g_autoptr (GError) error = NULL;

          if (!cogl_framebuffer_blit (source, dst, r.x, r.y, r.x, r.y,
                                      r.width, r.height, &error))
            {
              g_warning ("mutter-rt UI: layer blit: %s", error->message);
              break;
            }
        }
      fence_or_finish (ctx, b->dmabuf, dst);
      return;
    }
  for (i = 0; i < n; i++)
    {
      MtkRectangle r = mtk_region_get_rectangle (clipped, i);
      g_autoptr (CoglBitmap) bitmap = NULL;

      bitmap = cogl_bitmap_new_for_data (ctx, r.width, r.height,
                                         COGL_PIXEL_FORMAT_BGRA_8888_PRE,
                                         b->stride,
                                         b->data + (size_t) r.y * b->stride + r.x * 4);
      cogl_framebuffer_read_pixels_into_bitmap (source, r.x, r.y,
                                                COGL_READ_PIXELS_COLOR_BUFFER,
                                                bitmap);
    }
}

/* ---- layers (2c) ---- */

/* DAMAGE of SOURCE (framebuffer coordinates, NULL: none new) to the core:
 * into a free buffer (each buffer is brought up to date: what changed
 * since it was filled last), attached with the damage not shown yet */
/* fills a free buffer with LAYER's damage not shown yet (DAMAGE added) from
 * SOURCE; the buffer, busy, and *OUT_DAMAGE, what changed on it since the
 * layer's last commit; NULL if nothing changed or no buffer is free (the
 * damage stays pending) */
static ShmBuf *
layer_fill (Layer           *layer,
            CoglFramebuffer *source,
            const MtkRegion *damage,
            MtkRegion      **out_damage)
{
  Client *c = layer->client;
  ShmBuf *b = NULL;
  int i;

  if (damage)
    {
      for (i = 0; i < LAYER_BUFFERS; i++)
        {
          if (layer->bufs[i])
            mtk_region_union (layer->bufs[i]->stale, damage);
        }
      mtk_region_union (layer->pending, damage);
    }
  if (layer->source != source)
    g_set_object (&layer->source, source);
  if (mtk_region_is_empty (layer->pending))
    return NULL;

  for (i = 0; i < LAYER_BUFFERS && !b; i++)
    {
      if (layer->bufs[i] && !layer->bufs[i]->busy)
        b = layer->bufs[i];
    }
  for (i = 0; i < LAYER_BUFFERS && !b; i++)
    {
      if (!layer->bufs[i])
        b = layer->bufs[i] = layer_buf_new (c, layer);
    }
  if (!b)
    {
      /* all three with the core: when one comes back */
      meta_topic (META_DEBUG_RENDER,
                  "mutter-rt UI: layer %d: all %d buffers with the core, "
                  "the frame waits for one", layer->monitor, LAYER_BUFFERS);
      layer->waiting_since_us = g_get_monotonic_time ();
      return NULL;
    }

  copy_region (source, b, b->stale);
  g_clear_pointer (&b->stale, mtk_region_unref);
  b->stale = mtk_region_create ();
  b->busy = TRUE;
  *out_damage = layer->pending;
  layer->pending = mtk_region_create ();
  return b;
}

/* the clones the core draws under LAYER, applied with the next commit:
 * only when they changed */
static void
send_clones (Layer  *layer,
             GArray *clones)
{
  struct wl_array array;
  guint i;

  if (!clones)
    return;
  if (layer->sent_clones->len == clones->len &&
      memcmp (layer->sent_clones->data, clones->data,
              clones->len * sizeof (ClonePlacement)) == 0)
    return;
  wl_array_init (&array);
  for (i = 0; i < clones->len; i++)
    {
      ClonePlacement *p = &g_array_index (clones, ClonePlacement, i);
      int32_t *v = wl_array_add (&array, 9 * sizeof (int32_t));

      v[0] = (int32_t) p->id;
      v[1] = (int32_t) lroundf (p->x1 * 256.f);
      v[2] = (int32_t) lroundf (p->y1 * 256.f);
      v[3] = (int32_t) lroundf (p->x2 * 256.f);
      v[4] = (int32_t) lroundf (p->y2 * 256.f);
      v[5] = p->cx1;
      v[6] = p->cy1;
      v[7] = p->cx2;
      v[8] = p->cy2;
    }
  mutter_rt_layer_v1_set_clones (layer->layer, &array);
  wl_array_release (&array);
  g_array_set_size (layer->sent_clones, 0);
  g_array_append_vals (layer->sent_clones, clones->data, clones->len);
}

/* B (layer_fill) with DAMAGE (taken) to the core */
static void
layer_commit (Layer     *layer,
              ShmBuf    *b,
              MtkRegion *damage)
{
  int i, n;

  wl_surface_attach (layer->surface, b->buffer, 0, 0);
  n = mtk_region_num_rectangles (damage);
  for (i = 0; i < n; i++)
    {
      MtkRectangle r = mtk_region_get_rectangle (damage, i);

      wl_surface_damage_buffer (layer->surface, r.x, r.y, r.width, r.height);
    }
  mtk_region_unref (damage);
  send_clones (layer, layer->next_clones ? layer->next_clones : layer->clones);
  layer->next_clones = NULL;
  wl_surface_commit (layer->surface);
  layer->attached = TRUE;
  flush (layer->client);
}

static void
layer_deliver (Layer           *layer,
               CoglFramebuffer *source,
               const MtkRegion *damage)
{
  MtkRegion *changed = NULL;
  ShmBuf *b = layer_fill (layer, source, damage, &changed);

  if (b)
    layer_commit (layer, b, changed);
}

static void
set_input_region (Layer     *layer,
                  MtkRegion *region)
{
  Client *c = layer->client;
  struct wl_region *wl_region;
  int i, n;

  if (layer->input && mtk_region_equal (layer->input, region))
    return;
  g_clear_pointer (&layer->input, mtk_region_unref);
  layer->input = mtk_region_ref (region);
  wl_region = wl_compositor_create_region (c->wl_compositor);
  n = mtk_region_num_rectangles (region);
  for (i = 0; i < n; i++)
    {
      MtkRectangle r = mtk_region_get_rectangle (region, i);

      wl_region_add (wl_region, r.x, r.y, r.width, r.height);
    }
  wl_surface_set_input_region (layer->surface, wl_region);
  wl_region_destroy (wl_region);
}

static void
add_reactive (ClutterActor *actor,
              ClutterActor *skip1,
              ClutterActor *skip2,
              MtkRegion    *region)
{
  ClutterActorIter iter;
  ClutterActor *child;

  if (actor == skip1 || actor == skip2 || !clutter_actor_is_mapped (actor))
    return;
  if (clutter_actor_get_reactive (actor) && !CLUTTER_IS_STAGE (actor))
    {
      graphene_rect_t e;
      MtkRectangle r;

      clutter_actor_get_transformed_extents (actor, &e);
      r.x = (int) floorf (e.origin.x);
      r.y = (int) floorf (e.origin.y);
      r.width = (int) ceilf (e.origin.x + e.size.width) - r.x;
      r.height = (int) ceilf (e.origin.y + e.size.height) - r.y;
      if (r.width > 0 && r.height > 0)
        mtk_region_union_rectangle (region, &r);
    }
  clutter_actor_iter_init (&iter, actor);
  while (clutter_actor_iter_next (&iter, &child))
    add_reactive (child, skip1, skip2, region);
}

/* where the UI takes pointer input on its above layer: its reactive
 * actors (not the windows') */
static void
update_input_region (Layer *layer)
{
  Client *c = layer->client;
  MetaDisplay *display = client_display (c);
  MetaBackend *backend = meta_context_get_backend (c->context);
  ClutterActor *stage = meta_backend_get_stage (backend);
  g_autoptr (MtkRegion) region = mtk_region_create ();

  if (c->modal)
    return;  /* the core sends all input while modal */
  add_reactive (stage, meta_compositor_get_window_group (display->compositor),
                meta_compositor_get_top_window_group (display->compositor), region);
  mtk_region_intersect_rectangle (region, &layer->rect);
  mtk_region_translate (region, -layer->rect.x, -layer->rect.y);
  set_input_region (layer, region);
}

static Layer *
find_layer (Client             *c,
            int                 position,
            const MtkRectangle *rect)
{
  guint i;

  for (i = 0; c->layers && i < c->layers->len; i++)
    {
      Layer *layer = g_ptr_array_index (c->layers, i);

      if (layer->position == position && mtk_rectangle_equal (&layer->rect, rect))
        return layer;
    }
  return NULL;
}

/*
 * The UI's frames are shown by the core. A view's frame is presented to the
 * view's frame clock (meta_stage_view_defer_fake_swap) when the core has
 * taken it: the frame callback of the above layer's commit, which the core
 * sends right after the frame of its own that painted the commit (or the
 * next, for a commit too late for that one). Not at a virtual vblank of the
 * UI's own, whose phase has nothing to do with the core's: a frame done in
 * time for the core but after the UI's vblank cost a refresh (see
 * meta-stage-view.c). Not at the core's presentation either (its
 * presentation feedback): that comes at the core's vblank, after the core's
 * own frame, and a UI starting its next frame only then had too little of
 * the refresh left at 144 Hz (half the frames, measured). The presentation
 * is told META_RT_UI_CORE_LEAD_US before the callback came: the frame clock
 * aims to be done 1 ms (clutter's constant) before the next presentation,
 * and the core's next frame takes the layers about when this callback came
 * plus a refresh.
 */
typedef struct
{
  Client *client;
  MtkRectangle rect;
  int64_t frame_counter;
} LayerFrame;

static ClutterStageView *
view_at (Client             *c,
         const MtkRectangle *rect)
{
  MetaBackend *backend = meta_context_get_backend (c->context);
  ClutterStage *stage = CLUTTER_STAGE (meta_backend_get_stage (backend));
  GList *l;

  for (l = clutter_stage_peek_stage_views (stage); l; l = l->next)
    {
      MtkRectangle view_rect;

      clutter_stage_view_get_layout (l->data, &view_rect);
      if (mtk_rectangle_equal (&view_rect, rect))
        return l->data;
    }
  return NULL;
}

static gboolean request_layer_frame (Layer   *layer,
                                     int64_t  frame_counter);

/*
 * The flip queue: with the UI's frames pipelined (triple buffering), a frame
 * done while the one before is still at the core waits for the core to take
 * that one, as a display's flip queue holds a frame for the next vblank; its
 * pixels are copied at once (the view's framebuffer is painted over by the
 * next frame), the commit waits. Committed at once, it replaced the one
 * before before the core took it: the core showed one of the two, the frame
 * clock took the second as presented a refresh early, and the UI fell into
 * a rhythm of two frames every other refresh (measured at 60 Hz: overview
 * transitions at half the rate).
 */
static void
flip_queue_taken (Layer *layer)
{
  int64_t counter = layer->queued_counter;
  ShmBuf *b = layer->queued;
  MtkRegion *damage = layer->queued_damage;

  layer->in_flight = FALSE;
  if (counter < 0)
    return;
  layer->queued_counter = -1;
  layer->queued = NULL;
  layer->queued_damage = NULL;
  /* the frame callback rides the commit of the frame's buffer */
  layer->in_flight = request_layer_frame (layer, counter);
  if (!b)
    {
      b = layer_fill (layer, layer->source, NULL, &damage);
      /* a copy of a frame whose ready time was given (its own fence) */
      g_clear_fd (&layer->client->frame_fence_fd, NULL);
    }
  if (b)
    {
      layer->next_clones = layer->queued_clones;
      layer_commit (layer, b, damage);
    }
  else
    {
      /* no buffer yet: the callback comes at the core's next frame */
      wl_surface_commit (layer->surface);
      flush (layer->client);
    }
}

static void
layer_frame_done (void               *data,
                  struct wl_callback *callback,
                  uint32_t            time_ms)
{
  LayerFrame *lf = data;
  Client *c = lf->client;
  ClutterStageView *view = view_at (c, &lf->rect);

  wl_callback_destroy (callback);
  if (view && META_IS_STAGE_VIEW (view))
    meta_stage_view_present_deferred (META_STAGE_VIEW (view), lf->frame_counter,
                                      g_get_monotonic_time () -
                                      META_RT_UI_CORE_LEAD_US);
  {
    Layer *layer = find_layer (c, MUTTER_RT_UI_V1_LAYER_POSITION_ABOVE, &lf->rect);

    if (layer && layer->in_flight)
      flip_queue_taken (layer);
  }
  g_free (lf);
}

static const struct wl_callback_listener layer_frame_listener = {
  layer_frame_done,
};

/* the core taking LAYER's next commit (frame FRAME_COUNTER of its view)
 * presents the frame */
static gboolean
request_layer_frame (Layer   *layer,
                     int64_t  frame_counter)
{
  Client *c = layer->client;
  LayerFrame *lf;

  lf = g_new0 (LayerFrame, 1);
  lf->client = c;
  lf->rect = layer->rect;
  lf->frame_counter = frame_counter;
  wl_callback_add_listener (wl_surface_frame (layer->surface), &layer_frame_listener, lf);
  return TRUE;
}

/* the frame's clones: those painted in it, and the ones before it outside
 * what it redrew (a clone no longer painted inside the redrawn region is
 * gone) */
static void
layer_update_clones (Layer           *layer,
                     const MtkRegion *redrawn)
{
  g_autoptr (GArray) clones = NULL;
  guint i;

  clones = g_array_new (FALSE, FALSE, sizeof (ClonePlacement));
  for (i = 0; i < layer->clones->len; i++)
    {
      ClonePlacement *p = &g_array_index (layer->clones, ClonePlacement, i);
      MtkRectangle r = { p->cx1, p->cy1, p->cx2 - p->cx1, p->cy2 - p->cy1 };

      if (mtk_region_contains_rectangle (redrawn, &r) == MTK_REGION_OVERLAP_OUT)
        g_array_append_val (clones, *p);
    }
  for (i = 0; i < layer->painting->len; i++)
    {
      ClonePlacement *p = &g_array_index (layer->painting, ClonePlacement, i);
      guint j;

      for (j = 0; j < clones->len; j++)
        {
          if (memcmp (&g_array_index (clones, ClonePlacement, j), p, sizeof (*p)) == 0)
            break;
        }
      if (j == clones->len)
        g_array_append_val (clones, *p);
    }
  g_array_set_size (layer->painting, 0);
  /* a Wayland message is at most 4096 bytes: more clones than fit (never
   * seen) keep only the newest */
  if (clones->len > MAX_CLONES)
    g_array_remove_range (clones, 0, clones->len - MAX_CLONES);
  g_array_set_size (layer->clones, 0);
  g_array_append_vals (layer->clones, clones->data, clones->len);
}

/* the stage's frame on VIEW, painted: the above layer */
typedef struct
{
  MetaStageView *view;
  int64_t frame_counter;
} FrameFence;

static void
frame_fence_free (gpointer data)
{
  FrameFence *ff = data;

  g_object_unref (ff->view);
  g_free (ff);
}

static gboolean
frame_fence_signalled (int          fd,
                       GIOCondition condition,
                       gpointer     user_data)
{
  FrameFence *ff = user_data;

  meta_stage_view_set_frame_ready (ff->view, ff->frame_counter,
                                   g_get_monotonic_time ());
  close (fd);
  return G_SOURCE_REMOVE;
}

/* the frame FRAME_COUNTER of VIEW, about to be deferred: its copy's fence
 * (if any) gives its ready time (meta_stage_view_set_frame_ready) */
static void
watch_frame_fence (Client           *c,
                   ClutterStageView *view,
                   int64_t           frame_counter)
{
  FrameFence *ff;

  if (c->frame_fence_fd < 0 || !META_IS_STAGE_VIEW (view))
    {
      g_clear_fd (&c->frame_fence_fd, NULL);
      return;
    }
  ff = g_new0 (FrameFence, 1);
  ff->view = g_object_ref (META_STAGE_VIEW (view));
  ff->frame_counter = frame_counter;
  meta_stage_view_set_next_frame_fenced (META_STAGE_VIEW (view));
  g_unix_fd_add_full (G_PRIORITY_HIGH, g_steal_fd (&c->frame_fence_fd), G_IO_IN,
                      frame_fence_signalled, ff, frame_fence_free);
}

static gboolean
ui_swap_hook (ClutterStageView *view,
              CoglFramebuffer  *framebuffer,
              const MtkRegion  *swap_region,
              int64_t           frame_counter)
{
  Client *c = the_client;
  MtkRectangle view_rect;
  Layer *layer;
  g_autoptr (MtkRegion) full = NULL;
  gboolean paced;

  if (!c || !c->ui)
    return FALSE;
  clutter_stage_view_get_layout (view, &view_rect);
  layer = find_layer (c, MUTTER_RT_UI_V1_LAYER_POSITION_ABOVE, &view_rect);
  if (!layer)
    return FALSE;
  update_input_region (layer);
  if (mtk_region_is_empty (swap_region))
    {
      full = mtk_region_create_rectangle (&(MtkRectangle) {
        0, 0,
        cogl_framebuffer_get_width (framebuffer),
        cogl_framebuffer_get_height (framebuffer),
      });
      swap_region = full;
    }
  layer_update_clones (layer, swap_region);
  if (layer->in_flight && layer->queued_counter < 0)
    {
      /* the one before is at the core: this one waits (flip_queue_taken) */
      MtkRegion *damage = NULL;

      g_array_set_size (layer->queued_clones, 0);
      g_array_append_vals (layer->queued_clones, layer->clones->data, layer->clones->len);

      layer->queued = layer_fill (layer, framebuffer, swap_region, &damage);
      layer->queued_damage = damage;
      layer->queued_counter = frame_counter;
      watch_frame_fence (c, view, frame_counter);
      /* an input region change */
      wl_surface_commit (layer->surface);
      flush (c);
      return TRUE;
    }
  layer_deliver (layer, framebuffer, swap_region);
  paced = request_layer_frame (layer, frame_counter);
  layer->in_flight = paced;
  if (paced)
    watch_frame_fence (c, view, frame_counter);
  else
    g_clear_fd (&c->frame_fence_fd, NULL);
  /* an input region change without a new buffer */
  wl_surface_commit (layer->surface);
  flush (c);
  return paced;
}

/* the window group alone: the below layer */
static void
render_below (Layer *layer)
{
  Client *c = layer->client;
  MetaDisplay *display = client_display (c);
  MetaBackend *backend = meta_context_get_backend (c->context);
  ClutterActor *stage = meta_backend_get_stage (backend);
  ClutterActor *window_group = meta_compositor_get_window_group (display->compositor);
  CoglFramebuffer *fb;
  g_autoptr (MtkRegion) full = NULL;

  if (!clutter_actor_is_mapped (window_group))
    {
      if (layer->attached)
        {
          wl_surface_attach (layer->surface, NULL, 0, 0);
          wl_surface_commit (layer->surface);
          layer->attached = FALSE;
          flush (c);
        }
      return;
    }
  if (!layer->offscreen)
    {
      ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
      CoglContext *ctx = clutter_backend_get_cogl_context (clutter_backend);
      g_autoptr (CoglTexture) texture = NULL;
      g_autoptr (GError) error = NULL;

      texture = cogl_texture_2d_new_with_size (ctx, layer->rect.width,
                                               layer->rect.height);
      layer->offscreen = cogl_offscreen_new_with_texture (texture);
      if (!cogl_framebuffer_allocate (COGL_FRAMEBUFFER (layer->offscreen), &error))
        {
          g_warning ("mutter-rt UI: below layer: %s", error->message);
          g_clear_object (&layer->offscreen);
          return;
        }
    }
  fb = COGL_FRAMEBUFFER (layer->offscreen);
  meta_rt_ui_set_below_pass (TRUE);
  clutter_stage_paint_actor_to_framebuffer (CLUTTER_STAGE (stage), window_group,
                                            fb, &layer->rect, 1.0f,
                                            CLUTTER_PAINT_FLAG_CLEAR |
                                            CLUTTER_PAINT_FLAG_NO_CURSORS);
  meta_rt_ui_set_below_pass (FALSE);
  full = mtk_region_create_rectangle (&(MtkRectangle) {
    0, 0, layer->rect.width, layer->rect.height,
  });
  layer_deliver (layer, fb, full);
  /* no frame clock waits for it */
  g_clear_fd (&c->frame_fence_fd, NULL);
}

static void
layer_free (Layer *layer)
{
  int i;

  for (i = 0; i < LAYER_BUFFERS; i++)
    shm_buf_free (layer->bufs[i]);
  if (layer->layer)
    mutter_rt_layer_v1_destroy (layer->layer);
  if (layer->surface)
    wl_surface_destroy (layer->surface);
  g_clear_object (&layer->offscreen);
  g_clear_object (&layer->source);
  g_clear_pointer (&layer->pending, mtk_region_unref);
  g_clear_pointer (&layer->queued_damage, mtk_region_unref);
  g_clear_pointer (&layer->input, mtk_region_unref);
  g_array_unref (layer->painting);
  g_array_unref (layer->clones);
  g_array_unref (layer->queued_clones);
  g_array_unref (layer->sent_clones);
  if (layer->client->pointer_layer == layer)
    layer->client->pointer_layer = NULL;
  g_free (layer);
}

static Layer *
layer_new (Client             *c,
           int                 monitor,
           int                 position,
           const MtkRectangle *rect)
{
  Layer *layer = g_new0 (Layer, 1);
  g_autoptr (MtkRegion) empty = mtk_region_create ();

  layer->client = c;
  layer->monitor = monitor;
  layer->position = position;
  layer->queued_counter = -1;
  layer->rect = *rect;
  layer->pending = mtk_region_create ();
  layer->painting = g_array_new (FALSE, FALSE, sizeof (ClonePlacement));
  layer->clones = g_array_new (FALSE, FALSE, sizeof (ClonePlacement));
  layer->queued_clones = g_array_new (FALSE, FALSE, sizeof (ClonePlacement));
  layer->sent_clones = g_array_new (FALSE, FALSE, sizeof (ClonePlacement));
  layer->surface = wl_compositor_create_surface (c->wl_compositor);
  set_input_region (layer, empty);
  layer->layer = mutter_rt_ui_v1_get_layer (c->ui, layer->surface,
                                            (uint32_t) monitor, (uint32_t) position);
  return layer;
}

/* a below and an above layer on each monitor */
static void
rebuild_layers (Client *c)
{
  MetaBackend *backend = meta_context_get_backend (c->context);
  MetaMonitorManager *monitor_manager = meta_backend_get_monitor_manager (backend);
  GList *l;
  int i = 0;

  if (!c->ui || !c->wl_compositor || !c->shm)
    return;
  g_ptr_array_set_size (c->layers, 0);
  for (l = meta_monitor_manager_get_logical_monitors (monitor_manager); l; l = l->next, i++)
    {
      MtkRectangle rect = meta_logical_monitor_get_layout (l->data);

      g_ptr_array_add (c->layers,
                       layer_new (c, i, MUTTER_RT_UI_V1_LAYER_POSITION_BELOW, &rect));
      g_ptr_array_add (c->layers,
                       layer_new (c, i, MUTTER_RT_UI_V1_LAYER_POSITION_ABOVE, &rect));
    }
  c->below_dirty = TRUE;
  /* everything once */
  clutter_actor_queue_redraw (meta_backend_get_stage (backend));
  flush (c);
}

static void
ui_monitors_changed_cb (MetaMonitorManager *monitor_manager,
                        Client             *c)
{
  rebuild_layers (c);
}

/* a redraw of an actor in the window group: the below layer (unless it is
 * a window's: the core draws windows), never the stage's frame */
static gboolean
ui_redraw_hook (ClutterStage *stage,
                ClutterActor *actor,
                gpointer      user_data)
{
  Client *c = user_data;
  MetaDisplay *display = client_display (c);
  ClutterActor *window_group = meta_compositor_get_window_group (display->compositor);
  ClutterActor *top_window_group = meta_compositor_get_top_window_group (display->compositor);
  gboolean in_window = FALSE;
  ClutterActor *a;

  for (a = actor; a; a = clutter_actor_get_parent (a))
    {
      if (META_IS_WINDOW_ACTOR (a))
        in_window = TRUE;
      if (a == window_group)
        {
          if (!in_window)
            c->below_dirty = TRUE;
          return TRUE;
        }
      if (a == top_window_group)
        return TRUE;
    }
  return FALSE;
}

static void
window_group_mapped_cb (ClutterActor *window_group,
                        GParamSpec   *pspec,
                        Client       *c)
{
  MetaBackend *backend = meta_context_get_backend (c->context);

  c->below_dirty = TRUE;
  clutter_stage_schedule_update (CLUTTER_STAGE (meta_backend_get_stage (backend)));
}

/* ---- window content for clones (2d) ---- */

static MetaWindowActor *
mirror_actor (Client   *c,
              uint32_t  id)
{
  Win *win = g_hash_table_lookup (c->windows, GUINT_TO_POINTER (id));

  if (!win || !win->window)
    return NULL;
  return meta_window_actor_from_window (win->window);
}

/*
 * The core draws the content of window clones.
 * A clone painted into an above layer's view, axis aligned, paints a hole
 * instead of the window: the layer's pixels there are what is under the
 * clone times one minus the clone's alpha (DST * (1 - SRC_ALPHA), the
 * clone's opacity included), and the clone's place in the layer goes to
 * the core with the frame's commit (ClonePlacement, mutter_rt_layer_v1.
 * set_clones). The core draws the window's current buffer there, below the
 * layer, unpremultiplied and opaque: over an opaque backdrop that is
 * exactly the clone drawn over it, while what is above the clone (icons,
 * close buttons) stays above. The UI no longer redraws for new content of
 * a window shown only as holes: its frames stop while only windows change
 * (the overview with a video playing), and so do its stalls (GJS's garbage
 * collection) show there. Elsewhere (screenshots, offscreen effects,
 * rotated clones) the clone is painted as before. On by default since the
 * A/B on the real pipeline (docs/rt-compositor.md).
 */
#define META_TYPE_RT_WINDOW_CONTENT (meta_rt_window_content_get_type ())
G_DECLARE_FINAL_TYPE (MetaRtWindowContent, meta_rt_window_content,
                      META, RT_WINDOW_CONTENT, GObject)

struct _MetaRtWindowContent
{
  GObject parent;

  uint32_t id;
  CoglTexture *texture;
  gboolean reusable;
  gboolean only_holes;           /* painted, and only as holes, since the texture changed */
};

static void meta_rt_window_content_iface_init (ClutterContentInterface *iface);

G_DEFINE_TYPE_WITH_CODE (MetaRtWindowContent, meta_rt_window_content, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (CLUTTER_TYPE_CONTENT,
                                                meta_rt_window_content_iface_init))

static CoglPipelineFilter
cogl_filter (ClutterScalingFilter filter)
{
  switch (filter)
    {
    case CLUTTER_SCALING_FILTER_NEAREST:
      return COGL_PIPELINE_FILTER_NEAREST;
    case CLUTTER_SCALING_FILTER_TRILINEAR:
      return COGL_PIPELINE_FILTER_LINEAR_MIPMAP_LINEAR;
    case CLUTTER_SCALING_FILTER_LINEAR:
    default:
      return COGL_PIPELINE_FILTER_LINEAR;
    }
}

/* the hole of a clone of the window, if it is one the core can draw */
static gboolean
paint_hole (MetaRtWindowContent *wc,
            ClutterActor        *actor,
            ClutterPaintNode    *root,
            ClutterPaintContext *paint_context)
{
  Client *c = the_client;
  ClutterStageView *view = clutter_paint_context_get_stage_view (paint_context);
  CoglFramebuffer *fb = clutter_paint_context_get_framebuffer (paint_context);
  MtkRectangle view_rect;
  ClutterActorBox box;
  ClutterScalingFilter min_filter, mag_filter;
  ClonePlacement placement;
  g_autoptr (CoglPipeline) pipeline = NULL;
  g_autoptr (ClutterPaintNode) node = NULL;
  g_autoptr (GError) error = NULL;
  Layer *layer;
  float out[4];
  int clip[4];
  guint8 opacity;
  CoglColor color;

  if (!c || !clutter_actor_is_in_clone_paint (actor) ||
      !view || fb != clutter_stage_view_get_framebuffer (view))
    return FALSE;
  clutter_stage_view_get_layout (view, &view_rect);
  layer = find_layer (c, MUTTER_RT_UI_V1_LAYER_POSITION_ABOVE, &view_rect);
  if (!layer ||
      cogl_framebuffer_get_width (fb) != view_rect.width ||
      cogl_framebuffer_get_height (fb) != view_rect.height)
    return FALSE;
  clutter_actor_get_content_box (actor, &box);
  /* no place (a degenerate transformation, as a clone of an actor of no
   * size has): the UI paints the clone itself, the core has nothing to
   * draw there */
  if (!cogl_framebuffer_get_window_rectangle (fb, box.x1, box.y1, box.x2, box.y2,
                                              out, clip) ||
      !isfinite (out[0]) || !isfinite (out[1]) ||
      !isfinite (out[2]) || !isfinite (out[3]))
    return FALSE;

  pipeline = cogl_pipeline_new (cogl_framebuffer_get_context (fb));
  cogl_pipeline_set_layer_texture (pipeline, 0, wc->texture);
  clutter_actor_get_content_scaling_filters (actor, &min_filter, &mag_filter);
  cogl_pipeline_set_layer_filters (pipeline, 0, cogl_filter (min_filter),
                                   cogl_filter (mag_filter));
  opacity = clutter_actor_get_paint_opacity (actor);
  cogl_color_init_from_4f (&color, opacity / 255.f, opacity / 255.f,
                           opacity / 255.f, opacity / 255.f);
  cogl_pipeline_set_color (pipeline, &color);
  if (!cogl_pipeline_set_blend (pipeline,
                                "RGBA = ADD (SRC_COLOR * (0), DST_COLOR * (1-SRC_COLOR[A]))",
                                &error))
    {
      g_warning ("mutter-rt UI: clone hole: %s", error->message);
      return FALSE;
    }
  node = clutter_pipeline_node_new (pipeline);
  clutter_paint_node_set_static_name (node, "mutter-rt clone hole");
  clutter_paint_node_add_rectangle (node, &box);
  clutter_paint_node_add_child (root, node);

  /* the clip: what of the clone shows in this view (none: no place; a
   * clone wholly outside the view would never be repainted over and stay) */
  placement = (ClonePlacement) {
    .id = wc->id,
    .x1 = out[0], .y1 = out[1], .x2 = out[2], .y2 = out[3],
    .cx1 = MAX (MAX (clip[0], 0), (int) floorf (out[0])),
    .cy1 = MAX (MAX (clip[1], 0), (int) floorf (out[1])),
    .cx2 = MIN (MIN (clip[2], view_rect.width), (int) ceilf (out[2])),
    .cy2 = MIN (MIN (clip[3], view_rect.height), (int) ceilf (out[3])),
  };
  if (placement.cx1 < placement.cx2 && placement.cy1 < placement.cy2)
    g_array_append_val (layer->painting, placement);
  return TRUE;
}

static void
meta_rt_window_content_paint_content (ClutterContent      *content,
                                      ClutterActor        *actor,
                                      ClutterPaintNode    *root,
                                      ClutterPaintContext *paint_context)
{
  MetaRtWindowContent *wc = META_RT_WINDOW_CONTENT (content);
  ClutterPaintNode *node;

  if (paint_hole (wc, actor, root, paint_context))
    return;
  wc->only_holes = FALSE;
  node = clutter_actor_create_texture_paint_node (actor, wc->texture);
  clutter_paint_node_set_static_name (node, "Texture Content");
  clutter_paint_node_add_child (root, node);
  clutter_paint_node_unref (node);
}

static gboolean
meta_rt_window_content_get_preferred_size (ClutterContent *content,
                                           float          *width,
                                           float          *height)
{
  MetaRtWindowContent *wc = META_RT_WINDOW_CONTENT (content);

  if (width)
    *width = cogl_texture_get_width (wc->texture);
  if (height)
    *height = cogl_texture_get_height (wc->texture);
  return TRUE;
}

static void
meta_rt_window_content_iface_init (ClutterContentInterface *iface)
{
  iface->get_preferred_size = meta_rt_window_content_get_preferred_size;
  iface->paint_content = meta_rt_window_content_paint_content;
}

static void
meta_rt_window_content_finalize (GObject *object)
{
  MetaRtWindowContent *wc = META_RT_WINDOW_CONTENT (object);

  g_clear_object (&wc->texture);
  G_OBJECT_CLASS (meta_rt_window_content_parent_class)->finalize (object);
}

static void
meta_rt_window_content_init (MetaRtWindowContent *wc)
{
}

static void
meta_rt_window_content_class_init (MetaRtWindowContentClass *klass)
{
  G_OBJECT_CLASS (klass)->finalize = meta_rt_window_content_finalize;
}

/* new content of a window: no redraw while its clones are holes only and
 * its size stays (the core draws it) */
static void
window_content_changed (ClutterContent *content,
                        int             old_width,
                        int             old_height)
{
  MetaRtWindowContent *wc = META_RT_WINDOW_CONTENT (content);

  if (wc->only_holes &&
      cogl_texture_get_width (wc->texture) == old_width &&
      cogl_texture_get_height (wc->texture) == old_height)
    return;
  wc->only_holes = TRUE;
  clutter_content_invalidate (content);
}

static void
set_content_texture (ClutterActor *actor,
                     uint32_t      id,
                     CoglTexture  *texture,
                     gboolean      reusable)
{
  g_autoptr (ClutterContent) content = NULL;

  if (the_client)
    {
      ClutterContent *old = clutter_actor_get_content (actor);

      if (old && META_IS_RT_WINDOW_CONTENT (old))
        {
          MetaRtWindowContent *wc = META_RT_WINDOW_CONTENT (old);
          int old_width = cogl_texture_get_width (wc->texture);
          int old_height = cogl_texture_get_height (wc->texture);

          g_set_object (&wc->texture, texture);
          wc->reusable = reusable;
          window_content_changed (old, old_width, old_height);
          return;
        }
      content = g_object_new (META_TYPE_RT_WINDOW_CONTENT, NULL);
      META_RT_WINDOW_CONTENT (content)->id = id;
      META_RT_WINDOW_CONTENT (content)->texture = g_object_ref (texture);
      META_RT_WINDOW_CONTENT (content)->reusable = reusable;
      clutter_actor_set_content (actor, content);
      return;
    }
  content = clutter_texture_content_new_from_texture (texture, NULL);
  if (reusable)
    g_object_set_data (G_OBJECT (content), "mutter-rt-reusable", GINT_TO_POINTER (1));
  clutter_actor_set_content (actor, content);
}

static void
set_content_pixels (Client          *c,
                    uint32_t         id,
                    CoglPixelFormat  format,
                    int              width,
                    int              height,
                    int              stride,
                    const uint8_t   *data)
{
  MetaWindowActor *window_actor = mirror_actor (c, id);
  ClutterActor *actor;
  ClutterContent *content;
  MetaBackend *backend = meta_context_get_backend (c->context);
  CoglContext *ctx =
    clutter_backend_get_cogl_context (meta_backend_get_clutter_backend (backend));
  g_autoptr (CoglTexture) texture = NULL;
  g_autoptr (GError) error = NULL;

  if (!window_actor)
    return;
  actor = CLUTTER_ACTOR (window_actor);
  content = clutter_actor_get_content (actor);
  if (content && META_IS_RT_WINDOW_CONTENT (content) &&
      META_RT_WINDOW_CONTENT (content)->reusable)
    {
      CoglTexture *old = META_RT_WINDOW_CONTENT (content)->texture;

      if (cogl_texture_get_width (old) == width &&
          cogl_texture_get_height (old) == height &&
          cogl_texture_set_region (old, 0, 0, 0, 0, width, height, width, height,
                                   format, stride, data))
        {
          window_content_changed (content, width, height);
          return;
        }
    }
  if (content && CLUTTER_IS_TEXTURE_CONTENT (content) &&
      g_object_get_data (G_OBJECT (content), "mutter-rt-reusable"))
    {
      CoglTexture *old =
        clutter_texture_content_get_texture (CLUTTER_TEXTURE_CONTENT (content));

      if (cogl_texture_get_width (old) == width &&
          cogl_texture_get_height (old) == height &&
          cogl_texture_set_region (old, 0, 0, 0, 0, width, height, width, height,
                                   format, stride, data))
        {
          clutter_content_invalidate (content);
          return;
        }
    }
  texture = cogl_texture_2d_new_from_data (ctx, width, height, format, stride,
                                           data, &error);
  if (!texture)
    {
      meta_topic (META_DEBUG_WAYLAND, "mutter-rt UI: content of %u: %s", id,
                  error->message);
      return;
    }
  set_content_texture (actor, id, texture, TRUE);
}

static void
u_content_shm (void *data, struct mutter_rt_ui_v1 *ui, uint32_t id, int32_t fd,
               int32_t width, int32_t height, int32_t stride, uint32_t format)
{
  Client *c = data;
  size_t size = (size_t) stride * height;
  void *map;

  map = mmap (NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close (fd);
  if (map == MAP_FAILED)
    return;
  set_content_pixels (c, id,
                      format == WL_SHM_FORMAT_XRGB8888 ?
                      COGL_PIXEL_FORMAT_BGRX_8888 : COGL_PIXEL_FORMAT_BGRA_8888_PRE,
                      width, height, stride, map);
  munmap (map, size);
}

static void
u_content_dmabuf_plane (void *data, struct mutter_rt_ui_v1 *ui, int32_t fd,
                        uint32_t offset, uint32_t stride)
{
  Client *c = data;

  if (c->n_dmabuf_planes >= 4)
    {
      close (fd);
      return;
    }
  c->dmabuf_fds[c->n_dmabuf_planes] = fd;
  c->dmabuf_offsets[c->n_dmabuf_planes] = offset;
  c->dmabuf_strides[c->n_dmabuf_planes] = stride;
  c->n_dmabuf_planes++;
}

static void
u_content_dmabuf (void *data, struct mutter_rt_ui_v1 *ui, uint32_t id,
                  int32_t width, int32_t height, uint32_t format,
                  uint32_t modifier_hi, uint32_t modifier_lo)
{
  Client *c = data;
  MetaWindowActor *window_actor = mirror_actor (c, id);
  MetaBackend *backend = meta_context_get_backend (c->context);
  MetaEgl *egl = meta_backend_get_egl (backend);
  CoglContext *ctx =
    clutter_backend_get_cogl_context (meta_backend_get_clutter_backend (backend));
  const MetaFormatInfo *format_info = meta_format_info_from_drm_format (format);
  uint64_t modifiers[4];
  g_autoptr (GError) error = NULL;
  g_autoptr (CoglTexture) texture = NULL;
  EGLDisplay egl_display;
  EGLImageKHR egl_image;
  int i;

  for (i = 0; i < c->n_dmabuf_planes; i++)
    modifiers[i] = ((uint64_t) modifier_hi << 32) | modifier_lo;
  if (!window_actor || !format_info ||
      format_info->multi_texture_format != META_MULTI_TEXTURE_FORMAT_SIMPLE)
    goto out;
  egl_display = cogl_context_get_egl_display (ctx);
  egl_image = meta_egl_create_dmabuf_image (egl, egl_display, width, height, format,
                                            c->n_dmabuf_planes, c->dmabuf_fds,
                                            c->dmabuf_strides, c->dmabuf_offsets,
                                            modifiers, &error);
  if (egl_image == EGL_NO_IMAGE_KHR)
    goto out;
  texture = cogl_texture_2d_new_from_egl_image (ctx, width, height,
                                                format_info->cogl_format, egl_image,
                                                COGL_EGL_IMAGE_FLAG_NO_GET_DATA,
                                                &error);
  meta_egl_destroy_image (egl, egl_display, egl_image, NULL);
  if (texture)
    set_content_texture (CLUTTER_ACTOR (window_actor), id, texture, FALSE);

out:
  if (error)
    meta_topic (META_DEBUG_WAYLAND, "mutter-rt UI: dmabuf content of %u: %s", id,
                error->message);
  for (i = 0; i < c->n_dmabuf_planes; i++)
    close (c->dmabuf_fds[i]);
  c->n_dmabuf_planes = 0;
}

static void
u_content_color (void *data, struct mutter_rt_ui_v1 *ui, uint32_t id,
                 uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
  Client *c = data;
  uint8_t pixel[4] = { b >> 24, g >> 24, r >> 24, a >> 24 };

  set_content_pixels (c, id, COGL_PIXEL_FORMAT_BGRA_8888_PRE, 1, 1, 4, pixel);
}

static void
u_content_none (void *data, struct mutter_rt_ui_v1 *ui, uint32_t id)
{
  Client *c = data;
  MetaWindowActor *window_actor = mirror_actor (c, id);

  if (window_actor)
    clutter_actor_set_content (CLUTTER_ACTOR (window_actor), NULL);
}

/* clones of mirrors want the window's content: subscribed while any is
 * shown */
static void
check_clones (Client *c)
{
  guint i;

  for (i = 0; i < c->order->len; i++)
    {
      Win *win = g_ptr_array_index (c->order, i);
      MetaWindowActor *window_actor;
      gboolean want, have;

      if (!win->window || win->removed)
        continue;
      window_actor = meta_window_actor_from_window (win->window);
      if (!window_actor)
        continue;
      want = clutter_actor_has_mapped_clones (CLUTTER_ACTOR (window_actor));
      have = g_hash_table_contains (c->subscribed, GUINT_TO_POINTER (win->id));
      if (want && !have)
        {
          g_hash_table_add (c->subscribed, GUINT_TO_POINTER (win->id));
          mutter_rt_ui_v1_subscribe_content (c->ui, win->id);
        }
      else if (!want && have)
        {
          g_hash_table_remove (c->subscribed, GUINT_TO_POINTER (win->id));
          mutter_rt_ui_v1_unsubscribe_content (c->ui, win->id);
        }
    }
}

static void
stage_after_update_cb (ClutterStage     *stage,
                       ClutterStageView *view,
                       ClutterFrame     *frame,
                       Client           *c)
{
  guint i;

  if (!c->ui)
    return;
  check_clones (c);
  if (c->below_dirty)
    {
      c->below_dirty = FALSE;
      for (i = 0; i < c->layers->len; i++)
        {
          Layer *layer = g_ptr_array_index (c->layers, i);

          if (layer->position == MUTTER_RT_UI_V1_LAYER_POSITION_BELOW)
            render_below (layer);
        }
    }
  flush (c);
}

/* ---- modal and the core's events (2e) ---- */

static void
send_modal (Client *c)
{
  MetaBackend *backend = meta_context_get_backend (c->context);
  ClutterStage *stage = CLUTTER_STAGE (meta_backend_get_stage (backend));
  gboolean grabbed = clutter_stage_get_grab_actor (stage) != NULL;

  c->modal = grabbed;
  if (!c->ui)
    return;
  mutter_rt_ui_v1_set_modal (c->ui, grabbed);
  flush (c);
}

static void
stage_grab_cb (GObject    *stage,
               GParamSpec *pspec,
               Client     *c)
{
  g_clear_handle_id (&c->modal_answer_id, g_source_remove);
  send_modal (c);
}

static gboolean
modal_answer_cb (gpointer user_data)
{
  Client *c = user_data;

  c->modal_answer_id = 0;
  send_modal (c);
  return G_SOURCE_REMOVE;
}

/* the core made the UI modal for an event: answer once it has been
 * handled (the keys come through the virtual keyboard, asynchronously) */
static void
schedule_modal_answer (Client *c)
{
  g_clear_handle_id (&c->modal_answer_id, g_source_remove);
  c->modal_answer_id = g_timeout_add (300, modal_answer_cb, c);
}

static void
u_keybinding (void *data, struct mutter_rt_ui_v1 *ui, const char *name,
              uint32_t timestamp, uint32_t window_id, struct wl_array *keys)
{
  Client *c = data;

  meta_topic (META_DEBUG_KEYBINDINGS, "mutter-rt UI: the core sends binding %s", name);
  schedule_modal_answer (c);
}

static void
u_overlay_key (void *data, struct mutter_rt_ui_v1 *ui, uint32_t timestamp)
{
  Client *c = data;

  g_signal_emit_by_name (client_display (c), "overlay-key");
  schedule_modal_answer (c);
}

static void
u_window_menu (void *data, struct mutter_rt_ui_v1 *ui, uint32_t window_id,
               uint32_t menu, int32_t x, int32_t y)
{
  Client *c = data;
  Win *win = g_hash_table_lookup (c->windows, GUINT_TO_POINTER (window_id));
  MetaDisplay *display = client_display (c);

  if (win && win->window)
    meta_compositor_show_window_menu (display->compositor, win->window,
                                      (MetaWindowMenuType) menu, x, y);
  schedule_modal_answer (c);
}

static void u_pointer_origin (void *data, struct mutter_rt_ui_v1 *ui,
                              wl_fixed_t x, wl_fixed_t y,
                              wl_fixed_t dx, wl_fixed_t dy);

static const struct mutter_rt_ui_v1_listener ui_listener = {
  .keybinding = u_keybinding,
  .overlay_key = u_overlay_key,
  .window_menu = u_window_menu,
  .content_shm = u_content_shm,
  .content_dmabuf_plane = u_content_dmabuf_plane,
  .content_dmabuf = u_content_dmabuf,
  .content_color = u_content_color,
  .content_none = u_content_none,
  .pointer_origin = u_pointer_origin,
};

/* ---- input from the core (2e) ---- */

static Layer *
layer_for_surface (Client            *c,
                   struct wl_surface *surface)
{
  guint i;

  for (i = 0; i < c->layers->len; i++)
    {
      Layer *layer = g_ptr_array_index (c->layers, i);

      if (layer->surface == surface)
        return layer;
    }
  return NULL;
}

static uint64_t
now_us (void)
{
  return (uint64_t) g_get_monotonic_time ();
}

static void
set_pointer_position (Client *c,
                      double  x,
                      double  y)
{
  MetaBackend *backend = meta_context_get_backend (c->context);

  /* no motion, no event */
  clutter_seat_init_pointer_position (meta_backend_get_default_seat (backend),
                                      (float) x, (float) y);
}

/* the motion behind the pointer's position (hot corners): done here as the
 * core's pointer did it; wl_pointer's position is the one that counts */
static void
u_pointer_origin (void *data, struct mutter_rt_ui_v1 *ui,
                  wl_fixed_t x, wl_fixed_t y, wl_fixed_t dx, wl_fixed_t dy)
{
  Client *c = data;

  if (!c->pointer_layer || !c->vpointer)
    return;
  set_pointer_position (c, wl_fixed_to_double (x), wl_fixed_to_double (y));
  clutter_virtual_input_device_notify_relative_motion (c->vpointer, now_us (),
                                                       wl_fixed_to_double (dx),
                                                       wl_fixed_to_double (dy));
}

static void
pointer_to (Client     *c,
            wl_fixed_t  sx,
            wl_fixed_t  sy)
{
  if (!c->pointer_layer || !c->vpointer)
    return;
  clutter_virtual_input_device_notify_absolute_motion (c->vpointer, now_us (),
                                                       c->pointer_layer->rect.x +
                                                       wl_fixed_to_double (sx),
                                                       c->pointer_layer->rect.y +
                                                       wl_fixed_to_double (sy));
}

static void
update_cursor (Client *c)
{
  MetaBackend *backend = meta_context_get_backend (c->context);
  MetaCursorTracker *tracker = meta_backend_get_cursor_tracker (backend);
  CoglTexture *texture;
  ShmBuf *b;
  int hot_x, hot_y, width, height;

  if (!c->pointer || !c->pointer_layer)
    return;
  texture = meta_cursor_tracker_get_sprite (tracker);
  if (!texture)
    {
      wl_pointer_set_cursor (c->pointer, c->pointer_serial, NULL, 0, 0);
      flush (c);
      return;
    }
  meta_cursor_tracker_get_hot (tracker, &hot_x, &hot_y);
  width = cogl_texture_get_width (texture);
  height = cogl_texture_get_height (texture);
  b = shm_buf_new (c, NULL, width, height);
  if (!b)
    return;
  cogl_texture_get_data (texture, COGL_PIXEL_FORMAT_BGRA_8888_PRE, b->stride, b->data);
  if (!c->cursor_surface)
    c->cursor_surface = wl_compositor_create_surface (c->wl_compositor);
  wl_surface_attach (c->cursor_surface, b->buffer, 0, 0);
  wl_surface_damage_buffer (c->cursor_surface, 0, 0, width, height);
  wl_surface_commit (c->cursor_surface);
  wl_pointer_set_cursor (c->pointer, c->pointer_serial, c->cursor_surface,
                         hot_x, hot_y);
  /* the core has its own copy (shm cursors are uploaded at commit) */
  shm_buf_free (c->cursor_buf);
  c->cursor_buf = b;
  flush (c);
}

static void
cursor_changed_cb (MetaCursorTracker *tracker,
                   Client            *c)
{
  update_cursor (c);
}

static void
p_enter (void *data, struct wl_pointer *pointer, uint32_t serial,
         struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
  Client *c = data;

  c->pointer_layer = layer_for_surface (c, surface);
  c->pointer_serial = serial;
  /* The UI's pointer waited elsewhere (p_leave): the way from there is no
   * motion of the user's, it must not run into a barrier (it opened the
   * overview from the left edge). The real one follows: pointer_origin */
  if (c->pointer_layer && c->vpointer)
    set_pointer_position (c, c->pointer_layer->rect.x + wl_fixed_to_double (sx),
                          c->pointer_layer->rect.y + wl_fixed_to_double (sy));
  pointer_to (c, sx, sy);
  update_cursor (c);
}

static void
p_leave (void *data, struct wl_pointer *pointer, uint32_t serial,
         struct wl_surface *surface)
{
  Client *c = data;
  Layer *layer = c->pointer_layer;
  static const float at[] = { 0.5f, 0.25f, 0.75f, 0.125f, 0.875f };
  guint i, j;

  c->pointer_layer = NULL;
  /* The core's pointer went off the layer's input region (onto a window):
   * the UI's goes to a point of the layer outside that region too, so
   * that the shell's actors under its last position get their leave
   * (hover, the dock's labels); it would stay on them otherwise. */
  if (!layer || !c->vpointer)
    return;
  for (i = 0; i < G_N_ELEMENTS (at); i++)
    for (j = 0; j < G_N_ELEMENTS (at); j++)
      {
        int x = (int) (layer->rect.width * at[i]);
        int y = (int) (layer->rect.height * at[j]);

        if (layer->input && mtk_region_contains_point (layer->input, x, y))
          continue;
        clutter_virtual_input_device_notify_absolute_motion (c->vpointer, now_us (),
                                                             layer->rect.x + x,
                                                             layer->rect.y + y);
        return;
      }
}

static void
p_motion (void *data, struct wl_pointer *pointer, uint32_t time,
          wl_fixed_t sx, wl_fixed_t sy)
{
  pointer_to (data, sx, sy);
}

static void
p_button (void *data, struct wl_pointer *pointer, uint32_t serial,
          uint32_t time, uint32_t button, uint32_t state)
{
  Client *c = data;

  if (!c->vpointer)
    return;
  /* wl_pointer has evdev codes, the virtual device takes Clutter's */
  clutter_virtual_input_device_notify_button (c->vpointer, now_us (),
                                              meta_evdev_button_to_clutter (button),
                                              state == WL_POINTER_BUTTON_STATE_PRESSED ?
                                              CLUTTER_BUTTON_STATE_PRESSED :
                                              CLUTTER_BUTTON_STATE_RELEASED);
}

static void
p_axis (void *data, struct wl_pointer *pointer, uint32_t time,
        uint32_t axis, wl_fixed_t value)
{
  Client *c = data;

  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
    c->scroll_dy += wl_fixed_to_double (value) / 10.0;
  else
    c->scroll_dx += wl_fixed_to_double (value) / 10.0;
}

static void
p_frame (void *data, struct wl_pointer *pointer)
{
  Client *c = data;
  ClutterScrollFinishFlags finish = CLUTTER_SCROLL_FINISHED_NONE;

  if (c->scroll_stop_x)
    finish |= CLUTTER_SCROLL_FINISHED_HORIZONTAL;
  if (c->scroll_stop_y)
    finish |= CLUTTER_SCROLL_FINISHED_VERTICAL;
  if (c->vpointer && (c->scroll_dx != 0 || c->scroll_dy != 0 || finish))
    clutter_virtual_input_device_notify_scroll_continuous (c->vpointer, now_us (),
                                                           c->scroll_dx, c->scroll_dy,
                                                           c->scroll_source, finish);
  c->scroll_dx = c->scroll_dy = 0;
  c->scroll_stop_x = c->scroll_stop_y = FALSE;
  c->scroll_source = CLUTTER_SCROLL_SOURCE_WHEEL;
}

static void
p_axis_source (void *data, struct wl_pointer *pointer, uint32_t source)
{
  Client *c = data;

  switch (source)
    {
    case WL_POINTER_AXIS_SOURCE_FINGER:
      c->scroll_source = CLUTTER_SCROLL_SOURCE_FINGER;
      break;
    case WL_POINTER_AXIS_SOURCE_CONTINUOUS:
      c->scroll_source = CLUTTER_SCROLL_SOURCE_CONTINUOUS;
      break;
    default:
      c->scroll_source = CLUTTER_SCROLL_SOURCE_WHEEL;
      break;
    }
}

static void
p_axis_stop (void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis)
{
  Client *c = data;

  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
    c->scroll_stop_y = TRUE;
  else
    c->scroll_stop_x = TRUE;
}

static void
p_axis_discrete (void *data, struct wl_pointer *pointer, uint32_t axis,
                 int32_t discrete)
{
}

static const struct wl_pointer_listener pointer_listener = {
  .enter = p_enter,
  .leave = p_leave,
  .motion = p_motion,
  .button = p_button,
  .axis = p_axis,
  .frame = p_frame,
  .axis_source = p_axis_source,
  .axis_stop = p_axis_stop,
  .axis_discrete = p_axis_discrete,
};

static gboolean
key_pressed (Client   *c,
             uint32_t  key)
{
  guint i;

  for (i = 0; i < c->pressed->len; i++)
    {
      if (g_array_index (c->pressed, uint32_t, i) == key)
        return TRUE;
    }
  return FALSE;
}

static void
key_set (Client   *c,
         uint32_t  key,
         gboolean  pressed)
{
  guint i;

  if (!c->vkeyboard || key_pressed (c, key) == pressed)
    return;
  if (pressed)
    {
      g_array_append_val (c->pressed, key);
    }
  else
    {
      for (i = 0; i < c->pressed->len; i++)
        {
          if (g_array_index (c->pressed, uint32_t, i) == key)
            {
              g_array_remove_index (c->pressed, i);
              break;
            }
        }
    }
  clutter_virtual_input_device_notify_key (c->vkeyboard, now_us (), key,
                                           pressed ? CLUTTER_KEY_STATE_PRESSED :
                                           CLUTTER_KEY_STATE_RELEASED);
}

static void
release_all_keys (Client *c)
{
  while (c->pressed->len)
    key_set (c, g_array_index (c->pressed, uint32_t, c->pressed->len - 1), FALSE);
}

static void
k_keymap (void *data, struct wl_keyboard *keyboard, uint32_t format,
          int32_t fd, uint32_t size)
{
  close (fd);  /* the UI's keymap is its own (the same settings) */
}

static void
k_enter (void *data, struct wl_keyboard *keyboard, uint32_t serial,
         struct wl_surface *surface, struct wl_array *keys)
{
  Client *c = data;
  uint32_t *key;
  guint i;

  /* the keys held now: modifiers first (they come first anyway), the
   * binding's key last */
  for (i = 0; i < c->pressed->len;)
    {
      uint32_t k = g_array_index (c->pressed, uint32_t, i);
      gboolean held = FALSE;

      wl_array_for_each (key, keys)
        held |= *key == k;
      if (!held)
        key_set (c, k, FALSE);
      else
        i++;
    }
  wl_array_for_each (key, keys)
    key_set (c, *key, TRUE);
}

static void
k_leave (void *data, struct wl_keyboard *keyboard, uint32_t serial,
         struct wl_surface *surface)
{
  release_all_keys (data);
}

static void
k_key (void *data, struct wl_keyboard *keyboard, uint32_t serial,
       uint32_t time, uint32_t key, uint32_t state)
{
  Client *c = data;
  gboolean pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;

  /* A keyboard that came with its first key (a remote desktop session's
   * virtual keyboard) came after that key's press, which no wl_keyboard
   * got: its release first is the whole key */
  if (c->keyboard_fresh && !pressed && !key_pressed (c, key))
    key_set (c, key, TRUE);
  c->keyboard_fresh = FALSE;
  key_set (c, key, pressed);
}

static void
k_modifiers (void *data, struct wl_keyboard *keyboard, uint32_t serial,
             uint32_t depressed, uint32_t latched, uint32_t locked,
             uint32_t group)
{
}

static void
k_repeat_info (void *data, struct wl_keyboard *keyboard, int32_t rate,
               int32_t delay)
{
}

static const struct wl_keyboard_listener keyboard_listener = {
  .keymap = k_keymap,
  .enter = k_enter,
  .leave = k_leave,
  .key = k_key,
  .modifiers = k_modifiers,
  .repeat_info = k_repeat_info,
};

static void
seat_capabilities (void *data, struct wl_seat *seat, uint32_t caps)
{
  Client *c = data;

  /* The core takes a capability away when its last device of the kind
   * goes (a remote desktop session ends: its virtual devices go) and makes
   * the objects it had handed out inert: they get no events any more,
   * also once the capability is back. Release them, so that a new one is
   * taken when it is. */
  if (!(caps & WL_SEAT_CAPABILITY_POINTER) && c->pointer)
    {
      if (wl_pointer_get_version (c->pointer) >= WL_POINTER_RELEASE_SINCE_VERSION)
        wl_pointer_release (c->pointer);
      else
        wl_pointer_destroy (c->pointer);
      c->pointer = NULL;
      c->pointer_layer = NULL;
    }
  if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && c->keyboard)
    {
      release_all_keys (c);
      if (wl_keyboard_get_version (c->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release (c->keyboard);
      else
        wl_keyboard_destroy (c->keyboard);
      c->keyboard = NULL;
    }
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !c->pointer)
    {
      c->pointer = wl_seat_get_pointer (seat);
      wl_pointer_add_listener (c->pointer, &pointer_listener, c);
    }
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !c->keyboard)
    {
      c->keyboard = wl_seat_get_keyboard (seat);
      c->keyboard_fresh = TRUE;
      wl_keyboard_add_listener (c->keyboard, &keyboard_listener, c);
    }
}

static void
seat_name (void *data, struct wl_seat *seat, const char *name)
{
}

static const struct wl_seat_listener seat_listener = {
  .capabilities = seat_capabilities,
  .name = seat_name,
};

/* ---- connection ---- */

static void
registry_global (void *data, struct wl_registry *registry, uint32_t name,
                 const char *interface, uint32_t version)
{
  Client *c = data;

  if (strcmp (interface, mutter_rt_ui_v1_interface.name) == 0 && !c->ui)
    c->ui = wl_registry_bind (registry, name, &mutter_rt_ui_v1_interface,
                              MIN (version, 2));
  else if (strcmp (interface, wl_compositor_interface.name) == 0 && !c->wl_compositor)
    c->wl_compositor = wl_registry_bind (registry, name, &wl_compositor_interface,
                                         MIN (version, 4));
  else if (strcmp (interface, wl_shm_interface.name) == 0 && !c->shm)
    c->shm = wl_registry_bind (registry, name, &wl_shm_interface, 1);
  else if (strcmp (interface, zwp_linux_dmabuf_v1_interface.name) == 0 &&
           !c->linux_dmabuf && version >= 2)
    c->linux_dmabuf = wl_registry_bind (registry, name, &zwp_linux_dmabuf_v1_interface,
                                        MIN (version, 3));
  else if (strcmp (interface, wl_seat_interface.name) == 0 && !c->seat)
    {
      c->seat = wl_registry_bind (registry, name, &wl_seat_interface, MIN (version, 5));
      wl_seat_add_listener (c->seat, &seat_listener, c);
    }
}

static void
registry_global_remove (void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
  .global = registry_global,
  .global_remove = registry_global_remove,
};

static void
core_lost (Client *c,
           const char *why)
{
  g_warning ("mutter-rt UI: lost the core (%s), quitting", why);
  g_clear_handle_id (&c->source_id, g_source_remove);
  meta_window_mirror_set_backend (NULL);
  meta_context_terminate (c->context);
}

static gboolean
dispatch_cb (int          fd,
             GIOCondition condition,
             gpointer     user_data)
{
  Client *c = user_data;

  if (wl_display_dispatch (c->display) < 0)
    {
      c->source_id = 0;
      core_lost (c, g_strerror (errno));
      return G_SOURCE_REMOVE;
    }
  flush (c);
  return G_SOURCE_CONTINUE;
}

static void
setup_pixels_and_input (Client *c)
{
  MetaBackend *backend = meta_context_get_backend (c->context);
  ClutterStage *stage = CLUTTER_STAGE (meta_backend_get_stage (backend));
  ClutterSeat *seat =
    clutter_backend_get_default_seat (meta_backend_get_clutter_backend (backend));
  MetaDisplay *display = client_display (c);

  if (!c->wl_compositor || !c->shm)
    {
      g_warning ("mutter-rt UI: the core offers no wl_compositor/wl_shm");
      return;
    }
  /* layers in dmabufs, no copy through the CPU (wl_shm if the core takes
   * none or they cannot be made here) */
  c->layer_dmabuf = c->linux_dmabuf != NULL;
  clutter_stage_set_clear_transparent (stage, TRUE);
  clutter_stage_set_redraw_hook (stage, ui_redraw_hook, c);
  meta_rt_ui_set_swap_hook (ui_swap_hook);
  g_signal_connect (stage, "after-update", G_CALLBACK (stage_after_update_cb), c);
  g_signal_connect (stage, "notify::is-grabbed", G_CALLBACK (stage_grab_cb), c);
  g_signal_connect (meta_compositor_get_window_group (display->compositor), "notify::mapped",
                    G_CALLBACK (window_group_mapped_cb), c);
  g_signal_connect (meta_backend_get_monitor_manager (backend),
                    "monitors-changed-internal",
                    G_CALLBACK (ui_monitors_changed_cb), c);
  g_signal_connect (meta_backend_get_cursor_tracker (backend), "cursor-changed",
                    G_CALLBACK (cursor_changed_cb), c);
  c->vpointer = clutter_seat_create_virtual_device (seat, CLUTTER_POINTER_DEVICE);
  c->vkeyboard = clutter_seat_create_virtual_device (seat, CLUTTER_KEYBOARD_DEVICE);
  rebuild_layers (c);
}

static void
context_started_cb (MetaContext *context,
                    Client      *c)
{
  c->display = wl_display_connect_to_fd (c->fd);
  if (!c->display)
    {
      g_warning ("mutter-rt UI: cannot connect to the core");
      meta_context_terminate (c->context);
      return;
    }
  c->registry = wl_display_get_registry (c->display);
  wl_registry_add_listener (c->registry, &registry_listener, c);
  wl_display_roundtrip (c->display);
  if (!c->ui)
    {
      g_warning ("mutter-rt UI: the core offers no mutter_rt_ui_v1");
      meta_context_terminate (c->context);
      return;
    }
  mutter_rt_ui_v1_add_listener (c->ui, &ui_listener, c);
  meta_window_mirror_set_backend (&mirror_backend);
  c->mirror = mutter_rt_ui_v1_get_mirror (c->ui);
  mutter_rt_mirror_v1_add_listener (c->mirror, &mirror_listener, c);
  setup_pixels_and_input (c);
  flush (c);
  c->source_id = g_unix_fd_add (wl_display_get_fd (c->display),
                                G_IO_IN | G_IO_ERR | G_IO_HUP,
                                dispatch_cb, c);
  g_message ("mutter-rt UI: connected to the core");
}

/* the longest the least urgent sources wait while animations run */
#define HOLD_LOW_MAX_US 1000000

/*
 * While an animation runs on one of the UI's frame clocks, the main loop
 * holds back sources of G_PRIORITY_LOW and below (GJS's full garbage
 * collection among them: 30-50 ms in one piece) until it ends, at most
 * HOLD_LOW_MAX_US (clutter-main-loop-gate.h): they run on a still picture
 * instead of costing the animation frames.
 */
static int64_t
hold_low_until (gpointer data)
{
  Client *c = data;
  MetaBackend *backend = meta_context_get_backend (c->context);
  int64_t due = -1, now;
  gboolean animating = FALSE;
  GList *l;

  if (!backend)
    return -1;
  for (l = meta_renderer_get_views (meta_backend_get_renderer (backend)); l; l = l->next)
    {
      ClutterFrameClock *frame_clock =
        clutter_stage_view_get_frame_clock (CLUTTER_STAGE_VIEW (l->data));
      int64_t t;

      if (!frame_clock || !clutter_frame_clock_has_timelines (frame_clock))
        continue;
      animating = TRUE;
      t = clutter_frame_clock_get_dispatch_time_us (frame_clock);
      if (t >= 0 && (due < 0 || t < due))
        due = t;
    }
  if (!animating)
    {
      c->held_since_us = 0;
      return -1;
    }
  now = g_get_monotonic_time ();
  if (!c->held_since_us)
    c->held_since_us = now;
  if (now - c->held_since_us > HOLD_LOW_MAX_US)
    return -1;
  return due >= 0 ? due : now + 16000;
}

gboolean
meta_wayland_rt_ui_client_init (MetaWaylandCompositor *compositor)
{
  const char *socket = g_getenv ("MUTTER_RT_CORE_SOCKET");
  Client *c;
  int fd;

  if (!socket || !*socket)
    return FALSE;
  fd = atoi (socket);
  /* nothing this process starts (Xwayland, apps of the shell) may get the
   * socket or become a UI or a core of its own */
  fcntl (fd, F_SETFD, fcntl (fd, F_GETFD) | FD_CLOEXEC);
  g_unsetenv ("MUTTER_RT_CORE_SOCKET");
  g_unsetenv ("MUTTER_RT_UI_COMMAND");

  c = g_new0 (Client, 1);
  c->context = meta_wayland_compositor_get_context (compositor);
  c->fd = fd;
  c->frame_fence_fd = -1;
  c->windows = g_hash_table_new (NULL, NULL);
  c->order = g_ptr_array_new ();
  c->stack = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  c->core_monitors = g_array_new (FALSE, FALSE, sizeof (CoreMonitor));
  c->new_monitors = g_array_new (FALSE, FALSE, sizeof (CoreMonitor));
  c->virtual_monitors = g_ptr_array_new_with_free_func (g_object_unref);
  c->layers = g_ptr_array_new_with_free_func ((GDestroyNotify) layer_free);
  c->pressed = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  c->subscribed = g_hash_table_new (NULL, NULL);
  c->scroll_source = CLUTTER_SCROLL_SOURCE_WHEEL;
  the_client = c;
  meta_context_set_main_loop_hold (c->context, hold_low_until, c);
  meta_rt_ui_set_role ();
  g_signal_connect (c->context, "started", G_CALLBACK (context_started_cb), c);
  return TRUE;
}
