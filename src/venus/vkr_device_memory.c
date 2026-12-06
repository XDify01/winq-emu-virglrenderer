/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_device_memory.h"
#include "winq_dbg.h"
#include <stdio.h>

#include <math.h>
#ifdef _WIN32
#include <windows.h>
#include <vulkan/vulkan_win32.h>
static inline int getpagesize(void) {
   SYSTEM_INFO si;
   GetSystemInfo(&si);
   return (int)si.dwPageSize;
}
#endif

#include "venus-protocol/vn_protocol_renderer_transport.h"

#include "util/os_file.h"

#include "vkr_device_memory_gen.h"
#include "vkr_physical_device.h"
#include "vkr_queue.h"
#include "vkr_allocator.h"

#ifdef _WIN32
/*
 * Opaque Win32 imports must use the exporter's memoryTypeIndex and
 * allocationSize. The guest imports "dma-buf" resources with whatever type
 * it likes, so remember what each exported handle was allocated with and
 * patch the import to match.
 */
struct vkr_win32_export_entry {
   HANDLE ref; /* our own duplicate of the exported handle */
   const struct vkr_device_memory *mem;
   uint32_t memory_type_index;
   uint64_t allocation_size;
   uint8_t luid[VK_LUID_SIZE]; /* exporting GPU */
   uint8_t uuid[VK_UUID_SIZE];
   uint32_t property_flags;
   bool luid_valid;
   bool dedicated;
   struct vkr_winq_image_params img; /* image the exporter bound */
};

#define VKR_WIN32_MAX_EXPORTS 1024
static struct vkr_win32_export_entry vkr_win32_exports[VKR_WIN32_MAX_EXPORTS];
static int vkr_win32_export_count;
static SRWLOCK vkr_win32_export_lock = SRWLOCK_INIT;

typedef BOOL(WINAPI *vkr_compare_object_handles_fn)(HANDLE, HANDLE);

static bool
vkr_win32_same_object(HANDLE a, HANDLE b)
{
   static vkr_compare_object_handles_fn compare;
   static bool looked_up;
   if (!looked_up) {
      HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
      if (kb)
         compare = (vkr_compare_object_handles_fn)GetProcAddress(kb, "CompareObjectHandles");
      looked_up = true;
   }
   if (a == b)
      return true;
   return compare && compare(a, b);
}

static void
vkr_win32_export_record(const struct vkr_device_memory *mem, HANDLE handle)
{
   HANDLE ref = NULL;
   if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &ref, 0, FALSE,
                        DUPLICATE_SAME_ACCESS))
      return;

   AcquireSRWLockExclusive(&vkr_win32_export_lock);
   if (vkr_win32_export_count < VKR_WIN32_MAX_EXPORTS) {
      vkr_win32_exports[vkr_win32_export_count++] = (struct vkr_win32_export_entry){
         .ref = ref,
         .mem = mem,
         .memory_type_index = mem->memory_type_index,
         .allocation_size = mem->allocation_size,
      };
      const struct vkr_physical_device *pdev = mem->device->physical_device;
      struct vkr_win32_export_entry *e = &vkr_win32_exports[vkr_win32_export_count - 1];
      e->luid_valid = pdev->id_properties.deviceLUIDValid;
      e->dedicated = mem->dedicated;
      e->property_flags = mem->property_flags;
      e->img = mem->winq_bound;
      memcpy(e->uuid, pdev->id_properties.deviceUUID, VK_UUID_SIZE);
      memcpy(e->luid, pdev->id_properties.deviceLUID, VK_LUID_SIZE);
      ref = NULL;
   }
   ReleaseSRWLockExclusive(&vkr_win32_export_lock);

   if (ref)
      CloseHandle(ref);
}

void
vkr_device_memory_win32_note_bind(struct vkr_device_memory *mem,
                                  const struct vkr_winq_image_params *img)
{
   mem->winq_bound = *img;
   if (!mem->exported)
      return;
   AcquireSRWLockExclusive(&vkr_win32_export_lock);
   for (int i = 0; i < vkr_win32_export_count; i++) {
      if (vkr_win32_exports[i].mem == mem)
         vkr_win32_exports[i].img = *img;
   }
   ReleaseSRWLockExclusive(&vkr_win32_export_lock);
}

static void
vkr_win32_export_forget(const struct vkr_device_memory *mem)
{
   AcquireSRWLockExclusive(&vkr_win32_export_lock);
   for (int i = 0; i < vkr_win32_export_count;) {
      if (vkr_win32_exports[i].mem == mem) {
         CloseHandle(vkr_win32_exports[i].ref);
         vkr_win32_exports[i] = vkr_win32_exports[--vkr_win32_export_count];
      } else {
         i++;
      }
   }
   ReleaseSRWLockExclusive(&vkr_win32_export_lock);
}

/* Returns 1 if the handle was exported on the importer's GPU, -1 if it was
 * exported on a different GPU (the memory type index, and the memory itself,
 * mean nothing there), 0 if unknown.
 */
static int
vkr_win32_export_lookup(HANDLE handle,
                        const struct vkr_physical_device *importer,
                        uint32_t *out_type,
                        uint64_t *out_size,
                        bool *out_dedicated,
                        uint8_t *out_uuid,
                        uint32_t *out_props,
                        struct vkr_winq_image_params *out_img)
{
   int found = 0;
   AcquireSRWLockShared(&vkr_win32_export_lock);
   for (int i = 0; i < vkr_win32_export_count; i++) {
      const struct vkr_win32_export_entry *e = &vkr_win32_exports[i];
      if (vkr_win32_same_object(e->ref, handle)) {
         *out_type = e->memory_type_index;
         *out_size = e->allocation_size;
         if (out_dedicated)
            *out_dedicated = e->dedicated;
         if (out_uuid)
            memcpy(out_uuid, e->uuid, VK_UUID_SIZE);
         if (out_props)
            *out_props = e->property_flags;
         if (out_img)
            *out_img = e->img;
         found = 1;
         if (importer && e->luid_valid && importer->id_properties.deviceLUIDValid &&
             memcmp(e->luid, importer->id_properties.deviceLUID, VK_LUID_SIZE)) {
            found = -1;
            if (winq_dbg_enabled()) {
               const uint8_t *a = e->luid, *b = importer->id_properties.deviceLUID;
               fprintf(stderr,
                       "[importdbg] venus: cross-GPU import (exporter luid "
                       "%02x%02x%02x%02x%02x%02x%02x%02x, importer \"%s\" luid "
                       "%02x%02x%02x%02x%02x%02x%02x%02x)\n",
                       a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                       importer->properties.deviceName, b[0], b[1], b[2], b[3], b[4],
                       b[5], b[6], b[7]);
               fflush(stderr);
            }
         }
         break;
      }
   }
   ReleaseSRWLockShared(&vkr_win32_export_lock);
   return found;
}

