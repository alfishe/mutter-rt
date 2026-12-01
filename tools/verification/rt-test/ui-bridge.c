/*
 * ui-bridge: step 1 prototype of the UI process split. Records the monitor
 * of a UI compositor (gnome-shell on its own headless mutter, own D-Bus
 * session) through mutter's ScreenCast API and PipeWire, and shows every
 * frame as a surface in the main compositor (a plain Wayland client of it).
 *
 *   ui-bridge UI_BUS_ADDRESS CONNECTOR SECONDS [LOG]
 *   ui-bridge UI_BUS_ADDRESS virtual SECONDS [LOG]
 *   ui-bridge synthetic:MS - SECONDS [LOG]
 *
 * virtual: the session form. The UI compositor gets a virtual monitor of the
 * main compositor's output size and refresh (it follows when that changes),
 * recorded through a RemoteDesktop session; pointer, wheel and keys that the
 * layer surface gets go to the UI through that session. The surface has the
 * app id org.mutter_rt.UiLayer (mutter-rt makes it the desktop) and carries
 * the UI's work area in its title ("struts T L R B"), read once a second
 * through org.gnome.Shell.Eval (the UI gnome-shell runs with --unsafe-mode
 * on its private bus). SECONDS 0: until SIGTERM or the main compositor goes.
 *
 * synthetic: no UI process; a full-screen 1920x1080 frame of a new color
 * every MS ms, to measure what the main compositor pays for the layer alone.
 *
 * The main compositor is the one in WAYLAND_DISPLAY. LOG lines,
 * CLOCK_MONOTONIC ns:  U n arrived_ns committed_ns
 * Prints at the end: frames received, committed, dropped (no free buffer),
 * longest gap between frames.
 *
 * Buffers: DMA-BUF when both compositors have a GPU. The UI compositor's
 * screencast buffer goes to the main compositor as a linux-dmabuf wl_buffer,
 * no copy; a PipeWire buffer goes back to the UI only when the main
 * compositor has released its wl_buffer. Otherwise (software GL) frames are
 * copied through wl_shm, which costs the main compositor an upload per frame.
 * UI_BRIDGE_SHM=1 forces the copy for A/B.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/buffers.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <wayland-client.h>
#include <wayland-cursor.h>

#include "linux-dmabuf-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#define N_BUFFERS 3

typedef struct
{
  struct wl_buffer *wl_buffer;
  void *data;
  int busy;
} ShmBuffer;

static struct wl_display *wl_display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wl_surface *surface;
static int configured;

static ShmBuffer buffers[N_BUFFERS];
static int buf_width, buf_height, buf_stride;
static uint32_t wl_format;

static struct pw_thread_loop *pw_loop;
static struct pw_stream *pw_stream;
static struct spa_video_info_raw video_format;
static uint32_t node_id = SPA_ID_INVALID;

/* DMA-BUF path */
static struct zwp_linux_dmabuf_v1 *dmabuf;
static GArray *modifiers_argb, *modifiers_xrgb; /* uint64_t, from the main compositor */
static int use_dmabuf;          /* the negotiated format has a modifier */
static GHashTable *dmabuf_wl_buffers; /* struct pw_buffer * -> struct wl_buffer * */
static GMutex pending_lock;
static struct pw_buffer *pending; /* newest frame not yet committed */
static int64_t pending_arrived;
static guint pending_idle;
static uint64_t n_dmabuf;

/* virtual (session) form */
static int virtual_mode;
static GDBusConnection *ui_bus;
static char *rd_session_path, *stream_path;
static int rd_started;
static struct wl_seat *seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keyboard;
static struct wl_output *output;
static int out_w = 1920, out_h = 1080, out_refresh = 60;
static int stream_w, stream_h;
static struct xdg_toplevel *toplevel;
static struct wl_cursor_theme *cursor_theme;
static struct wl_surface *cursor_surface;
static struct wl_cursor_image *cursor_image;
static GArray *pressed_keys; /* uint32_t evdev codes */
static double axis_dx, axis_dy;
static int axis_discrete_x, axis_discrete_y, axis_stop, axis_wheel;
static int n_notify_errors;
static char last_title[128];

static FILE *log_file;
static uint64_t n_received, n_committed, n_dropped, n_process, n_empty;
static int64_t last_arrival, longest_gap;
static GMainLoop *main_loop;

