/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_image.h"

#include "vkr_image_gen.h"
#include "vkr_device.h"
#include "vkr_physical_device.h"
#include "vkr_device_memory.h"
#include "winq_dbg.h"
#include "vkr_render_pass.h"
#include <inttypes.h>
#include <stdio.h>

#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif

#ifdef _WIN32
static bool
winq_is_depth_stencil(VkFormat f)
{
   switch (f) {
   case VK_FORMAT_D16_UNORM:
   case VK_FORMAT_X8_D24_UNORM_PACK32:
   case VK_FORMAT_D32_SFLOAT:
   case VK_FORMAT_S8_UINT:
   case VK_FORMAT_D16_UNORM_S8_UINT:
   case VK_FORMAT_D24_UNORM_S8_UINT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return true;
   default:
      return false;
   }
}

/* WINQ_LINEAR_COLOR: see winq_dbg.h */
static void
winq_maybe_force_linear(struct vkr_device *dev, VkImageCreateInfo *info)
{
   if (info->tiling != VK_IMAGE_TILING_OPTIMAL || info->imageType != VK_IMAGE_TYPE_2D ||
       info->mipLevels != 1 || info->arrayLayers != 1 ||
       info->samples != VK_SAMPLE_COUNT_1_BIT || winq_is_depth_stencil(info->format) ||
       (info->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) ||
       (info->flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) ||
       info->extent.width < 64 || info->extent.height < 64)
      return;

   struct vkr_physical_device *pdev = dev->physical_device;
   VkImageFormatProperties props;
   if (pdev->proc_table.GetPhysicalDeviceImageFormatProperties(
          pdev->base.handle.physical_device, info->format, info->imageType,
          VK_IMAGE_TILING_LINEAR, info->usage, info->flags, &props) != VK_SUCCESS ||
       props.maxExtent.width < info->extent.width ||
       props.maxExtent.height < info->extent.height)
      return;

   info->tiling = VK_IMAGE_TILING_LINEAR;

   static int lines;
   if (winq_dbg_enabled() && lines < 100) {
      lines++;
      fprintf(stderr, "[binddbg] forced LINEAR: %ux%u fmt %d usage 0x%x flags 0x%x\n",
              info->extent.width, info->extent.height, (int)info->format, info->usage,
              info->flags);
      fflush(stderr);
   }
}
#endif

