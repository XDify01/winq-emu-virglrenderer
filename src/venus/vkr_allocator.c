/**************************************************************************
 *
 * Copyright (C) 2022 Collabora Ltd
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 **************************************************************************/

#include "vkr_allocator.h"
#include "winq_dbg.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>
#else
#include <unistd.h>
#endif

#include "util/list.h"
#include "util/macros.h"
#include "util/os_file.h"
#include "venus-protocol/vulkan.h"
#include "virgl_resource.h"

#include "vkr_library.h"

/* Assume that we will deal with at most 4 devices.
 *  This is to avoid per-device resource dynamic allocations.
 *  For now, `vkr_allocator` is designed for Mesa CI use which
 *  uses lavapipe as the only Vulkan driver, but allow logic to
 *  assume more for some leeway and felxibilty; especially if
 *  this allocator is expanded to use whatever devices available.
 */
#define VKR_ALLOCATOR_MAX_DEVICE_COUNT 4

struct vkr_inst_proc_table {
   PFN_vkCreateInstance CreateInstance;
   PFN_vkDestroyInstance DestroyInstance;
   PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
   PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
   PFN_vkCreateDevice CreateDevice;
   PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
#ifdef _WIN32
   PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
#endif
};

struct vkr_dev_proc_table {
   PFN_vkDestroyDevice DestroyDevice;
   PFN_vkAllocateMemory AllocateMemory;
   PFN_vkFreeMemory FreeMemory;
   PFN_vkMapMemory MapMemory;
   PFN_vkUnmapMemory UnmapMemory;
#ifdef _WIN32
   PFN_vkCreateBuffer CreateBuffer;
   PFN_vkDestroyBuffer DestroyBuffer;
   PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
   PFN_vkBindBufferMemory BindBufferMemory;
   PFN_vkCreateCommandPool CreateCommandPool;
   PFN_vkDestroyCommandPool DestroyCommandPool;
   PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
   PFN_vkResetCommandBuffer ResetCommandBuffer;
   PFN_vkBeginCommandBuffer BeginCommandBuffer;
   PFN_vkEndCommandBuffer EndCommandBuffer;
   PFN_vkCmdCopyBuffer CmdCopyBuffer;
   PFN_vkGetDeviceQueue GetDeviceQueue;
   PFN_vkQueueSubmit QueueSubmit;
   PFN_vkCreateFence CreateFence;
   PFN_vkDestroyFence DestroyFence;
   PFN_vkWaitForFences WaitForFences;
   PFN_vkResetFences ResetFences;
#endif
};

struct vkr_opaque_fd_mem_info {
   struct vkr_dev_proc_table *vk;

   VkDevice device;
   VkDeviceMemory device_memory;
   uint32_t res_id;
   uint64_t size;

#ifdef _WIN32
   /* shadow copy for device-local (not host-visible) memory */
   bool shadow;
   VkBuffer src_buf;
   VkBuffer dst_buf;
   VkDeviceMemory dst_mem;
   VkCommandPool pool;
   VkCommandBuffer cmd;
   VkFence fence;
   VkQueue queue;
   bool recorded;
#endif

   struct list_head head;
};

static struct vkr_allocator {
   struct vkr_inst_proc_table proc_table;
   VkInstance instance;

   struct vkr_dev_proc_table proc_tables[VKR_ALLOCATOR_MAX_DEVICE_COUNT];
   VkPhysicalDevice physical_devices[VKR_ALLOCATOR_MAX_DEVICE_COUNT];
   VkDevice devices[VKR_ALLOCATOR_MAX_DEVICE_COUNT];
   uint8_t device_uuids[VKR_ALLOCATOR_MAX_DEVICE_COUNT][VK_UUID_SIZE];
#ifdef _WIN32
   VkPhysicalDeviceMemoryProperties mem_props[VKR_ALLOCATOR_MAX_DEVICE_COUNT];
#endif
   uint32_t device_count;

