#include <clutter/clutter.h>

#include "tests/clutter-test-utils.h"

/* A transition's "stopped" handler that removes another transition of the
 * same actor, while the actor leaves its parent (which stops them all):
 * the table of transitions changed under its iterator (a critical). Seen
 * with the default plugin's workspace switch while windows animate. */

typedef struct
{
  ClutterActor *actor;
  int stopped;
} Data;

static void
on_stopped (ClutterTransition *transition,
            gboolean           is_finished,
            Data              *data)
{
  data->stopped++;
  clutter_actor_remove_transition (data->actor, "b");
  clutter_actor_remove_transition (data->actor, "a");
}

static ClutterTransition *
add (ClutterActor *actor,
     const char   *name,
     const char   *property,
     float         to)
{
  ClutterTransition *transition = clutter_property_transition_new (property);

  clutter_transition_set_to (transition, G_TYPE_FLOAT, to);
  clutter_timeline_set_duration (CLUTTER_TIMELINE (transition), 10000);
  clutter_transition_set_remove_on_complete (transition, FALSE);
  clutter_actor_add_transition (actor, name, transition);
  g_object_unref (transition);
  return transition;
}

static void
actor_transitions_reentrancy (void)
{
  ClutterActor *stage = clutter_test_get_stage ();
  Data data = { 0 };
  ClutterTransition *a, *b;

  data.actor = clutter_actor_new ();
  g_object_ref_sink (data.actor);
  clutter_actor_add_child (stage, data.actor);
  clutter_actor_show (stage);

  a = add (data.actor, "a", "x", 100.0f);
  b = add (data.actor, "b", "y", 100.0f);
  g_signal_connect (a, "stopped", G_CALLBACK (on_stopped), &data);
  g_signal_connect (b, "stopped", G_CALLBACK (on_stopped), &data);
  g_assert_true (clutter_timeline_is_playing (CLUTTER_TIMELINE (a)));
  g_assert_true (clutter_timeline_is_playing (CLUTTER_TIMELINE (b)));

  /* stops both; the first one's handler removes both */
  clutter_actor_remove_child (stage, data.actor);

  g_assert_cmpint (data.stopped, >=, 1);
  g_assert_null (clutter_actor_get_transition (data.actor, "a"));
  g_assert_null (clutter_actor_get_transition (data.actor, "b"));
  g_object_unref (data.actor);
}

CLUTTER_TEST_SUITE (
  CLUTTER_TEST_UNIT ("/actor/transitions/reentrancy", actor_transitions_reentrancy)
)
