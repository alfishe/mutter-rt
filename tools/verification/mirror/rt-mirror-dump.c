/*
 * rt-mirror-dump: a client of mutter-rt's private UI protocol
 * (src/wayland/protocol/mutter-rt-ui.xml) standing in for the UI process
 * in tests: it keeps the mirrored state, prints all of it after every
 * batch, and sends the requests it reads from a command file.
 *
 *   rt-mirror-dump [-1] CMD_FIFO|- OUT|-
 *
 * Connects through MUTTER_RT_CORE_SOCKET (an fd, when the core started
 * it), else to WAYLAND_DISPLAY (the core then needs
 * MUTTER_RT_UI_ANY_CLIENT=1). -1: print the first batch (the whole state)
 * and exit. RT_MIRROR_DUMP_SLOW_START_MS: the pings of that many ms after
 * the start go unanswered (a UI whose JS takes long to start).
 *
 * Output, after every done (lines sorted where order does not matter):
 *   B serial
 *   M x y w h scale refresh_mhz primary connector
 *   K count active                       (workspaces)
 *   W id |title| class=C name=N app=A gtkapp=G type=T client=C layer=L pid=P
 *     frame=x,y,w,h buffer=x,y,w,h ws=N mon=N flags=0x.. parent=ID
 *   S id id ...                          (stack, bottom to top)
 *   F id                                 (focus)
 *   E
 * "X disconnected" when the core drops the connection (exit status 3).
 *
 * Commands, one per line:
 *   ws-append | ws-activate N | ws-remove N | ws-reorder I J
 *   struts X Y W H SIDE [X Y W H SIDE ...]
 *   win TITLE activate|focus|minimize|unminimize|maximize|unmaximize|
 *       fullscreen|unfullscreen|above|unabove|stick|unstick|close|kill|
 *       raise|lower|ws N|move X Y|resize X Y W H|monitor N
 *   sync                                 (prints "Y" once the core answered)
 *   quit
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "mutter-rt-ui-client-protocol.h"

#define MAX_WINDOWS 4096
#define MAX_MONITORS 16

typedef struct
{
  struct mutter_rt_mirror_window_v1 *obj;
  uint32_t id;
  char *title, *res_class, *res_name, *sandboxed, *gtkapp, *startup;
  uint32_t type, client, layer;
  int32_t pid;
  int32_t frame[4], buffer[4];
  int32_t ws, mon;
  uint32_t flags, parent, user_time;
  int removed;
} Win;

typedef struct
{
  int32_t x, y, w, h;
  double scale;
  uint32_t refresh, primary;
  char connector[64];
} Mon;

static struct wl_display *display;
static struct mutter_rt_ui_v1 *ui;
static struct mutter_rt_mirror_v1 *mirror;
static Win *wins[MAX_WINDOWS];
static int n_wins;
static Mon mons[MAX_MONITORS];
static int n_mons;
static uint32_t n_ws, active_ws, focus;
static uint32_t *stack;
static size_t n_stack;
static FILE *out;
static int once, batches;

static void
set_str (char **dst, const char *src)
{
  free (*dst);
  *dst = src ? strdup (src) : NULL;
}

static Win *
find_title (const char *title)
{
  int i;

  for (i = 0; i < n_wins; i++)
    if (!wins[i]->removed && wins[i]->title && strcmp (wins[i]->title, title) == 0)
      return wins[i];
  return NULL;
}

/* ---- window events ---- */

static void
w_title (void *data, struct mutter_rt_mirror_window_v1 *o, const char *title)
{
  set_str (&((Win *) data)->title, title);
}

static void
w_wm_class (void *data, struct mutter_rt_mirror_window_v1 *o, const char *c, const char *n)
{
  Win *w = data;

  set_str (&w->res_class, c);
  set_str (&w->res_name, n);
}

static void
w_app_ids (void *data, struct mutter_rt_mirror_window_v1 *o, const char *sandboxed,
           const char *gtkapp, const char *startup)
{
  Win *w = data;

  set_str (&w->sandboxed, sandboxed);
  set_str (&w->gtkapp, gtkapp);
  set_str (&w->startup, startup);
}