   struct list_head memories;
   /* WINQ: views made by vkr_allocator_cpu_view_create, kept apart so the
    * res_id lookups of map/unmap never find them */
   struct list_head cpu_views;
   struct vulkan_library vulkan_library;
} vkr_allocator;

static bool vkr_allocator_initialized;

#ifdef _WIN32
/* WINQ: cpu views are used from the vrend thread and from Venus context
 * threads; this guards the cpu_views list, lazy init from those paths and
 * the allocator queues used for shadow readbacks. */
static SRWLOCK vkr_allocator_view_lock = SRWLOCK_INIT;
#define VIEW_LOCK() AcquireSRWLockExclusive(&vkr_allocator_view_lock)
#define VIEW_UNLOCK() ReleaseSRWLockExclusive(&vkr_allocator_view_lock)
#else
#define VIEW_LOCK() ((void)0)
#define VIEW_UNLOCK() ((void)0)
#endif

static void
vkr_allocator_free_memory(struct vkr_opaque_fd_mem_info *mem_info)
{
#ifdef _WIN32
   struct vkr_dev_proc_table *svk = mem_info->vk;
   VkDevice sdev = mem_info->device;
   if (mem_info->fence)
      svk->DestroyFence(sdev, mem_info->fence, NULL);
   if (mem_info->pool)
      svk->DestroyCommandPool(sdev, mem_info->pool, NULL);
   if (mem_info->src_buf)
      svk->DestroyBuffer(sdev, mem_info->src_buf, NULL);
   if (mem_info->dst_buf)
      svk->DestroyBuffer(sdev, mem_info->dst_buf, NULL);
   if (mem_info->dst_mem)
      svk->FreeMemory(sdev, mem_info->dst_mem, NULL);
#endif
   mem_info->vk->FreeMemory(mem_info->device, mem_info->device_memory, NULL);
   list_del(&mem_info->head);
   free(mem_info);
}

static uint32_t
vkr_allocator_get_dev_idx(struct virgl_resource *res)
{
   for (uint32_t i = 0; i < vkr_allocator.device_count; ++i) {
      if (memcmp(vkr_allocator.device_uuids[i], res->vulkan_info.device_uuid,
                 VK_UUID_SIZE) == 0)
         return i;
   }

   return VKR_ALLOCATOR_MAX_DEVICE_COUNT;
}

static struct vkr_opaque_fd_mem_info *
vkr_allocator_allocate_memory(struct virgl_resource *res)
{
   const uint32_t idx = vkr_allocator_get_dev_idx(res);
   if (idx == VKR_ALLOCATOR_MAX_DEVICE_COUNT) {
      if (winq_dbg_enabled())
         fprintf(stderr, "[blobdbg] allocator: res %u no device for uuid\n", res->res_id);
      return NULL;
   }

   VkDevice dev_handle = vkr_allocator.devices[idx];
   if (dev_handle == VK_NULL_HANDLE)
      return NULL;

   struct vkr_dev_proc_table *vk = &vkr_allocator.proc_tables[idx];

   int fd = -1;
   const enum virgl_resource_fd_type exp_type = virgl_resource_export_fd(res, &fd);
#ifdef _WIN32
   /* shim dma-bufs are opaque Win32 handles too */
   const bool importable = exp_type == VIRGL_RESOURCE_FD_OPAQUE ||
                           (exp_type == VIRGL_RESOURCE_FD_DMABUF && fd >= 0 &&
                            os_fd_is_handle_token(fd));
#else
   const bool importable = exp_type == VIRGL_RESOURCE_FD_OPAQUE;
#endif
   if (!importable) {
      if (fd >= 0)
         os_close_fd(fd);
      return NULL;
   }

#ifdef _WIN32
   HANDLE import_handle = os_get_win32_handle_from_fd(fd);
   HANDLE dup_handle = NULL;
   if (import_handle == INVALID_HANDLE_VALUE ||
       !DuplicateHandle(GetCurrentProcess(), import_handle, GetCurrentProcess(), &dup_handle,
                        0, FALSE, DUPLICATE_SAME_ACCESS)) {
      os_close_fd(fd);
      return NULL;
   }

   VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext =
         &(VkImportMemoryWin32HandleInfoKHR){
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
            .handle = dup_handle,
            .name = NULL,
         },
      .allocationSize = res->vulkan_info.allocation_size,
      .memoryTypeIndex = res->vulkan_info.memory_type_index
   };
