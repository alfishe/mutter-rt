/*
 * mutter-rt: a pool of released GL framebuffer objects.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <glib.h>
#include <stdint.h>

/*
 * gnome-shell's overview allocates 29 small offscreens (icons' shadows and
 * the like, 64x64 to 3840x32) in the first frame of every opening and frees
 * them at the closing. On NVIDIA each costs about 0.45 ms in the driver
 * (depth-stencil renderbuffer, FBO completeness): 13-17 ms of the frame.
 * A released FBO with its renderbuffers waits here for an offscreen of the
 * same size and flags, which gets it with only its texture attached anew.
 *
 * Bounds: COGL_GL_FBO_POOL_MAX entries, COGL_GL_FBO_POOL_MAX_PIXELS in all
 * (a depth-stencil renderbuffer is 4 bytes a pixel: 16 MB), each released
 * within COGL_GL_FBO_POOL_AGE_US; only single-sampled ones of at most
 * COGL_GL_FBO_POOL_MAX_ENTRY_PIXELS. The bounds are applied whenever an entry
 * is put or taken (no timer: an idle pool keeps at most the bounds).
 */
#define COGL_GL_FBO_POOL_MAX 64
#define COGL_GL_FBO_POOL_MAX_PIXELS (4 * 1024 * 1024)
#define COGL_GL_FBO_POOL_MAX_ENTRY_PIXELS (1024 * 1024)
#define COGL_GL_FBO_POOL_AGE_US (5 * G_USEC_PER_SEC)

typedef struct _CoglGlFboPoolEntry
{
  int width;
  int height;
  int flags;
  uint32_t fbo_handle;
  GList *renderbuffers;
  int64_t released_us;
} CoglGlFboPoolEntry;

/* whether a released FBO of this size may wait in the pool */
static inline gboolean
cogl_gl_fbo_pool_keeps (int width,
                        int height,
                        int n_samples)
{
  return n_samples == 0 && width > 0 && height > 0 &&
         (int64_t) width * height <= COGL_GL_FBO_POOL_MAX_ENTRY_PIXELS;
}

/*
 * Moves the entries beyond the bounds to EXPIRED (their GL objects to be
 * deleted by the caller). POOL: newest first.
 */
static inline void
cogl_gl_fbo_pool_expire (GQueue  *pool,
                         int64_t  now_us,
                         GQueue  *expired)
{
  GList *l = pool->head;
  int64_t pixels = 0;
  unsigned int n = 0;

  while (l)
    {
      CoglGlFboPoolEntry *e = l->data;
      GList *next = l->next;

      pixels += (int64_t) e->width * e->height;
      n++;
      if (n > COGL_GL_FBO_POOL_MAX || pixels > COGL_GL_FBO_POOL_MAX_PIXELS ||
          now_us - e->released_us > COGL_GL_FBO_POOL_AGE_US)
        {
          g_queue_delete_link (pool, l);
          g_queue_push_tail (expired, e);
        }
      l = next;
    }
}

/* the newest entry of this size and flags, removed from POOL; or NULL */
static inline CoglGlFboPoolEntry *
cogl_gl_fbo_pool_take (GQueue *pool,
                       int     width,
                       int     height,
                       int     flags)
{
  GList *l;

  for (l = pool->head; l; l = l->next)
    {
      CoglGlFboPoolEntry *e = l->data;

      if (e->width == width && e->height == height && e->flags == flags)
        {
          g_queue_delete_link (pool, l);
          return e;
        }
    }
  return NULL;
}
