/*
 * mutter-rt: wl_shm buffers to the GPU off the main thread (docs/rt-compositor.md,
 * "wl_shm without the main thread"): the client's pages are imported into
 * Vulkan as they are (no CPU copy) and the GPU's copy engine moves what
 * changed into a per-surface image in video memory, shown through cogl as
 * a dma-buf texture. The commit's transaction waits for the copy instead of
 * the main thread uploading.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */
#pragma once

#include <glib.h>

#include "wayland/meta-wayland-types.h"
#include "meta/meta-multi-texture.h"
#include "wayland/meta-wayland-dma-buf.h"

typedef struct _MetaWaylandShmCopyJob MetaWaylandShmCopyJob;

/* At commit of an shm BUFFER to SURFACE: if the copier takes it, PENDING's
 * texture is set (an image the copy goes to) and PENDING carries the job;
 * FALSE: the caller uploads as usual. Called for every shm commit, so the
 * damage reaches all images of the surface. */
gboolean meta_wayland_shm_copy_commit (MetaWaylandSurface      *surface,
                                       MetaWaylandBuffer       *buffer,
                                       MetaWaylandSurfaceState *pending);

/* A source that calls DISPATCH once JOB's copy is done, or NULL when it is
 * done already */
GSource * meta_wayland_shm_copy_create_source (MetaWaylandShmCopyJob           *job,
                                               MetaWaylandBuffer               *buffer,
                                               MetaWaylandDmaBufSourceDispatch  dispatch,
                                               gpointer                         user_data);

void meta_wayland_shm_copy_job_unref (MetaWaylandShmCopyJob *job);

/* the copy is done and failed (the buffer was gone, or Vulkan failed): the
 * state's texture has to be uploaded the stock way */
gboolean meta_wayland_shm_copy_job_failed (MetaWaylandShmCopyJob *job);

/* TEXTURE is a copier image: the copy fills it, no upload of damage */
gboolean meta_wayland_shm_copy_owns_texture (MetaMultiTexture *texture);
