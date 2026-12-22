/*
 * Copyright (C) 2007,2008,2009,2010,2011  Intel Corporation.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.

 * Authors:
 *  Matthew Allum
 *  Robert Bragg
 *  Neil Roberts
 *  Emmanuele Bassi
 */

#include "config.h"

#include "backends/meta-stage-view-private.h"
#include "core/util-private.h"

typedef struct _MetaStageViewPrivate
{
  /* Damage history, in stage view render target framebuffer coordinate space.
   */
  ClutterDamageHistory *damage_history;

  guint notify_presented_handle_id;

  /* mutter-rt: frames shown by another process, not yet presented, oldest
   * first (NotifyPresentedClosure); the fallback if it never says */
  GQueue deferred_queue;
  guint deferred_timeout_id;
  gboolean next_frame_fenced;

  CoglFrameClosure *frame_cb_closure;

  int inhibit_cursor_overlay_count;
} MetaStageViewPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (MetaStageView, meta_stage_view,
                            CLUTTER_TYPE_STAGE_VIEW)

static void
frame_cb (CoglOnscreen  *onscreen,
          CoglFrameEvent frame_event,
          CoglFrameInfo *frame_info,
          void          *user_data)
{
  ClutterStageView *view = user_data;

  if (frame_event == COGL_FRAME_EVENT_SYNC)
    return;

  if (cogl_frame_info_get_is_symbolic (frame_info))
    {
      clutter_stage_view_notify_ready (view);
    }
  else
    {
      ClutterFrameInfo clutter_frame_info;
      ClutterFrameInfoFlag flags = CLUTTER_FRAME_INFO_FLAG_NONE;

      if (cogl_frame_info_is_hw_clock (frame_info))
        flags |= CLUTTER_FRAME_INFO_FLAG_HW_CLOCK;

      if (cogl_frame_info_is_zero_copy (frame_info))
        flags |= CLUTTER_FRAME_INFO_FLAG_ZERO_COPY;

      if (cogl_frame_info_is_vsync (frame_info))
        flags |= CLUTTER_FRAME_INFO_FLAG_VSYNC;

      clutter_frame_info = (ClutterFrameInfo) {
        .global_frame_counter = cogl_frame_info_get_global_frame_counter (frame_info),
        .view_frame_counter = cogl_frame_info_get_view_frame_counter (frame_info),
        .refresh_rate = cogl_frame_info_get_refresh_rate (frame_info),
        .presentation_time =
          cogl_frame_info_get_presentation_time_us (frame_info),
        .flags = flags,
        .sequence = cogl_frame_info_get_sequence (frame_info),
        .kms_ready_time_us =
          cogl_frame_info_get_kms_ready_time_us (frame_info),
      };
      clutter_stage_view_notify_presented (view, &clutter_frame_info);
    }
}

static void
meta_stage_view_dispose (GObject *object)
{
  MetaStageView *view = META_STAGE_VIEW (object);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  ClutterStageView *stage_view = CLUTTER_STAGE_VIEW (view);

  g_clear_handle_id (&priv->notify_presented_handle_id, g_source_remove);
  g_clear_handle_id (&priv->deferred_timeout_id, g_source_remove);
  g_queue_clear_full (&priv->deferred_queue, g_free);
  g_clear_pointer (&priv->damage_history, clutter_damage_history_free);

  if (priv->frame_cb_closure)
    {
      CoglFramebuffer *framebuffer;

      framebuffer = clutter_stage_view_get_onscreen (stage_view);
      cogl_onscreen_remove_frame_callback (COGL_ONSCREEN (framebuffer),
                                           priv->frame_cb_closure);
      priv->frame_cb_closure = NULL;
    }

  G_OBJECT_CLASS (meta_stage_view_parent_class)->dispose (object);
}