static int64_t
now_ns (void)
{
  struct timespec ts;
  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* --- Wayland side: the main compositor --------------------------------- */

static const struct wl_output_listener output_listener;
static uint32_t output_name;

static void
registry_global (void *data, struct wl_registry *registry, uint32_t name,
                 const char *interface, uint32_t version)
{
  if (strcmp (interface, wl_compositor_interface.name) == 0)
    compositor = wl_registry_bind (registry, name, &wl_compositor_interface, 4);
  else if (strcmp (interface, wl_shm_interface.name) == 0)
    shm = wl_registry_bind (registry, name, &wl_shm_interface, 1);
  else if (strcmp (interface, xdg_wm_base_interface.name) == 0)
    wm_base = wl_registry_bind (registry, name, &xdg_wm_base_interface, 1);
  else if (strcmp (interface, zwp_linux_dmabuf_v1_interface.name) == 0 && version >= 3)
    dmabuf = wl_registry_bind (registry, name, &zwp_linux_dmabuf_v1_interface, 3);
  else if (strcmp (interface, wl_seat_interface.name) == 0 && !seat && version >= 5)
    seat = wl_registry_bind (registry, name, &wl_seat_interface, 5);
  else if (strcmp (interface, wl_output_interface.name) == 0 && !output && version >= 2)
    {
      /* in a session the output may come after us: listen from the start */
      output = wl_registry_bind (registry, name, &wl_output_interface, 2);
      output_name = name;
      if (virtual_mode)
        wl_output_add_listener (output, &output_listener, NULL);
    }
}

static void
dmabuf_format (void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t format)
{
}

static void
dmabuf_modifier (void *data, struct zwp_linux_dmabuf_v1 *d, uint32_t format,
                 uint32_t hi, uint32_t lo)
{
  uint64_t m = ((uint64_t) hi << 32) | lo;

  if (m == DRM_FORMAT_MOD_INVALID)
    return;
  if (format == DRM_FORMAT_ARGB8888)
    g_array_append_val (modifiers_argb, m);
  else if (format == DRM_FORMAT_XRGB8888)
    g_array_append_val (modifiers_xrgb, m);
}

static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
  dmabuf_format, dmabuf_modifier,
};

static void
registry_global_remove (void *data, struct wl_registry *registry, uint32_t name)
{
  /* the monitor was replaced: follow the next one */
  if (output && name == output_name)
    {
      wl_output_destroy (output);
      output = NULL;
    }
}

static const struct wl_registry_listener registry_listener = {
  registry_global, registry_global_remove,
};

static void
wm_base_ping (void *data, struct xdg_wm_base *base, uint32_t serial)
{
  xdg_wm_base_pong (base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

static void
xdg_surface_configure (void *data, struct xdg_surface *xs, uint32_t serial)
{
  xdg_surface_ack_configure (xs, serial);
  configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
  xdg_surface_configure,
};

static void
buffer_release (void *data, struct wl_buffer *wl_buffer)
{
  ShmBuffer *b = data;
  b->busy = 0;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void
create_buffers (int width, int height, uint32_t format)
{
  int i;

  buf_width = width;
  buf_height = height;
  buf_stride = width * 4;
  wl_format = format;
  for (i = 0; i < N_BUFFERS; i++)
    {
      size_t size = (size_t) buf_stride * height;
      int fd = memfd_create ("ui-bridge", MFD_CLOEXEC);
      struct wl_shm_pool *pool;

      if (fd < 0 || ftruncate (fd, size) < 0)
        {
          perror ("ui-bridge: memfd");
          exit (1);
        }
      buffers[i].data = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      pool = wl_shm_create_pool (shm, fd, size);
      buffers[i].wl_buffer = wl_shm_pool_create_buffer (pool, 0, width, height,
                                                        buf_stride, format);
      wl_buffer_add_listener (buffers[i].wl_buffer, &buffer_listener, &buffers[i]);
      wl_shm_pool_destroy (pool);
      close (fd);
    }
}

/* Called on the main thread with a frame copied out of PipeWire. */
static void
show_frame (const uint8_t *src, int src_stride, int64_t arrived)
{
  ShmBuffer *b = NULL;
  int i, y;

  for (i = 0; i < N_BUFFERS; i++)
    if (!buffers[i].busy)
      {
        b = &buffers[i];
        break;
      }
  if (!b || !configured)
    {
      n_dropped++;
      return;
    }
  for (y = 0; y < buf_height; y++)
    memcpy ((uint8_t *) b->data + (size_t) y * buf_stride,
            src + (size_t) y * src_stride, buf_stride);
  b->busy = 1;
  wl_surface_attach (surface, b->wl_buffer, 0, 0);
  wl_surface_damage_buffer (surface, 0, 0, buf_width, buf_height);
  wl_surface_commit (surface);
  wl_display_flush (wl_display);
  n_committed++;
  if (log_file)
    fprintf (log_file, "U %llu %lld %lld\n", (unsigned long long) n_committed,
             (long long) arrived, (long long) now_ns ());
}

static gboolean
on_wayland_fd (gint fd, GIOCondition condition, gpointer user_data)
{
  if (wl_display_dispatch (wl_display) == -1)
    {
      fprintf (stderr, "ui-bridge: main compositor gone\n");
      g_main_loop_quit (main_loop);
      return G_SOURCE_REMOVE;
    }
  return G_SOURCE_CONTINUE;
}

/* --- Input: what the layer surface gets goes to the UI ----------------- */

static void
on_notify_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source),
                                                              res, &error);

  if (!reply && n_notify_errors++ < 5)
    fprintf (stderr, "ui-bridge: %s: %s\n", (const char *) user_data, error->message);
}

static void
notify (const char *method, GVariant *args)
{
  if (!rd_started)
    {
      g_variant_unref (g_variant_ref_sink (args));
      return;
    }
  g_dbus_connection_call (ui_bus, "org.gnome.Mutter.RemoteDesktop", rd_session_path,
                          "org.gnome.Mutter.RemoteDesktop.Session", method, args, NULL,
                          G_DBUS_CALL_FLAGS_NO_AUTO_START, -1, NULL, on_notify_done,
                          (gpointer) method);
}

