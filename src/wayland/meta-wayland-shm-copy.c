/*
 * mutter-rt: wl_shm buffers to the GPU off the main thread
 * (meta-wayland-shm-copy.h).
 *
 * One worker thread owns a Vulkan device on the GPU of the EGL display, with
 * a queue of the copy engine. Per wl_buffer, the client's pages (the
 * compositor's mapping of the shm pool) are imported once as host memory:
 * pinned, never touched by the CPU. Per surface, up to MAX_IMAGES images in
 * video memory, created with a modifier both Vulkan and EGL take, exported as
 * dma-bufs and imported into cogl once. A commit picks an image no one
 * uses (no reference but ours: not committed, applied or shown), adds the
 * damage to what each image lacks, and queues a job: copy what the picked
 * image lacks from the buffer. The job waits on the GPU for the last frame's
 * GL work (the image may have been sampled until it was replaced), copies,
 * waits for the copy, and hands the job back to the main thread, which then
 * lets the transaction apply. All objects are freed on the main thread.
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

#include "config.h"

#include "wayland/meta-wayland-shm-copy.h"

#ifdef HAVE_VULKAN

#include <drm_fourcc.h>
#include <glib-unix.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-egl.h"
#include "backends/meta-egl-ext.h"
#include "clutter/clutter-mutter.h"
#include "cogl/cogl-egl.h"
#include "common/meta-cogl-drm-formats.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-cursor-surface.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface-private.h"

/* smaller buffers (cursors, small popups) are not worth a thread hop */
#define MIN_PIXELS (256 * 256)
#define MAX_IMAGES 4
#define MAX_RECTS 16
#define MAX_MODIFIERS 64
/* a buffer's pages are pinned for the copy engine (no CPU copy) from its
 * third commit on: pinning holds the driver's global lock for some 15 ms
 * (4K), and the main thread's GL calls wait for it. Buffers of one or two
 * commits (a resize makes new ones at every step) go through the staging
 * buffer: a CPU copy of the damage, here on the worker. */
#define PIN_FROM_USE 3

typedef struct _Image
{
  gatomicrefcount ref;
  int width;
  int height;
  uint32_t drm_format;
  VkImage image;
  VkDeviceMemory memory;
  MetaMultiTexture *texture;
  /* what changed since the image was last filled (buffer coordinates) */
  MtkRegion *stale;
  gboolean initialized;  /* worker only: out of VK_IMAGE_LAYOUT_UNDEFINED */
} Image;

typedef enum
{
  JOB_COPY,
  JOB_FORGET,  /* the wl_buffer is gone: drop its host import */
} JobKind;

struct _MetaWaylandShmCopyJob
{
  gatomicrefcount ref;
  JobKind kind;

  /* main thread */
  MetaWaylandBuffer *buffer;
  MetaWaylandDmaBufSourceDispatch dispatch;
  gpointer dispatch_data;
  GSource *source;
  gboolean done;

  /* worker */
  gconstpointer key;  /* the MetaWaylandBuffer, as an id */
  int uses;  /* commits of the buffer so far, this one included */
  /* forget: our mapping of the buffer's pages, unmapped here */
  void *unmap;
  size_t unmap_size;
  Image *image;
  const uint8_t *data;
  size_t size;
  int stride;
  int n_rects;
  MtkRectangle rects[MAX_RECTS];
  int wait_fd;  /* GL's last frame, -1: none */
  gboolean ok;
  gboolean vulkan_failed;  /* not just this buffer: no more copies */
  const char *failure;  /* the step that failed */
  VkResult result;
};

typedef struct
{
  const uint8_t *data;
  size_t size;
  const uint8_t *base;  /* page aligned start of the import */
  VkDeviceMemory memory;
  VkBuffer vk_buffer;
} HostImport;

typedef struct
{
  GPtrArray *images;
} SurfaceCopy;

/* per wl_buffer, main thread. The worker reads the client's pages through a
 * mapping of its own (mremap of the pool's, same pages): the pool's mapping
 * is then never touched, so its unmap on the main thread is cheap, and the
 * last unmap of a memfd, which frees its pages (some 50 ms for 4K), is
 * ours, on the worker. */
typedef struct
{
  int uses;
  uint8_t *map;  /* NULL: no mapping, not for the copier */
  size_t map_size;
  ptrdiff_t data_offset;  /* of the buffer's first pixel in MAP */
} BufferWatch;

typedef enum
{
  STATE_OFF,
  STATE_STARTING,
  STATE_READY,
} CopierState;

static struct
{
  gboolean initialized;
  CopierState state;  /* atomic */

  /* set on the main thread before the worker starts */
  gboolean have_device_id;
  dev_t device_id;

  GThread *thread;
  GAsyncQueue *jobs;
  GAsyncQueue *done;
  int done_fd;

  VkInstance instance;
  VkPhysicalDevice physical_device;
  VkDevice device;
  VkQueue queue;
  uint32_t queue_family;
  gboolean foreign_queue;
  VkDeviceSize host_alignment;
  VkCommandPool command_pool;
  VkCommandBuffer command_buffer;
  VkFence fence;
  VkSemaphore semaphore;
  GHashTable *imports;  /* worker: key -> HostImport */
  VkBuffer staging;
  VkDeviceMemory staging_memory;
  uint8_t *staging_map;
  VkDeviceSize staging_size;

  PFN_vkGetMemoryHostPointerPropertiesEXT get_host_pointer_properties;
  PFN_vkGetMemoryFdKHR get_memory_fd;
  PFN_vkImportSemaphoreFdKHR import_semaphore_fd;
  PFN_vkGetImageDrmFormatModifierPropertiesEXT get_image_modifier_properties;

  /* main thread: modifiers EGL samples (not external only), per format */
  GHashTable *egl_modifiers;  /* drm format -> GArray of uint64_t */
} copier;

static GQuark image_quark;
static GQuark surface_quark;

static void
image_unref (Image *image)
{
  if (!g_atomic_ref_count_dec (&image->ref))
    return;
  g_clear_object (&image->texture);
  if (image->image)
    vkDestroyImage (copier.device, image->image, NULL);
  if (image->memory)
    vkFreeMemory (copier.device, image->memory, NULL);
  g_clear_pointer (&image->stale, mtk_region_unref);
  g_free (image);
}