static void
w_gtk (void *data, struct mutter_rt_mirror_window_v1 *o, const char *a, const char *b,
       const char *c, const char *d, const char *e)
{
}

static void
w_kind (void *data, struct mutter_rt_mirror_window_v1 *o, uint32_t type,
        uint32_t client, int32_t pid, uint32_t layer)
{
  Win *w = data;

  w->type = type;
  w->client = client;
  w->pid = pid;
  w->layer = layer;
}

static void
w_frame (void *data, struct mutter_rt_mirror_window_v1 *o, int32_t x, int32_t y,
         int32_t wd, int32_t h)
{
  Win *w = data;

  w->frame[0] = x; w->frame[1] = y; w->frame[2] = wd; w->frame[3] = h;
}

static void
w_buffer (void *data, struct mutter_rt_mirror_window_v1 *o, int32_t x, int32_t y,
          int32_t wd, int32_t h)
{
  Win *w = data;

  w->buffer[0] = x; w->buffer[1] = y; w->buffer[2] = wd; w->buffer[3] = h;
}

static void
w_place (void *data, struct mutter_rt_mirror_window_v1 *o, int32_t ws, int32_t mon)
{
  Win *w = data;

  w->ws = ws;
  w->mon = mon;
}

static void
w_flags (void *data, struct mutter_rt_mirror_window_v1 *o, uint32_t flags)
{
  ((Win *) data)->flags = flags;
}

static void
w_parent (void *data, struct mutter_rt_mirror_window_v1 *o, uint32_t id)
{
  ((Win *) data)->parent = id;
}

static void
w_user_time (void *data, struct mutter_rt_mirror_window_v1 *o, uint32_t t)
{
  ((Win *) data)->user_time = t;
}

static void
w_removed (void *data, struct mutter_rt_mirror_window_v1 *o)
{
  Win *w = data;

  w->removed = 1;
  mutter_rt_mirror_window_v1_destroy (o);
  w->obj = NULL;
}

static const struct mutter_rt_mirror_window_v1_listener win_listener = {
  w_title, w_wm_class, w_app_ids, w_gtk, w_kind, w_frame, w_buffer, w_place,
  w_flags, w_parent, w_user_time, w_removed,
};

/* ---- mirror events ---- */

static void
m_monitors_reset (void *data, struct mutter_rt_mirror_v1 *m)
{
  n_mons = 0;
}

static void
m_monitor (void *data, struct mutter_rt_mirror_v1 *m, int32_t x, int32_t y,
           int32_t w, int32_t h, wl_fixed_t scale, uint32_t refresh,
           uint32_t primary, const char *connector)
{
  Mon *o;

  if (n_mons >= MAX_MONITORS)
    return;
  o = &mons[n_mons++];
  o->x = x; o->y = y; o->w = w; o->h = h;
  o->scale = wl_fixed_to_double (scale);
  o->refresh = refresh;
  o->primary = primary;
  snprintf (o->connector, sizeof o->connector, "%s", connector ? connector : "");
}

static void
m_workspaces (void *data, struct mutter_rt_mirror_v1 *m, uint32_t count, uint32_t active)
{
  n_ws = count;
  active_ws = active;
}

static void
m_window (void *data, struct mutter_rt_mirror_v1 *m,
          struct mutter_rt_mirror_window_v1 *obj, uint32_t id)
{
  Win *w;
  int i;

  /* drop the removed ones first: ids are unique, slots are not */
  for (i = 0; i < n_wins; i++)
    if (wins[i]->removed)
      {
        Win *r = wins[i];

        free (r->title); free (r->res_class); free (r->res_name);
        free (r->sandboxed); free (r->gtkapp); free (r->startup);
        free (r);
        wins[i--] = wins[--n_wins];
      }
  if (n_wins >= MAX_WINDOWS)
    {
      fprintf (stderr, "rt-mirror-dump: too many windows\n");
      exit (2);
    }
  w = calloc (1, sizeof *w);
  w->obj = obj;
  w->id = id;
  w->ws = w->mon = -1;
  wins[n_wins++] = w;
  mutter_rt_mirror_window_v1_add_listener (obj, &win_listener, w);
}

