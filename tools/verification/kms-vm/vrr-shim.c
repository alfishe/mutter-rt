/*
 * vrr-shim: VRR for a KMS device without it (vkms), for tests. An LD_PRELOAD
 * library over libdrm that makes every connector "vrr_capable" and gives
 * every CRTC a "VRR_ENABLED" property, so that mutter offers variable
 * refresh rate modes and turns VRR on and off as on real hardware. The
 * property's writes (atomic or legacy) stay in the shim: the device keeps
 * its fixed refresh, what is tested is mutter's side (its frame clock in
 * variable mode, the KMS updates). Every change of a CRTC's VRR_ENABLED
 * that a commit made is printed to stderr:
 *   vrr-shim: crtc ID VRR_ENABLED V at NS     (CLOCK_MONOTONIC)
 *
 *   cc -shared -fPIC -O2 vrr-shim.c $(pkg-config --cflags --libs libdrm) \
 *     -ldl -o vrr-shim.so
 *   LD_PRELOAD=.../vrr-shim.so mutter ...
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* ids no device hands out (DRM object ids are small) */
#define PROP_VRR_ENABLED 0x7ffff001u
#define PROP_VRR_CAPABLE 0x7ffff002u
#define MAX_CRTCS 64
#define MAX_PENDING 64

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t id; uint64_t value; } crtcs[MAX_CRTCS];
static int n_crtcs;
/* VRR_ENABLED added to atomic requests, applied when the request commits */
static struct { drmModeAtomicReqPtr req; uint32_t crtc; uint64_t value; } pending[MAX_PENDING];
static int n_pending;