#else
   VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext =
         &(VkImportMemoryFdInfoKHR){ .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                     .handleType =
                                        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                     .fd = fd },
      .allocationSize = res->vulkan_info.allocation_size,
      .memoryTypeIndex = res->vulkan_info.memory_type_index
   };
#endif

   VkDeviceMemory mem_handle;
   VkResult imp_ret = vk->AllocateMemory(dev_handle, &alloc_info, NULL, &mem_handle);
   if (winq_dbg_enabled())
      fprintf(stderr, "[blobdbg] allocator: import res %u type %u size %llu ret %d\n",
           res->res_id, res->vulkan_info.memory_type_index,
           (unsigned long long)res->vulkan_info.allocation_size, imp_ret);
   if (imp_ret != VK_SUCCESS) {
#ifdef _WIN32
      CloseHandle(dup_handle);
#endif
      os_close_fd(fd);
      return NULL;
   }

   os_close_fd(fd);

   struct vkr_opaque_fd_mem_info *mem_info = calloc(1, sizeof(*mem_info));
   if (!mem_info) {
      vk->FreeMemory(dev_handle, mem_handle, NULL);
      return NULL;
   }

   mem_info->vk = vk;
   mem_info->device = dev_handle;
   mem_info->device_memory = mem_handle;
   mem_info->res_id = res->res_id;
   mem_info->size = res->vulkan_info.allocation_size;
#ifdef _WIN32
   mem_info->shadow =
      !(vkr_allocator.mem_props[idx].memoryTypes[res->vulkan_info.memory_type_index]
           .propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
#endif

   list_addtail(&mem_info->head, &vkr_allocator.memories);

   return mem_info;
}

void
vkr_allocator_fini(void)
{
   if (!vkr_allocator_initialized)
      return;

   list_for_each_entry_safe (struct vkr_opaque_fd_mem_info, mem_info, &vkr_allocator.memories, head)
      vkr_allocator_free_memory(mem_info);
   list_for_each_entry_safe (struct vkr_opaque_fd_mem_info, mem_info, &vkr_allocator.cpu_views, head)
      vkr_allocator_free_memory(mem_info);

   for (uint32_t i = 0; i < vkr_allocator.device_count; i++) {
      struct vkr_dev_proc_table *vk = &vkr_allocator.proc_tables[i];
      vk->DestroyDevice(vkr_allocator.devices[i], NULL);
   }

   struct vkr_inst_proc_table *vk = &vkr_allocator.proc_table;
   vk->DestroyInstance(vkr_allocator.instance, NULL);

   vkr_library_unload(&vkr_allocator.vulkan_library);

   memset(&vkr_allocator, 0, sizeof(vkr_allocator));

   vkr_allocator_initialized = false;
}

static void
vkr_allocator_inst_proc_table_init(VkInstance inst_handle,
                                   PFN_vkGetInstanceProcAddr get_proc_addr,
                                   struct vkr_inst_proc_table *vk)
{
#define VN_GIPA(cmd) (PFN_##cmd) get_proc_addr(inst_handle, #cmd)
   vk->DestroyInstance = VN_GIPA(vkDestroyInstance);
   vk->EnumeratePhysicalDevices = VN_GIPA(vkEnumeratePhysicalDevices);
   vk->GetPhysicalDeviceProperties2 = VN_GIPA(vkGetPhysicalDeviceProperties2);
   vk->CreateDevice = VN_GIPA(vkCreateDevice);
   vk->GetDeviceProcAddr = VN_GIPA(vkGetDeviceProcAddr);
#ifdef _WIN32
   vk->GetPhysicalDeviceMemoryProperties = VN_GIPA(vkGetPhysicalDeviceMemoryProperties);
#endif
#undef VN_GIPA
}