static Image *
image_ref (Image *image)
{
  g_atomic_ref_count_inc (&image->ref);
  return image;
}

static void
job_free (MetaWaylandShmCopyJob *job)
{
  g_clear_pointer (&job->image, image_unref);
  g_clear_object (&job->buffer);
  if (job->wait_fd >= 0)
    close (job->wait_fd);
  g_free (job);
}

void
meta_wayland_shm_copy_job_unref (MetaWaylandShmCopyJob *job)
{
  if (g_atomic_ref_count_dec (&job->ref))
    job_free (job);
}

static MetaWaylandShmCopyJob *
job_ref (MetaWaylandShmCopyJob *job)
{
  g_atomic_ref_count_inc (&job->ref);
  return job;
}

/* ---- the worker ---- */

static void
host_import_free (gpointer data)
{
  HostImport *import = data;

  vkDestroyBuffer (copier.device, import->vk_buffer, NULL);
  vkFreeMemory (copier.device, import->memory, NULL);
  g_free (import);
}

static HostImport *
host_import (MetaWaylandShmCopyJob *job)
{
  HostImport *import = g_hash_table_lookup (copier.imports, job->key);
  VkMemoryHostPointerPropertiesEXT properties = {
    .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
  };
  uintptr_t start, end;
  VkResult result;

  /* the pool can be mapped elsewhere after it grew */
  if (import && import->data == job->data && import->size == job->size)
    return import;
  if (import)
    g_hash_table_remove (copier.imports, job->key);

  start = (uintptr_t) job->data & ~(uintptr_t) (copier.host_alignment - 1);
  end = ((uintptr_t) job->data + job->size + copier.host_alignment - 1) &
        ~(uintptr_t) (copier.host_alignment - 1);
  if (copier.get_host_pointer_properties (copier.device,
                                          VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                          (void *) start, &properties) != VK_SUCCESS ||
      !properties.memoryTypeBits)
    return NULL;

  import = g_new0 (HostImport, 1);
  import->data = job->data;
  import->size = job->size;
  import->base = (const uint8_t *) start;
  {
    VkImportMemoryHostPointerInfoEXT host_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
      .pHostPointer = (void *) start,
    };
    VkMemoryAllocateInfo allocate_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &host_info,
      .allocationSize = end - start,
      .memoryTypeIndex = g_bit_nth_lsf (properties.memoryTypeBits, -1),
    };

    result = vkAllocateMemory (copier.device, &allocate_info, NULL, &import->memory);
    if (result != VK_SUCCESS)
      {
        g_free (import);
        return NULL;
      }
  }
  {
    VkExternalMemoryBufferCreateInfo external_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    VkBufferCreateInfo buffer_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .pNext = &external_info,
      .size = end - start,
      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };

    if (vkCreateBuffer (copier.device, &buffer_info, NULL,
                        &import->vk_buffer) != VK_SUCCESS)
      {
        vkFreeMemory (copier.device, import->memory, NULL);
        g_free (import);
        return NULL;
      }
    if (vkBindBufferMemory (copier.device, import->vk_buffer,
                            import->memory, 0) != VK_SUCCESS)
      {
        host_import_free (import);
        return NULL;
      }
  }
  g_hash_table_insert (copier.imports, (gpointer) job->key, import);
  return import;
}

static void
image_barrier (VkCommandBuffer  command_buffer,
               Image           *image,
               VkImageLayout    old_layout,
               uint32_t         src_family,
               uint32_t         dst_family,
               VkAccessFlags    src_access,
               VkAccessFlags    dst_access)
{
  VkImageMemoryBarrier barrier = {
    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
    .srcAccessMask = src_access,
    .dstAccessMask = dst_access,
    .oldLayout = old_layout,
    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
    .srcQueueFamilyIndex = src_family,
    .dstQueueFamilyIndex = dst_family,
    .image = image->image,
    .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
  };

  vkCmdPipelineBarrier (command_buffer,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 1, &barrier);
}

static gboolean
ensure_staging (VkDeviceSize size)
{
  VkPhysicalDeviceMemoryProperties memory_properties;
  VkMemoryRequirements requirements;
  VkBufferCreateInfo buffer_info = {
    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
  };
  VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  uint32_t i, memory_type = UINT32_MAX;

  if (copier.staging_size >= size)
    return TRUE;
  if (copier.staging)
    {
      vkDestroyBuffer (copier.device, copier.staging, NULL);
      vkFreeMemory (copier.device, copier.staging_memory, NULL);
      copier.staging = VK_NULL_HANDLE;
      copier.staging_memory = VK_NULL_HANDLE;
      copier.staging_map = NULL;
      copier.staging_size = 0;
    }
  /* grows rarely: in steps of 16 MiB */
  size = (size + (16 << 20) - 1) & ~(VkDeviceSize) ((16 << 20) - 1);
  buffer_info.size = size;
  if (vkCreateBuffer (copier.device, &buffer_info, NULL, &copier.staging) != VK_SUCCESS)
    return FALSE;
  vkGetBufferMemoryRequirements (copier.device, copier.staging, &requirements);
  vkGetPhysicalDeviceMemoryProperties (copier.physical_device, &memory_properties);
  for (i = 0; i < memory_properties.memoryTypeCount && memory_type == UINT32_MAX; i++)
    {
      if ((requirements.memoryTypeBits & (1u << i)) &&
          (memory_properties.memoryTypes[i].propertyFlags & want) == want)
        memory_type = i;
    }
  if (memory_type == UINT32_MAX)
    goto fail;
  {
    VkMemoryAllocateInfo allocate_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = requirements.size,
      .memoryTypeIndex = memory_type,
    };

    if (vkAllocateMemory (copier.device, &allocate_info, NULL,
                          &copier.staging_memory) != VK_SUCCESS)
      goto fail;
  }
  if (vkBindBufferMemory (copier.device, copier.staging,
                          copier.staging_memory, 0) != VK_SUCCESS ||
      vkMapMemory (copier.device, copier.staging_memory, 0, VK_WHOLE_SIZE, 0,
                   (void **) &copier.staging_map) != VK_SUCCESS)
    goto fail;
  copier.staging_size = size;
  return TRUE;

