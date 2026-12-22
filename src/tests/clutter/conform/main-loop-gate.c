/*
 * mutter-rt: a main loop holding back its least urgent sources for a while
 * (clutter/clutter-main-loop-gate.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <glib.h>
#include <glib-unix.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>

#include "clutter/clutter-main-loop-gate.h"

static gboolean
count_cb (gpointer data)
{
  (*(int *) data)++;
  return G_SOURCE_REMOVE;
}

static GSource *
add_idle (GMainContext *context,
          int           priority,
          int          *counter)
{
  GSource *source = g_idle_source_new ();

  g_source_set_priority (source, priority);
  g_source_set_callback (source, count_cb, counter, NULL);
  g_source_attach (source, context);
  return source;
}

/* GJS's collection: a G_PRIORITY_LOW timeout, due */
static GSource *
add_low_timeout (GMainContext *context,
                 int          *counter)
{
  GSource *source = g_timeout_source_new (0);

  g_source_set_priority (source, G_PRIORITY_LOW);
  g_source_set_callback (source, count_cb, counter, NULL);
  g_source_attach (source, context);
  return source;
}

/* held until the given time, without spinning: iterations sleep up to it,
 * a millisecond at a time */
static void
main_loop_gate_holds_low (void)
{
  g_autoptr (GMainContext) context = g_main_context_new ();
  ClutterMainLoopGate *gate = clutter_main_loop_gate_new (context);
  g_autoptr (GSource) low = NULL;
  int low_runs = 0, iterations = 0;
  int64_t start, until;

  low = add_low_timeout (context, &low_runs);
  g_usleep (2000);
  start = g_get_monotonic_time ();
  until = start + 30000;
  while (g_get_monotonic_time () < until)
    {
      g_assert_true (clutter_main_loop_gate_iterate (gate, until));
      iterations++;
    }
  g_assert_cmpint (low_runs, ==, 0);
  g_assert_cmpint (iterations, <=, 40);
  /* the frame drawn: it runs */
  g_assert_false (clutter_main_loop_gate_iterate (gate, -1));
  g_assert_cmpint (low_runs, ==, 1);
  clutter_main_loop_gate_free (gate);
}

static gboolean
stamp_cb (gpointer data)
{
  *(int64_t *) data = g_get_monotonic_time ();
  return G_SOURCE_REMOVE;
}

/* a more urgent timeout due before the frame runs on time, not at the
 * frame (GLib reports one timeout, 0 because of the held source) */
static void
main_loop_gate_urgent_timeout_on_time (void)
{
  g_autoptr (GMainContext) context = g_main_context_new ();
  ClutterMainLoopGate *gate = clutter_main_loop_gate_new (context);
  g_autoptr (GSource) low = NULL;
  g_autoptr (GSource) urgent = NULL;
  int low_runs = 0;
  int64_t start, ran = 0;

  low = add_low_timeout (context, &low_runs);
  g_usleep (2000);
  start = g_get_monotonic_time ();
  urgent = g_timeout_source_new (5);
  g_source_set_callback (urgent, stamp_cb, &ran, NULL);
  g_source_attach (urgent, context);
  while (!ran && g_get_monotonic_time () < start + 30000)
    clutter_main_loop_gate_iterate (gate, start + 30000);
  g_assert_cmpint (ran, >, 0);
  g_assert_cmpint (ran - start, <, 12000);
  g_assert_cmpint (low_runs, ==, 0);
  clutter_main_loop_gate_free (gate);
}

/* more urgent sources run as usual meanwhile */
static void
main_loop_gate_runs_urgent (void)
{
  g_autoptr (GMainContext) context = g_main_context_new ();
  ClutterMainLoopGate *gate = clutter_main_loop_gate_new (context);
  g_autoptr (GSource) low = NULL;
  g_autoptr (GSource) idle = NULL;
  int low_runs = 0, idle_runs = 0;

  low = add_low_timeout (context, &low_runs);
  idle = add_idle (context, G_PRIORITY_DEFAULT_IDLE, &idle_runs);
  g_usleep (2000);
  clutter_main_loop_gate_iterate (gate, g_get_monotonic_time () + 30000);
  g_assert_cmpint (idle_runs, ==, 1);
  g_assert_cmpint (low_runs, ==, 0);
  clutter_main_loop_gate_free (gate);
}

static gboolean
fd_cb (int          fd,
       GIOCondition condition,
       gpointer     data)
{
  char byte;

  g_assert_cmpint (read (fd, &byte, 1), ==, 1);
  (*(int *) data)++;
  return G_SOURCE_CONTINUE;
}

static gpointer
write_later (gpointer data)
{
  g_usleep (5000);
  g_assert_cmpint (write (GPOINTER_TO_INT (data), "x", 1), ==, 1);
  return NULL;
}

/* an fd (the core's socket, input) wakes a held loop at once */
static void
main_loop_gate_fd_wakes (void)
{
  g_autoptr (GMainContext) context = g_main_context_new ();
  ClutterMainLoopGate *gate = clutter_main_loop_gate_new (context);
  g_autoptr (GSource) low = NULL;
  g_autoptr (GSource) fd_source = NULL;
  g_autoptr (GThread) thread = NULL;
  int low_runs = 0, fd_runs = 0;
  int pipe_fds[2];
  int64_t start;

  g_assert_true (g_unix_open_pipe (pipe_fds, O_CLOEXEC, NULL));
  fd_source = g_unix_fd_source_new (pipe_fds[0], G_IO_IN);
  g_source_set_callback (fd_source, (GSourceFunc) fd_cb, &fd_runs, NULL);
  g_source_attach (fd_source, context);
  low = add_low_timeout (context, &low_runs);
  g_usleep (2000);
  thread = g_thread_new ("write", write_later, GINT_TO_POINTER (pipe_fds[1]));
  start = g_get_monotonic_time ();
  while (fd_runs == 0 && g_get_monotonic_time () - start < 1000000)
    clutter_main_loop_gate_iterate (gate, start + 1000000);
  g_assert_cmpint (fd_runs, ==, 1);
  g_assert_cmpint (low_runs, ==, 0);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 500000);
  g_thread_join (g_steal_pointer (&thread));
  close (pipe_fds[0]);
  close (pipe_fds[1]);
  clutter_main_loop_gate_free (gate);
}

int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/main-loop-gate/holds-low", main_loop_gate_holds_low);
  g_test_add_func ("/main-loop-gate/runs-urgent", main_loop_gate_runs_urgent);
  g_test_add_func ("/main-loop-gate/urgent-timeout-on-time",
                   main_loop_gate_urgent_timeout_on_time);
  g_test_add_func ("/main-loop-gate/fd-wakes", main_loop_gate_fd_wakes);
  return g_test_run ();
}