static void
vkr_allocator_dev_proc_table_init(VkDevice dev_handle,
                                  PFN_vkGetDeviceProcAddr get_proc_addr,
                                  struct vkr_dev_proc_table *vk)
{
#define VN_GDPA(cmd) (PFN_##cmd) get_proc_addr(dev_handle, #cmd)
   vk->DestroyDevice = VN_GDPA(vkDestroyDevice);
   vk->AllocateMemory = VN_GDPA(vkAllocateMemory);
   vk->FreeMemory = VN_GDPA(vkFreeMemory);
   vk->MapMemory = VN_GDPA(vkMapMemory);
    vk->UnmapMemory = VN_GDPA(vkUnmapMemory);
#ifdef _WIN32
   vk->CreateBuffer = VN_GDPA(vkCreateBuffer);
   vk->DestroyBuffer = VN_GDPA(vkDestroyBuffer);
   vk->GetBufferMemoryRequirements = VN_GDPA(vkGetBufferMemoryRequirements);
   vk->BindBufferMemory = VN_GDPA(vkBindBufferMemory);
   vk->CreateCommandPool = VN_GDPA(vkCreateCommandPool);
   vk->DestroyCommandPool = VN_GDPA(vkDestroyCommandPool);
   vk->AllocateCommandBuffers = VN_GDPA(vkAllocateCommandBuffers);
   vk->ResetCommandBuffer = VN_GDPA(vkResetCommandBuffer);
   vk->BeginCommandBuffer = VN_GDPA(vkBeginCommandBuffer);
   vk->EndCommandBuffer = VN_GDPA(vkEndCommandBuffer);
   vk->CmdCopyBuffer = VN_GDPA(vkCmdCopyBuffer);
   vk->GetDeviceQueue = VN_GDPA(vkGetDeviceQueue);
   vk->QueueSubmit = VN_GDPA(vkQueueSubmit);
   vk->CreateFence = VN_GDPA(vkCreateFence);
   vk->DestroyFence = VN_GDPA(vkDestroyFence);
   vk->WaitForFences = VN_GDPA(vkWaitForFences);
   vk->ResetFences = VN_GDPA(vkResetFences);
#endif
#undef VN_GDPA
}

int
vkr_allocator_init(void)
{
#ifdef _WIN32
   static const char *required_extensions[] = {
      "VK_KHR_external_memory_win32",
   };
#else
   static const char *required_extensions[] = {
      "VK_KHR_external_memory_fd",
   };
#endif
   struct vkr_inst_proc_table *vk = &vkr_allocator.proc_table;
   VkResult res;

   bool ret = vkr_library_load(&vkr_allocator.vulkan_library);
   if (!ret) {
      return -1;
   }

   /* Get vkGetInstanceProcAddr from libvulkan */
   PFN_vkGetInstanceProcAddr get_proc_addr = vkr_allocator.vulkan_library.GetInstanceProcAddr;

   VkApplicationInfo app_info = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .apiVersion = VK_API_VERSION_1_1,
   };

   VkInstanceCreateInfo inst_info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app_info,
   };

   VkInstance inst_handle;
   vk->CreateInstance =
      (PFN_vkCreateInstance)get_proc_addr(VK_NULL_HANDLE, "vkCreateInstance");
   res = vk->CreateInstance(&inst_info, NULL, &inst_handle);
   if (res != VK_SUCCESS)
      goto fail;

   vkr_allocator.instance = inst_handle;
   vkr_allocator_inst_proc_table_init(vkr_allocator.instance, get_proc_addr, vk);

   vkr_allocator.device_count = VKR_ALLOCATOR_MAX_DEVICE_COUNT;

   res = vk->EnumeratePhysicalDevices(vkr_allocator.instance, &vkr_allocator.device_count,
                                      vkr_allocator.physical_devices);
   if (res != VK_SUCCESS && res != VK_INCOMPLETE)
      goto fail;

   for (uint32_t i = 0; i < vkr_allocator.device_count; ++i) {
      VkPhysicalDevice physical_dev_handle = vkr_allocator.physical_devices[i];

      VkPhysicalDeviceIDProperties id_props = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES
      };
      VkPhysicalDeviceProperties2 props2 = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id_props
      };
      vk->GetPhysicalDeviceProperties2(physical_dev_handle, &props2);

      memcpy(vkr_allocator.device_uuids[i], id_props.deviceUUID, VK_UUID_SIZE);