static void
m_stack (void *data, struct mutter_rt_mirror_v1 *m, struct wl_array *ids)
{
  free (stack);
  n_stack = ids->size / sizeof (uint32_t);
  stack = malloc (ids->size ? ids->size : 1);
  memcpy (stack, ids->data, ids->size);
}

static void
m_focus (void *data, struct mutter_rt_mirror_v1 *m, uint32_t id)
{
  focus = id;
}

static int
cmp_win (const void *a, const void *b)
{
  const Win *x = *(Win * const *) a, *y = *(Win * const *) b;

  return x->id < y->id ? -1 : x->id > y->id;
}

static const char *
s (const char *v)
{
  return v ? v : "-";
}

static void
m_done (void *data, struct mutter_rt_mirror_v1 *m, uint32_t serial)
{
  Win *sorted[MAX_WINDOWS];
  int i, n = 0;
  size_t k;

  fprintf (out, "B %u\n", serial);
  for (i = 0; i < n_mons; i++)
    fprintf (out, "M %d %d %d %d %.3f %u %u %s\n", mons[i].x, mons[i].y, mons[i].w,
             mons[i].h, mons[i].scale, mons[i].refresh, mons[i].primary,
             mons[i].connector);
  fprintf (out, "K %u %u\n", n_ws, active_ws);
  for (i = 0; i < n_wins; i++)
    if (!wins[i]->removed)
      sorted[n++] = wins[i];
  qsort (sorted, n, sizeof sorted[0], cmp_win);
  for (i = 0; i < n; i++)
    {
      Win *w = sorted[i];

      fprintf (out, "W %u |%s| class=%s name=%s app=%s gtkapp=%s type=%u client=%u "
               "layer=%u pid=%d frame=%d,%d,%d,%d buffer=%d,%d,%d,%d ws=%d mon=%d "
               "flags=0x%x parent=%u\n",
               w->id, s (w->title), s (w->res_class), s (w->res_name),
               s (w->sandboxed), s (w->gtkapp), w->type, w->client, w->layer, w->pid,
               w->frame[0], w->frame[1], w->frame[2], w->frame[3],
               w->buffer[0], w->buffer[1], w->buffer[2], w->buffer[3],
               w->ws, w->mon, w->flags, w->parent);
    }
  fprintf (out, "S");
  for (k = 0; k < n_stack; k++)
    fprintf (out, " %u", stack[k]);
  fprintf (out, "\nF %u\nE\n", focus);
  fflush (out);
  batches++;
  if (once)
    exit (0);
}

static long long
monotonic_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static long long started_ms;

static void
m_ping (void *data, struct mutter_rt_mirror_v1 *m, uint32_t serial)
{
  const char *slow = getenv ("RT_MIRROR_DUMP_SLOW_START_MS");

  if (slow && monotonic_ms () - started_ms < atoll (slow))
    return;
  mutter_rt_mirror_v1_pong (m, serial);
}

static const struct mutter_rt_mirror_v1_listener mirror_listener = {
  m_monitors_reset, m_monitor, m_workspaces, m_window, m_stack, m_focus, m_done,
  m_ping,
};

static void
reg_global (void *data, struct wl_registry *r, uint32_t name, const char *iface,
            uint32_t version)
{
  if (strcmp (iface, mutter_rt_ui_v1_interface.name) == 0)
    ui = wl_registry_bind (r, name, &mutter_rt_ui_v1_interface, 1);
}

static void
reg_remove (void *data, struct wl_registry *r, uint32_t name)
{
}

static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

/* ---- commands ---- */

static void
sync_done (void *data, struct wl_callback *cb, uint32_t t)
{
  fprintf (out, "Y\n");
  fflush (out);
  wl_callback_destroy (cb);
}

static const struct wl_callback_listener sync_listener = { sync_done };