#define REAL(name) \
  static __typeof__ (name) *real_##name; \
  if (!real_##name) \
    real_##name = (__typeof__ (name) *) dlsym (RTLD_NEXT, #name)

static int64_t
now_ns (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (int64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* under the lock */
static uint64_t *
crtc_value (uint32_t id)
{
  int i;

  for (i = 0; i < n_crtcs; i++)
    if (crtcs[i].id == id)
      return &crtcs[i].value;
  if (n_crtcs == MAX_CRTCS)
    return NULL;
  crtcs[n_crtcs].id = id;
  crtcs[n_crtcs].value = 0;
  return &crtcs[n_crtcs++].value;
}

static void
set_crtc (uint32_t id, uint64_t value)
{
  uint64_t *v;

  pthread_mutex_lock (&lock);
  v = crtc_value (id);
  if (v && *v != value)
    {
      *v = value;
      fprintf (stderr, "vrr-shim: crtc %u VRR_ENABLED %llu at %lld\n", id,
               (unsigned long long) value, (long long) now_ns ());
    }
  pthread_mutex_unlock (&lock);
}

static uint64_t
get_crtc (uint32_t id)
{
  uint64_t *v, value = 0;

  pthread_mutex_lock (&lock);
  v = crtc_value (id);
  if (v)
    value = *v;
  pthread_mutex_unlock (&lock);
  return value;
}

/* appends a property to libdrm's arrays (allocated with drmMalloc, freed
 * with drmFree: malloc and free) */
static void
append_prop (uint32_t **props, uint64_t **values, uint32_t *count,
             uint32_t prop, uint64_t value)
{
  uint32_t *p = realloc (*props, (*count + 1) * sizeof **props);
  uint64_t *v;

  if (!p)
    return;
  *props = p;
  v = realloc (*values, (*count + 1) * sizeof **values);
  if (!v)
    return;
  *values = v;
  p[*count] = prop;
  v[*count] = value;
  (*count)++;
}

drmModeObjectPropertiesPtr
drmModeObjectGetProperties (int fd, uint32_t object_id, uint32_t object_type)
{
  drmModeObjectPropertiesPtr r;
  REAL (drmModeObjectGetProperties);

  r = real_drmModeObjectGetProperties (fd, object_id, object_type);
  if (!r)
    return r;
  if (object_type == DRM_MODE_OBJECT_CRTC)
    append_prop (&r->props, &r->prop_values, &r->count_props, PROP_VRR_ENABLED,
                 get_crtc (object_id));
  else if (object_type == DRM_MODE_OBJECT_CONNECTOR)
    append_prop (&r->props, &r->prop_values, &r->count_props, PROP_VRR_CAPABLE, 1);
  return r;
}

static drmModeConnectorPtr
with_capable (drmModeConnectorPtr c)
{
  uint32_t n;

  if (!c)
    return c;
  n = (uint32_t) c->count_props;
  append_prop (&c->props, &c->prop_values, &n, PROP_VRR_CAPABLE, 1);
  c->count_props = (int) n;
  return c;
}

drmModeConnectorPtr
drmModeGetConnector (int fd, uint32_t connector_id)
{
  REAL (drmModeGetConnector);
  return with_capable (real_drmModeGetConnector (fd, connector_id));
}

drmModeConnectorPtr
drmModeGetConnectorCurrent (int fd, uint32_t connector_id)
{
  REAL (drmModeGetConnectorCurrent);
  return with_capable (real_drmModeGetConnectorCurrent (fd, connector_id));
}

drmModePropertyPtr
drmModeGetProperty (int fd, uint32_t property_id)
{
  drmModePropertyPtr p;
  REAL (drmModeGetProperty);

  if (property_id != PROP_VRR_ENABLED && property_id != PROP_VRR_CAPABLE)
    return real_drmModeGetProperty (fd, property_id);

  /* both ranges 0..1, as the kernel's; vrr_capable immutable */
  p = calloc (1, sizeof *p);
  if (!p)
    return NULL;
  p->prop_id = property_id;
  p->flags = DRM_MODE_PROP_RANGE |
    (property_id == PROP_VRR_CAPABLE ? DRM_MODE_PROP_IMMUTABLE : 0);
  snprintf (p->name, sizeof p->name, "%s",
            property_id == PROP_VRR_ENABLED ? "VRR_ENABLED" : "vrr_capable");
  p->count_values = 2;
  p->values = calloc (2, sizeof *p->values);
  if (p->values)
    p->values[1] = 1;
  return p;
}

int
drmModeAtomicAddProperty (drmModeAtomicReqPtr req, uint32_t object_id,
                          uint32_t property_id, uint64_t value)
{
  int ret = 0;
  REAL (drmModeAtomicAddProperty);
  REAL (drmModeAtomicGetCursor);

  if (property_id != PROP_VRR_ENABLED)
    return real_drmModeAtomicAddProperty (req, object_id, property_id, value);

  pthread_mutex_lock (&lock);
  if (n_pending < MAX_PENDING)
    {
      pending[n_pending].req = req;
      pending[n_pending].crtc = object_id;
      pending[n_pending].value = value;
      n_pending++;
    }
  else
    ret = -1;
  pthread_mutex_unlock (&lock);
  /* the cursor (number of properties) as libdrm returns it */
  return ret < 0 ? ret : real_drmModeAtomicGetCursor (req);
}

/* the request's VRR_ENABLED: applied (COMMIT) or forgotten */
static void
settle (drmModeAtomicReqPtr req, int commit)
{
  int i, j;
  struct { uint32_t crtc; uint64_t value; } done[MAX_PENDING];
  int n_done = 0;

  pthread_mutex_lock (&lock);
  for (i = 0, j = 0; i < n_pending; i++)
    {
      if (pending[i].req == req)
        {
          done[n_done].crtc = pending[i].crtc;
          done[n_done].value = pending[i].value;
          n_done++;
        }
      else
        pending[j++] = pending[i];
    }
  n_pending = j;
  pthread_mutex_unlock (&lock);
  if (commit)
    for (i = 0; i < n_done; i++)
      set_crtc (done[i].crtc, done[i].value);
}

int
drmModeAtomicCommit (int fd, drmModeAtomicReqPtr req, uint32_t flags,
                     void *user_data)
{
  int ret;
  REAL (drmModeAtomicCommit);

  ret = real_drmModeAtomicCommit (fd, req, flags, user_data);
  if (!(flags & DRM_MODE_ATOMIC_TEST_ONLY))
    settle (req, ret == 0);
  return ret;
}

void
drmModeAtomicFree (drmModeAtomicReqPtr req)
{
  REAL (drmModeAtomicFree);

  settle (req, 0);
  real_drmModeAtomicFree (req);
}

int
drmModeObjectSetProperty (int fd, uint32_t object_id, uint32_t object_type,
                          uint32_t property_id, uint64_t value)
{
  REAL (drmModeObjectSetProperty);

  if (property_id != PROP_VRR_ENABLED)
    return real_drmModeObjectSetProperty (fd, object_id, object_type,
                                          property_id, value);
  set_crtc (object_id, value);
  return 0;
}
