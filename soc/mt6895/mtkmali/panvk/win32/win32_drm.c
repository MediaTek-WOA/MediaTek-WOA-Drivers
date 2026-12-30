/*
 * Windows DRM/Panthor shim for Mesa PanVK (Mali-G610 on Windows ARM64).
 *
 * Translates the Panthor/libdrm userspace API consumed by Mesa's pan_kmod and
 * Vulkan runtime into MTKMALI DeviceIoControl calls on \\.\MtkMali0.
 * DRM syncobjs are emulated in-process; group completion fences are resolved
 * by polling the kernel's MTKMALI_IOCTL_SYNCOBJ_WAIT against the CSG sync page.
 *
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

#include "xf86drm.h"
#include "drm-uapi/drm.h"
#include "drm-uapi/panthor_drm.h"
#include "util/os_mman.h"
#include "poll.h"
#include "mtkmali_uapi.h"

#ifndef ETIME
#define ETIME 62
#endif
#ifndef ENOSYS
#define ENOSYS 38
#endif

#define MTK_DRM_FAKE_FD             0x4D4B0001
#define MTK_BO_MMAP_BASE_HI         0x20000000u
#define MTK_BO_MMAP_BASE            0x2000000000000000ULL
#define MTK_FLUSH_MMIO_32BIT        (1ULL << 43)
#define MTK_FLUSH_MMIO_64BIT        (1ULL << 56)

#define MTK_MAX_SYNCOBJ             1024u
#define MTK_MAX_POINTS              32u
#define MTK_MAX_FENCES              8u
#define MTK_MAX_GROUPS              8u
#define MTK_MAX_QUEUES              4u
#define MTK_MAX_SYNC_FDS            256u

typedef struct {
   uint32_t group;
   uint32_t queue;
   uint64_t seq;
   uint8_t valid;
} MTK_FENCE;

typedef struct {
   uint8_t in_use;
   uint8_t done;
   uint64_t point;
   uint8_t fence_count;
   MTK_FENCE fences[MTK_MAX_FENCES];
} MTK_SYNCPOINT;

typedef struct {
   uint8_t in_use;
   uint8_t binary_signaled;
   uint8_t binary_fence_count;
   MTK_FENCE binary_fences[MTK_MAX_FENCES];
   uint64_t max_point;
   uint64_t signaled_point;
   MTK_SYNCPOINT points[MTK_MAX_POINTS];
} MTK_SYNCOBJ;

static SRWLOCK g_lock = SRWLOCK_INIT;
static HANDLE g_dev = INVALID_HANDLE_VALUE;
static LONG g_dev_ref;
static MTK_SYNCOBJ g_syncobjs[MTK_MAX_SYNCOBJ];
static uint32_t g_sync_fds[MTK_MAX_SYNC_FDS];
static uint64_t g_group_last_seq[MTK_MAX_GROUPS + 1u][MTK_MAX_QUEUES];

/* Kernel UAPI is intentionally duplicated with a couple of forward declarations
 * only where the public header is not needed by Mesa itself. */
static int
mtk_win32_to_errno(DWORD e)
{
   switch (e) {
   case 0:
      return 0;
   case 0xC000000D: /* STATUS_INVALID_PARAMETER */
   case ERROR_INVALID_PARAMETER:
   case ERROR_BAD_ARGUMENTS:
      return EINVAL;
   case 0xC000009A: /* STATUS_INSUFFICIENT_RESOURCES */
   case 0xC0000017: /* STATUS_NO_MEMORY */
   case ERROR_NOT_ENOUGH_MEMORY:
   case ERROR_OUTOFMEMORY:
      return ENOMEM;
   case 0xC000009C: /* STATUS_DEVICE_DATA_ERROR */
   case 0xC000000E: /* STATUS_NO_SUCH_DEVICE */
   case ERROR_CRC:
      return EIO;
   case 0xC00000B5: /* STATUS_IO_TIMEOUT */
   case ERROR_TIMEOUT:
      return ETIMEDOUT;
   case 0xC00000BB: /* STATUS_NOT_SUPPORTED */
      return ENOSYS;
   case 0xC0000022: /* STATUS_ACCESS_DENIED */
   case ERROR_ACCESS_DENIED:
      return EACCES;
   case 0xC0000184: /* STATUS_INVALID_DEVICE_STATE */
      return EBUSY;
   default:
      return EIO;
   }
}

static int
mtk_ioctl_raw(ULONG code, void *buf, ULONG len)
{
   DWORD ret = 0;
   if (g_dev == INVALID_HANDLE_VALUE) {
      errno = EBADF;
      return -1;
   }
   if (!DeviceIoControl(g_dev, code, buf, len, buf, len, &ret, NULL)) {
      DWORD e = GetLastError();
      errno = mtk_win32_to_errno(e);
      return -1;
   }
   return 0;
}

int
mtk_drm_fd_valid(int fd)
{
   return fd == MTK_DRM_FAKE_FD && g_dev != INVALID_HANDLE_VALUE;
}