static void
command (char *line)
{
  char *argv[64];
  int argc = 0;
  char *tok, *save = NULL;

  for (tok = strtok_r (line, " \t\n", &save); tok && argc < 64;
       tok = strtok_r (NULL, " \t\n", &save))
    argv[argc++] = tok;
  if (argc == 0)
    return;

  if (strcmp (argv[0], "quit") == 0)
    exit (0);
  else if (strcmp (argv[0], "sync") == 0)
    wl_callback_add_listener (wl_display_sync (display), &sync_listener, NULL);
  else if (strcmp (argv[0], "ws-append") == 0)
    mutter_rt_mirror_v1_append_workspace (mirror, 0);
  else if (strcmp (argv[0], "ws-activate") == 0 && argc == 2)
    mutter_rt_mirror_v1_activate_workspace (mirror, atoi (argv[1]), 0);
  else if (strcmp (argv[0], "ws-remove") == 0 && argc == 2)
    mutter_rt_mirror_v1_remove_workspace (mirror, atoi (argv[1]), 0);
  else if (strcmp (argv[0], "ws-reorder") == 0 && argc == 3)
    mutter_rt_mirror_v1_reorder_workspace (mirror, atoi (argv[1]), atoi (argv[2]));
  else if (strcmp (argv[0], "struts") == 0 && (argc - 1) % 5 == 0)
    {
      struct wl_array a;
      int i;

      wl_array_init (&a);
      for (i = 1; i < argc; i++)
        *(int32_t *) wl_array_add (&a, sizeof (int32_t)) = atoi (argv[i]);
      mutter_rt_mirror_v1_set_struts (mirror, &a);
      wl_array_release (&a);
    }
  else if (strcmp (argv[0], "win") == 0 && argc >= 3)
    {
      Win *w = find_title (argv[1]);
      struct mutter_rt_mirror_window_v1 *o;
      const char *op = argv[2];

      if (!w || !w->obj)
        {
          fprintf (out, "? no window %s\n", argv[1]);
          fflush (out);
          return;
        }
      o = w->obj;
      if (strcmp (op, "activate") == 0) mutter_rt_mirror_window_v1_activate (o, 0);
      else if (strcmp (op, "focus") == 0) mutter_rt_mirror_window_v1_focus (o, 0);
      else if (strcmp (op, "minimize") == 0) mutter_rt_mirror_window_v1_set_minimized (o, 1);
      else if (strcmp (op, "unminimize") == 0) mutter_rt_mirror_window_v1_set_minimized (o, 0);
      else if (strcmp (op, "maximize") == 0) mutter_rt_mirror_window_v1_maximize (o, 3);
      else if (strcmp (op, "unmaximize") == 0) mutter_rt_mirror_window_v1_unmaximize (o, 3);
      else if (strcmp (op, "fullscreen") == 0) mutter_rt_mirror_window_v1_set_fullscreen (o, 1);
      else if (strcmp (op, "unfullscreen") == 0) mutter_rt_mirror_window_v1_set_fullscreen (o, 0);
      else if (strcmp (op, "above") == 0) mutter_rt_mirror_window_v1_set_above (o, 1);
      else if (strcmp (op, "unabove") == 0) mutter_rt_mirror_window_v1_set_above (o, 0);
      else if (strcmp (op, "stick") == 0) mutter_rt_mirror_window_v1_set_on_all_workspaces (o, 1);
      else if (strcmp (op, "unstick") == 0) mutter_rt_mirror_window_v1_set_on_all_workspaces (o, 0);
      else if (strcmp (op, "close") == 0) mutter_rt_mirror_window_v1_close (o, 0);
      else if (strcmp (op, "kill") == 0) mutter_rt_mirror_window_v1_kill (o);
      else if (strcmp (op, "raise") == 0) mutter_rt_mirror_window_v1_raise (o);
      else if (strcmp (op, "lower") == 0) mutter_rt_mirror_window_v1_lower (o);
      else if (strcmp (op, "ws") == 0 && argc == 4)
        mutter_rt_mirror_window_v1_change_workspace (o, atoi (argv[3]));
      else if (strcmp (op, "move") == 0 && argc == 5)
        mutter_rt_mirror_window_v1_move_frame (o, atoi (argv[3]), atoi (argv[4]));
      else if (strcmp (op, "resize") == 0 && argc == 7)
        mutter_rt_mirror_window_v1_move_resize_frame (o, atoi (argv[3]), atoi (argv[4]),
                                                      atoi (argv[5]), atoi (argv[6]));
      else if (strcmp (op, "monitor") == 0 && argc == 4)
        mutter_rt_mirror_window_v1_move_to_monitor (o, atoi (argv[3]));
      else
        {
          fprintf (out, "? bad command\n");
          fflush (out);
        }
    }
  else
    {
      fprintf (out, "? bad command\n");
      fflush (out);
    }
}

