/*
 * mutter-rt: pools of released GL objects (framebuffer objects, textures).
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <glib.h>
#include <stdint.h>

/*
 * gnome-shell's overview allocates 29 small offscreens (icons' shadows and
 * their blur passes, 64x64 to 3840x32) in the first frame of every opening,
 * most of them freed in the same frame, the rest at the closing. On NVIDIA
 * a new FBO costs about 0.45 ms in the driver (depth-stencil renderbuffer,
 * completeness) and a new texture its memory at its first use (attaching it
 * to an FBO: about 0.2 ms). A released FBO with its renderbuffers, and a
 * released texture, wait here for one of the same size and kind (an FBO's
 * allocation flags, a texture's pixel format).
 *
 * Bounds (CoglGlPoolBounds): entries, pixels in all, each released within
 * age_us; only entries of at most max_entry_pixels. The bounds are applied
 * whenever an entry is put or taken (no timer: an idle pool keeps at most
 * the bounds).
 */
typedef struct _CoglGlPoolBounds
{
  unsigned int max;
  int64_t max_pixels;
  int64_t max_entry_pixels;
  int64_t age_us;
} CoglGlPoolBounds;

/* FBOs: a depth-stencil renderbuffer is 4 bytes a pixel, 16 MB in all */
#define COGL_GL_FBO_POOL_BOUNDS \
  ((CoglGlPoolBounds) { 64, 4 * 1024 * 1024, 1024 * 1024, 5 * G_USEC_PER_SEC })
/* textures: RGBA8 is 4 bytes a pixel, 32 MB in all */
#define COGL_GL_TEXTURE_POOL_BOUNDS \
  ((CoglGlPoolBounds) { 128, 8 * 1024 * 1024, 1024 * 1024, 5 * G_USEC_PER_SEC })

typedef struct _CoglGlPoolEntry
{
  int width;
  int height;
  int key;                 /* an FBO's flags, a texture's pixel format */
  uint32_t handle;         /* the GL name */
  GList *renderbuffers;    /* an FBO's */
  uint32_t filters[2];     /* a texture's own min and mag filters */
  int64_t released_us;
} CoglGlPoolEntry;

/* whether a released object of this size may wait in the pool */
static inline gboolean
cogl_gl_pool_keeps (CoglGlPoolBounds bounds,
                    int              width,
                    int              height)
{
  return width > 0 && height > 0 &&
         (int64_t) width * height <= bounds.max_entry_pixels;
}

/*
 * Moves the entries beyond the bounds to EXPIRED (their GL objects to be
 * deleted by the caller). POOL: newest first.
 */
static inline void
cogl_gl_pool_expire (GQueue           *pool,
                     CoglGlPoolBounds  bounds,
                     int64_t           now_us,
                     GQueue           *expired)
{
  GList *l = pool->head;
  int64_t pixels = 0;
  unsigned int n = 0;

  while (l)
    {
      CoglGlPoolEntry *e = l->data;
      GList *next = l->next;

      pixels += (int64_t) e->width * e->height;
      n++;
      if (n > bounds.max || pixels > bounds.max_pixels ||
          now_us - e->released_us > bounds.age_us)
        {
          g_queue_delete_link (pool, l);
          g_queue_push_tail (expired, e);
        }
      l = next;
    }
}

/* the newest entry of this size and key, removed from POOL; or NULL */
static inline CoglGlPoolEntry *
cogl_gl_pool_take (GQueue *pool,
                   int     width,
                   int     height,
                   int     key)
{
  GList *l;

  for (l = pool->head; l; l = l->next)
    {
      CoglGlPoolEntry *e = l->data;

      if (e->width == width && e->height == height && e->key == key)
        {
          g_queue_delete_link (pool, l);
          return e;
        }
    }
  return NULL;
}
