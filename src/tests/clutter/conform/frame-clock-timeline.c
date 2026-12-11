#include <stdio.h>

#include "clutter/clutter.h"
#include "clutter/clutter-frame.h"
#include "tests/clutter-test-utils.h"

static const float refresh_rate = 60.0;
static const int64_t refresh_interval_us = G_USEC_PER_SEC / refresh_rate;

static ClutterFrameResult
timeline_frame_clock_frame (ClutterFrameClock *frame_clock,
                            ClutterFrame      *frame,
                            gpointer           user_data)
{
  ClutterFrameInfo frame_info;

  frame_info = (ClutterFrameInfo) {
    .refresh_rate = refresh_rate,
    .flags = CLUTTER_FRAME_INFO_FLAG_NONE,
    .sequence = 0,
  };

  if (!clutter_frame_get_target_presentation_time (frame,
                                                   &frame_info.presentation_time))
    frame_info.presentation_time = g_get_monotonic_time ();

  clutter_frame_clock_notify_presented (frame_clock, &frame_info);
  clutter_frame_clock_schedule_update (frame_clock);

  return CLUTTER_FRAME_RESULT_PENDING_PRESENTED;
}

static const ClutterFrameListenerIface timeline_frame_listener_iface = {
  .frame = timeline_frame_clock_frame,
};

static void
on_marker_reached (ClutterTimeline *timeline,
                   const char      *marker_name,
                   unsigned int     frame_number,
                   gboolean        *marker_reached)
{
  *marker_reached = TRUE;
}

static void
on_timeline_new_frame (ClutterTimeline *timeline,
                       int              time_ms,
                       int             *frame_counter)
{
  (*frame_counter)++;
}

static void
on_timeline_completed (ClutterTimeline *timeline,
                       GMainLoop       *main_loop)
{
  g_main_loop_quit (main_loop);
}

static void
frame_clock_timeline_basic (void)
{
  GMainLoop *main_loop;
  ClutterFrameClock *frame_clock;
  ClutterTimeline *timeline;
  gboolean marker1_reached;
  int frame_counter;
  int64_t before_us;
  int64_t after_us;
  int64_t duration_us;
  int64_t lateness_us;

  main_loop = g_main_loop_new (NULL, FALSE);
  frame_clock = clutter_frame_clock_new (refresh_rate,
                                         0,
                                         NULL,
                                         &timeline_frame_listener_iface,
                                         NULL);
  g_object_add_weak_pointer (G_OBJECT (frame_clock), (gpointer *) &frame_clock);

  timeline = g_object_new (CLUTTER_TYPE_TIMELINE,
                           "duration", 1000,
                           "frame-clock", frame_clock,
                           NULL);
  g_object_add_weak_pointer (G_OBJECT (timeline), (gpointer *) &timeline);

  clutter_timeline_add_marker_at_time (timeline, "marker1", 500);

  marker1_reached = FALSE;
  frame_counter = 0;

  g_signal_connect (timeline, "marker-reached::marker1",
                    G_CALLBACK (on_marker_reached),
                    &marker1_reached);
  g_signal_connect (timeline, "new-frame",
                    G_CALLBACK (on_timeline_new_frame),
                    &frame_counter);
  g_signal_connect (timeline, "completed",
                    G_CALLBACK (on_timeline_completed),
                    main_loop);

  clutter_timeline_start (timeline);

  before_us = g_get_monotonic_time ();

  g_main_loop_run (main_loop);

  after_us = g_get_monotonic_time ();
  duration_us = after_us - before_us;
  lateness_us = duration_us - ms2us (clutter_timeline_get_duration (timeline));

  g_assert_cmpint (lateness_us, >, -refresh_interval_us);

  g_assert_true (marker1_reached);

  /* Just check that we got at least a few frames. Require too high and we'll be
   * flaky.
   */
  g_assert_cmpint (frame_counter, >, 20);

  g_main_loop_unref (main_loop);
  g_object_unref (timeline);
  g_assert_null (timeline);
  clutter_frame_clock_destroy (frame_clock);
  g_assert_null (frame_clock);
}

static void
on_switch_reached (ClutterTimeline   *timeline,
                   const char        *marker_name,
                   unsigned int       frame_number,
                   ClutterFrameClock *new_frame_clock)
{
  ClutterFrameClock *old_frame_clock;

  old_frame_clock = clutter_timeline_get_frame_clock (timeline);
  clutter_frame_clock_inhibit (old_frame_clock);

  clutter_timeline_set_frame_clock (timeline, new_frame_clock);
}