fail:
  if (copier.staging)
    vkDestroyBuffer (copier.device, copier.staging, NULL);
  if (copier.staging_memory)
    vkFreeMemory (copier.device, copier.staging_memory, NULL);
  copier.staging = VK_NULL_HANDLE;
  copier.staging_memory = VK_NULL_HANDLE;
  return FALSE;
}

/* the damage of JOB into the staging buffer, at the offsets it has in the
 * client's buffer. Through the kernel (process_vm_readv on ourselves), not
 * memcpy: a client that shrank its pool gets the copy failed (EFAULT), not
 * the compositor killed by SIGBUS (libwayland's guard against that is for
 * the main thread). */
static gboolean
fill_staging (MetaWaylandShmCopyJob *job)
{
  struct iovec local[64], remote[64];
  int n = 0, i, y;

  for (i = 0; i < job->n_rects; i++)
    {
      MtkRectangle *r = &job->rects[i];
      gboolean whole_rows = r->x == 0 && r->width * 4 == job->stride;
      int rows = whole_rows ? 1 : r->height;

      for (y = 0; y < rows; y++)
        {
          size_t offset = (size_t) (r->y + y) * job->stride + (size_t) r->x * 4;
          size_t length = whole_rows ? (size_t) job->stride * r->height
                                     : (size_t) r->width * 4;

          local[n] = (struct iovec) { copier.staging_map + offset, length };
          remote[n] = (struct iovec) { (void *) (job->data + offset), length };
          if (++n == G_N_ELEMENTS (local) ||
              (i == job->n_rects - 1 && y == rows - 1))
            {
              size_t want = 0;
              ssize_t got;
              int k;

              for (k = 0; k < n; k++)
                want += local[k].iov_len;
              got = process_vm_readv (getpid (), local, n, remote, n, 0);
              if (got < 0 || (size_t) got != want)
                return FALSE;
              n = 0;
            }
        }
    }
  return TRUE;
}

static gboolean
run_copy (MetaWaylandShmCopyJob *job)
{
  VkCommandBuffer cb = copier.command_buffer;
  VkCommandBufferBeginInfo begin_info = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  VkBufferImageCopy regions[MAX_RECTS];
  VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkSubmitInfo submit_info = {
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = 1,
    .pCommandBuffers = &cb,
  };
  uint32_t foreign = copier.foreign_queue ? VK_QUEUE_FAMILY_FOREIGN_EXT
                                          : VK_QUEUE_FAMILY_IGNORED;
  uint32_t own = copier.foreign_queue ? copier.queue_family
                                      : VK_QUEUE_FAMILY_IGNORED;
  HostImport *import = g_hash_table_lookup (copier.imports, job->key);
  VkBuffer source;
  VkDeviceSize base;
  int i;

  if (import || job->uses >= PIN_FROM_USE)
    import = host_import (job);
  if (import)
    {
      source = import->vk_buffer;
      base = job->data - import->base;
    }
  else
    {
      if (!ensure_staging (job->size))
        {
          job->vulkan_failed = TRUE;
          job->failure = "staging buffer";
          return FALSE;
        }
      if (!fill_staging (job))
        {
          job->failure = "reading the client's buffer";
          return FALSE;
        }
      source = copier.staging;
      base = 0;
    }
  job->vulkan_failed = TRUE;  /* until the copy went through */

  job->failure = "command buffer";
  if ((job->result = vkResetCommandBuffer (cb, 0)) != VK_SUCCESS ||
      (job->result = vkBeginCommandBuffer (cb, &begin_info)) != VK_SUCCESS)
    return FALSE;
  if (!job->image->initialized)
    image_barrier (cb, job->image, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                   0, VK_ACCESS_TRANSFER_WRITE_BIT);
  else
    image_barrier (cb, job->image, VK_IMAGE_LAYOUT_GENERAL, foreign, own,
                   0, VK_ACCESS_TRANSFER_WRITE_BIT);

  for (i = 0; i < job->n_rects; i++)
    {
      MtkRectangle *r = &job->rects[i];

      regions[i] = (VkBufferImageCopy) {
        .bufferOffset = base + (VkDeviceSize) r->y * job->stride + r->x * 4,
        .bufferRowLength = job->stride / 4,
        .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { r->x, r->y, 0 },
        .imageExtent = { r->width, r->height, 1 },
      };
    }
  vkCmdCopyBufferToImage (cb, source, job->image->image,
                          VK_IMAGE_LAYOUT_GENERAL, job->n_rects, regions);

  /* to GL */
  {
    VkImageMemoryBarrier barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = 0,
      .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = own,
      .dstQueueFamilyIndex = foreign,
      .image = job->image->image,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };

    vkCmdPipelineBarrier (cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 0, NULL, 1, &barrier);
  }
  if ((job->result = vkEndCommandBuffer (cb)) != VK_SUCCESS)
    return FALSE;

  if (job->wait_fd >= 0)
    {
      VkImportSemaphoreFdInfoKHR import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = copier.semaphore,
        .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
        .fd = job->wait_fd,
      };

      /* the import takes the fd */
      if (copier.import_semaphore_fd (copier.device, &import_info) == VK_SUCCESS)
        {
          job->wait_fd = -1;
          submit_info.waitSemaphoreCount = 1;
          submit_info.pWaitSemaphores = &copier.semaphore;
          submit_info.pWaitDstStageMask = &wait_stage;
        }
    }

  job->failure = "submit";
  if ((job->result = vkQueueSubmit (copier.queue, 1, &submit_info,
                                    copier.fence)) != VK_SUCCESS)
    return FALSE;
  job->failure = "waiting for the copy";
  if ((job->result = vkWaitForFences (copier.device, 1, &copier.fence, VK_TRUE,
                                      5 * G_TIME_SPAN_SECOND * 1000)) != VK_SUCCESS)
    return FALSE;
  job->failure = NULL;
  vkResetFences (copier.device, 1, &copier.fence);
  job->image->initialized = TRUE;
  job->vulkan_failed = FALSE;
  return TRUE;
}