#ifdef _WIN32
      vk->GetPhysicalDeviceMemoryProperties(physical_dev_handle,
                                            &vkr_allocator.mem_props[i]);
#endif

      float priority = 1.0;
      VkDeviceQueueCreateInfo queue_info = {
         .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
         /* Use any queue since we dont really need it.
          * We are guaranteed at least one by the spec */
         .queueFamilyIndex = 0,
         .queueCount = 1,
         .pQueuePriorities = &priority
      };

      VkDeviceCreateInfo dev_info = {
         .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
         .queueCreateInfoCount = 1,
         .pQueueCreateInfos = &queue_info,
         .enabledExtensionCount = ARRAY_SIZE(required_extensions),
         .ppEnabledExtensionNames = required_extensions,
      };

      res = vk->CreateDevice(physical_dev_handle, &dev_info, NULL,
                             &vkr_allocator.devices[i]);
      if (res == VK_ERROR_EXTENSION_NOT_PRESENT) {
         vkr_allocator.devices[i] = VK_NULL_HANDLE;
         continue;
      } else if (res != VK_SUCCESS) {
         goto fail;
      }

      vkr_allocator_dev_proc_table_init(vkr_allocator.devices[i], vk->GetDeviceProcAddr,
                                        &vkr_allocator.proc_tables[i]);
   }

   list_inithead(&vkr_allocator.memories);
   list_inithead(&vkr_allocator.cpu_views);

   return 0;

fail:
   for (uint32_t i = 0; i < vkr_allocator.device_count; ++i) {
      struct vkr_dev_proc_table *dev_vk = &vkr_allocator.proc_tables[i];
      dev_vk->DestroyDevice(vkr_allocator.devices[i], NULL);
   }
   vk->DestroyInstance(vkr_allocator.instance, NULL);

   memset(&vkr_allocator, 0, sizeof(vkr_allocator));

   vkr_library_unload(&vkr_allocator.vulkan_library);

   return -1;
}

#ifdef _WIN32
static uint32_t
vkr_allocator_find_dev_idx(VkDevice dev)
{
   for (uint32_t i = 0; i < vkr_allocator.device_count; i++) {
      if (vkr_allocator.devices[i] == dev)
         return i;
   }
   return 0;
}

static int
vkr_allocator_shadow_readback_locked(struct vkr_opaque_fd_mem_info *m)
{
   struct vkr_dev_proc_table *vk = m->vk;

   /* the copy never changes: record once, resubmit every frame */
   if (!m->recorded) {
      VkCommandBufferBeginInfo begin = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      };
      if (vk->BeginCommandBuffer(m->cmd, &begin) != VK_SUCCESS)
         return -EINVAL;
      VkBufferCopy region = { .srcOffset = 0, .dstOffset = 0, .size = m->size };
      vk->CmdCopyBuffer(m->cmd, m->src_buf, m->dst_buf, 1, &region);
      if (vk->EndCommandBuffer(m->cmd) != VK_SUCCESS)
         return -EINVAL;
      m->recorded = true;
   }

   VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &m->cmd,
   };
   vk->ResetFences(m->device, 1, &m->fence);
   VkResult r = vk->QueueSubmit(m->queue, 1, &submit, m->fence);
   if (r == VK_SUCCESS)
      r = vk->WaitForFences(m->device, 1, &m->fence, VK_TRUE, 1000000000ull);
   if (r != VK_SUCCESS) {
      if (winq_dbg_enabled())
         fprintf(stderr, "[blobdbg] allocator: readback res %u failed %d\n", m->res_id, r);
      return -EINVAL;
   }
   return 0;
}