static void
frame_clock_timeline_switch (void)
{
  GMainLoop *main_loop;
  ClutterFrameClock *frame_clock2;
  ClutterFrameClock *frame_clock1;
  ClutterTimeline *timeline;
  int frame_counter;
  int64_t before_us;
  int64_t after_us;
  int64_t duration_us;
  int64_t lateness_us;

  main_loop = g_main_loop_new (NULL, FALSE);

  frame_clock1 = clutter_frame_clock_new (refresh_rate,
                                          0,
                                          NULL,
                                          &timeline_frame_listener_iface,
                                          NULL);
  g_object_add_weak_pointer (G_OBJECT (frame_clock1), (gpointer *) &frame_clock1);
  frame_clock2 = clutter_frame_clock_new (refresh_rate,
                                          0,
                                          NULL,
                                          &timeline_frame_listener_iface,
                                          NULL);
  g_object_add_weak_pointer (G_OBJECT (frame_clock2), (gpointer *) &frame_clock2);

  timeline = g_object_new (CLUTTER_TYPE_TIMELINE,
                           "duration", 1000,
                           "frame-clock", frame_clock1,
                           NULL);
  g_object_add_weak_pointer (G_OBJECT (timeline), (gpointer *) &timeline);

  clutter_timeline_add_marker_at_time (timeline, "switch", 500);

  frame_counter = 0;

  g_signal_connect (timeline, "marker-reached::switch",
                    G_CALLBACK (on_switch_reached),
                    frame_clock2);
  g_signal_connect (timeline, "new-frame",
                    G_CALLBACK (on_timeline_new_frame),
                    &frame_counter);
  g_signal_connect (timeline, "completed",
                    G_CALLBACK (on_timeline_completed),
                    main_loop);

  clutter_timeline_start (timeline);

  before_us = g_get_monotonic_time ();

  g_main_loop_run (main_loop);

  after_us = g_get_monotonic_time ();
  duration_us = after_us - before_us;
  lateness_us = duration_us - ms2us (clutter_timeline_get_duration (timeline));

  /* Our threshold is two frames. This is because switching a timeline to a
   * new clock of the same frequency shifts the phase up to one frame. And
   * this timeline has seen two different clocks so its overall duration may
   * be out by almost two frames. But more than two frames is a bug.
   */
  g_assert_cmpint (lateness_us, >, -2 * refresh_interval_us);

  g_assert (clutter_timeline_get_frame_clock (timeline) == frame_clock2);

  /* The duration is 1s, with a 60hz clock, and we switch after 0.5s. To verify
   * we continued to get frames, check that we have a bit more than half of the
   * frames accounted for.
   */
  g_assert_cmpint (frame_counter, >, 35);

  g_main_loop_unref (main_loop);
  g_object_unref (timeline);
  g_assert_null (timeline);
  clutter_frame_clock_destroy (frame_clock1);
  g_assert_null (frame_clock1);
  clutter_frame_clock_destroy (frame_clock2);
  g_assert_null (frame_clock2);
}

typedef struct _TransitionTest
{
  GMainLoop *main_loop;
  /* the update duration the presented frames report */
  int64_t update_us;
  /* stop after this many frames, or at this time (0: unused) */
  int frames_left;
  int64_t until_us;
} TransitionTest;

static ClutterFrameResult
transition_frame_clock_frame (ClutterFrameClock *frame_clock,
                              ClutterFrame      *frame,
                              gpointer           user_data)
{
  TransitionTest *test = user_data;
  ClutterFrameInfo frame_info;

  frame_info = (ClutterFrameInfo) {
    .refresh_rate = refresh_rate,
    .flags = CLUTTER_FRAME_INFO_FLAG_NONE,
    .sequence = 0,
    /* dispatch to swap: the update duration */
    .cpu_time_before_buffer_swap_us = g_get_monotonic_time () + test->update_us,
    .has_valid_gpu_rendering_duration = TRUE,
  };

  if (!clutter_frame_get_target_presentation_time (frame,
                                                   &frame_info.presentation_time))
    frame_info.presentation_time = g_get_monotonic_time ();

  clutter_frame_clock_notify_presented (frame_clock, &frame_info);

  if ((test->frames_left > 0 && --test->frames_left == 0) ||
      (test->until_us && g_get_monotonic_time () >= test->until_us))
    g_main_loop_quit (test->main_loop);
  else
    clutter_frame_clock_schedule_update (frame_clock);

  return CLUTTER_FRAME_RESULT_PENDING_PRESENTED;
}