static gboolean
has_extension (const VkExtensionProperties *extensions,
               uint32_t                     n,
               const char                  *name)
{
  uint32_t i;

  for (i = 0; i < n; i++)
    {
      if (strcmp (extensions[i].extensionName, name) == 0)
        return TRUE;
    }
  return FALSE;
}

static gboolean
init_vulkan (void)
{
  VkApplicationInfo app_info = {
    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
    .pApplicationName = "mutter-rt",
    .apiVersion = VK_API_VERSION_1_1,
  };
  VkInstanceCreateInfo instance_info = {
    .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
    .pApplicationInfo = &app_info,
  };
  g_autofree VkPhysicalDevice *devices = NULL;
  g_autofree VkExtensionProperties *extensions = NULL;
  g_autofree VkQueueFamilyProperties *families = NULL;
  const char *device_extensions[8];
  uint32_t n_device_extensions = 0;
  uint32_t n, n_extensions, n_families, i;
  int family = -1;

  if (vkCreateInstance (&instance_info, NULL, &copier.instance) != VK_SUCCESS)
    return FALSE;
  if (vkEnumeratePhysicalDevices (copier.instance, &n, NULL) != VK_SUCCESS || !n)
    return FALSE;
  devices = g_new0 (VkPhysicalDevice, n);
  vkEnumeratePhysicalDevices (copier.instance, &n, devices);

  for (i = 0; i < n && !copier.physical_device; i++)
    {
      VkPhysicalDeviceDrmPropertiesEXT drm = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
      };
      VkPhysicalDeviceProperties2 properties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &drm,
      };
      uint32_t n_ext = 0;
      g_autofree VkExtensionProperties *ext = NULL;

      vkEnumerateDeviceExtensionProperties (devices[i], NULL, &n_ext, NULL);
      ext = g_new0 (VkExtensionProperties, n_ext);
      vkEnumerateDeviceExtensionProperties (devices[i], NULL, &n_ext, ext);
      if (!has_extension (ext, n_ext, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME))
        continue;
      vkGetPhysicalDeviceProperties2 (devices[i], &properties);
      if (!copier.have_device_id ||
          (drm.hasRender &&
           makedev (drm.renderMajor, drm.renderMinor) == copier.device_id) ||
          (drm.hasPrimary &&
           makedev (drm.primaryMajor, drm.primaryMinor) == copier.device_id))
        {
          if (!copier.have_device_id &&
              properties.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
            continue;
          copier.physical_device = devices[i];
        }
    }
  if (!copier.physical_device)
    return FALSE;

  vkEnumerateDeviceExtensionProperties (copier.physical_device, NULL,
                                        &n_extensions, NULL);
  extensions = g_new0 (VkExtensionProperties, n_extensions);
  vkEnumerateDeviceExtensionProperties (copier.physical_device, NULL,
                                        &n_extensions, extensions);
  {
    const char *required[] = {
      VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
      VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
      VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
      VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
      VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
      VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
    };

    for (i = 0; i < G_N_ELEMENTS (required); i++)
      {
        if (!has_extension (extensions, n_extensions, required[i]))
          {
            g_message ("mutter-rt: shm copy: no %s", required[i]);
            return FALSE;
          }
        device_extensions[n_device_extensions++] = required[i];
      }
    if (has_extension (extensions, n_extensions,
                       VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME))
      {
        device_extensions[n_device_extensions++] =
          VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME;
        copier.foreign_queue = TRUE;
      }
  }

  {
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT,
    };
    VkPhysicalDeviceProperties2 properties = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
      .pNext = &host,
    };

    vkGetPhysicalDeviceProperties2 (copier.physical_device, &properties);
    copier.host_alignment = MAX (host.minImportedHostPointerAlignment, 4096);
  }

  /* the copy engine: a transfer queue without graphics or compute */
  vkGetPhysicalDeviceQueueFamilyProperties (copier.physical_device, &n_families, NULL);
  families = g_new0 (VkQueueFamilyProperties, n_families);
  vkGetPhysicalDeviceQueueFamilyProperties (copier.physical_device, &n_families,
                                            families);
  for (i = 0; i < n_families && family < 0; i++)
    {
      if ((families[i].queueFlags & VK_QUEUE_TRANSFER_BIT) &&
          !(families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
        family = i;
    }
  for (i = 0; i < n_families && family < 0; i++)
    {
      if (families[i].queueFlags &
          (VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
        family = i;
    }
  if (family < 0)
    return FALSE;
  copier.queue_family = family;

  {
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = copier.queue_family,
      .queueCount = 1,
      .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo device_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = n_device_extensions,
      .ppEnabledExtensionNames = device_extensions,
    };

    if (vkCreateDevice (copier.physical_device, &device_info, NULL,
                        &copier.device) != VK_SUCCESS)
      return FALSE;
  }
  vkGetDeviceQueue (copier.device, copier.queue_family, 0, &copier.queue);

  copier.get_host_pointer_properties = (PFN_vkGetMemoryHostPointerPropertiesEXT)
    vkGetDeviceProcAddr (copier.device, "vkGetMemoryHostPointerPropertiesEXT");
  copier.get_memory_fd = (PFN_vkGetMemoryFdKHR)
    vkGetDeviceProcAddr (copier.device, "vkGetMemoryFdKHR");
  copier.import_semaphore_fd = (PFN_vkImportSemaphoreFdKHR)
    vkGetDeviceProcAddr (copier.device, "vkImportSemaphoreFdKHR");
  copier.get_image_modifier_properties = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)
    vkGetDeviceProcAddr (copier.device, "vkGetImageDrmFormatModifierPropertiesEXT");
  if (!copier.get_host_pointer_properties || !copier.get_memory_fd ||
      !copier.import_semaphore_fd || !copier.get_image_modifier_properties)
    return FALSE;

  {
    VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = copier.queue_family,
    };
    VkCommandBufferAllocateInfo allocate_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
    };
    VkFenceCreateInfo fence_info = {
      .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    };
    VkSemaphoreCreateInfo semaphore_info = {
      .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };

    if (vkCreateCommandPool (copier.device, &pool_info, NULL,
                             &copier.command_pool) != VK_SUCCESS)
      return FALSE;
    allocate_info.commandPool = copier.command_pool;
    if (vkAllocateCommandBuffers (copier.device, &allocate_info,
                                  &copier.command_buffer) != VK_SUCCESS ||
        vkCreateFence (copier.device, &fence_info, NULL, &copier.fence) != VK_SUCCESS ||
        vkCreateSemaphore (copier.device, &semaphore_info, NULL,
                           &copier.semaphore) != VK_SUCCESS)
      return FALSE;
  }
  return TRUE;
}

