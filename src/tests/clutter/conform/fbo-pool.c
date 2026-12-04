/*
 * mutter-rt: the pool of released GL framebuffer objects
 * (cogl/driver/gl/cogl-gl-fbo-pool.h), without GL.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <glib.h>

#include "cogl/driver/gl/cogl-gl-fbo-pool.h"

static CoglGlFboPoolEntry *
entry (int     width,
       int     height,
       int     flags,
       int     fbo,
       int64_t released_us)
{
  CoglGlFboPoolEntry *e = g_new0 (CoglGlFboPoolEntry, 1);

  e->width = width;
  e->height = height;
  e->flags = flags;
  e->fbo_handle = fbo;
  e->released_us = released_us;
  return e;
}

/* the overview's offscreens: kept; a multisampled or a big one: not */
static void
fbo_pool_keeps (void)
{
  g_assert_true (cogl_gl_fbo_pool_keeps (72, 72, 0));
  g_assert_true (cogl_gl_fbo_pool_keeps (3840, 32, 0));
  g_assert_false (cogl_gl_fbo_pool_keeps (72, 72, 4));
  g_assert_false (cogl_gl_fbo_pool_keeps (3840, 2160, 0));
  g_assert_false (cogl_gl_fbo_pool_keeps (0, 72, 0));
}

/* an offscreen gets the newest FBO of its size and flags, and only that */
static void
fbo_pool_take (void)
{
  GQueue pool = G_QUEUE_INIT;
  CoglGlFboPoolEntry *e;

  g_queue_push_head (&pool, entry (72, 72, 1, 1, 0));
  g_queue_push_head (&pool, entry (125, 125, 1, 2, 0));
  g_queue_push_head (&pool, entry (72, 72, 1, 3, 0));
  g_queue_push_head (&pool, entry (72, 72, 0, 4, 0));

  e = cogl_gl_fbo_pool_take (&pool, 72, 72, 1);
  g_assert_nonnull (e);
  g_assert_cmpint (e->fbo_handle, ==, 3);
  g_free (e);
  g_assert_cmpint (pool.length, ==, 3);

  g_assert_null (cogl_gl_fbo_pool_take (&pool, 64, 64, 1));
  g_assert_null (cogl_gl_fbo_pool_take (&pool, 125, 125, 0));

  g_queue_clear_full (&pool, g_free);
}

/* old entries, entries over the count and over the pixels go, oldest first */
static void
fbo_pool_expire (void)
{
  GQueue pool = G_QUEUE_INIT, expired = G_QUEUE_INIT;
  int64_t now = 100 * G_USEC_PER_SEC;
  int i;

  /* age */
  g_queue_push_head (&pool, entry (72, 72, 1, 1, now - 6 * G_USEC_PER_SEC));
  g_queue_push_head (&pool, entry (72, 72, 1, 2, now - G_USEC_PER_SEC));
  cogl_gl_fbo_pool_expire (&pool, now, &expired);
  g_assert_cmpint (pool.length, ==, 1);
  g_assert_cmpint (((CoglGlFboPoolEntry *) pool.head->data)->fbo_handle, ==, 2);
  g_assert_cmpint (expired.length, ==, 1);
  g_assert_cmpint (((CoglGlFboPoolEntry *) expired.head->data)->fbo_handle, ==, 1);
  g_queue_clear_full (&pool, g_free);
  g_queue_clear_full (&expired, g_free);

  /* count */
  for (i = 0; i < COGL_GL_FBO_POOL_MAX + 3; i++)
    g_queue_push_head (&pool, entry (8, 8, 1, i + 1, now));
  cogl_gl_fbo_pool_expire (&pool, now, &expired);
  g_assert_cmpint (pool.length, ==, COGL_GL_FBO_POOL_MAX);
  g_assert_cmpint (expired.length, ==, 3);
  g_assert_cmpint (((CoglGlFboPoolEntry *) expired.head->data)->fbo_handle, ==, 3);
  g_queue_clear_full (&pool, g_free);
  g_queue_clear_full (&expired, g_free);

  /* pixels: five of 1024x1024 in a pool of 4M pixels */
  for (i = 0; i < 5; i++)
    g_queue_push_head (&pool, entry (1024, 1024, 1, i + 1, now));
  cogl_gl_fbo_pool_expire (&pool, now, &expired);
  g_assert_cmpint (pool.length, ==, 4);
  g_assert_cmpint (expired.length, ==, 1);
  g_assert_cmpint (((CoglGlFboPoolEntry *) expired.head->data)->fbo_handle, ==, 1);
  g_queue_clear_full (&pool, g_free);
  g_queue_clear_full (&expired, g_free);
}

int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/fbo-pool/keeps", fbo_pool_keeps);
  g_test_add_func ("/fbo-pool/take", fbo_pool_take);
  g_test_add_func ("/fbo-pool/expire", fbo_pool_expire);
  return g_test_run ();
}