/*
 * Cross-GPU imports. A Win32 handle exported on one GPU cannot be imported
 * on another, but the guest's vkAllocateMemory gets no reply, so failing the
 * import leaves the memory object missing and the next use of it is a fatal
 * CS error (the guest compositor dies). Instead, allocate host-visible memory
 * on the importer and keep it in sync with the exporter's memory through a
 * CPU view of it opened on the exporting GPU.
 *
 * Direction is decided per sync: if the importer changed the mirror since
 * the last sync, its contents are pushed to the exporter; otherwise the
 * exporter's contents are pulled in. Pulls are held off for a while after a
 * push so an importer that renders into the mirror isn't overwritten.
 */
struct vkr_win32_mirror {
   struct list_head head;
   struct vkr_device_memory *mem;
   struct vkr_device *importer;
   uint8_t exporter_uuid[VK_UUID_SIZE];
   void *view;
   uint8_t *src; /* exporter memory, through the view */
   uint8_t *dst; /* importer memory, mapped */
   uint8_t *snap; /* dst as of the last sync */
   uint64_t size;
   bool src_writable;
   uint32_t quiet; /* syncs left before pulls resume after a push */
   uint64_t pulls, pushes;
};

#define VKR_WIN32_MIRROR_QUIET 16

static struct list_head vkr_win32_mirrors = { &vkr_win32_mirrors, &vkr_win32_mirrors };
static SRWLOCK vkr_win32_mirror_lock = SRWLOCK_INIT;

static void
vkr_win32_mirror_log(const struct vkr_win32_mirror *m, const char *what)
{
   if (!winq_dbg_enabled())
      return;
   const uint64_t n = m->pulls + m->pushes;
   if (n > 8 && (n & (n - 1)))
      return;
   fprintf(stderr, "[importdbg] mirror %p %s (pulls %llu pushes %llu size %llu)\n",
           (const void *)m, what, (unsigned long long)m->pulls,
           (unsigned long long)m->pushes, (unsigned long long)m->size);
   fflush(stderr);
}

/* caller holds vkr_win32_mirror_lock */
static void
vkr_win32_mirror_push_if_changed(struct vkr_win32_mirror *m)
{
   if (!memcmp(m->dst, m->snap, m->size))
      return;
   memcpy(m->snap, m->dst, m->size);
   m->quiet = VKR_WIN32_MIRROR_QUIET;
   if (!m->src_writable) {
      vkr_win32_mirror_log(m, "changed, exporter not writable");
      return;
   }
   memcpy(m->src, m->snap, m->size);
   m->pushes++;
   vkr_win32_mirror_log(m, "push");
}

/* WINQ_MIRROR_WAIT (default on): before a mirror is compared or copied,
 * wait for the importer's GPU work to finish. Without it a sync can run while
 * the importer is still rendering into the mirror: the frame is pulled over
 * (stale exporter contents land on top of it and the change is never seen)
 * or pushed half done, which shows as flicker when an app on one GPU
 * presents through a swapchain owned by the other. */
static bool
vkr_win32_mirror_wait_enabled(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("WINQ_MIRROR_WAIT");
      on = !e || !*e || *e != '0';
   }
   return on;
}

/* caller holds vkr_win32_mirror_lock; waits once per device per sync */
static void
vkr_win32_mirror_wait_importer(struct vkr_device *importer,
                               struct vkr_device **waited,
                               uint32_t *waited_count,
                               uint32_t waited_max)
{
   if (!vkr_win32_mirror_wait_enabled())
      return;
   for (uint32_t i = 0; i < *waited_count; i++) {
      if (waited[i] == importer)
         return;
   }
   if (*waited_count < waited_max)
      waited[(*waited_count)++] = importer;

   struct vn_device_proc_table *vk = &importer->proc_table;
   list_for_each_entry (struct vkr_queue, q, &importer->queues, base.track_head) {
      mtx_lock(&q->vk_mutex);
      vk->QueueWaitIdle(q->base.handle.queue);
      mtx_unlock(&q->vk_mutex);
   }
}

void
vkr_device_memory_win32_sync_mirrors(struct vkr_device *dev)
{
   if (list_is_empty(&vkr_win32_mirrors))
      return;

   const uint8_t *uuid = dev->physical_device->id_properties.deviceUUID;
   struct vkr_device *waited[8];
   uint32_t waited_count = 0;
   AcquireSRWLockExclusive(&vkr_win32_mirror_lock);
   list_for_each_entry (struct vkr_win32_mirror, m, &vkr_win32_mirrors, head) {
      const bool mine = m->importer == dev;
      if (mine || !memcmp(m->exporter_uuid, uuid, VK_UUID_SIZE))
         vkr_win32_mirror_wait_importer(m->importer, waited, &waited_count, 8);
      if (mine) {
         if (memcmp(m->dst, m->snap, m->size)) {
            vkr_win32_mirror_push_if_changed(m);
         } else if (m->quiet) {
            m->quiet--;
         } else {
            vkr_allocator_cpu_view_refresh(m->view);
            memcpy(m->dst, m->src, m->size);
            memcpy(m->snap, m->dst, m->size);
            m->pulls++;
            vkr_win32_mirror_log(m, "pull");
         }
      } else if (!memcmp(m->exporter_uuid, uuid, VK_UUID_SIZE)) {
         /* the exporter's GPU is about to run work: hand it what the
          * importer rendered */
         vkr_win32_mirror_push_if_changed(m);
      }
   }
   ReleaseSRWLockExclusive(&vkr_win32_mirror_lock);
}

static struct vkr_win32_mirror *
vkr_win32_mirror_create(struct vkr_device *dev,
                        struct vkr_device_memory *mem,
                        void *view,
                        void *src,
                        uint64_t src_size,
                        const uint8_t *exporter_uuid,
                        uint32_t exporter_props)
{
   struct vn_device_proc_table *vk = &dev->proc_table;
   void *dst = NULL;
   if (vk->MapMemory(dev->base.handle.device, mem->base.handle.device_memory, 0,
                     VK_WHOLE_SIZE, 0, &dst) != VK_SUCCESS)
      return NULL;

   struct vkr_win32_mirror *m = calloc(1, sizeof(*m));
   if (m)
      m->size = MIN2(src_size, mem->allocation_size);
   if (m)
      m->snap = malloc(m->size);
   if (!m || !m->snap) {
      free(m);
      vk->UnmapMemory(dev->base.handle.device, mem->base.handle.device_memory);
      return NULL;
   }

   m->mem = mem;
   m->importer = dev;
   memcpy(m->exporter_uuid, exporter_uuid, VK_UUID_SIZE);
   m->view = view;
   m->src = src;
   m->dst = dst;
   m->src_writable = exporter_props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;

   vkr_allocator_cpu_view_refresh(view);
   memcpy(m->dst, m->src, m->size);
   memcpy(m->snap, m->dst, m->size);

   AcquireSRWLockExclusive(&vkr_win32_mirror_lock);
   list_addtail(&m->head, &vkr_win32_mirrors);
   ReleaseSRWLockExclusive(&vkr_win32_mirror_lock);
   return m;
}

static void
vkr_win32_mirror_destroy(struct vkr_win32_mirror *m)
{
   AcquireSRWLockExclusive(&vkr_win32_mirror_lock);
   list_del(&m->head);
   ReleaseSRWLockExclusive(&vkr_win32_mirror_lock);

   if (winq_dbg_enabled()) {
      fprintf(stderr, "[importdbg] mirror %p freed (pulls %llu pushes %llu)\n", (void *)m,
              (unsigned long long)m->pulls, (unsigned long long)m->pushes);
      fflush(stderr);
   }
   vkr_allocator_cpu_view_destroy(m->view);
   free(m->snap);
   free(m);
}