static void
vkr_dispatch_vkCreateImage(struct vn_dispatch_context *dispatch,
                           struct vn_command_vkCreateImage *args)
{
   /* XXX If VkExternalMemoryImageCreateInfo is chained by the app, all is
    * good.  If it is not chained, we might still bind an external memory to
    * the image, because vkr_dispatch_vkAllocateMemory makes any HOST_VISIBLE
    * memory external.  That is a spec violation.
    *
    * The discussions in vkr_dispatch_vkCreateBuffer are applicable to both
    * buffers and images.  Additionally, drivers usually use
    * VkExternalMemoryImageCreateInfo to pick a well-defined image layout for
    * interoperability with foreign queues.  However, a well-defined layout
    * might not exist for some images.  When it does, it might still require a
    * dedicated allocation or might have a degraded performance.
    *
    * On the other hand, binding an external memory to an image created
    * without VkExternalMemoryImageCreateInfo usually works.  Yes, it will
    * explode if the external memory is accessed by foreign queues due to the
    * lack of a well-defined image layout.  But we never end up in that
    * situation because the app does not consider the memory external.
    */

#ifdef _WIN32
   /*
    * Strip VK_EXT_image_drm_format_modifier pNext structs before the host
    * ICD sees them: the Windows ICD doesn't understand modifiers. Coerce
    * tiling=LINEAR so the layout matches what we'll report back through
    * vkGetImageDrmFormatModifierPropertiesEXT. LINEAR is the only modifier
    * we synthesize.
    */
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   bool shim_linear = false;
   if (dev->physical_device->dma_buf_shim_active) {
      VkImageCreateInfo *info = (VkImageCreateInfo *)args->pCreateInfo;
      VkBaseInStructure *prev = (VkBaseInStructure *)info;
      while (prev->pNext) {
         VkStructureType t = prev->pNext->sType;
         if (t == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT ||
             t == VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT) {
            prev->pNext = prev->pNext->pNext;
            shim_linear = true;
         } else {
            prev = (VkBaseInStructure *)prev->pNext;
         }
      }
      if (shim_linear) {
         /* Guest set tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT along
          * with the stripped modifier pNext. Without the pNext that tiling
          * value is invalid. We honor DRM_FORMAT_MOD_LINEAR by coercing to
          * TILING_LINEAR so the host ICD allocates genuinely row-major
          * memory. Cross-process dma-buf consumers (Wayland compositors,
          * Chromium's VaapiVideoDecoder GL import) need the backing pixels
          * to match what they'll interpret as LINEAR — any other tiling
          * produces garbage output even if vkCreateImage itself succeeds. */
         info->tiling = winq_external_tiling_optimal() ? VK_IMAGE_TILING_OPTIMAL
                                                       : VK_IMAGE_TILING_LINEAR;
         if (winq_dbg_enabled())
            fprintf(stderr, "[importdbg] venus: shared image %ux%u format %d created %s\n",
                    info->extent.width, info->extent.height, (int)info->format,
                    info->tiling == VK_IMAGE_TILING_OPTIMAL ? "OPTIMAL" : "LINEAR");
      }
   }
#endif

#ifdef _WIN32
   if (winq_linear_color())
      winq_maybe_force_linear(dev, (VkImageCreateInfo *)args->pCreateInfo);
#endif

#ifdef _WIN32
   /* An image the guest made without VkExternalMemoryImageCreateInfo can
    * still be bound to memory imported from another context (Venera's
    * swapchain images alias DXVK's D3D11 textures this way). NVIDIA's
    * Windows driver then faults writing through a NULL GPU address. Make
    * such images external on the host so the import is legal. */
   VkExternalMemoryImageCreateInfo winq_ext_info;
   {
      VkImageCreateInfo *info = (VkImageCreateInfo *)args->pCreateInfo;
      const int mode = winq_image_external_mode();
      const bool want =
         mode == 2 ? (info->imageType == VK_IMAGE_TYPE_2D &&
                      info->samples == VK_SAMPLE_COUNT_1_BIT &&
                      !winq_is_depth_stencil(info->format) &&
                      !(info->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT))
         : mode == 1 ? !!(info->flags & VK_IMAGE_CREATE_ALIAS_BIT)
         : mode == 3 ? (info->tiling == VK_IMAGE_TILING_LINEAR &&
                        !(info->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)))
         : false;
      if (want &&
          !vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO)) {
         winq_ext_info = (VkExternalMemoryImageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .pNext = info->pNext,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
         };
         info->pNext = &winq_ext_info;
         static int lines;
         if (winq_dbg_enabled() && lines < 100) {
            lines++;
            fprintf(stderr, "[binddbg] made external: %ux%u fmt %d %s usage 0x%x flags 0x%x\n",
                    info->extent.width, info->extent.height, (int)info->format,
                    info->tiling == VK_IMAGE_TILING_LINEAR ? "LINEAR" : "OPTIMAL",
                    info->usage, info->flags);
            fflush(stderr);
         }
      }
   }
#endif

   struct vkr_image *img = vkr_image_create_and_add(dispatch->data, args);
#ifdef _WIN32
   if (img && shim_linear)
      img->dma_buf_shim_linear = true;
   if (img) {
      const VkImageCreateInfo *info = args->pCreateInfo;
      const VkExternalMemoryImageCreateInfo *ext =
         vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
      const bool external = ext && ext->handleTypes;
      img->winq = (struct vkr_winq_image_params){
         .valid = true,
         .external = external,
         .type = info->imageType,
         .format = info->format,
         .extent = info->extent,
         /* vkr_win32_shim forces external images LINEAR on the host */
         .tiling = (external && !winq_external_tiling_optimal()) ? VK_IMAGE_TILING_LINEAR
                                                                 : info->tiling,
         .usage = info->usage,
         .flags = info->flags,
         .mips = info->mipLevels,
         .layers = info->arrayLayers,
         .samples = info->samples,
      };
   }
#else
   (void)img;
#endif
}

static void
vkr_dispatch_vkDestroyImage(struct vn_dispatch_context *dispatch,
                            struct vn_command_vkDestroyImage *args)
{
   vkr_image_destroy_and_remove(dispatch->data, args);
}

#ifdef _WIN32
/* WINQ_DEPTH_DEVICE_ONLY: drop host-visible memory types from an OPTIMAL
 * depth/stencil image's requirements, so it can't land in memory that
 * vkAllocateMemory force-exports as OPAQUE_WIN32. */