static int
vkr_allocator_shadow_readback(struct vkr_opaque_fd_mem_info *m)
{
   VIEW_LOCK();
   const int ret = vkr_allocator_shadow_readback_locked(m);
   VIEW_UNLOCK();
   return ret;
}

static int
vkr_allocator_shadow_setup(struct vkr_opaque_fd_mem_info *m, void **ptr)
{
   struct vkr_dev_proc_table *vk = m->vk;
   const uint32_t idx = vkr_allocator_find_dev_idx(m->device);
   const VkPhysicalDeviceMemoryProperties *mp = &vkr_allocator.mem_props[idx];
   VkResult r;

   VkBufferCreateInfo src_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .pNext = &(VkExternalMemoryBufferCreateInfo){
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
         .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
      },
      .size = m->size,
      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   r = vk->CreateBuffer(m->device, &src_info, NULL, &m->src_buf);
   if (r == VK_SUCCESS)
      r = vk->BindBufferMemory(m->device, m->src_buf, m->device_memory, 0);
   if (r != VK_SUCCESS) {
      if (winq_dbg_enabled())
         fprintf(stderr, "[blobdbg] allocator: shadow src buffer res %u failed %d\n",
              m->res_id, r);
      return -EINVAL;
   }

   VkBufferCreateInfo dst_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = m->size,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   if (vk->CreateBuffer(m->device, &dst_info, NULL, &m->dst_buf) != VK_SUCCESS)
      return -EINVAL;

   VkMemoryRequirements req;
   vk->GetBufferMemoryRequirements(m->device, m->dst_buf, &req);
   const VkMemoryPropertyFlags want =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   uint32_t type = UINT32_MAX;
   for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
      if (!(req.memoryTypeBits & (1u << i)) ||
          (mp->memoryTypes[i].propertyFlags & want) != want)
         continue;
      if (type == UINT32_MAX ||
          (mp->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
         type = i;
   }
   if (type == UINT32_MAX)
      return -EINVAL;

   VkMemoryAllocateInfo ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = type,
   };
   if (vk->AllocateMemory(m->device, &ai, NULL, &m->dst_mem) != VK_SUCCESS ||
       vk->BindBufferMemory(m->device, m->dst_buf, m->dst_mem, 0) != VK_SUCCESS)
      return -EINVAL;

   VkCommandPoolCreateInfo pi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = 0,
   };
   if (vk->CreateCommandPool(m->device, &pi, NULL, &m->pool) != VK_SUCCESS)
      return -EINVAL;
   VkCommandBufferAllocateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = m->pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   if (vk->AllocateCommandBuffers(m->device, &ci, &m->cmd) != VK_SUCCESS)
      return -EINVAL;
   VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   if (vk->CreateFence(m->device, &fi, NULL, &m->fence) != VK_SUCCESS)
      return -EINVAL;
   vk->GetDeviceQueue(m->device, 0, 0, &m->queue);

   if (vk->MapMemory(m->device, m->dst_mem, 0, m->size, 0, ptr) != VK_SUCCESS)
      return -EINVAL;

   if (winq_dbg_enabled())
      fprintf(stderr, "[blobdbg] allocator: shadow copy ready res %u size %llu\n",
           m->res_id, (unsigned long long)m->size);
   return vkr_allocator_shadow_readback_locked(m);
}
#endif