static void
pointer_enter (void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s,
               wl_fixed_t x, wl_fixed_t y)
{
  if (cursor_image)
    wl_pointer_set_cursor (p, serial, cursor_surface, cursor_image->hotspot_x,
                           cursor_image->hotspot_y);
  if (stream_path)
    notify ("NotifyPointerMotionAbsolute",
            g_variant_new ("(sdd)", stream_path, wl_fixed_to_double (x), wl_fixed_to_double (y)));
}

static void
pointer_leave (void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
}

static void
pointer_motion (void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
  if (stream_path)
    notify ("NotifyPointerMotionAbsolute",
            g_variant_new ("(sdd)", stream_path, wl_fixed_to_double (x), wl_fixed_to_double (y)));
}

static void
pointer_button (void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                uint32_t button, uint32_t state)
{
  notify ("NotifyPointerButton", g_variant_new ("(ib)", (int32_t) button,
                                                state == WL_POINTER_BUTTON_STATE_PRESSED));
}

static void
pointer_axis (void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
    axis_dy += wl_fixed_to_double (value);
  else
    axis_dx += wl_fixed_to_double (value);
}

static void
pointer_axis_source (void *data, struct wl_pointer *p, uint32_t source)
{
  axis_wheel = source == WL_POINTER_AXIS_SOURCE_WHEEL;
}

static void
pointer_axis_stop (void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
  axis_stop = 1;
}

static void
pointer_axis_discrete (void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete)
{
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
    axis_discrete_y += discrete;
  else
    axis_discrete_x += discrete;
}

/* One frame of axis events: wheel clicks as discrete steps, the rest
 * (touchpads) as smooth scrolling, finished on axis_stop. */
static void
pointer_frame (void *data, struct wl_pointer *p)
{
  if (axis_discrete_x || axis_discrete_y)
    {
      if (axis_discrete_y)
        notify ("NotifyPointerAxisDiscrete", g_variant_new ("(ui)", 0u, axis_discrete_y));
      if (axis_discrete_x)
        notify ("NotifyPointerAxisDiscrete", g_variant_new ("(ui)", 1u, axis_discrete_x));
    }
  else if (axis_dx != 0 || axis_dy != 0 || axis_stop)
    notify ("NotifyPointerAxis", g_variant_new ("(ddu)", axis_dx, axis_dy,
                                                axis_stop ? 1u : 0u));
  axis_dx = axis_dy = 0;
  axis_discrete_x = axis_discrete_y = axis_stop = axis_wheel = 0;
}

static const struct wl_pointer_listener pointer_listener = {
  pointer_enter, pointer_leave, pointer_motion, pointer_button, pointer_axis,
  pointer_frame, pointer_axis_source, pointer_axis_stop, pointer_axis_discrete,
};

static void
keyboard_keymap (void *data, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size)
{
  close (fd);
}

static void
keyboard_enter (void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s,
                struct wl_array *keys)
{
}

/* Focus left the layer: no key stays pressed in the UI. */
static void
keyboard_leave (void *data, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s)
{
  guint i;

  for (i = 0; i < pressed_keys->len; i++)
    notify ("NotifyKeyboardKeycode",
            g_variant_new ("(ub)", g_array_index (pressed_keys, uint32_t, i), FALSE));
  g_array_set_size (pressed_keys, 0);
}

static void
keyboard_key (void *data, struct wl_keyboard *k, uint32_t serial, uint32_t time,
              uint32_t key, uint32_t state)
{
  guint i;

  for (i = 0; i < pressed_keys->len; i++)
    if (g_array_index (pressed_keys, uint32_t, i) == key)
      {
        g_array_remove_index_fast (pressed_keys, i);
        break;
      }
  if (state == WL_KEYBOARD_KEY_STATE_PRESSED)
    g_array_append_val (pressed_keys, key);
  notify ("NotifyKeyboardKeycode",
          g_variant_new ("(ub)", key, state == WL_KEYBOARD_KEY_STATE_PRESSED));
}

static void
keyboard_modifiers (void *data, struct wl_keyboard *k, uint32_t serial, uint32_t dep,
                    uint32_t lat, uint32_t lock, uint32_t group)
{
}

static void
keyboard_repeat_info (void *data, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
}

static const struct wl_keyboard_listener keyboard_listener = {
  keyboard_keymap, keyboard_enter, keyboard_leave, keyboard_key, keyboard_modifiers,
  keyboard_repeat_info,
};

static void
seat_capabilities (void *data, struct wl_seat *s, uint32_t caps)
{
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer)
    {
      pointer = wl_seat_get_pointer (s);
      wl_pointer_add_listener (pointer, &pointer_listener, NULL);
    }
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard)
    {
      keyboard = wl_seat_get_keyboard (s);
      wl_keyboard_add_listener (keyboard, &keyboard_listener, NULL);
    }
}

static void
seat_name (void *data, struct wl_seat *s, const char *name)
{
}

static const struct wl_seat_listener seat_listener = { seat_capabilities, seat_name };

static void update_stream_size (void);

static void
output_geometry (void *data, struct wl_output *o, int32_t x, int32_t y, int32_t pw,
                 int32_t ph, int32_t subpixel, const char *make, const char *model,
                 int32_t transform)
{
}