static gpointer
worker (gpointer data)
{
  MetaWaylandShmCopyJob *job;
  uint64_t one = 1;

  if (!init_vulkan ())
    {
      g_message ("mutter-rt: shm copy: no usable Vulkan device, "
                 "wl_shm buffers are uploaded on the main thread");
      g_atomic_int_set (&copier.state, STATE_OFF);
      return NULL;
    }
  copier.imports = g_hash_table_new_full (NULL, NULL, NULL, host_import_free);
  {
    VkPhysicalDeviceProperties properties;

    vkGetPhysicalDeviceProperties (copier.physical_device, &properties);
    g_message ("mutter-rt: shm copy on %s, queue family %u%s",
               properties.deviceName, copier.queue_family,
               copier.foreign_queue ? "" : " (no foreign queue family)");
  }
  g_atomic_int_set (&copier.state, STATE_READY);

  while ((job = g_async_queue_pop (copier.jobs)))
    {
      if (job->kind == JOB_FORGET)
        {
          g_hash_table_remove (copier.imports, job->key);
          if (job->unmap)
            munmap (job->unmap, job->unmap_size);
        }
      else
        job->ok = run_copy (job);
      g_async_queue_push (copier.done, job);
      if (write (copier.done_fd, &one, sizeof one) < 0)
        g_warning ("mutter-rt: shm copy: %s", g_strerror (errno));
    }
  return NULL;
}

/* ---- the main thread ---- */

static gboolean
on_done (int          fd,
         GIOCondition condition,
         gpointer     user_data)
{
  MetaWaylandShmCopyJob *job;
  uint64_t count;

  if (read (fd, &count, sizeof count) < 0 && errno != EAGAIN)
    g_warning ("mutter-rt: shm copy: %s", g_strerror (errno));

  while ((job = g_async_queue_try_pop (copier.done)))
    {
      MetaWaylandDmaBufSourceDispatch dispatch = job->dispatch;
      gpointer dispatch_data = job->dispatch_data;

      job->done = TRUE;
      if (job->vulkan_failed && g_atomic_int_get (&copier.state) == STATE_READY)
        {
          g_atomic_int_set (&copier.state, STATE_OFF);
          g_warning ("mutter-rt: shm copy failed (%s, VkResult %d), wl_shm "
                     "buffers are uploaded on the main thread from now on",
                     job->failure ? job->failure : "?", job->result);
        }
      job->dispatch = NULL;
      if (dispatch)
        dispatch (job->buffer, dispatch_data);
      meta_wayland_shm_copy_job_unref (job);
    }
  return G_SOURCE_CONTINUE;
}

static void
on_buffer_gone (gpointer  data,
                GObject  *where_the_buffer_was)
{
  MetaWaylandShmCopyJob *job = g_new0 (MetaWaylandShmCopyJob, 1);

  g_atomic_ref_count_init (&job->ref);
  job->kind = JOB_FORGET;
  job->key = where_the_buffer_was;
  {
    BufferWatch *watch = data;

    job->unmap = watch->map;
    job->unmap_size = watch->map_size;
    g_free (watch);
  }
  job->wait_fd = -1;
  g_async_queue_push (copier.jobs, job);
}

static gboolean
find_device_id (MetaBackend *backend)
{
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_egl_context_get_egl_display (cogl_context);
  const char *path = NULL;
  EGLAttrib attrib;
  struct stat st;

  if (!meta_egl_query_display_attrib (egl, egl_display, EGL_DEVICE_EXT, &attrib, NULL))
    return FALSE;
  if (meta_egl_egl_device_has_extensions (egl, (EGLDeviceEXT) attrib, NULL,
                                          "EGL_EXT_device_drm_render_node", NULL))
    meta_egl_query_device_string (egl, (EGLDeviceEXT) attrib,
                                  EGL_DRM_RENDER_NODE_FILE_EXT, &path, NULL);
  if (!path &&
      meta_egl_egl_device_has_extensions (egl, (EGLDeviceEXT) attrib, NULL,
                                          "EGL_EXT_device_drm", NULL))
    meta_egl_query_device_string (egl, (EGLDeviceEXT) attrib,
                                  EGL_DRM_DEVICE_FILE_EXT, &path, NULL);
  if (!path || stat (path, &st) != 0)
    return FALSE;
  copier.device_id = st.st_rdev;
  return TRUE;
}

static gboolean
copier_ready (MetaBackend *backend)
{
  if (!copier.initialized)
    {
      const char *env = g_getenv ("MUTTER_RT_SHM_COPY");

      copier.initialized = TRUE;
      image_quark = g_quark_from_static_string ("meta-shm-copy-image");
      surface_quark = g_quark_from_static_string ("meta-shm-copy-surface");
      if (env && strcmp (env, "0") == 0)
        {
          g_message ("mutter-rt: shm copy off (MUTTER_RT_SHM_COPY=0)");
          return FALSE;
        }
      copier.have_device_id = find_device_id (backend);
      copier.jobs = g_async_queue_new ();
      copier.done = g_async_queue_new ();
      copier.done_fd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
      copier.egl_modifiers =
        g_hash_table_new_full (NULL, NULL, NULL, (GDestroyNotify) g_array_unref);
      g_unix_fd_add (copier.done_fd, G_IO_IN, on_done, NULL);
      copier.state = STATE_STARTING;
      copier.thread = g_thread_new ("shm copy", worker, NULL);
    }
  return g_atomic_int_get (&copier.state) == STATE_READY;
}