static void
winq_depth_reqs(struct vkr_device *dev, const struct vkr_image *img, VkMemoryRequirements *reqs)
{
   if (!img || !reqs || !img->winq.valid || img->winq.tiling != VK_IMAGE_TILING_OPTIMAL ||
       !(img->winq.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
      return;
   const VkPhysicalDeviceMemoryProperties *props = &dev->physical_device->memory_properties;
   uint32_t hv = 0;
   for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
      if (props->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
         hv |= 1u << i;
   }
   const uint32_t before = reqs->memoryTypeBits;
   const bool mask = winq_depth_device_only_enabled() && (before & ~hv);
   if (mask)
      reqs->memoryTypeBits = before & ~hv;
   if (winq_dbg_enabled()) {
      static int lines;
      if (lines < 50) {
         lines++;
         fprintf(stderr,
                 "[depthdbg] depth image %p %ux%u fmt %d types 0x%x (host-visible 0x%x) -> "
                 "0x%x%s\n",
                 (const void *)img, img->winq.extent.width, img->winq.extent.height,
                 (int)img->winq.format, before, hv, reqs->memoryTypeBits,
                 mask ? " masked" : "");
         fflush(stderr);
      }
   }
}
#endif

static void
vkr_dispatch_vkGetImageMemoryRequirements(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

#ifdef _WIN32
   const struct vkr_image *img = vkr_image_from_handle(args->image);
#endif
   vn_replace_vkGetImageMemoryRequirements_args_handle(args);
   vk->GetImageMemoryRequirements(args->device, args->image, args->pMemoryRequirements);
#ifdef _WIN32
   winq_depth_reqs(dev, img, args->pMemoryRequirements);
#endif
}

static void
vkr_dispatch_vkGetImageMemoryRequirements2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageMemoryRequirements2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

#ifdef _WIN32
   const struct vkr_image *img = vkr_image_from_handle(args->pInfo->image);
#endif
   vn_replace_vkGetImageMemoryRequirements2_args_handle(args);
   vk->GetImageMemoryRequirements2(args->device, args->pInfo, args->pMemoryRequirements);
#ifdef _WIN32
   winq_depth_reqs(dev, img, &args->pMemoryRequirements->memoryRequirements);
#endif
}

static void
vkr_dispatch_vkGetImageSparseMemoryRequirements(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSparseMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSparseMemoryRequirements_args_handle(args);
   vk->GetImageSparseMemoryRequirements(args->device, args->image,
                                        args->pSparseMemoryRequirementCount,
                                        args->pSparseMemoryRequirements);
}

static void
vkr_dispatch_vkGetImageSparseMemoryRequirements2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSparseMemoryRequirements2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetImageSparseMemoryRequirements2_args_handle(args);
   vk->GetImageSparseMemoryRequirements2(args->device, args->pInfo,
                                         args->pSparseMemoryRequirementCount,
                                         args->pSparseMemoryRequirements);
}

#ifdef _WIN32
static void
winq_fmt_params(char *buf, size_t n, const struct vkr_winq_image_params *p)
{
   if (!p->valid) {
      snprintf(buf, n, "(unknown)");
      return;
   }
   snprintf(buf, n, "%ux%u fmt %d %s usage 0x%x flags 0x%x mips %u layers %u samples %u ext %d",
            p->extent.width, p->extent.height, (int)p->format,
            p->tiling == VK_IMAGE_TILING_LINEAR ? "LINEAR" : "OPTIMAL", p->usage, p->flags,
            p->mips, p->layers, p->samples, (int)p->external);
}

/* WINQ: log an image bound to imported or exported memory: its create
 * params and requirements against the memory, and, for an import, against
 * the image the exporting context bound to the same memory. Two images
 * sharing memory with different OPTIMAL params can disagree on layout or
 * compression, which can lose the device.
 */