int
mtk_drm_open_device(void)
{
   if (InterlockedIncrement(&g_dev_ref) == 1) {
      g_dev = CreateFileW(L"\\\\.\\MtkMali0",
                          GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE,
                          NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
      if (g_dev == INVALID_HANDLE_VALUE) {
         DWORD e = GetLastError();
         InterlockedDecrement(&g_dev_ref);
         errno = mtk_win32_to_errno(e);
         return -1;
      }
   }
   return MTK_DRM_FAKE_FD;
}

int
mtk_drm_dup_fd(int fd)
{
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   InterlockedIncrement(&g_dev_ref);
   return MTK_DRM_FAKE_FD;
}

void
mtk_drm_close_fd(int fd)
{
   if (fd != MTK_DRM_FAKE_FD)
      return;
   if (InterlockedDecrement(&g_dev_ref) == 0) {
      if (g_dev != INVALID_HANDLE_VALUE) {
         CloseHandle(g_dev);
         g_dev = INVALID_HANDLE_VALUE;
      }
   }
}

static uint64_t
mtk_now_ns(void)
{
   LARGE_INTEGER c, f;
   uint64_t sec, rem;
   QueryPerformanceCounter(&c);
   QueryPerformanceFrequency(&f);
   if (f.QuadPart <= 0)
      return 0;
   sec = (uint64_t)c.QuadPart / (uint64_t)f.QuadPart;
   rem = (uint64_t)c.QuadPart % (uint64_t)f.QuadPart;
   return sec * 1000000000ULL + (rem * 1000000000ULL) / (uint64_t)f.QuadPart;
}

/* ---- kernel UAPI helpers ---- */

static int
mtk_uapi_bo_mmap(uint32_t handle, uint64_t *out_va, uint64_t *out_size)
{
   MTKMALI_BO_MMAP_OFFSET m;
   memset(&m, 0, sizeof(m));
   m.handle = handle;
   if (mtk_ioctl_raw(MTKMALI_IOCTL_BO_MMAP_OFFSET, &m, sizeof(m)) != 0)
      return -1;
   if (out_va)
      *out_va = m.user_va;
   if (out_size)
      *out_size = m.size;
   return 0;
}

void *
mtk_drm_os_mmap(void *addr, size_t length, int prot, int flags, int fd,
                uint64_t offset)
{
   static uint32_t flush_page[1024];
   (void)addr;
   (void)length;
   (void)prot;
   (void)flags;
   (void)fd;

   if (offset == MTK_FLUSH_MMIO_32BIT || offset == MTK_FLUSH_MMIO_64BIT) {
      /* LATEST_FLUSH_ID is zero: wrapper submits always flush+invalidate. */
      return flush_page;
   }
   if ((uint32_t)(offset >> 32) == MTK_BO_MMAP_BASE_HI) {
      uint32_t handle = (uint32_t)offset;
      uint64_t va = 0;
      if (mtk_uapi_bo_mmap(handle, &va, NULL) != 0)
         return MAP_FAILED;
      return (void *)(uintptr_t)va;
   }
   errno = EINVAL;
   return MAP_FAILED;
}

int
mtk_drm_os_munmap(void *addr, size_t length)
{
   (void)addr;
   (void)length;
   /* BO mappings are owned and unmapped by the kernel on BO destroy. */
   return 0;
}

/* ---- libdrm version/cap/device ---- */

drmVersionPtr
drmGetVersion(int fd)
{
   drmVersionPtr v;
   const char *name = "panthor";
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return NULL;
   }
   v = calloc(1, sizeof(*v));
   if (!v)
      return NULL;
   v->name = malloc(strlen(name) + 1u);
   if (!v->name) {
      free(v);
      return NULL;
   }
   strcpy(v->name, name);
   v->name_len = (int)strlen(name);
   v->version_major = 1;
   v->version_minor = 2;
   v->version_patchlevel = 0;
   return v;
}

void
drmFreeVersion(drmVersionPtr version)
{
   if (!version)
      return;
   free(version->name);
   free(version->date);
   free(version->desc);
   free(version);
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   if (!mtk_drm_fd_valid(fd) || !value) {
      errno = EINVAL;
      return -1;
   }
   switch (capability) {
   case DRM_CAP_PRIME:
      *value = 0;
      return 0;
   case DRM_CAP_SYNCOBJ:
   case DRM_CAP_SYNCOBJ_TIMELINE:
      *value = 1;
      return 0;
   default:
      *value = 0;
      return 0;
   }
}

static char *
mtk_strdup(const char *s)
{
   size_t n = strlen(s) + 1u;
   char *p = malloc(n);
   if (p)
      memcpy(p, s, n);
   return p;
}

static drmDevicePtr
mtk_alloc_device(void)
{
   drmDevicePtr d = calloc(1, sizeof(*d));
   if (!d)
      return NULL;
   d->nodes = calloc(DRM_NODE_MAX, sizeof(char *));
   if (!d->nodes) {
      free(d);
      return NULL;
   }
   d->nodes[DRM_NODE_RENDER] = mtk_strdup("\\\\.\\MtkMali0");
   if (!d->nodes[DRM_NODE_RENDER]) {
      free(d->nodes);
      free(d);
      return NULL;
   }
   d->available_nodes = 1 << DRM_NODE_RENDER;
   d->bustype = DRM_BUS_PLATFORM;
   return d;
}

int
drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
   (void)flags;
   /* Enumeration happens before the instance opens \\.\MtkMali0, so do not
    * require the device handle to be open yet. */
   if (!devices || max_devices <= 0)
      return 1;
   devices[0] = mtk_alloc_device();
   return devices[0] ? 1 : 0;
}

int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
   (void)flags;
   if (!mtk_drm_fd_valid(fd) || !device)
      return -1;
   *device = mtk_alloc_device();
   return *device ? 0 : -1;
}

void
drmFreeDevice(drmDevicePtr *device)
{
   if (!device || !*device)
      return;
   if ((*device)->nodes) {
      for (unsigned i = 0; i < DRM_NODE_MAX; i++)
         free((*device)->nodes[i]);
      free((*device)->nodes);
   }
   free(*device);
   *device = NULL;
}

void
drmFreeDevices(drmDevicePtr devices[], int count)
{
   if (!devices)
      return;
   for (int i = 0; i < count; i++)
      drmFreeDevice(&devices[i]);
}

int
drmDevicesEqual(drmDevicePtr a, drmDevicePtr b)
{
   if (a == b)
      return 1;
   if (!a || !b)
      return 0;
   return a->bustype == b->bustype && a->available_nodes == b->available_nodes;
}

int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
   (void)fd; (void)handle; (void)flags; (void)prime_fd;
   errno = ENOSYS;
   return -1;
}

int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
   (void)fd; (void)prime_fd; (void)handle;
   errno = ENOSYS;
   return -1;
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
   MTKMALI_BO_DESTROY d;
   (void)fd;
   memset(&d, 0, sizeof(d));
   d.handle = handle;
   return mtk_ioctl_raw(MTKMALI_IOCTL_BO_DESTROY, &d, sizeof(d));
}

/* ---- syncobj emulation ---- */

static MTK_SYNCOBJ *
mtk_syncobj_locked(uint32_t handle)
{
   if (handle == 0 || handle > MTK_MAX_SYNCOBJ)
      return NULL;
   if (!g_syncobjs[handle - 1u].in_use)
      return NULL;
   return &g_syncobjs[handle - 1u];
}

static int
mtk_fence_equal(MTK_FENCE a, MTK_FENCE b)
{
   return a.valid && b.valid && a.group == b.group && a.queue == b.queue &&
          a.seq == b.seq;
}

static void
mtk_add_fence(MTK_FENCE *arr, uint8_t *count, MTK_FENCE f)
{
   if (!f.valid)
      return;
   for (unsigned i = 0; i < *count; i++) {
      if (mtk_fence_equal(arr[i], f))
         return;
   }
   if (*count < MTK_MAX_FENCES)
      arr[(*count)++] = f;
}