static void
output_mode (void *data, struct wl_output *o, uint32_t flags, int32_t w, int32_t h,
             int32_t refresh)
{
  if (!(flags & WL_OUTPUT_MODE_CURRENT))
    return;
  out_w = w;
  out_h = h;
  out_refresh = refresh > 0 ? (refresh + 500) / 1000 : 60;
}

static void
output_done (void *data, struct wl_output *o)
{
  if (pw_stream && (out_w != stream_w || out_h != stream_h))
    update_stream_size ();
}

static void
output_scale (void *data, struct wl_output *o, int32_t factor)
{
}

static const struct wl_output_listener output_listener = {
  output_geometry, output_mode, output_done, output_scale,
};

/* The UI's work area becomes the main compositor's (see the header). */
static gboolean
on_struts_poll (gpointer user_data)
{
  static const char script[] =
    "(() => { const l = Main.layoutManager, m = l.primaryMonitor;"
    " if (!m) return ''; const w = l.getWorkAreaForMonitor (l.primaryIndex);"
    " return [w.y - m.y, w.x - m.x, m.x + m.width - w.x - w.width,"
    " m.y + m.height - w.y - w.height, m.width, m.height].join (' '); }) ()";
  g_autoptr (GVariant) reply = NULL;
  const char *result;
  gboolean ok;
  int t, l, r, b, w, h;
  char title[128];

  reply = g_dbus_connection_call_sync (ui_bus, "org.gnome.Shell", "/org/gnome/Shell",
                                       "org.gnome.Shell", "Eval", g_variant_new ("(s)", script),
                                       G_VARIANT_TYPE ("(bs)"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                       500, NULL, NULL);
  if (!reply)
    return G_SOURCE_CONTINUE;
  g_variant_get (reply, "(b&s)", &ok, &result);
  while (*result == '"')
    result++;
  if (!ok || sscanf (result, "%d %d %d %d %d %d", &t, &l, &r, &b, &w, &h) != 6)
    return G_SOURCE_CONTINUE;
  snprintf (title, sizeof title, "GNOME UI layer %dx%d struts %d %d %d %d", w, h, t, l, r, b);
  if (strcmp (title, last_title) != 0)
    {
      g_strlcpy (last_title, title, sizeof last_title);
      xdg_toplevel_set_title (toplevel, title);
      wl_display_flush (wl_display);
      fprintf (stderr, "ui-bridge: %s\n", title);
    }
  return G_SOURCE_CONTINUE;
}

/* --- PipeWire side: the UI compositor's monitor ------------------------ */

/* The main compositor is done with a buffer: give it back to the UI. */
static void
dmabuf_buffer_release (void *data, struct wl_buffer *wl_buffer)
{
  struct pw_buffer *b = data;

  pw_thread_loop_lock (pw_loop);
  pw_stream_queue_buffer (pw_stream, b);
  pw_thread_loop_unlock (pw_loop);
}

static const struct wl_buffer_listener dmabuf_buffer_listener = { dmabuf_buffer_release };

static struct wl_buffer *
wl_buffer_for (struct pw_buffer *b)
{
  struct spa_buffer *sb = b->buffer;
  struct wl_buffer *wb = g_hash_table_lookup (dmabuf_wl_buffers, b);
  struct zwp_linux_buffer_params_v1 *params;
  uint32_t i;

  if (wb)
    return wb;
  params = zwp_linux_dmabuf_v1_create_params (dmabuf);
  for (i = 0; i < sb->n_datas; i++)
    zwp_linux_buffer_params_v1_add (params, sb->datas[i].fd, i, sb->datas[i].chunk->offset,
                                    sb->datas[i].chunk->stride,
                                    video_format.modifier >> 32,
                                    video_format.modifier & 0xffffffff);
  wb = zwp_linux_buffer_params_v1_create_immed (
    params, video_format.size.width, video_format.size.height,
    video_format.format == SPA_VIDEO_FORMAT_BGRA ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888,
    0);
  zwp_linux_buffer_params_v1_destroy (params);
  wl_buffer_add_listener (wb, &dmabuf_buffer_listener, b);
  g_hash_table_insert (dmabuf_wl_buffers, b, wb);
  return wb;
}

static gboolean
deliver_dmabuf (gpointer user_data)
{
  struct pw_buffer *b;
  int64_t arrived;

  g_mutex_lock (&pending_lock);
  b = pending;
  arrived = pending_arrived;
  pending = NULL;
  pending_idle = 0;
  g_mutex_unlock (&pending_lock);
  if (!b)
    return G_SOURCE_REMOVE;
  if (!configured)
    {
      dmabuf_buffer_release (b, NULL);
      n_dropped++;
      return G_SOURCE_REMOVE;
    }
  wl_surface_attach (surface, wl_buffer_for (b), 0, 0);
  wl_surface_damage_buffer (surface, 0, 0, INT32_MAX, INT32_MAX);
  wl_surface_commit (surface);
  wl_display_flush (wl_display);
  n_committed++;
  if (log_file)
    fprintf (log_file, "U %llu %lld %lld\n", (unsigned long long) n_committed,
             (long long) arrived, (long long) now_ns ());
  return G_SOURCE_REMOVE;
}

/* PipeWire's thread, DMA-BUF: keep the buffer until the main compositor has
 * released it; a newer frame replaces a pending one, which goes back. */
static void
hand_over_dmabuf (struct pw_buffer *b, int64_t t)
{
  struct pw_buffer *old;

  g_mutex_lock (&pending_lock);
  old = pending;
  pending = b;
  pending_arrived = t;
  if (!pending_idle)
    pending_idle = g_idle_add (deliver_dmabuf, NULL);
  g_mutex_unlock (&pending_lock);
  if (old)
    {
      pw_stream_queue_buffer (pw_stream, old);
      n_dropped++;
    }
}

static void
on_stream_remove_buffer (void *data, struct pw_buffer *b)
{
  struct wl_buffer *wb;

  g_mutex_lock (&pending_lock);
  if (pending == b)
    pending = NULL;
  g_mutex_unlock (&pending_lock);
  /* the prototype only renegotiates at start and end: destroying here, off
   * the main thread, races with nothing that matters */
  wb = g_hash_table_lookup (dmabuf_wl_buffers, b);
  if (wb)
    {
      g_hash_table_remove (dmabuf_wl_buffers, b);
      wl_buffer_destroy (wb);
    }
}

typedef struct
{
  uint8_t *data;
  int stride;
  int64_t arrived;
} PendingFrame;

static gboolean
deliver_frame (gpointer user_data)
{
  PendingFrame *f = user_data;

  if (!buffers[0].wl_buffer)
    create_buffers (video_format.size.width, video_format.size.height,
                    video_format.format == SPA_VIDEO_FORMAT_BGRA ?
                    WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
  show_frame (f->data, f->stride, f->arrived);
  g_free (f->data);
  g_free (f);
  return G_SOURCE_REMOVE;
}

static void
on_stream_param_changed (void *data, uint32_t id, const struct spa_pod *param)
{
  uint8_t params_buffer[1024];
  struct spa_pod_builder pod_builder;
  const struct spa_pod *params[1];

  if (!param || id != SPA_PARAM_Format)
    return;
  spa_format_video_raw_parse (param, &video_format);
  use_dmabuf = spa_pod_find_prop (param, NULL, SPA_FORMAT_VIDEO_modifier) != NULL;
  fprintf (stderr, "ui-bridge: stream %ux%u format %s %s modifier 0x%llx\n",
           video_format.size.width, video_format.size.height,
           video_format.format == SPA_VIDEO_FORMAT_BGRA ? "BGRA" : "BGRx",
           use_dmabuf ? "DMA-BUF" : "shm",
           (unsigned long long) video_format.modifier);

  pod_builder = SPA_POD_BUILDER_INIT (params_buffer, sizeof (params_buffer));
  params[0] = spa_pod_builder_add_object (
    &pod_builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
    SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int (8, 2, 16),
    SPA_PARAM_BUFFERS_dataType,
    SPA_POD_Int (use_dmabuf ? 1 << SPA_DATA_DmaBuf
                            : (1 << SPA_DATA_MemPtr) | (1 << SPA_DATA_MemFd)));
  pw_stream_update_params (pw_stream, params, 1);
}

/* PipeWire's thread: copy the newest frame out and hand it to the main
 * thread. Older pending frames are dropped there (only the newest counts). */
static void
on_stream_process (void *data)
{
  struct pw_buffer *b = NULL, *next;
  struct spa_buffer *sb;
  PendingFrame *f;
  int64_t t = now_ns ();
  size_t size;

  n_process++;
  while ((next = pw_stream_dequeue_buffer (pw_stream)))
    {
      if (b)
        pw_stream_queue_buffer (pw_stream, b);
      b = next;
    }
  if (!b)
    return;
  sb = b->buffer;
  if (sb->datas[0].type == SPA_DATA_DmaBuf && sb->datas[0].chunk->size > 0)
    {
      n_received++;
      n_dmabuf++;
      if (last_arrival && t - last_arrival > longest_gap)
        longest_gap = t - last_arrival;
      last_arrival = t;
      hand_over_dmabuf (b, t);
      return;
    }
  if (!sb->datas[0].data || sb->datas[0].chunk->size == 0)
    {
      if (n_empty++ < 3)
        fprintf (stderr, "ui-bridge: empty buffer: type %u data %p size %u flags %d\n",
                 sb->datas[0].type, sb->datas[0].data, sb->datas[0].chunk->size,
                 sb->datas[0].chunk->flags);
      pw_stream_queue_buffer (pw_stream, b);
      return;
    }
  n_received++;
  if (last_arrival && t - last_arrival > longest_gap)
    longest_gap = t - last_arrival;
  last_arrival = t;

  f = g_new0 (PendingFrame, 1);
  f->stride = sb->datas[0].chunk->stride;
  size = (size_t) f->stride * video_format.size.height;
  f->data = g_memdup2 ((uint8_t *) sb->datas[0].data + sb->datas[0].chunk->offset, size);
  f->arrived = t;
  pw_stream_queue_buffer (pw_stream, b);
  g_idle_add_full (G_PRIORITY_DEFAULT, deliver_frame, f, NULL);
}

static void
on_stream_state_changed (void *data, enum pw_stream_state old,
                         enum pw_stream_state state, const char *error)
{
  fprintf (stderr, "ui-bridge: %.3f stream %s%s%s\n", now_ns () / 1e9, pw_stream_state_as_string (state),
           error ? ": " : "", error ? error : "");
}

static const struct pw_stream_events stream_events = {
  PW_VERSION_STREAM_EVENTS,
  .state_changed = on_stream_state_changed,
  .param_changed = on_stream_param_changed,
  .process = on_stream_process,
  .remove_buffer = on_stream_remove_buffer,
};

/* One EnumFormat: FORMAT with the main compositor's MODIFIERS (DMA-BUF), or
 * without modifiers (shm) when MODIFIERS is NULL. */
static const struct spa_pod *
build_format (struct spa_pod_builder *pb, uint32_t format, GArray *modifiers)
{
  struct spa_rectangle min = SPA_RECTANGLE (1, 1), max = SPA_RECTANGLE (8192, 8192),
                       def = SPA_RECTANGLE (1920, 1080);
  struct spa_fraction rate0 = SPA_FRACTION (0, 1), rate_max = SPA_FRACTION (1000, 1);
  struct spa_fraction rate_min = rate0;
  struct spa_pod_frame f[2];
  guint i;

  /* virtual: the UI's monitor is exactly the main compositor's output (a
   * range of one value) */
  if (virtual_mode)
    {
      min = max = def = SPA_RECTANGLE (out_w, out_h);
      rate_min = rate_max = SPA_FRACTION (out_refresh, 1);
    }

  spa_pod_builder_push_object (pb, &f[0], SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
  spa_pod_builder_add (pb, SPA_FORMAT_mediaType, SPA_POD_Id (SPA_MEDIA_TYPE_video),
                       SPA_FORMAT_mediaSubtype, SPA_POD_Id (SPA_MEDIA_SUBTYPE_raw),
                       SPA_FORMAT_VIDEO_format, SPA_POD_Id (format), 0);
  if (modifiers)
    {
      spa_pod_builder_prop (pb, SPA_FORMAT_VIDEO_modifier,
                            SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
      spa_pod_builder_push_choice (pb, &f[1], SPA_CHOICE_Enum, 0);
      spa_pod_builder_long (pb, g_array_index (modifiers, uint64_t, 0));
      for (i = 0; i < modifiers->len; i++)
        spa_pod_builder_long (pb, g_array_index (modifiers, uint64_t, i));
      spa_pod_builder_pop (pb, &f[1]);
    }
  spa_pod_builder_add (pb, SPA_FORMAT_VIDEO_size,
                       SPA_POD_CHOICE_RANGE_Rectangle (&def, &min, &max),
                       SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction (&rate0),
                       SPA_FORMAT_VIDEO_maxFramerate,
                       SPA_POD_CHOICE_RANGE_Fraction (&rate_max, &rate_min, &rate_max), 0);
  return spa_pod_builder_pop (pb, &f[0]);
}

static int
build_params (struct spa_pod_builder *pb, const struct spa_pod **params)
{
  int n = 0;

  stream_w = out_w;
  stream_h = out_h;
  if (dmabuf && !g_getenv ("UI_BRIDGE_SHM"))
    {
      if (modifiers_argb->len)
        params[n++] = build_format (pb, SPA_VIDEO_FORMAT_BGRA, modifiers_argb);
      if (modifiers_xrgb->len)
        params[n++] = build_format (pb, SPA_VIDEO_FORMAT_BGRx, modifiers_xrgb);
    }
  params[n++] = build_format (pb, SPA_VIDEO_FORMAT_BGRA, NULL);
  params[n++] = build_format (pb, SPA_VIDEO_FORMAT_BGRx, NULL);
  return n;
}

/* The main compositor's output changed: the UI's virtual monitor follows. */
static void
update_stream_size (void)
{
  uint8_t params_buffer[16384];
  struct spa_pod_builder pod_builder =
    SPA_POD_BUILDER_INIT (params_buffer, sizeof (params_buffer));
  const struct spa_pod *params[4];
  int n;

  if (!virtual_mode)
    return;
  fprintf (stderr, "ui-bridge: output %dx%d@%d, renegotiating\n", out_w, out_h, out_refresh);
  pw_thread_loop_lock (pw_loop);
  n = build_params (&pod_builder, params);
  pw_stream_update_params (pw_stream, params, n);
  pw_thread_loop_unlock (pw_loop);
}

static void
connect_stream (void)
{
  uint8_t params_buffer[16384];
  struct spa_pod_builder pod_builder =
    SPA_POD_BUILDER_INIT (params_buffer, sizeof (params_buffer));
  const struct spa_pod *params[4];
  int n;

  n = build_params (&pod_builder, params);
  fprintf (stderr, "ui-bridge: main compositor modifiers: ARGB8888 %u XRGB8888 %u%s\n",
           modifiers_argb->len, modifiers_xrgb->len,
           g_getenv ("UI_BRIDGE_SHM") ? " (UI_BRIDGE_SHM: not offered)" : "");
  pw_thread_loop_lock (pw_loop);
  pw_stream = pw_stream_new_simple (pw_thread_loop_get_loop (pw_loop), "ui-bridge",
                                    pw_properties_new (PW_KEY_MEDIA_TYPE, "Video",
                                                       PW_KEY_MEDIA_CATEGORY, "Capture",
                                                       NULL),
                                    &stream_events, NULL);
  pw_stream_connect (pw_stream, PW_DIRECTION_INPUT, node_id,
                     PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                     params, n);
  pw_thread_loop_unlock (pw_loop);
}

/* --- D-Bus: mutter's ScreenCast API on the UI's bus -------------------- */

static void
on_stream_added (GDBusConnection *c, const char *sender, const char *path,
                 const char *iface, const char *signal, GVariant *params,
                 gpointer user_data)
{
  g_variant_get (params, "(u)", &node_id);
  fprintf (stderr, "ui-bridge: PipeWire node %u\n", node_id);
  connect_stream ();
}

static gboolean
on_timeout (gpointer user_data)
{
  g_main_loop_quit (main_loop);
  return G_SOURCE_REMOVE;
}

static GVariant *
call_to (GDBusConnection *bus, const char *dest, const char *path, const char *iface,
         const char *method, GVariant *args, const char *reply_type)
{
  g_autoptr (GError) error = NULL;
  GVariant *reply = g_dbus_connection_call_sync (bus, dest,
                                                 path, iface, method, args,
                                                 G_VARIANT_TYPE (reply_type),
                                                 G_DBUS_CALL_FLAGS_NONE, 10000, NULL,
                                                 &error);
  if (!reply)
    {
      fprintf (stderr, "ui-bridge: %s: %s\n", method, error->message);
      exit (1);
    }
  return reply;
}

static GVariant *
call (GDBusConnection *bus, const char *path, const char *iface, const char *method,
      GVariant *args, const char *reply_type)
{
  return call_to (bus, "org.gnome.Mutter.ScreenCast", path, iface, method, args, reply_type);
}

static gboolean
on_synthetic_frame (gpointer user_data)
{
  static uint8_t *src;
  static uint32_t n;
  size_t i, size = (size_t) 1920 * 4 * 1080;

  if (!src)
    src = g_malloc (size);
  n++;
  for (i = 0; i < size / 4; i++)
    ((uint32_t *) src)[i] = 0xff000000u | (n * 0x10101u);
  n_received++;
  show_frame (src, 1920 * 4, now_ns ());
  return G_SOURCE_CONTINUE;
}

int
main (int argc, char **argv)
{
  g_autoptr (GError) error = NULL;
  GDBusConnection *bus;
  GVariantBuilder props;
  g_autofree char *session_path = NULL;
  struct xdg_surface *xs;

  if (argc < 4)
    {
      fprintf (stderr, "usage: ui-bridge UI_BUS_ADDRESS CONNECTOR SECONDS [LOG]\n");
      return 2;
    }
  virtual_mode = strcmp (argv[2], "virtual") == 0;
  pressed_keys = g_array_new (FALSE, FALSE, sizeof (uint32_t));
  if (argc > 4 && !(log_file = fopen (argv[4], "w")))
    {
      fprintf (stderr, "ui-bridge: %s: %s\n", argv[4], strerror (errno));
      return 1;
    }

  /* main compositor */
  wl_display = wl_display_connect (NULL);
  if (!wl_display)
    {
      fprintf (stderr, "ui-bridge: no main compositor\n");
      return 1;
    }
  modifiers_argb = g_array_new (FALSE, FALSE, sizeof (uint64_t));
  modifiers_xrgb = g_array_new (FALSE, FALSE, sizeof (uint64_t));
  dmabuf_wl_buffers = g_hash_table_new (NULL, NULL);
  wl_registry_add_listener (wl_display_get_registry (wl_display), &registry_listener, NULL);
  wl_display_roundtrip (wl_display);
  if (!compositor || !shm || !wm_base)
    return 1;
  if (dmabuf)
    zwp_linux_dmabuf_v1_add_listener (dmabuf, &dmabuf_listener, NULL);
  xdg_wm_base_add_listener (wm_base, &wm_base_listener, NULL);
  if (virtual_mode)
    {
      if (seat)
        wl_seat_add_listener (seat, &seat_listener, NULL);
      cursor_theme = wl_cursor_theme_load (getenv ("XCURSOR_THEME"), 24, shm);
      if (cursor_theme)
        {
          struct wl_cursor *c = wl_cursor_theme_get_cursor (cursor_theme, "default");

          if (!c)
            c = wl_cursor_theme_get_cursor (cursor_theme, "left_ptr");
          if (c)
            {
              cursor_image = c->images[0];
              cursor_surface = wl_compositor_create_surface (compositor);
              wl_surface_attach (cursor_surface, wl_cursor_image_get_buffer (cursor_image), 0, 0);
              wl_surface_damage_buffer (cursor_surface, 0, 0, INT32_MAX, INT32_MAX);
              wl_surface_commit (cursor_surface);
            }
        }
      wl_display_roundtrip (wl_display);
      fprintf (stderr, "ui-bridge: main output %dx%d@%d, seat %s\n", out_w, out_h, out_refresh,
               seat ? "yes" : "no");
    }
  surface = wl_compositor_create_surface (compositor);
  xs = xdg_wm_base_get_xdg_surface (wm_base, surface);
  xdg_surface_add_listener (xs, &xdg_surface_listener, NULL);
  toplevel = xdg_surface_get_toplevel (xs);
  xdg_toplevel_set_title (toplevel, "GNOME UI layer (prototype)");
  if (virtual_mode)
    xdg_toplevel_set_app_id (toplevel, "org.mutter_rt.UiLayer");
  wl_surface_commit (surface);
  wl_display_roundtrip (wl_display);

  if (g_str_has_prefix (argv[1], "synthetic:"))
    {
      create_buffers (1920, 1080, WL_SHM_FORMAT_XRGB8888);
      g_timeout_add (atoi (argv[1] + 10), on_synthetic_frame, NULL);
      goto run;
    }

  /* UI compositor's screencast */
  bus = g_dbus_connection_new_for_address_sync (
    argv[1], G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
             G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
    NULL, NULL, &error);
  if (!bus)
    {
      fprintf (stderr, "ui-bridge: UI bus: %s\n", error->message);
      return 1;
    }
  ui_bus = bus;
  g_variant_builder_init (&props, G_VARIANT_TYPE ("a{sv}"));
  if (virtual_mode)
    {
      g_autoptr (GVariant) id = NULL;
      const char *session_id;

      g_variant_get (call_to (bus, "org.gnome.Mutter.RemoteDesktop", "/org/gnome/Mutter/RemoteDesktop",
                              "org.gnome.Mutter.RemoteDesktop", "CreateSession", NULL, "(o)"),
                     "(o)", &rd_session_path);
      id = call_to (bus, "org.gnome.Mutter.RemoteDesktop", rd_session_path,
                    "org.freedesktop.DBus.Properties", "Get",
                    g_variant_new ("(ss)", "org.gnome.Mutter.RemoteDesktop.Session", "SessionId"),
                    "(v)");
      {
        g_autoptr (GVariant) v = NULL;

        g_variant_get (id, "(v)", &v);
        session_id = g_variant_get_string (v, NULL);
        g_variant_builder_add (&props, "{sv}", "remote-desktop-session-id",
                               g_variant_new_string (session_id));
      }
    }
  g_variant_get (call (bus, "/org/gnome/Mutter/ScreenCast", "org.gnome.Mutter.ScreenCast",
                       "CreateSession", g_variant_new ("(a{sv})", &props), "(o)"),
                 "(o)", &session_path);
  g_variant_builder_init (&props, G_VARIANT_TYPE ("a{sv}"));
  if (virtual_mode)
    {
      /* the main compositor draws the pointer: none in the UI's picture */
      g_variant_builder_add (&props, "{sv}", "cursor-mode", g_variant_new_uint32 (0));
      g_variant_get (call (bus, session_path, "org.gnome.Mutter.ScreenCast.Session",
                           "RecordVirtual", g_variant_new ("(a{sv})", &props), "(o)"),
                     "(o)", &stream_path);
    }
  else
    {
      g_variant_builder_add (&props, "{sv}", "cursor-mode", g_variant_new_uint32 (1));
      g_variant_get (call (bus, session_path, "org.gnome.Mutter.ScreenCast.Session",
                           "RecordMonitor", g_variant_new ("(sa{sv})", argv[2], &props), "(o)"),
                     "(o)", &stream_path);
    }
  g_dbus_connection_signal_subscribe (bus, NULL, "org.gnome.Mutter.ScreenCast.Stream",
                                      "PipeWireStreamAdded", stream_path, NULL,
                                      G_DBUS_SIGNAL_FLAGS_NONE, on_stream_added, NULL,
                                      NULL);

  pw_init (&argc, &argv);
  pw_loop = pw_thread_loop_new ("ui-bridge", NULL);
  pw_thread_loop_start (pw_loop);
  {
    struct pw_context *ctx;
    pw_thread_loop_lock (pw_loop);
    ctx = pw_context_new (pw_thread_loop_get_loop (pw_loop), NULL, 0);
    if (!pw_context_connect (ctx, NULL, 0))
      {
        fprintf (stderr, "ui-bridge: no PipeWire\n");
        return 1;
      }
    pw_thread_loop_unlock (pw_loop);
  }

  if (virtual_mode)
    {
      /* a linked screencast starts with its RemoteDesktop session */
      call_to (bus, "org.gnome.Mutter.RemoteDesktop", rd_session_path,
               "org.gnome.Mutter.RemoteDesktop.Session", "Start", NULL, "()");
      rd_started = 1;
      g_timeout_add (1000, on_struts_poll, NULL);
    }
  else
    call (bus, session_path, "org.gnome.Mutter.ScreenCast.Session", "Start", NULL, "()");

run:
  main_loop = g_main_loop_new (NULL, FALSE);
  g_unix_fd_add (wl_display_get_fd (wl_display), G_IO_IN, on_wayland_fd, NULL);
  if (atoi (argv[3]) > 0)
    g_timeout_add (atoi (argv[3]) * 1000, on_timeout, NULL);
  g_unix_signal_add (SIGTERM, on_timeout, NULL);
  wl_display_flush (wl_display);
  g_main_loop_run (main_loop);

  if (log_file)
    fclose (log_file);
  printf ("process calls %llu, empty %llu, dmabuf frames %llu\n",
          (unsigned long long) n_process, (unsigned long long) n_empty,
          (unsigned long long) n_dmabuf);
  printf ("ui frames received %llu committed %llu dropped %llu longest gap %.1f ms\n",
          (unsigned long long) n_received, (unsigned long long) n_committed,
          (unsigned long long) n_dropped, longest_gap / 1e6);
  return 0;
}