static GArray *
egl_modifiers (MetaBackend *backend,
               uint32_t     drm_format)
{
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_egl_context_get_egl_display (cogl_context);
  EGLuint64KHR modifiers[MAX_MODIFIERS];
  EGLBoolean external_only[MAX_MODIFIERS];
  EGLint n = 0, i;
  GArray *list;

  list = g_hash_table_lookup (copier.egl_modifiers, GUINT_TO_POINTER (drm_format));
  if (list)
    return list;
  list = g_array_new (FALSE, FALSE, sizeof (uint64_t));
  if (meta_egl_query_dma_buf_modifiers (egl, egl_display, drm_format,
                                        MAX_MODIFIERS, modifiers, external_only,
                                        &n, NULL))
    {
      for (i = 0; i < n; i++)
        {
          uint64_t modifier = modifiers[i];

          if (!external_only[i] && modifier != DRM_FORMAT_MOD_INVALID)
            g_array_append_val (list, modifier);
        }
    }
  g_hash_table_insert (copier.egl_modifiers, GUINT_TO_POINTER (drm_format), list);
  return list;
}

static VkFormat
vk_format (uint32_t drm_format)
{
  switch (drm_format)
    {
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
      return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
      return VK_FORMAT_R8G8B8A8_UNORM;
    default:
      return VK_FORMAT_UNDEFINED;
    }
}

/* modifiers of FORMAT that EGL samples and the copy engine writes, one
 * memory plane */