int
main (int argc, char **argv)
{
  const char *sock = getenv ("MUTTER_RT_CORE_SOCKET");
  struct wl_registry *reg;
  int cmd_fd = -1;
  char buf[65536];
  size_t used = 0;

  started_ms = monotonic_ms ();
  if (argc > 1 && strcmp (argv[1], "-1") == 0)
    {
      once = 1;
      argc--;
      argv++;
    }
  if (argc != 3)
    {
      fprintf (stderr, "usage: rt-mirror-dump [-1] CMD_FIFO|- OUT|-\n");
      return 2;
    }
  out = strcmp (argv[2], "-") == 0 ? stdout : fopen (argv[2], "w");
  if (!out)
    {
      perror (argv[2]);
      return 2;
    }
  if (strcmp (argv[1], "-") != 0)
    {
      /* O_RDWR: the FIFO never reports EOF when a writer goes */
      cmd_fd = open (argv[1], O_RDWR | O_NONBLOCK);
      if (cmd_fd < 0)
        {
          perror (argv[1]);
          return 2;
        }
    }

  if (sock)
    {
      int fd = atoi (sock);

      unsetenv ("MUTTER_RT_CORE_SOCKET");
      display = wl_display_connect_to_fd (fd);
    }
  else
    {
      display = wl_display_connect (NULL);
    }
  if (!display)
    {
      fprintf (stderr, "rt-mirror-dump: cannot connect\n");
      return 2;
    }
  reg = wl_display_get_registry (display);
  wl_registry_add_listener (reg, &reg_listener, NULL);
  wl_display_roundtrip (display);
  if (!ui)
    {
      fprintf (stderr, "rt-mirror-dump: no mutter_rt_ui_v1 (not the core's UI?)\n");
      return 2;
    }
  mirror = mutter_rt_ui_v1_get_mirror (ui);
  mutter_rt_mirror_v1_add_listener (mirror, &mirror_listener, NULL);

  for (;;)
    {
      struct pollfd p[2] = {
        { wl_display_get_fd (display), POLLIN, 0 },
        { cmd_fd, POLLIN, 0 },
      };

      while (wl_display_prepare_read (display) != 0)
        if (wl_display_dispatch_pending (display) < 0)
          goto gone;
      if (wl_display_flush (display) < 0 && errno != EAGAIN)
        {
          wl_display_cancel_read (display);
          goto gone;
        }
      if (poll (p, cmd_fd >= 0 ? 2 : 1, -1) < 0)
        {
          wl_display_cancel_read (display);
          if (errno == EINTR)
            continue;
          return 2;
        }
      if (p[0].revents & (POLLIN | POLLHUP | POLLERR))
        {
          if (wl_display_read_events (display) < 0)
            goto gone;
        }
      else
        {
          wl_display_cancel_read (display);
        }
      if (wl_display_dispatch_pending (display) < 0)
        goto gone;
      if (cmd_fd >= 0 && (p[1].revents & POLLIN))
        {
          ssize_t r = read (cmd_fd, buf + used, sizeof buf - 1 - used);
          char *nl;

          if (r > 0)
            {
              used += (size_t) r;
              buf[used] = 0;
              while ((nl = memchr (buf, '\n', used)))
                {
                  size_t len = (size_t) (nl - buf) + 1;

                  *nl = 0;
                  command (buf);
                  memmove (buf, buf + len, used - len);
                  used -= len;
                  buf[used] = 0;
                }
              if (used == sizeof buf - 1)
                used = 0;
            }
        }
    }

gone:
  fprintf (out, "X disconnected\n");
  fflush (out);
  return 3;
}