static const ClutterFrameListenerIface transition_frame_listener_iface = {
  .frame = transition_frame_clock_frame,
};

static void
run_transition_frames (ClutterFrameClock *frame_clock,
                       TransitionTest    *test,
                       int64_t            update_us,
                       int                frames,
                       int64_t            for_us)
{
  test->update_us = update_us;
  test->frames_left = frames;
  test->until_us = for_us ? g_get_monotonic_time () + for_us : 0;
  clutter_frame_clock_schedule_update (frame_clock);
  g_main_loop_run (test->main_loop);
}

static int64_t
max_render_time_us (ClutterFrameClock *frame_clock)
{
  g_autoptr (GString) info = NULL;
  int64_t us = -1;

  info = clutter_frame_clock_get_max_render_time_debug_info (frame_clock);
  g_assert_cmpint (sscanf (info->str, "Max render time: %" G_GINT64_FORMAT, &us), ==, 1);
  return us;
}

static void
end_transition (ClutterTimeline **timeline)
{
  clutter_timeline_stop (*timeline);
  g_clear_object (timeline);
}

static ClutterTimeline *
start_transition (ClutterFrameClock *frame_clock)
{
  ClutterTimeline *timeline;

  timeline = clutter_timeline_new_for_frame_clock (frame_clock, 100);
  clutter_timeline_start (timeline);
  return timeline;
}

/* mutter-rt: a transition's first frames start by the longest transition
 * frame of the last 30 s, not by the ordinary estimate, which falls within
 * seconds of cheap frames (the overview's closing after it was left open:
 * its first frames shown twice). Only those two frames, and only when on. */
static void
frame_clock_timeline_transition_estimate (void)
{
  TransitionTest test = { 0 };
  ClutterFrameClock *frame_clock;
  ClutterTimeline *timeline;
  int64_t low_us, transition_us, after_us, off_us;

  test.main_loop = g_main_loop_new (NULL, FALSE);
  frame_clock = clutter_frame_clock_new (refresh_rate,
                                         0,
                                         NULL,
                                         &transition_frame_listener_iface,
                                         &test);
  clutter_frame_clock_set_transition_estimate (frame_clock, TRUE);

  /* a transition of heavy frames, then 4 s of cheap ones: the ordinary
   * estimate halves its excess every second */
  timeline = start_transition (frame_clock);
  run_transition_frames (frame_clock, &test, 14000, 4, 0);
  run_transition_frames (frame_clock, &test, 1000, 0, 4 * G_USEC_PER_SEC);
  end_transition (&timeline);
  low_us = max_render_time_us (frame_clock);

  /* the next transition's first frames: by the heavy ones */
  timeline = start_transition (frame_clock);
  transition_us = max_render_time_us (frame_clock);
  g_test_message ("max render time: %" G_GINT64_FORMAT " µs, at a transition %"
                  G_GINT64_FORMAT " µs", low_us, transition_us);
  g_assert_cmpint (transition_us, >=, 14000);
  g_assert_cmpint (transition_us, >=, low_us + 8000);

  /* its third frame on: the ordinary estimate again */
  run_transition_frames (frame_clock, &test, 1000, 3, 0);
  end_transition (&timeline);
  after_us = max_render_time_us (frame_clock);
  g_assert_cmpint (after_us, <=, transition_us - 8000);

  /* off: a transition changes nothing */
  clutter_frame_clock_set_transition_estimate (frame_clock, FALSE);
  timeline = start_transition (frame_clock);
  off_us = max_render_time_us (frame_clock);
  g_assert_cmpint (off_us, <=, transition_us - 8000);
  run_transition_frames (frame_clock, &test, 1000, 1, 0);
  end_transition (&timeline);

  g_main_loop_unref (test.main_loop);
  clutter_frame_clock_destroy (frame_clock);
}

CLUTTER_TEST_SUITE (
  CLUTTER_TEST_UNIT ("/frame-clock/timeline/basic", frame_clock_timeline_basic)
  CLUTTER_TEST_UNIT ("/frame-clock/timeline/switch", frame_clock_timeline_switch)
  CLUTTER_TEST_UNIT ("/frame-clock/timeline/transition-estimate", frame_clock_timeline_transition_estimate)
)
