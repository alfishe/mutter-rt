/*
 * mutter-rt: one iteration of a main loop that holds back its least urgent
 * sources for a while (the UI's: while an animation runs).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <glib.h>
#include <stdint.h>

/*
 * The UI's main thread runs the shell's JS and draws the UI's frames. GJS
 * runs its full garbage collection (20-110 ms at 4K, the shell's heap
 * marked in one piece) from a G_PRIORITY_LOW timeout 10 s after a wrapped
 * GObject was released, i.e. after nearly every animation: whenever it
 * comes, the next frame waits for it (30-50 ms: two or three frames of an
 * animation lost). Held back while an animation runs, it runs on a still
 * picture after it (meta-wayland-rt-ui-client.c, hold_low_until ()).
 *
 * clutter_main_loop_gate_iterate () is g_main_context_iteration (CONTEXT,
 * TRUE), except when HOLD_UNTIL_US is not -1: sources of G_PRIORITY_LOW and
 * below are neither dispatched nor polled, and when only such sources are
 * ready the loop sleeps until HOLD_UNTIL_US (CLOCK_MONOTONIC, the next
 * frame's dispatch) or until a polled fd wakes it, instead of spinning, in polls
 * of at most 1 ms: GLib reports a single timeout, already 0 because of the
 * held source, so more urgent timeouts are looked at every millisecond
 * (a sleep to HOLD_UNTIL_US made them up to a frame late: more frames
 * shown twice).
 *
 * g_main_context_check () stops at MAX_PRIORITY only after a more urgent
 * source was found ready: the gate's own source, just above
 * G_PRIORITY_LOW, is ready in the check phase (never in prepare, which
 * would make the loop spin) while sources are held.
 */

typedef struct
{
  GSource source;
  gboolean holding;
} ClutterMainLoopGateSource;

typedef struct
{
  GMainContext *context;
  ClutterMainLoopGateSource *stop;
  GArray *fds;
} ClutterMainLoopGate;

static inline gboolean
clutter_main_loop_gate_stop_prepare (GSource *source,
                                     int     *timeout)
{
  *timeout = -1;
  return FALSE;
}

static inline gboolean
clutter_main_loop_gate_stop_check (GSource *source)
{
  return ((ClutterMainLoopGateSource *) source)->holding;
}

static inline gboolean
clutter_main_loop_gate_stop_dispatch (GSource     *source,
                                      GSourceFunc  callback,
                                      gpointer     data)
{
  return G_SOURCE_CONTINUE;
}

static GSourceFuncs clutter_main_loop_gate_stop_funcs = {
  .prepare = clutter_main_loop_gate_stop_prepare,
  .check = clutter_main_loop_gate_stop_check,
  .dispatch = clutter_main_loop_gate_stop_dispatch,
};

/* CONTEXT: NULL for the default one */
static inline ClutterMainLoopGate *
clutter_main_loop_gate_new (GMainContext *context)
{
  ClutterMainLoopGate *gate = g_new0 (ClutterMainLoopGate, 1);
  GSource *stop = g_source_new (&clutter_main_loop_gate_stop_funcs,
                                sizeof (ClutterMainLoopGateSource));

  gate->context = context ? g_main_context_ref (context) : g_main_context_ref_thread_default ();
  g_source_set_priority (stop, G_PRIORITY_LOW - 1);
  g_source_set_static_name (stop, "[mutter-rt] main loop gate");
  g_source_attach (stop, gate->context);
  gate->stop = (ClutterMainLoopGateSource *) stop;
  gate->fds = g_array_new (FALSE, TRUE, sizeof (GPollFD));
  return gate;
}

static inline void
clutter_main_loop_gate_free (ClutterMainLoopGate *gate)
{
  g_source_destroy ((GSource *) gate->stop);
  g_source_unref ((GSource *) gate->stop);
  g_array_unref (gate->fds);
  g_main_context_unref (gate->context);
  g_free (gate);
}

/* Returns whether a ready source was held back. */
static inline gboolean
clutter_main_loop_gate_iterate (ClutterMainLoopGate *gate,
                                int64_t              hold_until_us)
{
  GMainContext *context = gate->context;
  int max_priority, priority, timeout, n;
  gboolean held = FALSE;
  GPollFunc poll_func;

  if (!g_main_context_acquire (context))
    return FALSE;
  gate->stop->holding = FALSE;
  g_main_context_prepare (context, &max_priority);
  priority = max_priority;
  if (hold_until_us >= 0 && priority >= G_PRIORITY_LOW)
    {
      held = priority != G_MAXINT;
      priority = G_PRIORITY_LOW - 1;
      gate->stop->holding = TRUE;
    }
  for (;;)
    {
      n = g_main_context_query (context, priority, &timeout,
                                (GPollFD *) gate->fds->data, (int) gate->fds->len);
      if (n <= (int) gate->fds->len)
        break;
      g_array_set_size (gate->fds, n);
    }
  if (held)
    {
      int64_t wait_us = hold_until_us - g_get_monotonic_time ();

      /* at most 1 ms at a time: more urgent timeouts stay on time */
      timeout = wait_us <= 0 ? 0 : 1;
    }
  poll_func = g_main_context_get_poll_func (context);
  poll_func ((GPollFD *) gate->fds->data, n, timeout);
  g_main_context_check (context, priority, (GPollFD *) gate->fds->data, n);
  g_main_context_dispatch (context);
  gate->stop->holding = FALSE;
  g_main_context_release (context);
  return held;
}