static void
mtk_syncobj_update_signaled_locked(MTK_SYNCOBJ *s)
{
   uint64_t best = s->signaled_point;
   for (unsigned i = 0; i < MTK_MAX_POINTS; i++) {
      MTK_SYNCPOINT *p = &s->points[i];
      if (!p->in_use || !p->done || p->point <= best)
         continue;
      int all_lower_done = 1;
      for (unsigned j = 0; j < MTK_MAX_POINTS; j++) {
         MTK_SYNCPOINT *q = &s->points[j];
         if (q->in_use && !q->done && q->point <= p->point) {
            all_lower_done = 0;
            break;
         }
      }
      if (all_lower_done)
         best = p->point;
   }
   s->signaled_point = best;
}

static MTK_SYNCPOINT *
mtk_syncobj_point_for_write_locked(MTK_SYNCOBJ *s, uint64_t point)
{
   MTK_SYNCPOINT *free_slot = NULL;
   MTK_SYNCPOINT *victim = NULL;
   uint64_t victim_point = UINT64_MAX;
   for (unsigned i = 0; i < MTK_MAX_POINTS; i++) {
      MTK_SYNCPOINT *p = &s->points[i];
      if (p->in_use && p->point == point)
         return p;
      if (!p->in_use && !free_slot)
         free_slot = p;
      if (p->in_use && p->done && p->point < victim_point) {
         victim = p;
         victim_point = p->point;
      }
   }
   if (!free_slot)
      free_slot = victim;
   if (!free_slot)
      return NULL;
   memset(free_slot, 0, sizeof(*free_slot));
   free_slot->in_use = 1;
   free_slot->point = point;
   if (point > s->max_point)
      s->max_point = point;
   return free_slot;
}

static void
mtk_syncobj_record_point_locked(uint32_t handle, uint64_t point, MTK_FENCE f)
{
   MTK_SYNCOBJ *s = mtk_syncobj_locked(handle);
   if (!s)
      return;
   if (point == 0) {
      if (f.valid) {
         s->binary_signaled = 0;
         s->binary_fence_count = 0;
         mtk_add_fence(s->binary_fences, &s->binary_fence_count, f);
      } else {
         s->binary_signaled = 1;
         s->binary_fence_count = 0;
      }
      return;
   }
   MTK_SYNCPOINT *p = mtk_syncobj_point_for_write_locked(s, point);
   if (!p)
      return;
   p->fence_count = 0;
   if (f.valid) {
      p->done = 0;
      mtk_add_fence(p->fences, &p->fence_count, f);
   } else {
      p->done = 1;
   }
   mtk_syncobj_update_signaled_locked(s);
}

static void
mtk_syncobj_mark_fence_locked(MTK_SYNCOBJ *s, MTK_FENCE fence, uint64_t done_seq)
{
   for (unsigned i = 0; i < MTK_MAX_POINTS; i++) {
      MTK_SYNCPOINT *p = &s->points[i];
      if (!p->in_use || p->done)
         continue;
      uint8_t had = p->fence_count;
      for (unsigned j = 0; j < p->fence_count; ) {
         MTK_FENCE *f = &p->fences[j];
         if (f->group == fence.group && f->queue == fence.queue &&
             f->seq <= done_seq) {
            p->fences[j] = p->fences[--p->fence_count];
         } else {
            j++;
         }
      }
      if (had != 0 && p->fence_count == 0)
         p->done = 1;
   }
   if (s->binary_fence_count != 0) {
      uint8_t had = s->binary_fence_count;
      for (unsigned j = 0; j < s->binary_fence_count; ) {
         MTK_FENCE *f = &s->binary_fences[j];
         if (f->group == fence.group && f->queue == fence.queue &&
             f->seq <= done_seq) {
            s->binary_fences[j] = s->binary_fences[--s->binary_fence_count];
         } else {
            j++;
         }
      }
      if (had != 0 && s->binary_fence_count == 0)
         s->binary_signaled = 1;
   }
   mtk_syncobj_update_signaled_locked(s);
}

typedef struct {
   MTK_FENCE fences[MTK_MAX_FENCES * MTK_MAX_POINTS];
   unsigned count;
} MTK_FENCE_LIST;

static void
mtk_fence_list_add(MTK_FENCE_LIST *l, MTK_FENCE f)
{
   if (!f.valid)
      return;
   for (unsigned i = 0; i < l->count; i++) {
      if (mtk_fence_equal(l->fences[i], f))
         return;
   }
   if (l->count < sizeof(l->fences) / sizeof(l->fences[0]))
      l->fences[l->count++] = f;
}

static int
mtk_syncobj_ready_locked(MTK_SYNCOBJ *s, uint64_t point, unsigned flags,
                         int *ready, MTK_FENCE_LIST *out_fences)
{
   int wait_available = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
   *ready = 0;

   if (point == 0) {
      if (s->binary_signaled) {
         *ready = 1;
         return 0;
      }
      if (s->binary_fence_count != 0) {
         if (wait_available) {
            *ready = 1;
            return 0;
         }
         for (unsigned i = 0; i < s->binary_fence_count; i++)
            mtk_fence_list_add(out_fences, s->binary_fences[i]);
         return 0;
      }
      if (wait_available && s->max_point > 0) {
         *ready = 1;
         return 0;
      }
      return 0;
   }

   if (wait_available) {
      *ready = (point <= s->max_point || point <= s->signaled_point);
      return 0;
   }

   if (point <= s->signaled_point) {
      *ready = 1;
      return 0;
   }

   int have_exact = 0;
   int all_done = 1;
   for (unsigned i = 0; i < MTK_MAX_POINTS; i++) {
      MTK_SYNCPOINT *p = &s->points[i];
      if (!p->in_use || p->point > point)
         continue;
      if (p->point == point)
         have_exact = 1;
      if (!p->done) {
         all_done = 0;
         for (unsigned j = 0; j < p->fence_count; j++)
            mtk_fence_list_add(out_fences, p->fences[j]);
      }
   }
   if (have_exact && all_done)
      *ready = 1;
   return 0;
}

int
poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
   int ready = 0;
   if (timeout > 0)
      Sleep((DWORD)timeout);
   if (!fds)
      return 0;
   for (nfds_t i = 0; i < nfds; i++) {
      fds[i].revents = 0;
      if (fds[i].fd >= 0) {
         fds[i].revents = fds[i].events & (POLLIN | POLLERR | POLLNVAL);
         ready++;
      }
   }
   return ready;
}