static void
winq_bind_note(struct vkr_device *dev,
               const struct vkr_image *img,
               struct vkr_device_memory *mem,
               VkDeviceSize offset,
               VkResult ret)
{
   if (!winq_dbg_enabled() || !img || !mem)
      return;

   vkr_device_memory_win32_note_bind(mem, &img->winq);

   const bool depth = img->winq.valid &&
                      (img->winq.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   if (!depth && !img->winq.external && !mem->winq_imported && !mem->exported &&
       !mem->winq_mirror)
      return;

   static int lines;
   if (lines >= 300)
      return;
   lines++;

   VkMemoryRequirements reqs = { 0 };
   dev->proc_table.GetImageMemoryRequirements(dev->base.handle.device,
                                              img->base.handle.image, &reqs);
   const bool too_small = offset + reqs.size > mem->allocation_size;
   const bool bad_type = !(reqs.memoryTypeBits & (1u << mem->memory_type_index));

   char mine[192], theirs[192];
   winq_fmt_params(mine, sizeof(mine), &img->winq);
   const struct vkr_winq_image_params *e = &mem->winq_exporter_img;
   bool mismatch = false;
   if (mem->winq_imported && e->valid) {
      mismatch = e->format != img->winq.format || e->tiling != img->winq.tiling ||
                 e->usage != img->winq.usage || e->flags != img->winq.flags ||
                 e->extent.width != img->winq.extent.width ||
                 e->extent.height != img->winq.extent.height ||
                 e->mips != img->winq.mips || e->layers != img->winq.layers ||
                 e->samples != img->winq.samples;
   }
   winq_fmt_params(theirs, sizeof(theirs), e);

   fprintf(stderr,
           "[binddbg] image %p %s | needs size %" PRIu64 " align %" PRIu64 " types 0x%x | mem "
           "size %" PRIu64 " off %" PRIu64 " type %u props 0x%x %s%s%s%s | ret %d%s%s%s\n",
           (const void *)img, mine, (uint64_t)reqs.size, (uint64_t)reqs.alignment, reqs.memoryTypeBits,
           (uint64_t)mem->allocation_size, (uint64_t)offset, mem->memory_type_index,
           mem->property_flags,
           mem->winq_imported ? "imported" : "local", mem->exported ? " exported" : "",
           mem->winq_mirror ? " mirrored" : "", mem->dedicated ? " dedicated" : "", (int)ret,
           too_small ? " TOO-SMALL" : "", bad_type ? " BAD-TYPE" : "",
           mismatch ? " PARAM-MISMATCH" : "");
   if (mem->winq_imported)
      fprintf(stderr, "[binddbg]   exporter's image %s\n", theirs);
   fflush(stderr);
}
#endif

static void
vkr_dispatch_vkBindImageMemory(UNUSED struct vn_dispatch_context *dispatch,
                               struct vn_command_vkBindImageMemory *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;
#ifdef _WIN32
   const struct vkr_image *img = vkr_image_from_handle(args->image);
   struct vkr_device_memory *mem = vkr_device_memory_from_handle(args->memory);
   const VkDeviceSize offset = args->memoryOffset;
#endif

   vn_replace_vkBindImageMemory_args_handle(args);
   args->ret =
      vk->BindImageMemory(args->device, args->image, args->memory, args->memoryOffset);
#ifdef _WIN32
   winq_bind_note(dev, img, mem, offset, args->ret);
#endif
}

static void
vkr_dispatch_vkBindImageMemory2(UNUSED struct vn_dispatch_context *dispatch,
                                struct vn_command_vkBindImageMemory2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;
#ifdef _WIN32
#define WINQ_BIND_LOG_MAX 16
   const struct vkr_image *imgs[WINQ_BIND_LOG_MAX] = { 0 };
   struct vkr_device_memory *mems[WINQ_BIND_LOG_MAX] = { 0 };
   VkDeviceSize offsets[WINQ_BIND_LOG_MAX] = { 0 };
   const uint32_t n = MIN2(args->bindInfoCount, WINQ_BIND_LOG_MAX);
   if (winq_dbg_enabled()) {
      for (uint32_t i = 0; i < n; i++) {
         imgs[i] = vkr_image_from_handle(args->pBindInfos[i].image);
         mems[i] = vkr_device_memory_from_handle(args->pBindInfos[i].memory);
         offsets[i] = args->pBindInfos[i].memoryOffset;
      }
   }
#endif

   vn_replace_vkBindImageMemory2_args_handle(args);
   args->ret = vk->BindImageMemory2(args->device, args->bindInfoCount, args->pBindInfos);
#ifdef _WIN32
   for (uint32_t i = 0; i < n; i++)
      winq_bind_note(dev, imgs[i], mems[i], offsets[i], args->ret);
#endif
}

static void
vkr_dispatch_vkGetImageSubresourceLayout(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSubresourceLayout *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

#ifdef _WIN32
   /* For shim images (host-side tiling=LINEAR, guest thinks tiling=MODIFIER),
    * translate the guest's MEMORY_PLANE_0_BIT_EXT aspect (valid only for
    * MODIFIER tiling per spec) to COLOR_BIT (what the host's LINEAR image
    * understands). Forward the call to the host so the returned rowPitch is
    * what the ICD actually laid out — any synthesized row pitch we invented
    * would mismatch the real memory and produce garbled pixels in external
    * consumers (Wayland compositors, ANGLE dma-buf import).
    */
   struct vkr_image *img = vkr_image_from_handle(args->image);
   VkImageSubresource shim_sub;
   if (img && img->dma_buf_shim_linear && args->pSubresource) {
      shim_sub = *args->pSubresource;
      if (shim_sub.aspectMask & VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT)
         shim_sub.aspectMask =
            (shim_sub.aspectMask & ~VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT) |
            VK_IMAGE_ASPECT_COLOR_BIT;
      args->pSubresource = &shim_sub;
   }
#endif

   vn_replace_vkGetImageSubresourceLayout_args_handle(args);
   vk->GetImageSubresourceLayout(args->device, args->image, args->pSubresource,
                                 args->pLayout);
}

static void
vkr_dispatch_vkGetImageSubresourceLayout2(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageSubresourceLayout2 *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

#ifdef _WIN32
   /* Mirror of the non-2 path: translate MEMORY_PLANE_0_BIT_EXT → COLOR_BIT
    * for shim-LINEAR images so the host ICD can service the query on its
    * actually-LINEAR backing. */
   struct vkr_image *img = vkr_image_from_handle(args->image);
   VkImageSubresource2 shim_sub;
   if (img && img->dma_buf_shim_linear && args->pSubresource) {
      shim_sub = *args->pSubresource;
      if (shim_sub.imageSubresource.aspectMask &
          VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT)
         shim_sub.imageSubresource.aspectMask =
            (shim_sub.imageSubresource.aspectMask &
             ~VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT) |
            VK_IMAGE_ASPECT_COLOR_BIT;
      args->pSubresource = &shim_sub;
   }
#endif

   vn_replace_vkGetImageSubresourceLayout2_args_handle(args);
   vk->GetImageSubresourceLayout2(args->device, args->image, args->pSubresource,
                                  args->pLayout);
}

static void
vkr_dispatch_vkGetDeviceImageSubresourceLayout(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetDeviceImageSubresourceLayout *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceImageSubresourceLayout_args_handle(args);
   vk->GetDeviceImageSubresourceLayout(args->device, args->pInfo, args->pLayout);
}

static void
vkr_dispatch_vkGetImageDrmFormatModifierPropertiesEXT(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetImageDrmFormatModifierPropertiesEXT *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

#ifdef _WIN32
   /*
    * The Windows ICD doesn't implement this entry point (extension is
    * synthesized by vkr). Every image created through the shim was forced
    * to LINEAR, so answer LINEAR without calling the host.
    */
   if (dev->physical_device->dma_buf_shim_active) {
      args->pProperties->drmFormatModifier = DRM_FORMAT_MOD_LINEAR;
      args->ret = VK_SUCCESS;
      return;
   }
#endif

   vn_replace_vkGetImageDrmFormatModifierPropertiesEXT_args_handle(args);
   args->ret = vk->GetImageDrmFormatModifierPropertiesEXT(args->device, args->image,
                                                          args->pProperties);
}

static void
vkr_dispatch_vkCreateImageView(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkCreateImageView *args)
{
#ifdef _WIN32
   /* keep the view params (guest handles still in args) for the LINEAR
    * colour shadow in vkr_render_pass.c */
   struct vkr_winq_view_params p = { 0 };
   const VkImageViewCreateInfo *vi = args->pCreateInfo;
   struct vkr_image *img = vi ? vkr_image_from_handle(vi->image) : NULL;
   if (img && img->winq.valid) {
      p = (struct vkr_winq_view_params){
         .valid = true,
         .image = img->base.handle.image,
         .img = img->winq,
         .type = vi->viewType,
         .format = vi->format,
         .components = vi->components,
         .range = vi->subresourceRange,
      };
   }
   struct vkr_image_view *view = vkr_image_view_create_and_add(dispatch->data, args);
   if (view)
      view->winq = p;
#else
   vkr_image_view_create_and_add(dispatch->data, args);
#endif
}

static void
vkr_dispatch_vkDestroyImageView(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkDestroyImageView *args)
{
#ifdef _WIN32
   vkr_image_view_winq_release(vkr_device_from_handle(args->device),
                               vkr_image_view_from_handle(args->imageView));
#endif
   vkr_image_view_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateSampler(struct vn_dispatch_context *dispatch,
                             struct vn_command_vkCreateSampler *args)
{
   vkr_sampler_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroySampler(struct vn_dispatch_context *dispatch,
                              struct vn_command_vkDestroySampler *args)
{
   vkr_sampler_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateSamplerYcbcrConversion(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkCreateSamplerYcbcrConversion *args)
{
   vkr_sampler_ycbcr_conversion_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroySamplerYcbcrConversion(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkDestroySamplerYcbcrConversion *args)
{
   vkr_sampler_ycbcr_conversion_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetDeviceImageMemoryRequirements(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetDeviceImageMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceImageMemoryRequirements_args_handle(args);
   vk->GetDeviceImageMemoryRequirements(args->device, args->pInfo,
                                        args->pMemoryRequirements);
}

static void
vkr_dispatch_vkGetDeviceImageSparseMemoryRequirements(
   UNUSED struct vn_dispatch_context *ctx,
   struct vn_command_vkGetDeviceImageSparseMemoryRequirements *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetDeviceImageSparseMemoryRequirements_args_handle(args);
   vk->GetDeviceImageSparseMemoryRequirements(args->device, args->pInfo,
                                              args->pSparseMemoryRequirementCount,
                                              args->pSparseMemoryRequirements);
}

void
vkr_context_init_image_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateImage = vkr_dispatch_vkCreateImage;
   dispatch->dispatch_vkDestroyImage = vkr_dispatch_vkDestroyImage;
   dispatch->dispatch_vkGetImageMemoryRequirements =
      vkr_dispatch_vkGetImageMemoryRequirements;
   dispatch->dispatch_vkGetImageMemoryRequirements2 =
      vkr_dispatch_vkGetImageMemoryRequirements2;
   dispatch->dispatch_vkGetImageSparseMemoryRequirements =
      vkr_dispatch_vkGetImageSparseMemoryRequirements;
   dispatch->dispatch_vkGetImageSparseMemoryRequirements2 =
      vkr_dispatch_vkGetImageSparseMemoryRequirements2;
   dispatch->dispatch_vkBindImageMemory = vkr_dispatch_vkBindImageMemory;
   dispatch->dispatch_vkBindImageMemory2 = vkr_dispatch_vkBindImageMemory2;
   dispatch->dispatch_vkGetImageSubresourceLayout =
      vkr_dispatch_vkGetImageSubresourceLayout;
   dispatch->dispatch_vkGetImageSubresourceLayout2 =
      vkr_dispatch_vkGetImageSubresourceLayout2;
   dispatch->dispatch_vkGetDeviceImageSubresourceLayout =
      vkr_dispatch_vkGetDeviceImageSubresourceLayout;

   dispatch->dispatch_vkGetImageDrmFormatModifierPropertiesEXT =
      vkr_dispatch_vkGetImageDrmFormatModifierPropertiesEXT;
   dispatch->dispatch_vkGetDeviceImageMemoryRequirements =
      vkr_dispatch_vkGetDeviceImageMemoryRequirements;
   dispatch->dispatch_vkGetDeviceImageSparseMemoryRequirements =
      vkr_dispatch_vkGetDeviceImageSparseMemoryRequirements;
}

void
vkr_context_init_image_view_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateImageView = vkr_dispatch_vkCreateImageView;
   dispatch->dispatch_vkDestroyImageView = vkr_dispatch_vkDestroyImageView;
}

void
vkr_context_init_sampler_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateSampler = vkr_dispatch_vkCreateSampler;
   dispatch->dispatch_vkDestroySampler = vkr_dispatch_vkDestroySampler;
}

void
vkr_context_init_sampler_ycbcr_conversion_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateSamplerYcbcrConversion =
      vkr_dispatch_vkCreateSamplerYcbcrConversion;
   dispatch->dispatch_vkDestroySamplerYcbcrConversion =
      vkr_dispatch_vkDestroySamplerYcbcrConversion;
}
