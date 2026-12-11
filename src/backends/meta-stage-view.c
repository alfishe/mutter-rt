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
#include "clutter/clutter-virtual-vblank.h"
#include "core/util-private.h"

#include <errno.h>
#include <glib-unix.h>
#include <math.h>
#include <sys/timerfd.h>
#include <unistd.h>

typedef struct _VblankSource
{
  GSource source;
  int tfd;
  gpointer tag;
  MetaStageView *view;
} VblankSource;

typedef struct _MetaStageViewPrivate
{
  /* Damage history, in stage view render target framebuffer coordinate space.
   */
  ClutterDamageHistory *damage_history;

  guint notify_presented_handle_id;

  /* Virtual vblank of an offscreen view (ns, CLOCK_MONOTONIC): refreshes
   * are counted from the first presentation (the sequence, MSC) */
  int64_t vblank_origin_ns;
  /* sequence given to the newest queued frame */
  int64_t vblank_last_n;
  /* the rate limit (clutter_virtual_vblank_time) */
  ClutterVirtualVblank vblank_limit;
  /* frames swapped, not yet presented, oldest first (NotifyPresentedClosure) */
  GQueue vblank_queue;
  /* MUTTER_RT_VBLANK_TIMER=glib: a GLib timeout (ms resolution) */
  guint vblank_source_id;
  /* default: a timerfd (ns resolution), created on the first frame */
  VblankSource *vblank_source;

  /* frames shown by another process, not yet presented, oldest first
   * (NotifyPresentedClosure); the fallback if it never says */
  GQueue deferred_queue;
  guint deferred_timeout_id;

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
        .frame_counter = cogl_frame_info_get_global_frame_counter (frame_info),
        .refresh_rate = cogl_frame_info_get_refresh_rate (frame_info),
        .presentation_time =
          cogl_frame_info_get_presentation_time_us (frame_info),
        .flags = flags,
        .sequence = cogl_frame_info_get_sequence (frame_info),
        .has_valid_gpu_rendering_duration =
          cogl_frame_info_has_valid_gpu_rendering_duration (frame_info),
        .gpu_rendering_duration_ns =
          cogl_frame_info_get_rendering_duration_ns (frame_info),
        .cpu_time_before_buffer_swap_us =
          cogl_frame_info_get_time_before_buffer_swap_us (frame_info),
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
  g_clear_handle_id (&priv->vblank_source_id, g_source_remove);
  if (priv->vblank_source)
    {
      g_source_destroy ((GSource *) priv->vblank_source);
      g_source_unref ((GSource *) priv->vblank_source);
      priv->vblank_source = NULL;
    }
  g_queue_clear_full (&priv->vblank_queue, g_free);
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
  int64_t vblank_ns; /* virtual vblank: when it is presented */
  int64_t deferred_us; /* deferred: when its swap was */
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
 * An offscreen view (a virtual monitor, a view without a GPU) has no display
 * to wait for. Stock mutter reported every frame as presented at once, at
 * the current time; the frame clock aligns the next frame to the last
 * presentation, so with a client redrawing on every frame callback the view
 * repainted every ~2 ms (500/s at 60 Hz, 1400/s at 240 Hz, measured) and
 * the clients ran as fast. Here a frame is presented at the next point of a
 * fixed grid of refresh intervals, at that time, like a display's vblank.
 *
 * MUTTER_RT_VIRTUAL_VBLANK=0 restores the stock behavior.
 *
 * Not a fixed grid, though: a display's vblank comes at its own phase, and a
 * client that draws on its own clock (a video player, at the refresh rate)
 * then waits for it. Its frame callbacks come when the compositor has
 * painted, so a player blocked in eglSwapBuffers commits just after a frame
 * was dispatched and is shown a refresh later, 17..33 ms after its time at
 * 60 Hz, with the sound still on time: tests/integration/av_sync.sh of
 * unreal-rdp measured the pictures 15..28 ms behind the sound, 0..1 ms with
 * the stock behavior. Here a frame is presented when it is done, as long as
 * the view stays at its refresh rate: a rate limit (GCRA,
 * clutter-virtual-vblank.h). After a frame held for the limit, a frame less
 * than half a refresh before its time is shown at once and pays back part
 * of the backlog: a player
 * that starts right after frames at the limit (an animation) would
 * otherwise stay behind for good, a stream at exactly the rate never pays it
 * back. The frame clock starts a frame asked for in that window at once,
 * one asked for before it at the time the limit allows
 * (clutter_frame_clock_set_earliest_presentation), not a render time
 * estimate before the next refresh. A client drawing on frame callbacks in
 * under half a refresh still gets one frame per refresh; a player's frames,
 * at the refresh rate with some jitter, are painted and presented when
 * committed.
 * MUTTER_RT_VBLANK_GRID=1 restores the fixed grid (A/B).
 *
 * The vblank is a timerfd with an absolute deadline in ns: a GLib timeout
 * wakes up to 1 ms late (poll() takes ms), a quarter of a refresh at 240 Hz,
 * and a late presentation makes the frame clock start the next frame late.
 * Measured at 240 Hz: presentation feedback 0.6 ms (p50) .. 1.2 ms (p99)
 * after the vblank with the GLib timeout. MUTTER_RT_VBLANK_TIMER=glib
 * restores it for A/B.
 *
 * Such a view is double buffered; MUTTER_DEBUG_TRIPLE_BUFFERING=auto
 * restores Ubuntu's default for A/B.
 */
static gboolean
virtual_vblank_enabled (void)
{
  static int enabled = -1;

  if (enabled < 0)
    enabled = g_strcmp0 (g_getenv ("MUTTER_RT_VIRTUAL_VBLANK"), "0") != 0;
  return enabled;
}

static gboolean
vblank_timer_glib (void)
{
  static int glib = -1;

  if (glib < 0)
    glib = g_strcmp0 (g_getenv ("MUTTER_RT_VBLANK_TIMER"), "glib") == 0;
  return glib;
}

static gboolean
vblank_grid (void)
{
  static int grid = -1;

  if (grid < 0)
    grid = g_strcmp0 (g_getenv ("MUTTER_RT_VBLANK_GRID"), "1") == 0;
  return grid;
}

static void arm_virtual_vblank (MetaStageView *view);

/* the vblank of the oldest queued frame: it is presented, the next is armed */
static gboolean
on_virtual_vblank (gpointer user_data)
{
  MetaStageView *view = META_STAGE_VIEW (user_data);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *closure;

  priv->vblank_source_id = 0;
  closure = g_queue_pop_head (&priv->vblank_queue);
  if (closure)
    {
      clutter_stage_view_notify_presented (closure->view, &closure->frame_info);
      g_free (closure);
    }
  arm_virtual_vblank (view);

  return G_SOURCE_REMOVE;
}

/* timerfd vblank: every expiry presents the frames whose vblank has come */
static gboolean
vblank_source_dispatch (GSource     *source,
                        GSourceFunc  callback,
                        gpointer     user_data)
{
  VblankSource *vs = (VblankSource *) source;
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (vs->view);
  uint64_t expirations;
  NotifyPresentedClosure *closure;
  struct timespec ts;
  int64_t now_ns;

  if (read (vs->tfd, &expirations, sizeof expirations) < 0 && errno != EAGAIN)
    g_warning ("virtual vblank: timerfd read: %s", g_strerror (errno));
  clock_gettime (CLOCK_MONOTONIC, &ts);
  now_ns = (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
  while ((closure = g_queue_peek_head (&priv->vblank_queue)) &&
         closure->vblank_ns <= now_ns)
    {
      g_queue_pop_head (&priv->vblank_queue);
      clutter_stage_view_notify_presented (closure->view, &closure->frame_info);
      g_free (closure);
    }
  arm_virtual_vblank (vs->view);
  return G_SOURCE_CONTINUE;
}

static void
vblank_source_finalize (GSource *source)
{
  VblankSource *vs = (VblankSource *) source;

  g_clear_fd (&vs->tfd, NULL);
}

static GSourceFuncs vblank_source_funcs = {
  NULL,
  NULL,
  vblank_source_dispatch,
  vblank_source_finalize,
};

static VblankSource *
create_vblank_source (MetaStageView *view)
{
  VblankSource *vs =
    (VblankSource *) g_source_new (&vblank_source_funcs, sizeof (VblankSource));

  vs->view = view;
  vs->tfd = timerfd_create (CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (vs->tfd < 0)
    g_error ("virtual vblank: timerfd_create: %s", g_strerror (errno));
  vs->tag = g_source_add_unix_fd ((GSource *) vs, vs->tfd, G_IO_IN);
  g_source_set_name ((GSource *) vs, "[mutter] virtual vblank");
  /* a display's vblank arrives before anything else queued */
  g_source_set_priority ((GSource *) vs, G_PRIORITY_HIGH);
  g_source_set_can_recurse ((GSource *) vs, FALSE);
  g_source_attach ((GSource *) vs, NULL);
  return vs;
}

static void
arm_virtual_vblank (MetaStageView *view)
{
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *head = g_queue_peek_head (&priv->vblank_queue);
  GSource *source;

  if (!vblank_timer_glib ())
    {
      struct itimerspec spec = { 0 };

      if (!priv->vblank_source)
        priv->vblank_source = create_vblank_source (view);
      if (head)
        {
          spec.it_value.tv_sec = head->vblank_ns / 1000000000;
          spec.it_value.tv_nsec = head->vblank_ns % 1000000000;
        }
      /* 0 disarms; a deadline in the past expires at once */
      timerfd_settime (priv->vblank_source->tfd, TFD_TIMER_ABSTIME, &spec, NULL);
      return;
    }

  if (!head || priv->vblank_source_id)
    return;

  source = g_timeout_source_new (0);
  g_source_set_ready_time (source, head->frame_info.presentation_time);
  g_source_set_priority (source, G_PRIORITY_DEFAULT);
  g_source_set_callback (source, on_virtual_vblank, view, NULL);
  g_source_set_name (source, "[mutter] virtual vblank");
  priv->vblank_source_id = g_source_attach (source, NULL);
  g_source_unref (source);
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
                  closure->frame_info.frame_counter, DEFERRED_TIMEOUT_MS);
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
 * MUTTER_RT_UI_PIPELINE=0|1: never, always (A/B); auto (default): above
 * UI_PIPELINE_MIN_HZ.
 */
#define UI_PIPELINE_MIN_HZ 90.0f

static gboolean
ui_pipeline_allowed (float refresh_rate)
{
  static int mode = -2;  /* -1 auto, 0 never, 1 always */

  if (mode == -2)
    {
      const char *s = g_getenv ("MUTTER_RT_UI_PIPELINE");

      mode = g_strcmp0 (s, "0") == 0 ? 0 : g_strcmp0 (s, "1") == 0 ? 1 : -1;
    }
  if (mode >= 0)
    return mode;
  return refresh_rate > UI_PIPELINE_MIN_HZ;
}

/*
 * The overview builds itself in its first frame (33-45 ms at 4K, 60 Hz; the
 * rest 4-6 ms): with clutter's estimate (the longest update of the last
 * second) every frame after it started right after the core took the one
 * before and waited about 10 ms for the core. A lone frame over the budget
 * may leave the estimate as it was (clutter-frame-clock-estimate.h): off by
 * default, it cost frames shown twice on the real pipeline for ~1.5 ms of
 * latency. MUTTER_RT_UI_LONE_OVERRUN=1: on (A/B).
 */
static gboolean
ui_skip_lone_overruns (void)
{
  static int skip = -1;

  if (skip < 0)
    skip = g_strcmp0 (g_getenv ("MUTTER_RT_UI_LONE_OVERRUN"), "1") == 0;
  return skip;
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
 * MUTTER_RT_UI_TRANSITION_ESTIMATE=0: the ordinary estimate (A/B).
 */
static gboolean
ui_transition_estimate (void)
{
  static int on = -1;

  if (on < 0)
    on = g_strcmp0 (g_getenv ("MUTTER_RT_UI_TRANSITION_ESTIMATE"), "0") != 0;
  return on;
}

/*
 * The overview's opening builds it in its first frame (28-42 ms at 60 Hz,
 * offscreens for icons' shadows and the like): its animations, started in
 * that frame, jumped two or three refreshes into their course at the second.
 * The first step of a UI timeline is now at most a refresh
 * (clutter-timeline-step.h). MUTTER_RT_TIMELINE_FIRST_STEP=0: stock (A/B).
 */
static gboolean
ui_cap_timeline_first_step (void)
{
  static int cap = -1;

  if (cap < 0)
    cap = g_strcmp0 (g_getenv ("MUTTER_RT_TIMELINE_FIRST_STEP"), "0") != 0;
  return cap;
}

void
meta_stage_view_defer_fake_swap (MetaStageView *view,
                                 int64_t        counter)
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
    .frame_counter = counter,
    .refresh_rate = clutter_stage_view_get_refresh_rate (clutter_view),
    .presentation_time = now_us,
    .flags = CLUTTER_FRAME_INFO_FLAG_VSYNC,
    /* the frame clock learns the time from dispatch to swap, as with the
     * virtual vblank */
    .cpu_time_before_buffer_swap_us = now_us,
    .has_valid_gpu_rendering_duration = TRUE,
    .gpu_rendering_duration_ns = 0,
  };
  pipelined = ui_pipeline_allowed (closure->frame_info.refresh_rate);
  clutter_frame_clock_set_triple_buffering_allowed (
    clutter_stage_view_get_frame_clock (clutter_view), pipelined);
  clutter_frame_clock_set_skip_lone_overruns (
    clutter_stage_view_get_frame_clock (clutter_view),
    ui_skip_lone_overruns ());
  clutter_frame_clock_set_cap_timeline_first_step (
    clutter_stage_view_get_frame_clock (clutter_view),
    ui_cap_timeline_first_step ());
  clutter_frame_clock_set_transition_estimate (
    clutter_stage_view_get_frame_clock (clutter_view),
    ui_transition_estimate () && !pipelined);
  closure->deferred_us = now_us;
  g_queue_push_tail (&priv->deferred_queue, closure);
  if (!priv->deferred_timeout_id)
    arm_deferred_timeout (view);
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
         closure->frame_info.frame_counter <= counter)
    {
      g_queue_pop_head (&priv->deferred_queue);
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
                                   int64_t        counter)
{
  ClutterStageView *clutter_view = CLUTTER_STAGE_VIEW (view);
  MetaStageViewPrivate *priv =
    meta_stage_view_get_instance_private (view);
  NotifyPresentedClosure *closure;
  float refresh_rate = clutter_stage_view_get_refresh_rate (clutter_view);
  int64_t now_us = g_get_monotonic_time ();

  closure = g_new0 (NotifyPresentedClosure, 1);
  closure->view = clutter_view;
  closure->frame_info = (ClutterFrameInfo) {
    .frame_counter = counter,
    .refresh_rate = refresh_rate,
    .presentation_time = now_us,
    .flags = CLUTTER_FRAME_INFO_FLAG_NONE,
    .sequence = 0,
  };

  if (virtual_vblank_enabled () && refresh_rate > 1.0)
    {
      /* the exact period: at 240 Hz an interval rounded to µs drifts from
       * the rate the frame clock and the clients compute with */
      double interval_ns = 1e9 / refresh_rate;
      int64_t now_ns = now_us * 1000;
      int64_t n;
      int64_t vblank_ns;

      if (priv->vblank_origin_ns == 0)
        priv->vblank_origin_ns = now_ns;
      if (vblank_grid ())
        {
          /* the first grid point not before now, and after the one of the
           * frame queued before: one frame per vblank, as a display flips */
          n = (int64_t) ceil ((now_ns - priv->vblank_origin_ns) / interval_ns);
          if (n <= priv->vblank_last_n)
            n = priv->vblank_last_n + 1;
          vblank_ns = priv->vblank_origin_ns + llround (n * interval_ns);
        }
      else
        {
          vblank_ns = clutter_virtual_vblank_time (&priv->vblank_limit, now_ns,
                                                interval_ns);
          /* the next frame: drawn when a client commits, if the rate allows */
          clutter_frame_clock_set_earliest_presentation (
            clutter_stage_view_get_frame_clock (clutter_view),
            (int64_t) (clutter_virtual_vblank_earliest_ns (&priv->vblank_limit,
                                                           interval_ns) / 1000),
            (int64_t) (clutter_virtual_vblank_at_once_from_ns (&priv->vblank_limit,
                                                               interval_ns) / 1000));
          /* the refreshes since the first: a step over 1 is a skipped one */
          n = llround ((vblank_ns - priv->vblank_origin_ns) / interval_ns);
          if (n <= priv->vblank_last_n)
            n = priv->vblank_last_n + 1;
        }
      priv->vblank_last_n = n;

      /* a display flips one frame per vblank: double buffering (see
       * clutter_frame_clock_set_triple_buffering_allowed) */
      clutter_frame_clock_set_triple_buffering_allowed (
        clutter_stage_view_get_frame_clock (clutter_view), FALSE);

      closure->vblank_ns = vblank_ns;
      closure->frame_info.presentation_time = vblank_ns / 1000;
      closure->frame_info.sequence = n;
      closure->frame_info.flags = CLUTTER_FRAME_INFO_FLAG_VSYNC;
      /* the frame clock learns how long a frame takes from dispatch to swap
       * and starts the next one that much before the vblank; without these
       * it starts right after the previous vblank, and a client's commit
       * made after its frame callback waits a whole refresh more. The
       * offscreen GPU time is not measured yet (0). */
      closure->frame_info.cpu_time_before_buffer_swap_us = now_us;
      closure->frame_info.has_valid_gpu_rendering_duration = TRUE;
      closure->frame_info.gpu_rendering_duration_ns = 0;

      g_queue_push_tail (&priv->vblank_queue, closure);
      arm_virtual_vblank (view);
      return;
    }

  g_warn_if_fail (priv->notify_presented_handle_id == 0);

  priv->notify_presented_handle_id =
    g_idle_add_full (G_PRIORITY_DEFAULT,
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
