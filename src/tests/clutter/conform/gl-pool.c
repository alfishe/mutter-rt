/*
 * mutter-rt: the pools of released GL framebuffer objects and textures
 * (cogl/driver/gl/cogl-gl-pool.h), without GL.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <glib.h>

#include "cogl/driver/gl/cogl-gl-pool.h"

static CoglGlPoolEntry *
entry (int     width,
       int     height,
       int     key,
       int     handle,
       int64_t released_us)
{
  CoglGlPoolEntry *e = g_new0 (CoglGlPoolEntry, 1);

  e->width = width;
  e->height = height;
  e->key = key;
  e->handle = handle;
  e->released_us = released_us;
  return e;
}

/* the overview's offscreens and textures: kept; a big one: not */
static void
gl_pool_keeps (void)
{
  CoglGlPoolBounds fbo = COGL_GL_FBO_POOL_BOUNDS;
  CoglGlPoolBounds tex = COGL_GL_TEXTURE_POOL_BOUNDS;

  g_assert_true (cogl_gl_pool_keeps (fbo, 72, 72));
  g_assert_true (cogl_gl_pool_keeps (fbo, 3840, 32));
  g_assert_true (cogl_gl_pool_keeps (tex, 1024, 1024));
  g_assert_false (cogl_gl_pool_keeps (fbo, 3840, 2160));
  g_assert_false (cogl_gl_pool_keeps (tex, 1025, 1024));
  g_assert_false (cogl_gl_pool_keeps (fbo, 0, 72));
}

/* an object gets the newest entry of its size and key, and only that */
static void
gl_pool_take (void)
{
  GQueue pool = G_QUEUE_INIT;
  CoglGlPoolEntry *e;

  g_queue_push_head (&pool, entry (72, 72, 1, 1, 0));
  g_queue_push_head (&pool, entry (125, 125, 1, 2, 0));
  g_queue_push_head (&pool, entry (72, 72, 1, 3, 0));
  g_queue_push_head (&pool, entry (72, 72, 0, 4, 0));

  e = cogl_gl_pool_take (&pool, 72, 72, 1);
  g_assert_nonnull (e);
  g_assert_cmpint (e->handle, ==, 3);
  g_free (e);
  g_assert_cmpint (pool.length, ==, 3);

  g_assert_null (cogl_gl_pool_take (&pool, 64, 64, 1));
  g_assert_null (cogl_gl_pool_take (&pool, 125, 125, 0));
  g_assert_null (cogl_gl_pool_take (&pool, 72, 125, 1));

  g_queue_clear_full (&pool, g_free);
}

static void
expire_check (CoglGlPoolBounds bounds,
              int              n,
              int              size,
              int64_t          age_us,
              unsigned int     kept,
              int              first_expired)
{
  GQueue pool = G_QUEUE_INIT, expired = G_QUEUE_INIT;
  int64_t now = 100 * G_USEC_PER_SEC;
  int i;

  for (i = 0; i < n; i++)
    g_queue_push_head (&pool, entry (size, size, 1, i + 1, now - age_us));
  cogl_gl_pool_expire (&pool, bounds, now, &expired);
  g_assert_cmpint (pool.length, ==, kept);
  g_assert_cmpint (expired.length, ==, n - kept);
  if (first_expired)
    g_assert_cmpint (((CoglGlPoolEntry *) expired.head->data)->handle, ==, first_expired);
  g_queue_clear_full (&pool, g_free);
  g_queue_clear_full (&expired, g_free);
}

/* old entries, entries over the count and over the pixels go, oldest first */
static void
gl_pool_expire (void)
{
  CoglGlPoolBounds fbo = COGL_GL_FBO_POOL_BOUNDS;
  CoglGlPoolBounds tex = COGL_GL_TEXTURE_POOL_BOUNDS;
  GQueue pool = G_QUEUE_INIT, expired = G_QUEUE_INIT;
  int64_t now = 100 * G_USEC_PER_SEC;

  /* age: the older of two goes */
  g_queue_push_head (&pool, entry (72, 72, 1, 1, now - 6 * G_USEC_PER_SEC));
  g_queue_push_head (&pool, entry (72, 72, 1, 2, now - G_USEC_PER_SEC));
  cogl_gl_pool_expire (&pool, fbo, now, &expired);
  g_assert_cmpint (pool.length, ==, 1);
  g_assert_cmpint (((CoglGlPoolEntry *) pool.head->data)->handle, ==, 2);
  g_assert_cmpint (expired.length, ==, 1);
  g_assert_cmpint (((CoglGlPoolEntry *) expired.head->data)->handle, ==, 1);
  g_queue_clear_full (&pool, g_free);
  g_queue_clear_full (&expired, g_free);

  /* count: FBOs 64, textures 128 */
  expire_check (fbo, 67, 8, 0, 64, 3);
  expire_check (tex, 131, 8, 0, 128, 3);
  /* pixels: four 1024x1024 FBOs in 4M pixels, eight textures in 8M */
  expire_check (fbo, 5, 1024, 0, 4, 1);
  expire_check (tex, 9, 1024, 0, 8, 1);
  /* all within the age */
  expire_check (tex, 3, 64, 5 * G_USEC_PER_SEC, 3, 0);
}

int
main (int    argc,
      char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/gl-pool/keeps", gl_pool_keeps);
  g_test_add_func ("/gl-pool/take", gl_pool_take);
  g_test_add_func ("/gl-pool/expire", gl_pool_expire);
  return g_test_run ();
}