static void
meta_stage_view_constructed (GObject *object)
{
  MetaStageView *view = META_STAGE_VIEW (object);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  ClutterStageView *stage_view = CLUTTER_STAGE_VIEW (view);
  CoglFramebuffer *framebuffer;

  framebuffer = clutter_stage_view_get_onscreen (stage_view);
  if (framebuffer && COGL_IS_ONSCREEN (framebuffer))
    {
      priv->frame_cb_closure =
        cogl_onscreen_add_frame_callback (COGL_ONSCREEN (framebuffer),
                                          frame_cb,
                                          view,
                                          NULL);
    }

  G_OBJECT_CLASS (meta_stage_view_parent_class)->constructed (object);
}

static ClutterPaintFlag
meta_stage_view_get_default_paint_flags (ClutterStageView *clutter_view)
{
  MetaStageView *view = META_STAGE_VIEW (clutter_view);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  if (priv->inhibit_cursor_overlay_count > 0)
    return CLUTTER_PAINT_FLAG_NO_CURSORS;
  else
    return CLUTTER_PAINT_FLAG_NONE;
}

static void
meta_stage_view_init (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  priv->damage_history = clutter_damage_history_new ();
}

static void
meta_stage_view_class_init (MetaStageViewClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  ClutterStageViewClass *view_class = CLUTTER_STAGE_VIEW_CLASS (klass);

  object_class->constructed = meta_stage_view_constructed;
  object_class->dispose = meta_stage_view_dispose;

  view_class->get_default_paint_flags =
    meta_stage_view_get_default_paint_flags;
}

ClutterDamageHistory *
meta_stage_view_get_damage_history (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  return priv->damage_history;
}

typedef struct _NotifyPresentedClosure
{
  ClutterStageView *view;
  ClutterFrameInfo frame_info;
  int64_t deferred_us; /* deferred: when its swap was */
  gboolean ready_pending; /* its GPU work fenced, the time not known yet */
} NotifyPresentedClosure;

static gboolean
notify_presented_idle (gpointer user_data)
{
  NotifyPresentedClosure *closure = user_data;
  MetaStageView *view = META_STAGE_VIEW (closure->view);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  priv->notify_presented_handle_id = 0;
  clutter_stage_view_notify_presented (closure->view, &closure->frame_info);

  return G_SOURCE_REMOVE;
}

/*
 * mutter-rt's UI: an offscreen view whose frames another process (the core)
 * shows. A virtual vblank of the view's own (above) is at a phase of its
 * own: a frame done after the view's vblank but before the core took its
 * frame is shown by the core at once, while the view's frame clock takes it
 * as presented a refresh later and starts the next frame a refresh late;
 * the core shows one frame twice (measured, 4K at 60 Hz: a gap of 33 ms in
 * about every other overview transition). Here the frame is presented when
 * the core has taken it (meta_stage_view_present_deferred), as a nested
 * compositor's frames are; the frame clock starts the next frame from the
 * core's frame. A frame the core has not taken DEFERRED_TIMEOUT_MS after
 * its swap is presented then (the clock never stalls). The timeout is the
 * oldest waiting frame's: with the UI's frames pipelined (triple buffering)
 * the queue is seldom empty, and a timeout armed for the queue as a whole
 * presented a frame the core was about to take (measured at 144 Hz: 1-3
 * per shell-ui run).
 */
#define DEFERRED_TIMEOUT_MS 100

static gboolean on_deferred_timeout (gpointer user_data);

/* the timeout of the oldest frame waiting, none if none waits */
static void
arm_deferred_timeout (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *head = g_queue_peek_head (&priv->deferred_queue);
  int64_t left_us;

  g_clear_handle_id (&priv->deferred_timeout_id, g_source_remove);
  if (!head)
    return;
  left_us = head->deferred_us + DEFERRED_TIMEOUT_MS * 1000 - g_get_monotonic_time ();
  priv->deferred_timeout_id =
    g_timeout_add (left_us > 0 ? (guint) ((left_us + 999) / 1000) : 0,
                   on_deferred_timeout, view);
}