int
vkr_allocator_resource_map(struct virgl_resource *res, void **map, uint64_t *out_size)
{
   if (!vkr_allocator_initialized) {
      if (vkr_allocator_init())
         return -EINVAL;
      vkr_allocator_initialized = true;
   }

   assert(vkr_allocator_initialized);

   struct vkr_opaque_fd_mem_info *mem_info = vkr_allocator_allocate_memory(res);
   if (!mem_info)
      return -EINVAL;

   void *ptr;
#ifdef _WIN32
   if (mem_info->shadow) {
      VIEW_LOCK();
      const int setup_ret = vkr_allocator_shadow_setup(mem_info, &ptr);
      VIEW_UNLOCK();
      if (setup_ret) {
         vkr_allocator_free_memory(mem_info);
         return -EINVAL;
      }
      *map = ptr;
      *out_size = mem_info->size;
      return 0;
   }
#endif
   if (mem_info->vk->MapMemory(mem_info->device, mem_info->device_memory, 0,
                               mem_info->size, 0, &ptr) != VK_SUCCESS) {
      vkr_allocator_free_memory(mem_info);
      return -EINVAL;
   }

   *map = ptr;
   *out_size = mem_info->size;

   return 0;
}

static struct vkr_opaque_fd_mem_info *
vkr_allocator_get_mem_info(struct virgl_resource *res)
{
   list_for_each_entry_safe (struct vkr_opaque_fd_mem_info, mem_info, &vkr_allocator.memories, head)
      if (mem_info->res_id == res->res_id)
         return mem_info;

   return NULL;
}

int
vkr_allocator_resource_unmap(struct virgl_resource *res)
{
   assert(vkr_allocator_initialized);

   struct vkr_opaque_fd_mem_info *mem_info = vkr_allocator_get_mem_info(res);
   if (!mem_info)
      return -EINVAL;

#ifdef _WIN32
   if (mem_info->shadow)
      mem_info->vk->UnmapMemory(mem_info->device, mem_info->dst_mem);
   else
#endif
   mem_info->vk->UnmapMemory(mem_info->device, mem_info->device_memory);

   vkr_allocator_free_memory(mem_info);

   return 0;
}

int
vkr_allocator_resource_readback(struct virgl_resource *res)
{
#ifdef _WIN32
   if (!vkr_allocator_initialized)
      return -EINVAL;
   struct vkr_opaque_fd_mem_info *mem_info = vkr_allocator_get_mem_info(res);
   if (!mem_info)
      return -EINVAL;
   if (!mem_info->shadow)
      return 0;
   return vkr_allocator_shadow_readback(mem_info);
#else
   (void)res;
   return 0;
#endif
}

static void *
vkr_allocator_cpu_view_create_locked(struct virgl_resource *res,
                                     void **map,
                                     uint64_t *out_size)
{
   if (!vkr_allocator_initialized) {
      if (vkr_allocator_init())
         return NULL;
      vkr_allocator_initialized = true;
   }

   struct vkr_opaque_fd_mem_info *mem_info = vkr_allocator_allocate_memory(res);
   if (!mem_info)
      return NULL;
   list_del(&mem_info->head);
   list_addtail(&mem_info->head, &vkr_allocator.cpu_views);

   void *ptr = NULL;
#ifdef _WIN32
   if (mem_info->shadow) {
      if (vkr_allocator_shadow_setup(mem_info, &ptr)) {
         vkr_allocator_free_memory(mem_info);
         return NULL;
      }
   } else
#endif
   if (mem_info->vk->MapMemory(mem_info->device, mem_info->device_memory, 0,
                               mem_info->size, 0, &ptr) != VK_SUCCESS) {
      vkr_allocator_free_memory(mem_info);
      return NULL;
   }

   if (winq_dbg_enabled())
      fprintf(stderr, "[importdbg] cpu view res %u: size %llu shadow %d\n", res->res_id,
              (unsigned long long)mem_info->size,
#ifdef _WIN32
              (int)mem_info->shadow
#else
              0
#endif
      );
   *map = ptr;
   *out_size = mem_info->size;
   return mem_info;
}

void *
vkr_allocator_cpu_view_create(struct virgl_resource *res, void **map, uint64_t *out_size)
{
   VIEW_LOCK();
   void *view = vkr_allocator_cpu_view_create_locked(res, map, out_size);
   VIEW_UNLOCK();
   return view;
}