static GArray *
usable_modifiers (MetaBackend *backend,
                  uint32_t     drm_format)
{
  GArray *egl = egl_modifiers (backend, drm_format);
  VkDrmFormatModifierPropertiesListEXT list = {
    .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
  };
  VkFormatProperties2 properties = {
    .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
    .pNext = &list,
  };
  g_autofree VkDrmFormatModifierPropertiesEXT *vk = NULL;
  GArray *out = g_array_new (FALSE, FALSE, sizeof (uint64_t));
  uint32_t i, j;

  vkGetPhysicalDeviceFormatProperties2 (copier.physical_device,
                                        vk_format (drm_format), &properties);
  vk = g_new0 (VkDrmFormatModifierPropertiesEXT, list.drmFormatModifierCount);
  list.pDrmFormatModifierProperties = vk;
  vkGetPhysicalDeviceFormatProperties2 (copier.physical_device,
                                        vk_format (drm_format), &properties);
  for (i = 0; i < list.drmFormatModifierCount; i++)
    {
      if (vk[i].drmFormatModifierPlaneCount != 1 ||
          !(vk[i].drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
        continue;
      for (j = 0; j < egl->len; j++)
        {
          if (g_array_index (egl, uint64_t, j) == vk[i].drmFormatModifier)
            {
              g_array_append_val (out, vk[i].drmFormatModifier);
              break;
            }
        }
    }
  return out;
}

static Image *
image_new (MetaBackend *backend,
           int          width,
           int          height,
           uint32_t     drm_format)
{
  MetaEgl *egl = meta_backend_get_egl (backend);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  EGLDisplay egl_display = cogl_egl_context_get_egl_display (cogl_context);
  const MetaFormatInfo *format_info = meta_format_info_from_drm_format (drm_format);
  g_autoptr (GArray) modifiers = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (CoglTexture) cogl_texture = NULL;
  VkImageDrmFormatModifierPropertiesEXT chosen = {
    .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
  };
  VkSubresourceLayout layout;
  VkMemoryRequirements requirements;
  VkPhysicalDeviceMemoryProperties memory_properties;
  EGLImageKHR egl_image;
  Image *image;
  uint32_t i, memory_type = UINT32_MAX;
  int fd = -1;
  uint32_t stride, offset;
  uint64_t modifier;

  if (!format_info)
    return NULL;
  modifiers = usable_modifiers (backend, drm_format);
  if (!modifiers->len)
    return NULL;

  image = g_new0 (Image, 1);
  g_atomic_ref_count_init (&image->ref);
  image->width = width;
  image->height = height;
  image->drm_format = drm_format;
  image->stale = mtk_region_create_rectangle (&(MtkRectangle) { 0, 0, width, height });

  {
    VkImageDrmFormatModifierListCreateInfoEXT modifier_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
      .drmFormatModifierCount = modifiers->len,
      .pDrmFormatModifiers = (const uint64_t *) modifiers->data,
    };
    VkExternalMemoryImageCreateInfo external_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = &modifier_info,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageCreateInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &external_info,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = vk_format (drm_format),
      .extent = { width, height, 1 },
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    if (vkCreateImage (copier.device, &image_info, NULL, &image->image) != VK_SUCCESS)
      goto fail;
  }
  if (copier.get_image_modifier_properties (copier.device, image->image,
                                            &chosen) != VK_SUCCESS)
    goto fail;
  modifier = chosen.drmFormatModifier;

  vkGetImageMemoryRequirements (copier.device, image->image, &requirements);
  vkGetPhysicalDeviceMemoryProperties (copier.physical_device, &memory_properties);
  for (i = 0; i < memory_properties.memoryTypeCount && memory_type == UINT32_MAX; i++)
    {
      if ((requirements.memoryTypeBits & (1u << i)) &&
          (memory_properties.memoryTypes[i].propertyFlags &
           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        memory_type = i;
    }
  if (memory_type == UINT32_MAX)
    goto fail;
  {
    VkMemoryDedicatedAllocateInfo dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image->image,
    };
    VkExportMemoryAllocateInfo export_info = {
      .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
      .pNext = &dedicated_info,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkMemoryAllocateInfo allocate_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &export_info,
      .allocationSize = requirements.size,
      .memoryTypeIndex = memory_type,
    };
    VkMemoryGetFdInfoKHR fd_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };

    if (vkAllocateMemory (copier.device, &allocate_info, NULL,
                          &image->memory) != VK_SUCCESS ||
        vkBindImageMemory (copier.device, image->image, image->memory, 0) != VK_SUCCESS)
      goto fail;
    fd_info.memory = image->memory;
    if (copier.get_memory_fd (copier.device, &fd_info, &fd) != VK_SUCCESS)
      goto fail;
  }
  vkGetImageSubresourceLayout (copier.device, image->image,
                               &(VkImageSubresource) {
                                 VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 },
                               &layout);
  stride = layout.rowPitch;
  offset = layout.offset;

  egl_image = meta_egl_create_dmabuf_image (egl, egl_display, width, height,
                                            drm_format, 1, &fd, &stride, &offset,
                                            &modifier, &error);
  close (fd);
  if (egl_image == EGL_NO_IMAGE_KHR)
    goto fail;
  cogl_texture = cogl_egl_texture_2d_new_from_image (cogl_context, width, height,
                                                     format_info->cogl_format,
                                                     egl_image,
                                                     COGL_EGL_IMAGE_FLAG_NO_GET_DATA,
                                                     &error);
  meta_egl_destroy_image (egl, egl_display, egl_image, NULL);
  if (!cogl_texture)
    goto fail;
  image->texture = meta_multi_texture_new_simple (g_steal_pointer (&cogl_texture));
  g_object_set_qdata (G_OBJECT (image->texture), image_quark, image);
  return image;

fail:
  if (error)
    g_warning ("mutter-rt: shm copy: image %dx%d: %s", width, height, error->message);
  image_unref (image);
  return NULL;
}

static void
surface_copy_free (gpointer data)
{
  SurfaceCopy *surface_copy = data;

  g_ptr_array_unref (surface_copy->images);
  g_free (surface_copy);
}

/* damage of PENDING in buffer coordinates, within WIDTH x HEIGHT */
static MtkRegion *
buffer_damage (MetaWaylandSurface      *surface,
               MetaWaylandSurfaceState *pending,
               int                      width,
               int                      height)
{
  MtkRectangle rect = { 0, 0, width, height };
  MtkRegion *region = mtk_region_copy (pending->buffer_damage);

  if (!mtk_region_is_empty (pending->surface_damage))
    {
      gboolean identity =
        surface->committed_state.scale == 1 &&
        !surface->viewport.has_src_rect && !surface->viewport.has_dst_size &&
        !pending->has_new_viewport_src_rect && !pending->has_new_viewport_dst_size &&
        surface->buffer_transform == META_MONITOR_TRANSFORM_NORMAL &&
        (!pending->has_new_buffer_transform ||
         pending->buffer_transform == META_MONITOR_TRANSFORM_NORMAL);

      if (identity)
        mtk_region_union (region, pending->surface_damage);
      else
        mtk_region_union_rectangle (region, &rect);
    }
  mtk_region_intersect_rectangle (region, &rect);
  return region;
}

static gboolean
image_is_free (Image *image)
{
  /* only the surface's list and the texture's own reference */
  return g_atomic_ref_count_compare (&image->ref, 1) &&
         G_OBJECT (image->texture)->ref_count == 1;
}

gboolean
meta_wayland_shm_copy_commit (MetaWaylandSurface      *surface,
                              MetaWaylandBuffer       *buffer,
                              MetaWaylandSurfaceState *pending)
{
  MetaContext *context = meta_wayland_compositor_get_context (surface->compositor);
  MetaBackend *backend = meta_context_get_backend (context);
  ClutterBackend *clutter_backend = meta_backend_get_clutter_backend (backend);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (clutter_backend);
  struct wl_shm_buffer *shm_buffer;
  SurfaceCopy *surface_copy;
  g_autoptr (MtkRegion) damage = NULL;
  MetaWaylandShmCopyJob *job;
  Image *image = NULL;
  BufferWatch *watch;
  int width, height, stride, n;
  uint32_t drm_format;
  guint i;

  if (buffer->type != META_WAYLAND_BUFFER_TYPE_SHM ||
      (surface->role && META_IS_WAYLAND_CURSOR_SURFACE (surface->role)))
    return FALSE;
  shm_buffer = wl_shm_buffer_get (buffer->resource);
  if (!shm_buffer)
    return FALSE;
  width = wl_shm_buffer_get_width (shm_buffer);
  height = wl_shm_buffer_get_height (shm_buffer);
  stride = wl_shm_buffer_get_stride (shm_buffer);
  switch (wl_shm_buffer_get_format (shm_buffer))
    {
    case WL_SHM_FORMAT_ARGB8888: drm_format = DRM_FORMAT_ARGB8888; break;
    case WL_SHM_FORMAT_XRGB8888: drm_format = DRM_FORMAT_XRGB8888; break;
    case WL_SHM_FORMAT_ABGR8888: drm_format = DRM_FORMAT_ABGR8888; break;
    case WL_SHM_FORMAT_XBGR8888: drm_format = DRM_FORMAT_XBGR8888; break;
    default: drm_format = 0; break;
    }

  surface_copy = surface_quark ? g_object_get_qdata (G_OBJECT (surface), surface_quark)
                               : NULL;
  damage = buffer_damage (surface, pending, width, height);

  /* every image lacks the new damage, also when this commit is uploaded.
   * Clipped to each image: one of another size still shown now may be
   * picked again once a resize comes back to its size, and a copy past its
   * edges is refused by the copy engine (device lost). */
  for (i = 0; surface_copy && i < surface_copy->images->len; i++)
    {
      Image *other = g_ptr_array_index (surface_copy->images, i);

      mtk_region_union (other->stale, damage);
      mtk_region_intersect_rectangle (other->stale,
                                      &(MtkRectangle) { 0, 0, other->width,
                                                        other->height });
    }

  if (!drm_format || (int64_t) width * height < MIN_PIXELS || stride % 4 ||
      !copier_ready (backend))
    return FALSE;

  if (!surface_copy)
    {
      surface_copy = g_new0 (SurfaceCopy, 1);
      surface_copy->images = g_ptr_array_new_with_free_func ((GDestroyNotify) image_unref);
      g_object_set_qdata_full (G_OBJECT (surface), surface_quark, surface_copy,
                               surface_copy_free);
    }

  /* other sizes or formats are of no more use once free */
  for (i = surface_copy->images->len; i > 0; i--)
    {
      Image *other = g_ptr_array_index (surface_copy->images, i - 1);

      if ((other->width != width || other->height != height ||
           other->drm_format != drm_format) && image_is_free (other))
        g_ptr_array_remove_index_fast (surface_copy->images, i - 1);
    }
  for (i = 0; i < surface_copy->images->len && !image; i++)
    {
      Image *other = g_ptr_array_index (surface_copy->images, i);

      if (other->width == width && other->height == height &&
          other->drm_format == drm_format && image_is_free (other))
        image = other;
    }
  if (!image)
    {
      if (surface_copy->images->len >= MAX_IMAGES)
        return FALSE;
      image = image_new (backend, width, height, drm_format);
      if (!image)
        return FALSE;
      g_ptr_array_add (surface_copy->images, image);
    }

  /* the first copy from this buffer: our mapping and import of its pages
   * go with the wl_buffer (on_buffer_gone) */
  watch = g_object_get_data (G_OBJECT (buffer), "meta-shm-copy-watch");
  if (!watch)
    {
      uintptr_t data = (uintptr_t) wl_shm_buffer_get_data (shm_buffer);
      uintptr_t start = data & ~(uintptr_t) 4095;
      uintptr_t end = (data + (size_t) stride * height + 4095) & ~(uintptr_t) 4095;
      void *map;

      watch = g_new0 (BufferWatch, 1);
      map = mremap ((void *) start, 0, end - start, MREMAP_MAYMOVE);
      if (map != MAP_FAILED)
        {
          watch->map = map;
          watch->map_size = end - start;
          watch->data_offset = data - start;
        }
      g_object_set_data (G_OBJECT (buffer), "meta-shm-copy-watch", watch);
      g_object_weak_ref (G_OBJECT (buffer), on_buffer_gone, watch);
    }
  if (!watch->map)
    return FALSE;
  watch->uses = MIN (watch->uses + 1, PIN_FROM_USE);

  job = g_new0 (MetaWaylandShmCopyJob, 1);
  g_atomic_ref_count_init (&job->ref);
  job->kind = JOB_COPY;
  job->buffer = g_object_ref (buffer);
  job->key = buffer;
  job->image = image_ref (image);
  job->data = watch->map + watch->data_offset;
  job->size = (size_t) stride * height;
  job->stride = stride;
  job->uses = watch->uses;
  n = mtk_region_num_rectangles (image->stale);
  if (n > MAX_RECTS)
    {
      job->rects[0] = mtk_region_get_extents (image->stale);
      job->n_rects = 1;
    }
  else
    {
      for (i = 0; i < (guint) n; i++)
        job->rects[i] = mtk_region_get_rectangle (image->stale, i);
      job->n_rects = n;
    }
  g_clear_pointer (&image->stale, mtk_region_unref);
  image->stale = mtk_region_create ();
  /* GL may still sample the image in the frames drawn so far */
  job->wait_fd = cogl_context_get_latest_sync_fd (cogl_context);

  g_clear_pointer (&pending->shm_copy_job, meta_wayland_shm_copy_job_unref);
  pending->shm_copy_job = job;
  g_set_object (&surface->committed_state.texture, image->texture);
  /* rows top down, as the stock shm upload has them */
  buffer->is_y_inverted = TRUE;

  if (job->n_rects == 0)
    {
      /* nothing to copy: done at once */
      job->done = TRUE;
      job->ok = TRUE;
      return TRUE;
    }
  /* one reference for the worker, given back through on_done */
  g_async_queue_push (copier.jobs, job_ref (job));
  return TRUE;
}

typedef struct
{
  GSource base;
  MetaWaylandShmCopyJob *job;
} JobSource;

static gboolean
job_source_dispatch (GSource     *source,
                     GSourceFunc  callback,
                     gpointer     user_data)
{
  return G_SOURCE_CONTINUE;
}

static void
job_source_finalize (GSource *source)
{
  JobSource *job_source = (JobSource *) source;

  job_source->job->dispatch = NULL;
  job_source->job->dispatch_data = NULL;
  meta_wayland_shm_copy_job_unref (job_source->job);
}

static GSourceFuncs job_source_funcs = {
  .dispatch = job_source_dispatch,
  .finalize = job_source_finalize,
};

GSource *
meta_wayland_shm_copy_create_source (MetaWaylandShmCopyJob           *job,
                                     MetaWaylandBuffer               *buffer,
                                     MetaWaylandDmaBufSourceDispatch  dispatch,
                                     gpointer                         user_data)
{
  JobSource *source;

  if (job->done)
    return NULL;
  /* on_done calls DISPATCH; the source only ties it to the transaction's
   * lifetime */
  source = (JobSource *) g_source_new (&job_source_funcs, sizeof (JobSource));
  source->job = job_ref (job);
  job->dispatch = dispatch;
  job->dispatch_data = user_data;
  return (GSource *) source;
}

gboolean
meta_wayland_shm_copy_job_failed (MetaWaylandShmCopyJob *job)
{
  return job->done && !job->ok;
}

gboolean
meta_wayland_shm_copy_owns_texture (MetaMultiTexture *texture)
{
  return image_quark && texture &&
         g_object_get_qdata (G_OBJECT (texture), image_quark) != NULL;
}

#else /* HAVE_VULKAN */

gboolean
meta_wayland_shm_copy_commit (MetaWaylandSurface      *surface,
                              MetaWaylandBuffer       *buffer,
                              MetaWaylandSurfaceState *pending)
{
  return FALSE;
}

GSource *
meta_wayland_shm_copy_create_source (MetaWaylandShmCopyJob           *job,
                                     MetaWaylandBuffer               *buffer,
                                     MetaWaylandDmaBufSourceDispatch  dispatch,
                                     gpointer                         user_data)
{
  return NULL;
}

void
meta_wayland_shm_copy_job_unref (MetaWaylandShmCopyJob *job)
{
}

gboolean
meta_wayland_shm_copy_job_failed (MetaWaylandShmCopyJob *job)
{
  return FALSE;
}

gboolean
meta_wayland_shm_copy_owns_texture (MetaMultiTexture *texture)
{
  return FALSE;
}

#endif /* HAVE_VULKAN */