/* A host-visible coherent type of the importer: the guest's pick if it is
 * one, else preferably cached (the CPU reads the mirror on every sync).
 */
static int
vkr_win32_mirror_pick_type(const struct vkr_physical_device *pdev, uint32_t preferred)
{
   const VkPhysicalDeviceMemoryProperties *props = &pdev->memory_properties;
   const VkMemoryPropertyFlags need =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   if (preferred < props->memoryTypeCount &&
       (props->memoryTypes[preferred].propertyFlags & need) == need)
      return preferred;

   int best = -1, best_score = -1;
   for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
      const VkMemoryPropertyFlags f = props->memoryTypes[i].propertyFlags;
      if ((f & need) != need || (f & VK_MEMORY_PROPERTY_PROTECTED_BIT))
         continue;
      const int score = ((f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? 2 : 0) +
                        ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? 1 : 0);
      if (score > best_score) {
         best = i;
         best_score = score;
      }
   }
   return best;
}

static uint32_t
vkr_win32_mirror_type_bits(const struct vkr_physical_device *pdev)
{
   const VkPhysicalDeviceMemoryProperties *props = &pdev->memory_properties;
   const VkMemoryPropertyFlags need =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   uint32_t bits = 0, cached = 0;
   for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
      const VkMemoryPropertyFlags f = props->memoryTypes[i].propertyFlags;
      if ((f & need) == need && !(f & VK_MEMORY_PROPERTY_PROTECTED_BIT)) {
         bits |= 1u << i;
         if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
            cached |= 1u << i;
      }
   }
   /* steer the guest to cached types when there are some */
   return cached ? cached : bits;
}
#endif /* _WIN32 */


static bool
vkr_get_fd_info_from_resource_info(struct vkr_context *ctx,
                                   struct vkr_device *dev,
                                   const VkImportMemoryResourceInfoMESA *res_info,
                                   VkImportMemoryFdInfoKHR *out_fd,
#ifdef _WIN32
                                   VkImportMemoryWin32HandleInfoKHR *out_win32,
#endif
                                   const void **out_import_info)
{
   struct vkr_resource *res = vkr_context_get_resource(ctx, res_info->resourceId);
   if (!res) {
      vkr_log("failed to import resource: invalid res_id %u", res_info->resourceId);
      vkr_context_set_fatal(ctx);
      return false;
   }

   VkExternalMemoryHandleTypeFlagBits handle_type;
   switch (res->fd_type) {
   case VIRGL_RESOURCE_FD_DMABUF:
#ifdef _WIN32
      /*
       * The dma-buf shim stores Win32 HANDLEs wrapped as fds in "dma-buf"
       * resources. Unwrap and import as OPAQUE_WIN32 — the only handle
       * type the Windows ICD understands — while keeping the guest's
       * DMA_BUF viewpoint on its side of the wire.
       */
      if (dev->physical_device->dma_buf_shim_active) {
         HANDLE handle = os_get_win32_handle_from_fd(res->u.fd);
         HANDLE dup_handle = NULL;
         if (handle == INVALID_HANDLE_VALUE ||
             !DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &dup_handle,
                              0, FALSE, DUPLICATE_SAME_ACCESS)) {
            return false;
         }

         *out_win32 = (VkImportMemoryWin32HandleInfoKHR){
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
            .pNext = res_info->pNext,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
            .handle = dup_handle,
            .name = NULL,
         };
         *out_import_info = out_win32;
         return true;
      }
#endif
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      break;
   case VIRGL_RESOURCE_FD_OPAQUE:
#ifdef _WIN32
      if (dev->physical_device->host_external_memory_win32) {
         HANDLE handle = os_get_win32_handle_from_fd(res->u.fd);
         HANDLE dup_handle = NULL;
         if (handle == INVALID_HANDLE_VALUE ||
             !DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &dup_handle,
                              0, FALSE, DUPLICATE_SAME_ACCESS)) {
            return false;
         }

         *out_win32 = (VkImportMemoryWin32HandleInfoKHR){
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
            .pNext = res_info->pNext,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
            .handle = dup_handle,
            .name = NULL,
         };
         *out_import_info = out_win32;
         return true;
      }
#endif
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
      break;
   default:
      return false;
   }

   int fd = os_dupfd_cloexec(res->u.fd);
   if (fd < 0)
      return false;

   *out_fd = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = res_info->pNext,
      .fd = fd,
      .handleType = handle_type,
   };
   *out_import_info = out_fd;
   return true;
}

#if defined(HAVE_LINUX_UDMABUF_H) && defined(HAVE_MEMFD_CREATE)
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

static VkResult
vkr_udmabuf_get_fd_info_from_allocation_info(struct vkr_physical_device *physical_dev,
                                             const VkMemoryAllocateInfo *alloc_info,
                                             int *out_udmabuf_fd,
                                             VkImportMemoryFdInfoKHR *out_fd_info)
{
   int memfd = -1;
   int udmabuf_fd = -1;
   int fd = -1;

   memfd = memfd_create("vkr-udmabuf", MFD_CLOEXEC | MFD_ALLOW_SEALING);
   if (memfd < 0) {
      vkr_log("memfd_create failed (%s)", strerror(errno));
      goto fail;
   }

   const size_t size = align(alloc_info->allocationSize, getpagesize());
   int ret = ftruncate(memfd, size);
   if (ret) {
      vkr_log("ftruncate failed (%s)", strerror(errno));
      goto fail;
   }

   ret = fcntl(memfd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW);
   if (ret) {
      vkr_log("fcntl F_ADD_SEALS failed (%s)", strerror(errno));
      goto fail;
   }

   const struct udmabuf_create create = {
      .memfd = memfd,
      .flags = UDMABUF_FLAGS_CLOEXEC,
      .size = size,
   };
   udmabuf_fd = ioctl(physical_dev->udmabuf_dev_fd, UDMABUF_CREATE, &create);
   if (udmabuf_fd < 0) {
      vkr_log("ioctl UDMABUF_CREATE failed (%s)", strerror(errno));
      goto fail;
   }

   fd = os_dupfd_cloexec(udmabuf_fd);
   if (fd < 0) {
      vkr_log("os_dupfd_cloexec failed (%s)", strerror(errno));
      goto fail;
   }

   os_close_fd(memfd);

   *out_udmabuf_fd = udmabuf_fd;
   *out_fd_info = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = alloc_info->pNext,
      .fd = fd,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };

   return VK_SUCCESS;

fail:
   if (udmabuf_fd >= 0)
      os_close_fd(udmabuf_fd);
   if (memfd >= 0)
      os_close_fd(memfd);
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#else  /* HAVE_LINUX_UDMABUF_H && HAVE_MEMFD_CREATE */