#ifdef _WIN32
void *
vkr_allocator_cpu_view_create_win32(void *handle,
                                    const uint8_t *device_uuid,
                                    uint32_t memory_type_index,
                                    uint64_t size,
                                    void **map,
                                    uint64_t *out_size)
{
   VIEW_LOCK();
   struct vkr_opaque_fd_mem_info *mem_info = NULL;
   HANDLE dup_handle = NULL;

   if (!vkr_allocator_initialized) {
      if (vkr_allocator_init())
         goto fail;
      vkr_allocator_initialized = true;
   }

   uint32_t idx = VKR_ALLOCATOR_MAX_DEVICE_COUNT;
   for (uint32_t i = 0; i < vkr_allocator.device_count; i++) {
      if (!memcmp(vkr_allocator.device_uuids[i], device_uuid, VK_UUID_SIZE)) {
         idx = i;
         break;
      }
   }
   if (idx == VKR_ALLOCATOR_MAX_DEVICE_COUNT || !vkr_allocator.devices[idx] ||
       memory_type_index >= vkr_allocator.mem_props[idx].memoryTypeCount)
      goto fail;

   if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)handle, GetCurrentProcess(),
                        &dup_handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
      goto fail;

   struct vkr_dev_proc_table *vk = &vkr_allocator.proc_tables[idx];
   VkDevice dev_handle = vkr_allocator.devices[idx];
   const VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext =
         &(VkImportMemoryWin32HandleInfoKHR){
            .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
            .handle = dup_handle,
         },
      .allocationSize = size,
      .memoryTypeIndex = memory_type_index,
   };
   VkDeviceMemory mem_handle;
   VkResult r = vk->AllocateMemory(dev_handle, &alloc_info, NULL, &mem_handle);
   if (r != VK_SUCCESS) {
      if (winq_dbg_enabled())
         fprintf(stderr, "[importdbg] cpu view (win32): import failed %d\n", r);
      CloseHandle(dup_handle);
      goto fail;
   }
   /* the driver owns the handle once the import succeeded */

   mem_info = calloc(1, sizeof(*mem_info));
   if (!mem_info) {
      vk->FreeMemory(dev_handle, mem_handle, NULL);
      goto fail;
   }
   mem_info->vk = vk;
   mem_info->device = dev_handle;
   mem_info->device_memory = mem_handle;
   mem_info->res_id = 0;
   mem_info->size = size;
   mem_info->shadow = !(vkr_allocator.mem_props[idx].memoryTypes[memory_type_index]
                           .propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
   list_addtail(&mem_info->head, &vkr_allocator.cpu_views);

   void *ptr = NULL;
   if (mem_info->shadow) {
      if (vkr_allocator_shadow_setup(mem_info, &ptr)) {
         vkr_allocator_free_memory(mem_info);
         goto fail;
      }
   } else if (vk->MapMemory(dev_handle, mem_handle, 0, size, 0, &ptr) != VK_SUCCESS) {
      vkr_allocator_free_memory(mem_info);
      goto fail;
   }

   if (winq_dbg_enabled())
      fprintf(stderr, "[importdbg] cpu view (win32): size %llu shadow %d\n",
              (unsigned long long)size, (int)mem_info->shadow);
   VIEW_UNLOCK();
   *map = ptr;
   *out_size = size;
   return mem_info;

fail:
   VIEW_UNLOCK();
   return NULL;
}
#endif

int
vkr_allocator_cpu_view_refresh(void *view)
{
   struct vkr_opaque_fd_mem_info *mem_info = view;
   if (!vkr_allocator_initialized || !mem_info)
      return -EINVAL;
#ifdef _WIN32
   if (mem_info->shadow)
      return vkr_allocator_shadow_readback(mem_info);
#endif
   return 0;
}

void
vkr_allocator_cpu_view_destroy(void *view)
{
   if (!vkr_allocator_initialized || !view)
      return;
   VIEW_LOCK();
   list_for_each_entry_safe (struct vkr_opaque_fd_mem_info, mem_info, &vkr_allocator.cpu_views, head) {
      if (mem_info == view) {
         vkr_allocator_free_memory(mem_info);
         break;
      }
   }
   VIEW_UNLOCK();
}
