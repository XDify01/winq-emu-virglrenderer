/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_DEVICE_MEMORY_H
#define VKR_DEVICE_MEMORY_H

#include "vkr_common.h"

struct gbm_bo;

struct vkr_device_memory {
   struct vkr_object base;

   struct vkr_device *device;

   bool might_export;

   uint32_t property_flags;
   uint32_t valid_fd_types;

   /* gbm bo backing non-external mappable memory */
   struct gbm_bo *gbm_bo;

   /* udmabuf backing non-external mappable memory */
   int udmabuf_fd;

   uint64_t allocation_size;
   uint32_t memory_type_index;

   /* allocated with VkMemoryDedicatedAllocateInfo naming an image/buffer */
   bool dedicated;

   bool exported;

#ifdef _WIN32
   /* WINQ: set when a Win32 import from another GPU was replaced by a local
    * host-visible allocation kept in sync on the CPU (see
    * vkr_device_memory_win32_sync_mirrors). */
   void *winq_mirror;
   bool winq_imported;
   /* image bound to this memory, and, for an import, the image the exporter
    * bound to its memory */
   struct vkr_winq_image_params winq_bound;
   struct vkr_winq_image_params winq_exporter_img;
#endif
};
VKR_DEFINE_OBJECT_CAST(device_memory, VK_OBJECT_TYPE_DEVICE_MEMORY, VkDeviceMemory)

void
vkr_context_init_device_memory_dispatch(struct vkr_context *ctx);

void
vkr_device_memory_release(struct vkr_device_memory *mem);

bool
vkr_device_memory_export_blob(struct vkr_device_memory *mem,
                              uint64_t blob_size,
                              uint32_t blob_flags,
                              struct virgl_context_blob *out_blob);

#ifdef _WIN32
/* Record the image bound to mem (and, if exported, in its export entry). */
void
vkr_device_memory_win32_note_bind(struct vkr_device_memory *mem,
                                  const struct vkr_winq_image_params *img);

/* Copy cross-GPU mirrors to/from their exporter's memory. Call before a
 * queue submit on dev. */
void
vkr_device_memory_win32_sync_mirrors(struct vkr_device *dev);
#else
static inline void
vkr_device_memory_win32_sync_mirrors(UNUSED struct vkr_device *dev)
{
}
#endif

#endif /* VKR_DEVICE_MEMORY_H */