static int
mtk_fence_poll(MTK_FENCE f, int *done, int *fault)
{
   MTKMALI_SYNCOBJ_WAIT w;
   memset(&w, 0, sizeof(w));
   w.group_handle = f.group;
   w.queue_index = f.queue;
   w.sequence = f.seq;
   w.timeout_ms = 0;
   *done = 0;
   *fault = 0;
   if (g_dev == INVALID_HANDLE_VALUE) {
      errno = EBADF;
      return -1;
   }
   DWORD ret = 0;
   if (DeviceIoControl(g_dev, MTKMALI_IOCTL_SYNCOBJ_WAIT,
                       &w, sizeof(w), &w, sizeof(w), &ret, NULL)) {
      if (!w.timed_out)
         *done = 1;
      return 0;
   }
   DWORD e = GetLastError();
   if (e == 0xC00000B5 || e == ERROR_TIMEOUT) {
      if (w.completed_sequence >= f.seq)
         *done = 1;
      return 0;
   }
   if (e == 0xC000009C) { /* STATUS_DEVICE_DATA_ERROR: CS fault */
      *fault = 1;
      errno = EIO;
      return -1;
   }
   errno = mtk_win32_to_errno(e);
   return -1;
}

static int
mtk_syncobj_wait_impl(uint32_t *handles, uint64_t *points, unsigned num_handles,
                      int64_t timeout_nsec, unsigned flags,
                      uint32_t *first_signaled)
{
   int wait_all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
   uint64_t now = mtk_now_ns();
   uint64_t deadline = 0;
   int infinite = 0;

   if (!handles || num_handles == 0)
      return 0;
   if (num_handles > MTK_MAX_SYNCOBJ) {
      errno = EINVAL;
      return -1;
   }
   if (timeout_nsec == 0) {
      deadline = now;
   } else if (timeout_nsec < 0 ||
              (uint64_t)timeout_nsec >= (uint64_t)INT64_MAX / 2u) {
      infinite = 1;
   } else {
      /* DRM syncobj wait timeout is an absolute CLOCK_MONOTONIC deadline
       * (Mesa's Windows os_time_get_nano is QueryPerformanceCounter-based). */
      deadline = (uint64_t)timeout_nsec;
   }

   for (;;) {
      int all_ready = 1;
      int any_ready = 0;
      uint32_t first = 0;
      MTK_FENCE_LIST fences;
      memset(&fences, 0, sizeof(fences));

      AcquireSRWLockExclusive(&g_lock);
      for (unsigned i = 0; i < num_handles; i++) {
         MTK_SYNCOBJ *s = mtk_syncobj_locked(handles[i]);
         if (!s) {
            ReleaseSRWLockExclusive(&g_lock);
            errno = EINVAL;
            return -1;
         }
         uint64_t point = points ? points[i] : 0;
         int ready = 0;
         mtk_syncobj_ready_locked(s, point, flags, &ready, &fences);
         if (ready) {
            if (!any_ready)
               first = i;
            any_ready = 1;
         } else {
            all_ready = 0;
         }
      }
      ReleaseSRWLockExclusive(&g_lock);

      if ((wait_all && all_ready) || (!wait_all && any_ready)) {
         if (first_signaled)
            *first_signaled = first;
         return 0;
      }

      if (fences.count != 0) {
         int progressed = 0;
         for (unsigned i = 0; i < fences.count; i++) {
            int done = 0, fault = 0;
            if (mtk_fence_poll(fences.fences[i], &done, &fault) != 0)
               return -1;
            if (done) {
               AcquireSRWLockExclusive(&g_lock);
               for (unsigned j = 0; j < num_handles; j++) {
                  MTK_SYNCOBJ *s = mtk_syncobj_locked(handles[j]);
                  if (s)
                     mtk_syncobj_mark_fence_locked(s, fences.fences[i],
                                                   fences.fences[i].seq);
               }
               ReleaseSRWLockExclusive(&g_lock);
               progressed = 1;
            }
         }
         if (progressed)
            continue;
      }

      if (!infinite) {
         uint64_t n2 = mtk_now_ns();
         if (n2 >= deadline) {
            errno = ETIME;
            return -1;
         }
      }
      /* 1 ms keeps CPU usage low without adding visible vkcube latency. */
      Sleep(1);
   }
}

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   if (!mtk_drm_fd_valid(fd) || !handle ||
       (flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) != 0) {
      errno = EINVAL;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   uint32_t h = 0;
   for (unsigned i = 0; i < MTK_MAX_SYNCOBJ; i++) {
      if (!g_syncobjs[i].in_use) {
         memset(&g_syncobjs[i], 0, sizeof(g_syncobjs[i]));
         g_syncobjs[i].in_use = 1;
         g_syncobjs[i].binary_signaled =
            (flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 1 : 0;
         h = i + 1u;
         break;
      }
   }
   ReleaseSRWLockExclusive(&g_lock);
   if (!h) {
      errno = ENOMEM;
      return -1;
   }
   *handle = h;
   return 0;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   MTK_SYNCOBJ *s = mtk_syncobj_locked(handle);
   if (s)
      memset(s, 0, sizeof(*s));
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

int
drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
   if (!mtk_drm_fd_valid(fd) || !obj_fd) {
      errno = EINVAL;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   int found = -1;
   for (unsigned i = 0; i < MTK_MAX_SYNC_FDS; i++) {
      if (g_sync_fds[i] == 0) {
         g_sync_fds[i] = handle;
         found = (int)i;
         break;
      }
   }
   ReleaseSRWLockExclusive(&g_lock);
   if (found < 0) {
      errno = EMFILE;
      return -1;
   }
   *obj_fd = (int)(0x50000000u + (uint32_t)found + 1u);
   return 0;
}

int
drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
   if (!mtk_drm_fd_valid(fd) || !handle || obj_fd < 0 ||
       (uint32_t)obj_fd <= 0x50000000u) {
      errno = EINVAL;
      return -1;
   }
   uint32_t idx = (uint32_t)obj_fd - 0x50000001u;
   if (idx >= MTK_MAX_SYNC_FDS) {
      errno = EBADF;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   uint32_t src_handle = g_sync_fds[idx];
   MTK_SYNCOBJ *src = mtk_syncobj_locked(src_handle);
   if (!src) {
      ReleaseSRWLockExclusive(&g_lock);
      errno = EBADF;
      return -1;
   }
   uint32_t nh = 0;
   for (unsigned i = 0; i < MTK_MAX_SYNCOBJ; i++) {
      if (!g_syncobjs[i].in_use) {
         g_syncobjs[i] = *src;
         g_syncobjs[i].in_use = 1;
         nh = i + 1u;
         break;
      }
   }
   ReleaseSRWLockExclusive(&g_lock);
   if (!nh) {
      errno = ENOMEM;
      return -1;
   }
   *handle = nh;
   return 0;
}

int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   MTK_SYNCOBJ *dst = mtk_syncobj_locked(handle);
   if (!dst) {
      ReleaseSRWLockExclusive(&g_lock);
      errno = EINVAL;
      return -1;
   }
   if (sync_file_fd < 0) {
      memset(dst->points, 0, sizeof(dst->points));
      dst->binary_fences[0].valid = 0;
      dst->binary_fence_count = 0;
      dst->binary_signaled = 1;
      ReleaseSRWLockExclusive(&g_lock);
      return 0;
   }
   uint32_t idx = (uint32_t)sync_file_fd - 0x50000001u;
   if ((uint32_t)sync_file_fd <= 0x50000000u || idx >= MTK_MAX_SYNC_FDS ||
       g_sync_fds[idx] == 0) {
      ReleaseSRWLockExclusive(&g_lock);
      errno = EBADF;
      return -1;
   }
   MTK_SYNCOBJ *src = mtk_syncobj_locked(g_sync_fds[idx]);
   if (!src) {
      ReleaseSRWLockExclusive(&g_lock);
      errno = EBADF;
      return -1;
   }
   *dst = *src;
   dst->in_use = 1;
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
   if (!mtk_drm_fd_valid(fd) || !sync_file_fd) {
      errno = EINVAL;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   if (!mtk_syncobj_locked(handle)) {
      ReleaseSRWLockExclusive(&g_lock);
      errno = EINVAL;
      return -1;
   }
   int found = -1;
   for (unsigned i = 0; i < MTK_MAX_SYNC_FDS; i++) {
      if (g_sync_fds[i] == 0) {
         g_sync_fds[i] = handle;
         found = (int)i;
         break;
      }
   }
   ReleaseSRWLockExclusive(&g_lock);
   if (found < 0) {
      errno = EMFILE;
      return -1;
   }
   *sync_file_fd = (int)(0x50000000u + (uint32_t)found + 1u);
   return 0;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles,
               int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   return mtk_syncobj_wait_impl(handles, NULL, num_handles, timeout_nsec, flags,
                                 first_signaled);
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points,
                       unsigned num_handles, int64_t timeout_nsec,
                       unsigned flags, uint32_t *first_signaled)
{
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   return mtk_syncobj_wait_impl(handles, points, num_handles, timeout_nsec,
                                 flags, first_signaled);
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   for (uint32_t i = 0; i < handle_count; i++) {
      MTK_SYNCOBJ *s = mtk_syncobj_locked(handles[i]);
      if (!s)
         continue;
      memset(s->points, 0, sizeof(s->points));
      s->binary_signaled = 0;
      s->binary_fence_count = 0;
      s->binary_fences[0].valid = 0;
      s->max_point = 0;
      s->signaled_point = 0;
   }
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   for (uint32_t i = 0; i < handle_count; i++) {
      MTK_SYNCOBJ *s = mtk_syncobj_locked(handles[i]);
      if (!s)
         continue;
      s->binary_signaled = 1;
      s->binary_fence_count = 0;
      s->binary_fences[0].valid = 0;
   }
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points,
                         uint32_t handle_count)
{
   if (!mtk_drm_fd_valid(fd) || !points) {
      errno = EINVAL;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   for (uint32_t i = 0; i < handle_count; i++) {
      MTK_SYNCOBJ *s = mtk_syncobj_locked(handles[i]);
      if (!s)
         continue;
      uint64_t point = points[i];
      if (point == 0) {
         s->binary_signaled = 1;
         s->binary_fence_count = 0;
         s->binary_fences[0].valid = 0;
         continue;
      }
      MTK_SYNCPOINT *p = mtk_syncobj_point_for_write_locked(s, point);
      if (!p)
         continue;
      p->done = 1;
      p->fence_count = 0;
      mtk_syncobj_update_signaled_locked(s);
   }
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

int
drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points,
                 uint32_t handle_count, uint32_t flags)
{
   if (!mtk_drm_fd_valid(fd) || !handles || !points) {
      errno = EINVAL;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   for (uint32_t i = 0; i < handle_count; i++) {
      MTK_SYNCOBJ *s = mtk_syncobj_locked(handles[i]);
      if (!s) {
         points[i] = 0;
         continue;
      }
      if (flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED)
         points[i] = s->max_point;
      else if (s->max_point == 0 && s->binary_signaled)
         points[i] = 0;
      else
         points[i] = s->signaled_point;
   }
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points,
                uint32_t handle_count)
{
   return drmSyncobjQuery2(fd, handles, points, handle_count, 0);
}

int
drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point,
                   uint32_t src_handle, uint64_t src_point, uint32_t flags)
{
   (void)flags;
   if (!mtk_drm_fd_valid(fd)) {
      errno = EBADF;
      return -1;
   }
   AcquireSRWLockExclusive(&g_lock);
   MTK_SYNCOBJ *dst = mtk_syncobj_locked(dst_handle);
   MTK_SYNCOBJ *src = mtk_syncobj_locked(src_handle);
   if (!dst || !src) {
      ReleaseSRWLockExclusive(&g_lock);
      errno = EINVAL;
      return -1;
   }

   MTK_FENCE_LIST fences;
   memset(&fences, 0, sizeof(fences));
   int immediate = 0;

   if (src_point == 0) {
      if (src->binary_fence_count != 0) {
         for (unsigned i = 0; i < src->binary_fence_count; i++)
            mtk_fence_list_add(&fences, src->binary_fences[i]);
      } else if (src->max_point > 0) {
         for (unsigned i = 0; i < MTK_MAX_POINTS; i++) {
            MTK_SYNCPOINT *p = &src->points[i];
            if (!p->in_use || p->point > src->max_point || p->done)
               continue;
            for (unsigned j = 0; j < p->fence_count; j++)
               mtk_fence_list_add(&fences, p->fences[j]);
         }
         if (fences.count == 0)
            immediate = 1;
      } else {
         immediate = src->binary_signaled ? 1 : 1;
      }
   } else {
      if (src_point <= src->signaled_point)
         immediate = 1;
      for (unsigned i = 0; i < MTK_MAX_POINTS; i++) {
         MTK_SYNCPOINT *p = &src->points[i];
         if (!p->in_use || p->point > src_point || p->done)
            continue;
         for (unsigned j = 0; j < p->fence_count; j++)
            mtk_fence_list_add(&fences, p->fences[j]);
      }
      if (fences.count == 0)
         immediate = 1;
   }

   if (dst_point == 0) {
      dst->binary_signaled = 0;
      dst->binary_fence_count = 0;
      if (immediate) {
         dst->binary_signaled = 1;
      } else {
         for (unsigned i = 0; i < fences.count; i++)
            mtk_add_fence(dst->binary_fences, &dst->binary_fence_count,
                          fences.fences[i]);
      }
   } else {
      MTK_SYNCPOINT *p = mtk_syncobj_point_for_write_locked(dst, dst_point);
      if (p) {
         p->fence_count = 0;
         if (immediate) {
            p->done = 1;
         } else {
            p->done = 0;
            for (unsigned i = 0; i < fences.count; i++)
               mtk_add_fence(p->fences, &p->fence_count, fences.fences[i]);
         }
         mtk_syncobj_update_signaled_locked(dst);
      }
   }
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

/* ---- Panthor IOCTL translation ---- */

static int
mtk_wait_syncop(const struct drm_panthor_sync_op *sop)
{
   uint32_t htype = sop->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
   if (htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ) {
      uint64_t point = sop->timeline_value;
      return drmSyncobjTimelineWait(MTK_DRM_FAKE_FD, (uint32_t *)&sop->handle,
                                    &point, 1, INT64_MAX,
                                    DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
   }
   uint32_t h = sop->handle;
   return drmSyncobjWait(MTK_DRM_FAKE_FD, &h, 1, INT64_MAX,
                         DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL);
}

static int
mtk_signal_syncop(const struct drm_panthor_sync_op *sop, MTK_FENCE fence)
{
   uint32_t htype = sop->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
   uint64_t point =
      htype == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ
         ? sop->timeline_value
         : 0;
   AcquireSRWLockExclusive(&g_lock);
   mtk_syncobj_record_point_locked(sop->handle, point, fence);
   ReleaseSRWLockExclusive(&g_lock);
   return 0;
}

static int
mtk_copy_obj(const struct drm_panthor_obj_array *arr, uint32_t idx,
             void *dst, size_t dst_size)
{
   if (!arr->array)
      return -1;
   if (idx >= arr->count || arr->stride < dst_size)
      return -1;
   memset(dst, 0, dst_size);
   memcpy(dst, (const void *)(uintptr_t)(arr->array + (uint64_t)idx * arr->stride),
          dst_size);
   return 0;
}

static int
mtk_ioctl_dev_query(struct drm_panthor_dev_query *q)
{
   MTKMALI_DEV_QUERY m;
   uint32_t in_size = q->size;
   if (q->type > 4u) {
      errno = EINVAL;
      return -1;
   }
   memset(&m, 0, sizeof(m));
   m.type = q->type;
   m.size = in_size;
   if (mtk_ioctl_raw(MTKMALI_IOCTL_DEV_QUERY, &m, sizeof(m)) != 0)
      return -1;
   uint32_t out_size = m.size;
   if (out_size > sizeof(m.data.raw))
      out_size = sizeof(m.data.raw);
   if (q->pointer && in_size != 0) {
      uint32_t cp = out_size < in_size ? out_size : in_size;
      memcpy((void *)(uintptr_t)q->pointer, &m.data, cp);
   }
   q->size = out_size;
   return 0;
}

static int
mtk_ioctl_vm_create(struct drm_panthor_vm_create *req)
{
   MTKMALI_VM_CREATE m;
   memset(&m, 0, sizeof(m));
   m.flags = req->flags;
   m.user_va_range = req->user_va_range;
   if (mtk_ioctl_raw(MTKMALI_IOCTL_VM_CREATE, &m, sizeof(m)) != 0)
      return -1;
   req->id = m.id;
   req->user_va_range = m.user_va_range;
   return 0;
}

static int
mtk_ioctl_vm_destroy(struct drm_panthor_vm_destroy *req)
{
   MTKMALI_VM_DESTROY m;
   memset(&m, 0, sizeof(m));
   m.id = req->id;
   return mtk_ioctl_raw(MTKMALI_IOCTL_VM_DESTROY, &m, sizeof(m));
}

static int
mtk_ioctl_vm_get_state(struct drm_panthor_vm_get_state *req)
{
   MTKMALI_VM_GET_STATE m;
   memset(&m, 0, sizeof(m));
   m.vm_id = req->vm_id;
   if (mtk_ioctl_raw(MTKMALI_IOCTL_VM_GET_STATE, &m, sizeof(m)) != 0)
      return -1;
   req->state = m.state;
   return 0;
}

static int
mtk_ioctl_vm_bind(struct drm_panthor_vm_bind *req)
{
   struct drm_panthor_vm_bind_op op;
   if ((req->flags & ~DRM_PANTHOR_VM_BIND_ASYNC) != 0 ||
       (req->ops.count != 0 && (!req->ops.array ||
       req->ops.stride < sizeof(struct drm_panthor_vm_bind_op)))) {
      errno = EINVAL;
      return -1;
   }
   for (uint32_t i = 0; i < req->ops.count; i++) {
      if (mtk_copy_obj(&req->ops, i, &op, sizeof(op)) != 0) {
         errno = EFAULT;
         return -1;
      }
      if (!(req->flags & DRM_PANTHOR_VM_BIND_ASYNC) && op.syncs.count != 0) {
         errno = EINVAL;
         return -1;
      }
      if (op.syncs.count > 256u ||
          (op.syncs.count && (!op.syncs.array ||
          op.syncs.stride < sizeof(struct drm_panthor_sync_op)))) {
         errno = EINVAL;
         return -1;
      }
      /* Input synchronization: waits complete before the bind is applied. */
      for (uint32_t s = 0; s < op.syncs.count; s++) {
         struct drm_panthor_sync_op sop;
         if (mtk_copy_obj(&op.syncs, s, &sop, sizeof(sop)) != 0) {
            errno = EFAULT;
            return -1;
         }
         if ((sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0) {
            if (mtk_wait_syncop(&sop) != 0)
               return -1;
         }
      }

      uint32_t op_type = op.flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
      uint32_t low = op.flags & ~DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;

      if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
         if ((low & ~(DRM_PANTHOR_VM_BIND_OP_MAP_READONLY |
                      DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC |
                      DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED)) != 0 ||
             (low & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE) != 0) {
            errno = EINVAL;
            return -1;
         }
         MTKMALI_VM_BIND m;
         memset(&m, 0, sizeof(m));
         m.vm_id = req->vm_id;
         m.op_flags = MTKMALI_VM_BIND_OP_TYPE_MAP;
         if (low & DRM_PANTHOR_VM_BIND_OP_MAP_READONLY)
            m.op_flags |= MTKMALI_VM_BIND_MAP_READONLY;
         if (low & DRM_PANTHOR_VM_BIND_OP_MAP_NOEXEC)
            m.op_flags |= MTKMALI_VM_BIND_MAP_NOEXEC;
         if (low & DRM_PANTHOR_VM_BIND_OP_MAP_UNCACHED)
            m.op_flags |= MTKMALI_VM_BIND_MAP_UNCACHED;
         m.bo_handle = op.bo_handle;
         m.bo_offset = op.bo_offset;
         m.va = op.va;
         m.size = op.size;
         if (mtk_ioctl_raw(MTKMALI_IOCTL_VM_BIND, &m, sizeof(m)) != 0)
            return -1;
      } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
         if (low != 0 || op.bo_handle != 0 || op.bo_offset != 0) {
            errno = EINVAL;
            return -1;
         }
         MTKMALI_VM_BIND m;
         memset(&m, 0, sizeof(m));
         m.vm_id = req->vm_id;
         m.op_flags = MTKMALI_VM_BIND_OP_TYPE_UNMAP;
         m.va = op.va;
         m.size = op.size;
         if (mtk_ioctl_raw(MTKMALI_IOCTL_VM_BIND, &m, sizeof(m)) != 0)
            return -1;
      } else if (op_type == DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
         if (!(req->flags & DRM_PANTHOR_VM_BIND_ASYNC) ||
             op.syncs.count == 0 || low != 0 || op.bo_handle != 0 ||
             op.bo_offset != 0 || op.va != 0 || op.size != 0) {
            errno = EINVAL;
            return -1;
         }
      } else {
         errno = EINVAL;
         return -1;
      }

      /* VM bind is synchronous here; signal output syncobjs immediately. */
      for (uint32_t s = 0; s < op.syncs.count; s++) {
         struct drm_panthor_sync_op sop;
         if (mtk_copy_obj(&op.syncs, s, &sop, sizeof(sop)) != 0) {
            errno = EFAULT;
            return -1;
         }
         if (sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
            MTK_FENCE none = {0};
            mtk_signal_syncop(&sop, none);
         }
      }
   }
   return 0;
}

static int
mtk_ioctl_bo_create(struct drm_panthor_bo_create *req)
{
   MTKMALI_BO_CREATE m;
   memset(&m, 0, sizeof(m));
   m.size = req->size;
   m.flags = req->flags;
   m.exclusive_vm_id = req->exclusive_vm_id;
   if (mtk_ioctl_raw(MTKMALI_IOCTL_BO_CREATE, &m, sizeof(m)) != 0)
      return -1;
   req->size = m.size;
   req->handle = m.handle;
   return 0;
}

static int
mtk_ioctl_bo_mmap_offset(struct drm_panthor_bo_mmap_offset *req)
{
   uint64_t va = 0;
   if (mtk_uapi_bo_mmap(req->handle, &va, NULL) != 0)
      return -1;
   req->offset = MTK_BO_MMAP_BASE | (uint64_t)req->handle;
   return 0;
}

static int
mtk_ioctl_bo_sync(struct drm_panthor_bo_sync *req)
{
   struct drm_panthor_bo_sync_op op;
   if (req->ops.stride < sizeof(op) || (req->ops.count && !req->ops.array)) {
      errno = EINVAL;
      return -1;
   }
   for (uint32_t i = 0; i < req->ops.count; i++) {
      if (mtk_copy_obj(&req->ops, i, &op, sizeof(op)) != 0) {
         errno = EFAULT;
         return -1;
      }
      MTKMALI_BO_SYNC m;
      memset(&m, 0, sizeof(m));
      m.handle = op.handle;
      m.flags = (op.type == DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE)
                   ? 1u : 0u;
      if (mtk_ioctl_raw(MTKMALI_IOCTL_BO_SYNC, &m, sizeof(m)) != 0)
         return -1;
   }
   return 0;
}

static int
mtk_ioctl_group_create(struct drm_panthor_group_create *req)
{
   struct drm_panthor_queue_create qc[MTK_MAX_QUEUES];
   if (req->queues.count == 0 || req->queues.count > MTK_MAX_QUEUES ||
       !req->queues.array || req->queues.stride < sizeof(qc[0])) {
      errno = EINVAL;
      return -1;
   }
   for (uint32_t i = 0; i < req->queues.count; i++) {
      if (mtk_copy_obj(&req->queues, i, &qc[i], sizeof(qc[i])) != 0) {
         errno = EFAULT;
         return -1;
      }
   }
   MTKMALI_GROUP_CREATE m;
   memset(&m, 0, sizeof(m));
   m.vm_id = req->vm_id;
   m.max_compute_cores = req->max_compute_cores;
   m.max_fragment_cores = req->max_fragment_cores;
   m.max_tiler_cores = req->max_tiler_cores;
   m.priority = req->priority;
   m.queue_count = req->queues.count;
   m.compute_core_mask = req->compute_core_mask;
   m.fragment_core_mask = req->fragment_core_mask;
   m.tiler_core_mask = req->tiler_core_mask;
   for (uint32_t i = 0; i < req->queues.count; i++) {
      m.queues[i].priority = qc[i].priority;
      m.queues[i].ringbuf_size = qc[i].ringbuf_size;
   }
   if (mtk_ioctl_raw(MTKMALI_IOCTL_GROUP_CREATE, &m, sizeof(m)) != 0)
      return -1;
   req->group_handle = m.group_handle;
   if (m.group_handle <= MTK_MAX_GROUPS) {
      AcquireSRWLockExclusive(&g_lock);
      memset(g_group_last_seq[m.group_handle], 0,
             sizeof(g_group_last_seq[m.group_handle]));
      ReleaseSRWLockExclusive(&g_lock);
   }
   return 0;
}

static int
mtk_ioctl_group_destroy(struct drm_panthor_group_destroy *req)
{
   MTKMALI_GROUP_DESTROY m;
   memset(&m, 0, sizeof(m));
   m.group_handle = req->group_handle;
   int ret = mtk_ioctl_raw(MTKMALI_IOCTL_GROUP_DESTROY, &m, sizeof(m));
   if (ret == 0 && req->group_handle <= MTK_MAX_GROUPS) {
      AcquireSRWLockExclusive(&g_lock);
      memset(g_group_last_seq[req->group_handle], 0,
             sizeof(g_group_last_seq[req->group_handle]));
      ReleaseSRWLockExclusive(&g_lock);
   }
   return ret;
}

static int
mtk_ioctl_group_get_state(struct drm_panthor_group_get_state *req)
{
   MTKMALI_GROUP_GET_STATE m;
   memset(&m, 0, sizeof(m));
   m.group_handle = req->group_handle;
   if (mtk_ioctl_raw(MTKMALI_IOCTL_GROUP_GET_STATE, &m, sizeof(m)) != 0)
      return -1;
   req->state = m.state;
   req->fatal_queues = m.fatal_queues;
   return 0;
}

static int
mtk_ioctl_group_submit(struct drm_panthor_group_submit *req)
{
   struct drm_panthor_queue_submit qs;
   if (req->group_handle == 0 || req->group_handle > MTK_MAX_GROUPS ||
       (req->queue_submits.count && !req->queue_submits.array) ||
       req->queue_submits.stride < sizeof(qs)) {
      errno = EINVAL;
      return -1;
   }
   for (uint32_t i = 0; i < req->queue_submits.count; i++) {
      if (mtk_copy_obj(&req->queue_submits, i, &qs, sizeof(qs)) != 0) {
         errno = EFAULT;
         return -1;
      }
      if (qs.queue_index >= MTK_MAX_QUEUES ||
          qs.syncs.count > 256u ||
          (qs.syncs.count && (!qs.syncs.array ||
          qs.syncs.stride < sizeof(struct drm_panthor_sync_op)))) {
         errno = EINVAL;
         return -1;
      }
      /* Wait for all input dependencies before ordering the GPU submit. */
      for (uint32_t s = 0; s < qs.syncs.count; s++) {
         struct drm_panthor_sync_op sop;
         if (mtk_copy_obj(&qs.syncs, s, &sop, sizeof(sop)) != 0) {
            errno = EFAULT;
            return -1;
         }
         if ((sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL) == 0) {
            if (mtk_wait_syncop(&sop) != 0)
               return -1;
         }
      }

      MTK_FENCE fence = {0};
      if (qs.stream_size != 0) {
         MTKMALI_GROUP_SUBMIT m;
         memset(&m, 0, sizeof(m));
         m.group_handle = req->group_handle;
         m.queue_index = qs.queue_index;
         m.stream_size = qs.stream_size;
         m.latest_flush = qs.latest_flush;
         m.stream_addr = qs.stream_addr;
         if (mtk_ioctl_raw(MTKMALI_IOCTL_GROUP_SUBMIT, &m, sizeof(m)) != 0)
            return -1;
         fence.valid = m.sequence != 0;
         fence.group = req->group_handle;
         fence.queue = qs.queue_index;
         fence.seq = m.sequence;
         AcquireSRWLockExclusive(&g_lock);
         if (m.sequence > g_group_last_seq[req->group_handle][qs.queue_index])
            g_group_last_seq[req->group_handle][qs.queue_index] = m.sequence;
         ReleaseSRWLockExclusive(&g_lock);
      } else {
         if (qs.stream_addr != 0) {
            errno = EINVAL;
            return -1;
         }
         uint64_t seq;
         AcquireSRWLockExclusive(&g_lock);
         seq = g_group_last_seq[req->group_handle][qs.queue_index];
         ReleaseSRWLockExclusive(&g_lock);
         if (seq != 0) {
            fence.valid = 1;
            fence.group = req->group_handle;
            fence.queue = qs.queue_index;
            fence.seq = seq;
         }
      }

      for (uint32_t s = 0; s < qs.syncs.count; s++) {
         struct drm_panthor_sync_op sop;
         if (mtk_copy_obj(&qs.syncs, s, &sop, sizeof(sop)) != 0) {
            errno = EFAULT;
            return -1;
         }
         if (sop.flags & DRM_PANTHOR_SYNC_OP_SIGNAL)
            mtk_signal_syncop(&sop, fence);
      }
   }
   return 0;
}

static int
mtk_ioctl_tiler_heap_create(struct drm_panthor_tiler_heap_create *req)
{
   MTKMALI_TILER_HEAP_CREATE m;
   memset(&m, 0, sizeof(m));
   m.vm_id = req->vm_id;
   m.initial_chunk_count = req->initial_chunk_count;
   m.chunk_size = req->chunk_size;
   m.max_chunks = req->max_chunks;
   m.target_in_flight = req->target_in_flight;
   if (mtk_ioctl_raw(MTKMALI_IOCTL_TILER_HEAP_CREATE, &m, sizeof(m)) != 0)
      return -1;
   req->handle = m.handle;
   req->tiler_heap_ctx_gpu_va = m.tiler_heap_ctx_gpu_va;
   req->first_heap_chunk_gpu_va = m.first_heap_chunk_gpu_va;
   return 0;
}

static int
mtk_ioctl_tiler_heap_destroy(struct drm_panthor_tiler_heap_destroy *req)
{
   MTKMALI_TILER_HEAP_DESTROY m;
   memset(&m, 0, sizeof(m));
   m.handle = req->handle;
   return mtk_ioctl_raw(MTKMALI_IOCTL_TILER_HEAP_DESTROY, &m, sizeof(m));
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   if (!mtk_drm_fd_valid(fd) || !arg) {
      errno = EBADF;
      return -1;
   }
   switch (request) {
   case DRM_IOCTL_PANTHOR_DEV_QUERY:
      return mtk_ioctl_dev_query(arg);
   case DRM_IOCTL_PANTHOR_VM_CREATE:
      return mtk_ioctl_vm_create(arg);
   case DRM_IOCTL_PANTHOR_VM_DESTROY:
      return mtk_ioctl_vm_destroy(arg);
   case DRM_IOCTL_PANTHOR_VM_BIND:
      return mtk_ioctl_vm_bind(arg);
   case DRM_IOCTL_PANTHOR_VM_GET_STATE:
      return mtk_ioctl_vm_get_state(arg);
   case DRM_IOCTL_PANTHOR_BO_CREATE:
      return mtk_ioctl_bo_create(arg);
   case DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET:
      return mtk_ioctl_bo_mmap_offset(arg);
   case DRM_IOCTL_PANTHOR_BO_SYNC:
      return mtk_ioctl_bo_sync(arg);
   case DRM_IOCTL_PANTHOR_GROUP_CREATE:
      return mtk_ioctl_group_create(arg);
   case DRM_IOCTL_PANTHOR_GROUP_DESTROY:
      return mtk_ioctl_group_destroy(arg);
   case DRM_IOCTL_PANTHOR_GROUP_SUBMIT:
      return mtk_ioctl_group_submit(arg);
   case DRM_IOCTL_PANTHOR_GROUP_GET_STATE:
      return mtk_ioctl_group_get_state(arg);
   case DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE:
      return mtk_ioctl_tiler_heap_create(arg);
   case DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY:
      return mtk_ioctl_tiler_heap_destroy(arg);
   case DRM_IOCTL_PANTHOR_BO_SET_LABEL:
      return 0;
   case DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET:
      return 0;
   case DRM_IOCTL_PANTHOR_BO_QUERY_INFO: {
      struct drm_panthor_bo_query_info *qi = arg;
      memset(qi, 0, sizeof(*qi));
      return 0;
   }
   default:
      errno = ENOSYS;
      return -1;
   }
}