static inline VkResult
vkr_udmabuf_get_fd_info_from_allocation_info(
   UNUSED struct vkr_physical_device *physical_dev,
   UNUSED const VkMemoryAllocateInfo *alloc_info,
   UNUSED int *out_udmabuf_fd,
   UNUSED VkImportMemoryFdInfoKHR *out_fd_info)
{
   vkr_log("udmabuf_allocation is not enabled");
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#endif /* HAVE_LINUX_UDMABUF_H && HAVE_MEMFD_CREATE */

#ifdef ENABLE_GBM_ALLOCATION
#include <gbm.h>

#define GBM_BO_USE_SW_READ_RARELY (1 << 10)
#define GBM_BO_USE_SW_WRITE_RARELY (1 << 12)

static inline int
vkr_gbm_bo_get_fd(void *gbm_bo)
{
   assert(gbm_bo);

   /* gbm_bo_get_fd returns negative error code on failure */
   return gbm_bo_get_fd(gbm_bo);
}

static inline void
vkr_gbm_bo_destroy(void *gbm_bo)
{
   gbm_bo_destroy(gbm_bo);
}

static VkResult
vkr_gbm_get_fd_info_from_allocation_info(struct vkr_physical_device *physical_dev,
                                         const VkMemoryAllocateInfo *alloc_info,
                                         void **out_gbm_bo,
                                         VkImportMemoryFdInfoKHR *out_fd_info)
{
   const uint32_t flags =
      GBM_BO_USE_LINEAR | GBM_BO_USE_SW_READ_RARELY | GBM_BO_USE_SW_WRITE_RARELY;
   struct gbm_bo *gbm_bo;
   int fd = -1;

   assert(physical_dev->gbm_device);

   /*
    * Reject here for simplicity. Letting VkPhysicalDeviceVulkan11Properties return
    * min(maxMemoryAllocationSize, UINT32_MAX) will affect unmappable scenarios.
    */
   if (alloc_info->allocationSize > UINT32_MAX)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   /* Page alignment is used on all implementations we support. */
   const uint32_t alloc_size = align(alloc_info->allocationSize, getpagesize());
#ifdef MINIGBM
   const uint32_t format = GBM_FORMAT_R8;
   const uint32_t width = alloc_size;
   const uint32_t height = 1;
#else
   /* Mesa gbm has texture size limitations, so we can't rely on R8 here. Instead, we
    * allocate a large enough linear rgba8 buffer.
    */
   const uint32_t format = GBM_FORMAT_ABGR8888;
   const uint8_t pixel_bytes = 4;
   const uint32_t width =
      (uint32_t)ceil(sqrt((alloc_size + pixel_bytes - 1) / pixel_bytes));
   const uint32_t height = width;
#endif /* MINIGBM */

   gbm_bo = gbm_bo_create(physical_dev->gbm_device, width, height, format, flags);
   if (!gbm_bo)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   fd = vkr_gbm_bo_get_fd(gbm_bo);
   if (fd < 0) {
      vkr_gbm_bo_destroy(gbm_bo);
      return fd == -EMFILE ? VK_ERROR_TOO_MANY_OBJECTS : VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   *out_gbm_bo = (void *)gbm_bo;
   *out_fd_info = (VkImportMemoryFdInfoKHR){
      .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
      .pNext = alloc_info->pNext,
      .fd = fd,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   return VK_SUCCESS;
}

#else

static inline int
vkr_gbm_bo_get_fd(ASSERTED void *gbm_bo)
{
   vkr_log("minigbm_allocation is not enabled");
   assert(!gbm_bo);
   return -1;
}

static inline void
vkr_gbm_bo_destroy(ASSERTED void *gbm_bo)
{
   vkr_log("minigbm_allocation is not enabled");
   assert(!gbm_bo);
}

static inline VkResult
vkr_gbm_get_fd_info_from_allocation_info(UNUSED struct vkr_physical_device *physical_dev,
                                         UNUSED const VkMemoryAllocateInfo *alloc_info,
                                         UNUSED void **out_gbm_bo,
                                         UNUSED VkImportMemoryFdInfoKHR *out_fd_info)
{
   vkr_log("minigbm_allocation is not enabled");
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

#endif /* ENABLE_GBM_ALLOCATION */

static void
vkr_dispatch_vkAllocateMemory(struct vn_dispatch_context *dispatch,
                              struct vn_command_vkAllocateMemory *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vkr_physical_device *physical_dev = dev->physical_device;

   VkMemoryAllocateInfo *alloc_info = (VkMemoryAllocateInfo *)args->pAllocateInfo;
   uint32_t mem_type_index = alloc_info->memoryTypeIndex;

   if (winq_dbg_enabled()) {
      if (winq_dbg_enabled())
         fprintf(stderr, "[blobdbg] alloc enter id %" PRIu64 " size %" PRIu64 " type %u pNext:",
              (uint64_t)vkr_cs_handle_load_id((const void **)args->pMemory,
                                              VK_OBJECT_TYPE_DEVICE_MEMORY),
              (uint64_t)alloc_info->allocationSize, mem_type_index);
      for (const VkBaseInStructure *s = alloc_info->pNext; s; s = s->pNext)
         fprintf(stderr, " %d", (int)s->sType);
      fputc('\n', stderr);
      fflush(stderr);
   }
   if (unlikely(mem_type_index >= physical_dev->memory_properties.memoryTypeCount)) {
      args->ret = VK_ERROR_UNKNOWN;
      return;
   }

   /* translate VkImportMemoryResourceInfoMESA into VkImportMemoryFdInfoKHR in place */
   VkImportMemoryFdInfoKHR local_import_info = { .fd = -1 };
#ifdef _WIN32
   VkImportMemoryWin32HandleInfoKHR local_import_win32_info = {
      .handle = INVALID_HANDLE_VALUE,
   };
   bool cross_gpu = false;
   void *cross_view = NULL;
   void *cross_src = NULL;
   uint64_t cross_src_size = 0;
   uint8_t exp_uuid[VK_UUID_SIZE] = { 0 };
   uint32_t exp_props = 0;
   struct vkr_winq_image_params exp_img = { 0 };
#endif
   const void *import_info = NULL;
   VkImportMemoryResourceInfoMESA *res_info = NULL;
   VkBaseInStructure *prev_of_res_info = vkr_find_prev_struct(
      alloc_info, VK_STRUCTURE_TYPE_IMPORT_MEMORY_RESOURCE_INFO_MESA);
   if (prev_of_res_info) {
      res_info = (VkImportMemoryResourceInfoMESA *)prev_of_res_info->pNext;
      if (!vkr_get_fd_info_from_resource_info(ctx, dev, res_info, &local_import_info,
#ifdef _WIN32
                                              &local_import_win32_info,
#endif
                                              &import_info)) {
         if (winq_dbg_enabled())
            fprintf(stderr, "[blobdbg] alloc: import resource info failed\n");
         fflush(stderr);
         args->ret = VK_ERROR_INVALID_EXTERNAL_HANDLE;
         return;
      }

      prev_of_res_info->pNext = import_info;

#ifdef _WIN32
      /* Opaque Win32 import: memoryTypeIndex/allocationSize must match the
       * exporter's allocation, not what the guest picked for its "dma-buf".
       */
      if (import_info == (const void *)&local_import_win32_info) {
         uint32_t exp_type;
         uint64_t exp_size;
         bool exp_dedicated = false;
         int exp_found =
            vkr_win32_export_lookup(local_import_win32_info.handle, physical_dev, &exp_type,
                                    &exp_size, &exp_dedicated, exp_uuid, &exp_props,
                                    &exp_img);
         /* WINQ_FORCE_MIRROR: take the CPU mirror path for same-GPU imports
          * too. 1 = only imports the guest made dedicated on memory that was
          * exported plain (Venera swapchain images); all = every import. */
         if (exp_found > 0) {
            const char *fm = getenv("WINQ_FORCE_MIRROR");
            const bool fm_all = fm && !strcmp(fm, "all");
            const bool fm_on = fm && *fm && *fm != '0';
            const VkMemoryDedicatedAllocateInfo *ded = vkr_find_struct(
               alloc_info->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
            const bool imp_ded = ded && (ded->image || ded->buffer);
            if (fm_all || (fm_on && imp_ded && !exp_dedicated)) {
               exp_found = -1;
               if (winq_dbg_enabled()) {
                  fprintf(stderr, "[importdbg] venus: forcing CPU mirror for same-GPU import "
                                  "type %u size %" PRIu64 "\n",
                          exp_type, exp_size);
                  fflush(stderr);
               }
            }
         }
         if (exp_found < 0) {
            /* Exported on another GPU: the handle cannot be imported here.
             * The guest gets no reply to this call, so it must not fail.
             * Allocate local host-visible memory instead and mirror the
             * exporter's memory into it on the CPU.
             */
            cross_gpu = true;
            cross_view = vkr_allocator_cpu_view_create_win32(
               local_import_win32_info.handle, exp_uuid, exp_type, exp_size, &cross_src,
               &cross_src_size);
            CloseHandle(local_import_win32_info.handle);
            local_import_win32_info.handle = INVALID_HANDLE_VALUE;
            prev_of_res_info->pNext = local_import_win32_info.pNext;

            const int t = vkr_win32_mirror_pick_type(physical_dev, mem_type_index);
            if (t >= 0) {
               mem_type_index = t;
               alloc_info->memoryTypeIndex = t;
            } else if (cross_view) {
               /* nothing to map: plain allocation, no mirror */
               vkr_allocator_cpu_view_destroy(cross_view);
               cross_view = NULL;
            }
            if (alloc_info->allocationSize < exp_size)
               alloc_info->allocationSize = exp_size;
         }
         if (exp_found > 0) {
            if (winq_dbg_enabled())
               fprintf(stderr,
                    "[blobdbg] alloc import: guest type %u size %" PRIu64
                    " -> exporter type %u size %" PRIu64 "\n",
                    mem_type_index, (uint64_t)alloc_info->allocationSize, exp_type,
                    exp_size);
            fflush(stderr);
            if (exp_type < physical_dev->memory_properties.memoryTypeCount) {
               mem_type_index = exp_type;
               alloc_info->memoryTypeIndex = exp_type;
               alloc_info->allocationSize = exp_size;
            }

            /* An opaque import must be dedicated exactly when the export was
             * (VUID-VkMemoryDedicatedAllocateInfo-image-01878). Guest WSI
             * imports swapchain memory as dedicated even when the exporting
             * context (e.g. vkd3d-proton) allocated it plain; NVIDIA can lose
             * the device on such memory. Drop the dedicated info in that case.
             */
            VkBaseInStructure *prev_ded = vkr_find_prev_struct(
               alloc_info, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
            const VkMemoryDedicatedAllocateInfo *imp_ded =
               prev_ded ? (const VkMemoryDedicatedAllocateInfo *)prev_ded->pNext : NULL;
            const bool imp_dedicated = imp_ded && (imp_ded->image || imp_ded->buffer);
            const char *keep = getenv("WINQ_IMPORT_KEEP_DEDICATED");
            const bool strip = imp_dedicated && !exp_dedicated && !(keep && *keep && *keep != '0');
            if (winq_dbg_enabled() && imp_dedicated != exp_dedicated) {
               fprintf(stderr,
                       "[importdbg] venus: import dedicated mismatch: exporter %d importer %d%s\n",
                       (int)exp_dedicated, (int)imp_dedicated,
                       strip ? " (dropping importer's dedicated info)" : "");
               fflush(stderr);
            }
            if (strip)
               prev_ded->pNext = imp_ded->pNext;
         } else if (exp_found == 0) {
            if (winq_dbg_enabled())
               fprintf(stderr, "[blobdbg] alloc import: exporter not found for handle\n");
            fflush(stderr);
         }
      }
#endif
   }

   VkExportMemoryAllocateInfo *export_info =
      vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);

   /* track if driver has requested export allocation */
   const bool might_export = export_info && export_info->handleTypes;

   /* XXX Force dma_buf/opaque fd export or gbm bo import until a new extension that
    * supports direct export from host visible memory
    *
    * Most VkImage and VkBuffer are non-external while most VkDeviceMemory are external
    * if allocated with a host visible memory type. We still violate the spec by binding
    * external memory to non-external image or buffer, which needs spec changes with a
    * new extension.
    *
    * Skip forcing external if a valid VkImportMemoryResourceInfoMESA is provided, since
    * the mapping will be directly set up from the existing virgl resource.
    */
   const uint32_t property_flags =
      physical_dev->memory_properties.memoryTypes[mem_type_index].propertyFlags;
   uint32_t valid_fd_types = 0;
   VkExternalMemoryHandleTypeFlags guest_export_handle_types = 0;
   int udmabuf_fd = -1;
   void *gbm_bo = NULL;
   VkExportMemoryAllocateInfo local_export_info;
   if ((property_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !res_info) {
      /* An implementation can support dma_buf import along with opaque fd export/import.
       * If the client driver is using external memory and requesting dma_buf, without
       * dma_buf fd export support, we must use gbm bo import path instead of forcing
       * opaque fd export. e.g. the client driver uses external memory for wsi image.
       */
      const bool no_dma_buf_export =
         !export_info ||
         !(export_info->handleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
      const bool force_gbm_import = !!physical_dev->gbm_device;
      const bool force_udmabuf_import = physical_dev->udmabuf_dev_fd >= 0;
      /* With the Windows dma-buf shim, a guest DMA_BUF export request (e.g. a
       * Windows guest's scanout/shared surface) cannot go through the gbm or
       * udmabuf import path, which does not exist on Windows. Allocate it as
       * OPAQUE_WIN32 on the host and keep reporting DMA_BUF to the guest; the
       * shim export path in vkr_device_memory_export_blob handles the rest.
       */
#ifdef _WIN32
      const bool shim_dma_buf_export = physical_dev->dma_buf_shim_active &&
                                       physical_dev->host_external_memory_win32 &&
                                       physical_dev->is_opaque_fd_export_supported &&
                                       !no_dma_buf_export;
#else
      const bool shim_dma_buf_export = false;
#endif
      if (!(force_gbm_import || force_udmabuf_import) &&
          (physical_dev->is_dma_buf_fd_export_supported || shim_dma_buf_export ||
           (physical_dev->is_opaque_fd_export_supported && no_dma_buf_export))) {
         const VkExternalMemoryHandleTypeFlagBits guest_handle_type =
            (physical_dev->is_dma_buf_fd_export_supported || shim_dma_buf_export)
               ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
               : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
         VkExternalMemoryHandleTypeFlagBits host_handle_type = guest_handle_type;
#ifdef _WIN32
         if ((guest_handle_type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT ||
              shim_dma_buf_export) &&
             physical_dev->host_external_memory_win32) {
            host_handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
         }
#endif
         guest_export_handle_types = guest_handle_type;
         if (export_info) {
            export_info->handleTypes = host_handle_type;
         } else {
            local_export_info = (const VkExportMemoryAllocateInfo){
               .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
               .pNext = alloc_info->pNext,
               .handleTypes = host_handle_type,
            };
            export_info = &local_export_info;
            alloc_info->pNext = &local_export_info;

            if (guest_handle_type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT) {
               /* Guest virtgpu kernel aligns up blob mem size to the page boundary. No
                * matter dma-buf or opaque fd export allocation, the actual allocation
                * in most cases would follow the same padding. For dma-buf, we are able
                * to allocate and validate via lseek below. For opaque fd, Vulkan spec
                * requires to use the same size with allocation time for the mapper,
                * either vkr_allocator or vulkano, to import and populate the mapping.
                * Accessible mapping given by vkMapMemory is normally limited to just the
                * alloc size. When KVM register the mappings to guest pci bar, that
                * involves an invalid chunk towards the end of the page boundary. As a
                * result, any guest side accelerated instructions that rely on the
                * paddings can end up with Illegal instruction error. The most common
                * trigger is via memcpy'ing valid range to the guest side mapped buffer
                * memory, and then, e.g. __memcpy_avx_unaligned_erms  can hit the error.
                */
               alloc_info->allocationSize =
                  align(alloc_info->allocationSize, getpagesize());
            }
         }
      } else if (physical_dev->EXT_external_memory_dma_buf) {
         /* Allocate dma_buf externally and force to import. */
         if (export_info) {
            /* Strip export info since valid_fd_types can only be dma_buf here. */
            VkBaseInStructure *prev_of_export_info = vkr_find_prev_struct(
               alloc_info, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);

            prev_of_export_info->pNext = export_info->pNext;
            export_info = NULL;
         }

         if (force_udmabuf_import) {
            /* To be noted, there are 2 limits for udmabuf:
             * - list_limit: udmabuf_create_list->count limit. Default is 1024.
             * - size_limit_mb: Max size of a dmabuf, in megabytes. Default is 64.
             */
            args->ret = vkr_udmabuf_get_fd_info_from_allocation_info(
               physical_dev, alloc_info, &udmabuf_fd, &local_import_info);
         } else {
            args->ret = vkr_gbm_get_fd_info_from_allocation_info(
               physical_dev, alloc_info, &gbm_bo, &local_import_info);
         }
         if (args->ret != VK_SUCCESS)
            return;

         alloc_info->pNext = &local_import_info;
         valid_fd_types = 1 << VIRGL_RESOURCE_FD_DMABUF;
      }
   }

   if (!guest_export_handle_types && export_info)
      guest_export_handle_types = export_info->handleTypes;

   if (export_info) {
      if (guest_export_handle_types & VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT)
         valid_fd_types |= 1 << VIRGL_RESOURCE_FD_OPAQUE;
      if (guest_export_handle_types & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
         valid_fd_types |= 1 << VIRGL_RESOURCE_FD_DMABUF;
   }

#ifdef _WIN32
   /*
    * dma-buf shim: host ICD does not understand DMA_BUF_BIT_EXT. Remap any
    * DMA_BUF entry in the export info to OPAQUE_WIN32 before calling the
    * host. guest_export_handle_types was captured above and retains the
    * DMA_BUF bit, so valid_fd_types correctly reports DMA_BUF back to the
    * guest. OPAQUE_FD is similarly remapped to OPAQUE_WIN32 for consistency.
    */
   if (export_info && physical_dev->dma_buf_shim_active) {
      const VkExternalMemoryHandleTypeFlags fd_bits =
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
      if (export_info->handleTypes & fd_bits) {
         export_info->handleTypes =
            (export_info->handleTypes & ~fd_bits) |
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
      }
   }
#endif

   const vkr_object_id dbg_id =
      vkr_cs_handle_load_id((const void **)args->pMemory, VK_OBJECT_TYPE_DEVICE_MEMORY);
   bool alloc_dedicated;
   {
      const VkMemoryDedicatedAllocateInfo *ded =
         vkr_find_struct(alloc_info->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
      alloc_dedicated = ded && (ded->image || ded->buffer);
   }
   struct vkr_device_memory *mem = vkr_device_memory_create_and_add(ctx, args);
   if (winq_dbg_enabled())
      fprintf(stderr,
           "[blobdbg] alloc mem id %" PRIu64 " ret %d size %" PRIu64 " type %u props 0x%x "
           "export 0x%x guest_export 0x%x import %d shim %d dmabuf_exp %d opaque_exp %d "
           "luid %02x%02x%02x%02x%02x%02x%02x%02x (valid %d)\n",
           (uint64_t)dbg_id, (int)args->ret, (uint64_t)alloc_info->allocationSize,
           mem_type_index, property_flags, export_info ? export_info->handleTypes : 0,
           guest_export_handle_types, res_info != NULL,
#ifdef _WIN32
           physical_dev->dma_buf_shim_active,
#else
           0,
#endif
           physical_dev->is_dma_buf_fd_export_supported,
           physical_dev->is_opaque_fd_export_supported,
           physical_dev->id_properties.deviceLUID[0], physical_dev->id_properties.deviceLUID[1],
           physical_dev->id_properties.deviceLUID[2], physical_dev->id_properties.deviceLUID[3],
           physical_dev->id_properties.deviceLUID[4], physical_dev->id_properties.deviceLUID[5],
           physical_dev->id_properties.deviceLUID[6], physical_dev->id_properties.deviceLUID[7],
           (int)physical_dev->id_properties.deviceLUIDValid);
   fflush(stderr);
   if (!mem) {
      if (local_import_info.fd >= 0)
         os_close_fd(local_import_info.fd);
#ifdef _WIN32
      if (local_import_win32_info.handle &&
          local_import_win32_info.handle != INVALID_HANDLE_VALUE)
         CloseHandle(local_import_win32_info.handle);
      if (cross_view)
         vkr_allocator_cpu_view_destroy(cross_view);
#endif
      if (gbm_bo)
         vkr_gbm_bo_destroy(gbm_bo);
      return;
   }

   mem->device = dev;
   mem->dedicated = alloc_dedicated;
   mem->might_export = might_export;
   mem->property_flags = property_flags;
   mem->valid_fd_types = valid_fd_types;
   mem->udmabuf_fd = udmabuf_fd;
   mem->gbm_bo = gbm_bo;
   mem->allocation_size = alloc_info->allocationSize;
   mem->memory_type_index = mem_type_index;

#ifdef _WIN32
   mem->winq_imported = res_info != NULL;
   mem->winq_exporter_img = exp_img;
   if (cross_gpu) {
      if (cross_view) {
         mem->winq_mirror = vkr_win32_mirror_create(dev, mem, cross_view, cross_src,
                                                    cross_src_size, exp_uuid, exp_props);
         if (!mem->winq_mirror)
            vkr_allocator_cpu_view_destroy(cross_view);
      }
      if (winq_dbg_enabled()) {
         fprintf(stderr,
                 "[importdbg] venus: cross-GPU import %s: type %u size %" PRIu64
                 " exporter size %" PRIu64 " exporter writable %d\n",
                 mem->winq_mirror ? "mirrored" : "dummy (no copy)", mem_type_index,
                 (uint64_t)mem->allocation_size, (uint64_t)cross_src_size,
                 (int)!!(exp_props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT));
         fflush(stderr);
      }
   }
#endif
}

static void
vkr_dispatch_vkFreeMemory(struct vn_dispatch_context *dispatch,
                          struct vn_command_vkFreeMemory *args)
{
   TRACE_FUNC();
   struct vkr_device_memory *mem = vkr_device_memory_from_handle(args->memory);
   if (!mem)
      return;

   vkr_device_memory_release(mem);
   vkr_device_memory_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetDeviceMemoryCommitment(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceMemoryCommitment *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceMemoryCommitment_args_handle(args);
   vk->GetDeviceMemoryCommitment(args->device, args->memory,
                                 args->pCommittedMemoryInBytes);
}

static void
vkr_dispatch_vkGetDeviceMemoryOpaqueCaptureAddress(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceMemoryOpaqueCaptureAddress *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceMemoryOpaqueCaptureAddress_args_handle(args);
   args->ret = vk->GetDeviceMemoryOpaqueCaptureAddress(args->device, args->pInfo);
}

static void
vkr_dispatch_vkGetMemoryResourcePropertiesMESA(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetMemoryResourcePropertiesMESA *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   struct vkr_resource *res = vkr_context_get_resource(ctx, args->resourceId);
   if (!res) {
      vkr_log("failed to query resource props: invalid res_id %u", args->resourceId);
      vkr_context_set_fatal(ctx);
      return;
   }

   vn_replace_vkGetMemoryResourcePropertiesMESA_args_handle(args);
#ifdef _WIN32
   uint32_t exp_type;
   uint64_t exp_size;
   int exp_found = 0;
   if (res->fd_type == VIRGL_RESOURCE_FD_DMABUF || res->fd_type == VIRGL_RESOURCE_FD_OPAQUE)
      exp_found = vkr_win32_export_lookup(os_get_win32_handle_from_fd(res->u.fd),
                                          dev->physical_device, &exp_type, &exp_size, NULL,
                                          NULL, NULL, NULL);
   if (exp_found < 0) {
      /* Exported on another GPU. The import will be mirrored in local
       * host-visible memory (see vkr_dispatch_vkAllocateMemory), so offer
       * those types, not the exporter's index.
       */
      args->ret = VK_SUCCESS;
      args->pMemoryResourceProperties->memoryTypeBits =
         vkr_win32_mirror_type_bits(dev->physical_device);
      VkMemoryResourceAllocationSizePropertiesMESA *size_props =
         vkr_find_struct(args->pMemoryResourceProperties->pNext,
                         VK_STRUCTURE_TYPE_MEMORY_RESOURCE_ALLOCATION_SIZE_PROPERTIES_MESA);
      if (size_props)
         size_props->allocationSize = exp_size;
      return;
   }
   if (exp_found > 0) {
      args->ret = VK_SUCCESS;
      args->pMemoryResourceProperties->memoryTypeBits = 1u << exp_type;
      VkMemoryResourceAllocationSizePropertiesMESA *size_props =
         vkr_find_struct(args->pMemoryResourceProperties->pNext,
                         VK_STRUCTURE_TYPE_MEMORY_RESOURCE_ALLOCATION_SIZE_PROPERTIES_MESA);
      if (size_props)
         size_props->allocationSize = exp_size;
      return;
   }
#endif
   if (res->fd_type == VIRGL_RESOURCE_FD_DMABUF) {
      static const VkExternalMemoryHandleTypeFlagBits handle_type =
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
      VkMemoryFdPropertiesKHR mem_fd_props = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR,
         .pNext = NULL,
         .memoryTypeBits = 0,
      };
      args->ret =
         vk->GetMemoryFdPropertiesKHR(args->device, handle_type, res->u.fd, &mem_fd_props);
      if (args->ret != VK_SUCCESS)
         return;

      args->pMemoryResourceProperties->memoryTypeBits = mem_fd_props.memoryTypeBits;
#ifdef _WIN32
   } else if (res->fd_type == VIRGL_RESOURCE_FD_OPAQUE &&
              dev->GetMemoryWin32HandlePropertiesKHR) {
      HANDLE handle = os_get_win32_handle_from_fd(res->u.fd);
      VkMemoryWin32HandlePropertiesKHR props = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR,
         .pNext = NULL,
         .memoryTypeBits = 0,
      };
      args->ret = dev->GetMemoryWin32HandlePropertiesKHR(
         args->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT, handle, &props);
      if (args->ret != VK_SUCCESS)
         return;

      args->pMemoryResourceProperties->memoryTypeBits = props.memoryTypeBits;
#endif
   } else {
      args->ret = VK_ERROR_INVALID_EXTERNAL_HANDLE;
      return;
   }

   VkMemoryResourceAllocationSizePropertiesMESA *alloc_size_props =
      vkr_find_struct(args->pMemoryResourceProperties->pNext,
                      VK_STRUCTURE_TYPE_MEMORY_RESOURCE_ALLOCATION_SIZE_PROPERTIES_MESA);
   if (alloc_size_props)
      alloc_size_props->allocationSize = res->size;
}

void
vkr_context_init_device_memory_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkAllocateMemory = vkr_dispatch_vkAllocateMemory;
   dispatch->dispatch_vkFreeMemory = vkr_dispatch_vkFreeMemory;
   dispatch->dispatch_vkMapMemory = NULL;
   dispatch->dispatch_vkUnmapMemory = NULL;
   dispatch->dispatch_vkFlushMappedMemoryRanges = NULL;
   dispatch->dispatch_vkInvalidateMappedMemoryRanges = NULL;
   dispatch->dispatch_vkGetDeviceMemoryCommitment =
      vkr_dispatch_vkGetDeviceMemoryCommitment;
   dispatch->dispatch_vkGetDeviceMemoryOpaqueCaptureAddress =
      vkr_dispatch_vkGetDeviceMemoryOpaqueCaptureAddress;

   dispatch->dispatch_vkGetMemoryResourcePropertiesMESA =
      vkr_dispatch_vkGetMemoryResourcePropertiesMESA;
}

void
vkr_device_memory_release(struct vkr_device_memory *mem)
{
#ifdef _WIN32
   if (mem->exported)
      vkr_win32_export_forget(mem);
   if (mem->winq_mirror) {
      vkr_win32_mirror_destroy(mem->winq_mirror);
      mem->winq_mirror = NULL;
   }
#endif
   if (mem->gbm_bo)
      vkr_gbm_bo_destroy(mem->gbm_bo);
   if (mem->udmabuf_fd >= 0)
      os_close_fd(mem->udmabuf_fd);
}

bool
vkr_device_memory_export_blob(struct vkr_device_memory *mem,
                              uint64_t blob_size,
                              uint32_t blob_flags,
                              struct virgl_context_blob *out_blob)
{
   TRACE_FUNC();

   /* a memory can only be exported once; we don't want two resources to point
    * to the same storage.
    */
   if (mem->exported) {
      vkr_log("mem has been exported");
      return false;
   }

   uint32_t map_info = VIRGL_RENDERER_MAP_CACHE_NONE;
   if (blob_flags & VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE) {
      const bool visible = mem->property_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
      const bool coherent = mem->property_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      const bool cached = mem->property_flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
      if (!visible) {
         vkr_log("mem cannot support mappable blob");
         return false;
      }

      /* XXX guessed */
      map_info = (coherent && cached) ? VIRGL_RENDERER_MAP_CACHE_CACHED
                                      : VIRGL_RENDERER_MAP_CACHE_WC;
   }

   const bool can_export_dma_buf = mem->valid_fd_types & (1 << VIRGL_RESOURCE_FD_DMABUF);
   const bool can_export_opaque = mem->valid_fd_types & (1 << VIRGL_RESOURCE_FD_OPAQUE);
   enum virgl_resource_fd_type fd_type;
   VkExternalMemoryHandleTypeFlagBits handle_type;
   struct virgl_resource_vulkan_info vulkan_info;
   if (blob_flags & VIRGL_RENDERER_BLOB_FLAG_USE_CROSS_DEVICE) {
      if (!can_export_dma_buf) {
         vkr_log("mem cannot export to dma_buf for cross device blob sharing");
         return false;
      }
      fd_type = VIRGL_RESOURCE_FD_DMABUF;
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   } else if (can_export_dma_buf) {
      /* prefer dmabuf for easier mapping? */
      fd_type = VIRGL_RESOURCE_FD_DMABUF;
      handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   } else if (can_export_opaque) {
      /* prefer opaque for performance? */
      fd_type = VIRGL_RESOURCE_FD_OPAQUE;
      handle_type =
#ifdef _WIN32
         mem->device->physical_device->host_external_memory_win32
            ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT
            :
#endif
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

      STATIC_ASSERT(sizeof(vulkan_info.device_uuid) == VK_UUID_SIZE);
      STATIC_ASSERT(sizeof(vulkan_info.driver_uuid) == VK_UUID_SIZE);

      const VkPhysicalDeviceIDProperties *id_props =
         &mem->device->physical_device->id_properties;
      memcpy(vulkan_info.device_uuid, id_props->deviceUUID, VK_UUID_SIZE);
      memcpy(vulkan_info.driver_uuid, id_props->driverUUID, VK_UUID_SIZE);

      vulkan_info.allocation_size = mem->allocation_size;
      vulkan_info.memory_type_index = mem->memory_type_index;
   } else {
      vkr_log("mem is not exportable");
      return false;
   }

#ifdef _WIN32
   /* Shim "dma-bufs" are opaque Win32 handles underneath. Give them the same
    * vulkan_info as opaque exports so the host side (QEMU display, blob map)
    * can import and map them through vkr_allocator.
    */
   if (fd_type == VIRGL_RESOURCE_FD_DMABUF &&
       mem->device->physical_device->dma_buf_shim_active) {
      const VkPhysicalDeviceIDProperties *id_props =
         &mem->device->physical_device->id_properties;
      memcpy(vulkan_info.device_uuid, id_props->deviceUUID, VK_UUID_SIZE);
      memcpy(vulkan_info.driver_uuid, id_props->driverUUID, VK_UUID_SIZE);
      vulkan_info.allocation_size = mem->allocation_size;
      vulkan_info.memory_type_index = mem->memory_type_index;
   }
#endif

   int fd;
   if (mem->udmabuf_fd >= 0) {
      fd = os_dupfd_cloexec(mem->udmabuf_fd);
      if (fd < 0) {
         vkr_log("mem udmabuf fd dup failed (%s)", strerror(errno));
         return false;
      }
   } else if (mem->gbm_bo) {
      assert(handle_type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
      assert(can_export_dma_buf && !can_export_opaque);

      fd = vkr_gbm_bo_get_fd(mem->gbm_bo);
      if (fd < 0) {
         vkr_log("mem gbm bo export failed (ret %d)", fd);
         return false;
      }
   } else {
      struct vn_device_proc_table *vk = &mem->device->proc_table;
#ifdef _WIN32
      /* On Windows, both OPAQUE_WIN32 and shim-synthesized DMA_BUF exports
       * are backed by the same physical Win32 HANDLE. The shim advertises
       * DMA_BUF on the guest side; internally the host ICD knows only about
       * OPAQUE_WIN32. */
      const bool win32_export =
         handle_type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT ||
         (handle_type == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT &&
          mem->device->physical_device->dma_buf_shim_active);
      if (win32_export && mem->device->GetMemoryWin32HandleKHR) {
         HANDLE handle = INVALID_HANDLE_VALUE;
         const VkMemoryGetWin32HandleInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
            .memory = mem->base.handle.device_memory,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
         };
         VkResult ret = mem->device->GetMemoryWin32HandleKHR(
            mem->device->base.handle.device, &info, &handle);
         if (ret != VK_SUCCESS) {
            vkr_log("mem win32 handle export failed (vk ret %d)", ret);
            return false;
         }
         vkr_win32_export_record(mem, handle);
         fd = os_wrap_win32_handle(handle);
         if (fd < 0) {
            CloseHandle(handle);
            return false;
         }
      } else
#endif
      {
         const VkMemoryGetFdInfoKHR fd_info = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
            .memory = mem->base.handle.device_memory,
            .handleType = handle_type,
         };
         VkResult ret = vk->GetMemoryFdKHR(mem->device->base.handle.device, &fd_info, &fd);
         if (ret != VK_SUCCESS) {
            vkr_log("mem fd export failed (vk ret %d)", ret);
            return false;
         }
      }
   }

   if (fd_type == VIRGL_RESOURCE_FD_DMABUF) {
#ifndef _WIN32
      /* Real Linux dma-buf fds are seekable and lseek returns the size. On
       * Windows, the "fd" is a token wrapping an NT HANDLE that isn't a
       * real file descriptor; skip the size validation, we trust the size
       * that was passed to vkAllocateMemory. */
      const off_t dma_buf_size = lseek(fd, 0, SEEK_END);
      if (dma_buf_size < 0 || (uint64_t)dma_buf_size < blob_size) {
         vkr_log("mem dma_buf_size %lld < blob_size %" PRIu64, (long long)dma_buf_size,
                 blob_size);
         os_close_fd(fd);
         return false;
      }
#endif
   }

   mem->exported = true;
   *out_blob = (struct virgl_context_blob){
      .type = fd_type,
      .u.fd = fd,
      .map_info = map_info,
      .vulkan_info = vulkan_info,
   };

   return true;
}