static gboolean
on_deferred_timeout (gpointer user_data)
{
  MetaStageView *view = META_STAGE_VIEW (user_data);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *closure;
  int64_t now_us = g_get_monotonic_time ();

  priv->deferred_timeout_id = 0;
  /* the frames waiting that long; the later ones keep their time */
  while ((closure = g_queue_peek_head (&priv->deferred_queue)) &&
         now_us - closure->deferred_us >= DEFERRED_TIMEOUT_MS * 1000)
    {
      g_queue_pop_head (&priv->deferred_queue);
      /* the frame clock takes the wait for its render time: the next
       * frames start too early (the shell-ui test counts these) */
      meta_topic (META_DEBUG_RENDER,
                  "mutter-rt UI: frame %" G_GINT64_FORMAT " presented after "
                  "%d ms without the core taking it",
                  closure->frame_info.global_frame_counter, DEFERRED_TIMEOUT_MS);
      if (closure->ready_pending)
        closure->frame_info.kms_ready_time_us = now_us;
      closure->frame_info.presentation_time = now_us;
      clutter_stage_view_notify_presented (closure->view, &closure->frame_info);
      g_free (closure);
    }
  arm_deferred_timeout (view);
  return G_SOURCE_REMOVE;
}

/*
 * The UI's frames pipelined (the frame clock's triple buffering: a frame
 * started before the core took the one before; the UI client's flip queue
 * holds its commit until then). At 144 Hz a UI frame does not fit in a
 * refresh less the trip to the core: serial, the overview ran at every
 * other refresh (12-19 frames a transition where 23-31 pipelined, the
 * container, 1080p, two monitors), at the same latency. At 60 Hz serial
 * frames fit and pipelining showed slightly fewer frames: serial there.
 * Pipelined above UI_PIPELINE_MIN_HZ.
 */
#define UI_PIPELINE_MIN_HZ 90.0f

static gboolean
ui_pipeline_allowed (float refresh_rate)
{
  return refresh_rate > UI_PIPELINE_MIN_HZ;
}

/*
 * A transition's first frames (after a timeline is added) start by the
 * longest such frames of the last 30 s, not the ordinary estimate, which
 * the cheap live preview frames of an overview left open bring down within
 * a second: its closing's first frames (9-12 ms at 4K) then missed the
 * core's frame (clutter_frame_clock_set_transition_estimate). Serial
 * frames only: pipelined (144 Hz) a transition frame's update includes the
 * wait for the core (p50 10.6 ms at 144 Hz), so the transitions' max sits
 * at the two-refresh cap and gained nothing (closings' 2nd and 3rd
 * intervals doubled 6 in 48 on, 14 in 96 off).
 */

/*
 * The overview's opening builds it in its first frame (28-42 ms at 60 Hz,
 * offscreens for icons' shadows and the like): its animations, started in
 * that frame, jumped two or three refreshes into their course at the second.
 * The first step of a UI timeline is now at most a refresh
 * (clutter-timeline-step.h).
 */

void
meta_stage_view_defer_fake_swap (MetaStageView *view,
                                 int64_t        global_frame_counter,
                                 int64_t        view_frame_counter)
{
  ClutterStageView *clutter_view = CLUTTER_STAGE_VIEW (view);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *closure;
  int64_t now_us = g_get_monotonic_time ();
  gboolean pipelined;

  closure = g_new0 (NotifyPresentedClosure, 1);
  closure->view = clutter_view;
  closure->frame_info = (ClutterFrameInfo) {
    .global_frame_counter = global_frame_counter,
    .view_frame_counter = view_frame_counter,
    .refresh_rate = clutter_stage_view_get_refresh_rate (clutter_view),
    .presentation_time = now_us,
    .flags = CLUTTER_FRAME_INFO_FLAG_VSYNC,
    /* the frame clock learns the time from dispatch to swap (the frame is
     * ready for the core then) */
    .kms_ready_time_us = now_us,
  };
  pipelined = ui_pipeline_allowed (closure->frame_info.refresh_rate);
  clutter_frame_clock_set_triple_buffering_allowed (
    clutter_stage_view_get_frame_clock (clutter_view), pipelined);
  clutter_frame_clock_set_cap_timeline_first_step (
    clutter_stage_view_get_frame_clock (clutter_view), TRUE);
  clutter_frame_clock_set_transition_estimate (
    clutter_stage_view_get_frame_clock (clutter_view), !pipelined);
  closure->deferred_us = now_us;
  closure->ready_pending = priv->next_frame_fenced;
  priv->next_frame_fenced = FALSE;
  g_queue_push_tail (&priv->deferred_queue, closure);
  if (!priv->deferred_timeout_id)
    arm_deferred_timeout (view);
}

/*
 * The UI's frame goes to the core with a fence of its GPU work, not after
 * a glFinish (meta-wayland-rt-ui-client.c, fence_or_finish): its swap is
 * then before its rendering is done. The frame clock takes the time from
 * dispatch to ready for its estimate: the UI client says when the fence
 * signalled. The next deferred swap of VIEW is fenced
 * (meta_stage_view_set_next_frame_fenced); its fence signalled at READY_US
 * (meta_stage_view_set_frame_ready).
 */
void
meta_stage_view_set_next_frame_fenced (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  priv->next_frame_fenced = TRUE;
}

void
meta_stage_view_set_frame_ready (MetaStageView *view,
                                 int64_t        global_frame_counter,
                                 int64_t        ready_us)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  GList *l;

  for (l = priv->deferred_queue.head; l; l = l->next)
    {
      NotifyPresentedClosure *closure = l->data;

      if (closure->frame_info.global_frame_counter == global_frame_counter &&
          closure->ready_pending)
        {
          closure->frame_info.kms_ready_time_us = ready_us;
          closure->ready_pending = FALSE;
          return;
        }
    }
}

/* the frames up to COUNTER (meta_stage_view_defer_fake_swap) are presented
 * at PRESENTATION_US (CLOCK_MONOTONIC); FALSE if none was waiting (the
 * timeout presented them) */
gboolean
meta_stage_view_present_deferred (MetaStageView *view,
                                  int64_t        counter,
                                  int64_t        presentation_us)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *closure;
  gboolean any = FALSE;

  while ((closure = g_queue_peek_head (&priv->deferred_queue)) &&
         closure->frame_info.global_frame_counter <= counter)
    {
      g_queue_pop_head (&priv->deferred_queue);
      /* taken before its fence's time came: the core applied it, so its
       * GPU work was done by now (later than true: frames start earlier) */
      if (closure->ready_pending)
        closure->frame_info.kms_ready_time_us = g_get_monotonic_time ();
      closure->frame_info.presentation_time = presentation_us;
      clutter_stage_view_notify_presented (closure->view, &closure->frame_info);
      g_free (closure);
      any = TRUE;
    }
  if (any)
    arm_deferred_timeout (view);
  return any;
}

void
meta_stage_view_perform_fake_swap (MetaStageView *view,
                                   int64_t        global_frame_counter,
                                   int64_t        view_frame_counter)
{
  ClutterStageView *clutter_view = CLUTTER_STAGE_VIEW (view);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *closure;

  closure = g_new0 (NotifyPresentedClosure, 1);
  closure->view = clutter_view;
  closure->frame_info = (ClutterFrameInfo) {
    .global_frame_counter = global_frame_counter,
    .view_frame_counter = view_frame_counter,
    .refresh_rate = clutter_stage_view_get_refresh_rate (clutter_view),
    .presentation_time = g_get_monotonic_time (),
    .flags = CLUTTER_FRAME_INFO_FLAG_NONE,
    .sequence = 0,
  };

  g_warn_if_fail (priv->notify_presented_handle_id == 0);

  /* The priority needs to be higher than the source dispatching the frame
   * clock, to avoid racing with it.
   */
  priv->notify_presented_handle_id =
    g_idle_add_full (G_PRIORITY_HIGH,
                     notify_presented_idle,
                     closure, g_free);
}

void
meta_stage_view_inhibit_cursor_overlay (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  priv->inhibit_cursor_overlay_count++;
}

void
meta_stage_view_uninhibit_cursor_overlay (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  g_return_if_fail (priv->inhibit_cursor_overlay_count > 0);

  priv->inhibit_cursor_overlay_count--;
}

gboolean
meta_stage_view_is_cursor_overlay_inhibited (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);

  return priv->inhibit_cursor_overlay_count > 0;
}
