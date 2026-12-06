/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_render_pass.h"

#include "vkr_render_pass_gen.h"
#include "vkr_context.h"
#include "vkr_command_buffer.h"
#include "vkr_image.h"
#include "vkr_physical_device.h"
#include "winq_dbg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* WINQ_RP_NODEPTH=1: drop the depth attachment from every subpass of a
 * classic render pass (vkcube's), to test whether NVIDIA faults drawing to a
 * LINEAR colour attachment while a tiled depth buffer is bound. */
static void
winq_rp_edit(VkRenderPassCreateInfo *info)
{
   static int nodepth = -1;
   if (nodepth < 0) {
      const char *e = getenv("WINQ_RP_NODEPTH");
      nodepth = e && *e && *e != '0';
   }
   if (winq_dbg_enabled()) {
      for (uint32_t i = 0; i < info->attachmentCount; i++) {
         const VkAttachmentDescription *a = &info->pAttachments[i];
         fprintf(stderr,
                 "[drawdbg] render pass attachment %u fmt %d samples %u load %d store %d "
                 "layout %d -> %d\n",
                 i, (int)a->format, (unsigned)a->samples, (int)a->loadOp, (int)a->storeOp,
                 (int)a->initialLayout, (int)a->finalLayout);
      }
      fflush(stderr);
   }
   if (!nodepth)
      return;
   for (uint32_t i = 0; i < info->subpassCount; i++) {
      VkSubpassDescription *sp = (VkSubpassDescription *)&info->pSubpasses[i];
      if (sp->pDepthStencilAttachment) {
         sp->pDepthStencilAttachment = NULL;
         fprintf(stderr, "[drawdbg] dropped depth attachment from subpass %u\n", i);
         fflush(stderr);
      }
   }
}

#ifdef _WIN32
/* ---- LINEAR colour shadow (WINQ_LINEAR_SHADOW, see winq_dbg.h) ----
 *
 * NVIDIA faults on any draw into a LINEAR colour attachment while a tiled
 * depth attachment is bound.  Guest swapchain images are LINEAR on the host
 * (exported/imported memory), so vkcube's colour+depth render pass crashes.
 * For such framebuffers each LINEAR colour attachment is swapped for a tiled
 * shadow image; the render pass draws into the shadow and the command
 * buffer copies shadow -> LINEAR image at end (and LINEAR -> shadow at begin
 * when the attachment is loaded). */

static bool
winq_shadow_log(int *lines, int cap)
{
   if (!winq_dbg_enabled() || *lines >= cap)
      return false;
   (*lines)++;
   return true;
}

static bool
winq_format_is_depth(VkFormat f)
{
   return f >= VK_FORMAT_D16_UNORM && f <= VK_FORMAT_D32_SFLOAT_S8_UINT;
}

static void
winq_rp_store(struct vkr_render_pass *pass,
              uint32_t count,
              const VkAttachmentDescription *a1,
              const VkAttachmentDescription2 *a2,
              bool has_depth)
{
   if (!pass || count > VKR_WINQ_MAX_SHADOW)
      return;
   pass->winq_valid = true;
   pass->winq_has_depth = has_depth;
   pass->winq_count = count;
   for (uint32_t i = 0; i < count; i++) {
      struct vkr_winq_rp_attachment *d = &pass->winq_att[i];
      if (a1) {
         *d = (struct vkr_winq_rp_attachment){ a1[i].format,  a1[i].samples,
                                               a1[i].loadOp,  a1[i].storeOp,
                                               a1[i].initialLayout, a1[i].finalLayout };
      } else {
         *d = (struct vkr_winq_rp_attachment){ a2[i].format,  a2[i].samples,
                                               a2[i].loadOp,  a2[i].storeOp,
                                               a2[i].initialLayout, a2[i].finalLayout };
      }
   }
}

static void
winq_destroy_shadow(struct vkr_device *dev, struct vkr_winq_fb_shadow *s)
{
   struct vn_device_proc_table *vk = &dev->proc_table;
   VkDevice device = dev->base.handle.device;
   if (s->view)
      vk->DestroyImageView(device, s->view, NULL);
   if (s->image)
      vk->DestroyImage(device, s->image, NULL);
   if (s->mem)
      vk->FreeMemory(device, s->mem, NULL);
   memset(s, 0, sizeof(*s));
}

void
vkr_framebuffer_winq_release(struct vkr_device *dev, struct vkr_framebuffer *fb)
{
   if (!fb)
      return;
   for (uint32_t i = 0; i < fb->winq_count; i++)
      winq_destroy_shadow(dev, &fb->winq_shadow[i]);
   fb->winq_count = 0;
}

static bool
winq_create_shadow(struct vkr_device *dev,
                   const struct vkr_winq_view_params *v,
                   uint32_t index,
                   struct vkr_winq_fb_shadow *s)
{
   struct vn_device_proc_table *vk = &dev->proc_table;
   VkDevice device = dev->base.handle.device;
   const struct vkr_winq_image_params *im = &v->img;

   memset(s, 0, sizeof(*s));
   s->index = index;
   s->linear = v->image;
   s->mip = v->range.baseMipLevel;
   s->layer = v->range.baseArrayLayer;
   s->layers = v->range.layerCount == VK_REMAINING_ARRAY_LAYERS
                  ? im->layers - v->range.baseArrayLayer
                  : v->range.layerCount;
   s->extent.width = MAX2(im->extent.width >> s->mip, 1u);
   s->extent.height = MAX2(im->extent.height >> s->mip, 1u);

   const VkImageCreateFlags keep_flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
                                         VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
   const VkImageCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .flags = im->flags & keep_flags,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = im->format,
      .extent = { s->extent.width, s->extent.height, 1 },
      .mipLevels = 1,
      .arrayLayers = s->layers,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               (im->usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT),
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VkResult r = vk->CreateImage(device, &info, NULL, &s->image);
   if (r != VK_SUCCESS)
      goto fail;

   VkMemoryRequirements req;
   vk->GetImageMemoryRequirements(device, s->image, &req);
   const VkPhysicalDeviceMemoryProperties *mp = &dev->physical_device->memory_properties;
   int best = -1, best_score = -1;
   for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
      if (!(req.memoryTypeBits & (1u << i)))
         continue;
      const VkMemoryPropertyFlags f = mp->memoryTypes[i].propertyFlags;
      const int score = ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? 2 : 0) +
                        ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? 0 : 1);
      if (score > best_score) {
         best = (int)i;
         best_score = score;
      }
   }
   if (best < 0) {
      r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      goto fail;
   }
   const VkMemoryAllocateInfo alloc = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = (uint32_t)best,
   };
   r = vk->AllocateMemory(device, &alloc, NULL, &s->mem);
   if (r != VK_SUCCESS)
      goto fail;
   r = vk->BindImageMemory(device, s->image, s->mem, 0);
   if (r != VK_SUCCESS)
      goto fail;

   const VkImageViewCreateInfo vinfo = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = s->image,
      .viewType = v->type,
      .format = v->format,
      .components = v->components,
      .subresourceRange = {
         .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
         .baseMipLevel = 0,
         .levelCount = 1,
         .baseArrayLayer = 0,
         .layerCount = s->layers,
      },
   };
   r = vk->CreateImageView(device, &vinfo, NULL, &s->view);
   if (r != VK_SUCCESS)
      goto fail;

   static int create_lines;
   if (winq_shadow_log(&create_lines, 24)) {
      fprintf(stderr,
              "[shadowdbg] attachment %u: LINEAR image %p fmt %d %ux%u mip %u layers %u+%u "
              "-> tiled shadow %p (mem type %d, %llu bytes)\n",
              index, (void *)s->linear, (int)im->format, s->extent.width,
              s->extent.height, s->mip, s->layer, s->layers, (void *)s->image, best,
              (unsigned long long)req.size);
      fflush(stderr);
   }
   return true;

fail:
   fprintf(stderr, "[shadowdbg] shadow for attachment %u failed (%d), using LINEAR image\n",
           index, (int)r);
   fflush(stderr);
   winq_destroy_shadow(dev, s);
   return false;
}

/* which framebuffer attachments need a shadow (guest handles in info) */
static uint32_t
winq_plan_shadows(const VkFramebufferCreateInfo *info,
                  const struct vkr_winq_view_params **views)
{
   const int mode = winq_linear_shadow_mode();
   if (!mode || !info || (info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) ||
       !info->pAttachments)
      return 0;
   struct vkr_render_pass *rp = vkr_render_pass_from_handle(info->renderPass);
   if (!rp || !rp->winq_valid || rp->winq_count != info->attachmentCount)
      return 0;
   if (mode == 1 && !rp->winq_has_depth)
      return 0;

   uint32_t n = 0;
   for (uint32_t i = 0; i < info->attachmentCount; i++) {
      views[i] = NULL;
      struct vkr_image_view *view = vkr_image_view_from_handle(info->pAttachments[i]);
      if (!view || !view->winq.valid)
         continue;
      const struct vkr_winq_view_params *v = &view->winq;
      if (v->img.tiling != VK_IMAGE_TILING_LINEAR || v->img.type != VK_IMAGE_TYPE_2D ||
          v->img.samples != VK_SAMPLE_COUNT_1_BIT || winq_format_is_depth(v->img.format) ||
          winq_format_is_depth(rp->winq_att[i].format) ||
          !(v->range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) ||
          (v->type != VK_IMAGE_VIEW_TYPE_2D && v->type != VK_IMAGE_VIEW_TYPE_2D_ARRAY))
         continue;
      views[i] = v;
      n++;
   }
   return n;
}

static VkImageMemoryBarrier
winq_barrier(VkImage image,
             VkImageLayout from,
             VkImageLayout to,
             uint32_t mip,
             uint32_t layer,
             uint32_t layers)
{
   return (VkImageMemoryBarrier){
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, layers },
   };
}

static void
winq_emit_barriers(struct vkr_command_buffer *cmd,
                   uint32_t count,
                   const VkImageMemoryBarrier *barriers)
{
   const VkMemoryBarrier mb = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
   };
   cmd->device->proc_table.CmdPipelineBarrier(
      cmd->base.handle.command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, count, barriers);
}

static VkImageCopy
winq_copy_region(const struct vkr_winq_fb_shadow *s, const VkRect2D *area, bool to_shadow)
{
   const int32_t x = MIN2(area->offset.x, (int32_t)s->extent.width);
   const int32_t y = MIN2(area->offset.y, (int32_t)s->extent.height);
   const uint32_t w = MIN2(area->extent.width, s->extent.width - (uint32_t)x);
   const uint32_t h = MIN2(area->extent.height, s->extent.height - (uint32_t)y);
   const VkImageSubresourceLayers sh = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, s->layers };
   const VkImageSubresourceLayers li = { VK_IMAGE_ASPECT_COLOR_BIT, s->mip, s->layer,
                                         s->layers };
   return (VkImageCopy){
      .srcSubresource = to_shadow ? li : sh,
      .srcOffset = { x, y, 0 },
      .dstSubresource = to_shadow ? sh : li,
      .dstOffset = { x, y, 0 },
      .extent = { w, h, 1 },
   };
}

/* records the copies/transitions that put each shadow in its starting layout:
 * load[i] copies the LINEAR image (in layout[i]) into the shadow first */
static void
winq_shadow_prepare(struct vkr_command_buffer *cmd,
                    uint32_t count,
                    struct vkr_winq_fb_shadow *const *sh,
                    const VkImageLayout *layout,
                    const bool *load,
                    const VkRect2D *area)
{
   struct vn_device_proc_table *vk = &cmd->device->proc_table;
   VkCommandBuffer handle = cmd->base.handle.command_buffer;
   VkImageMemoryBarrier pre[2 * VKR_WINQ_MAX_SHADOW], post[2 * VKR_WINQ_MAX_SHADOW];
   uint32_t npre = 0, npost = 0;

   for (uint32_t i = 0; i < count; i++) {
      const struct vkr_winq_fb_shadow *s = sh[i];
      if (load[i]) {
         pre[npre++] = winq_barrier(s->image, VK_IMAGE_LAYOUT_UNDEFINED,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, s->layers);
         pre[npre++] = winq_barrier(s->linear, layout[i],
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->mip, s->layer,
                                    s->layers);
         post[npost++] = winq_barrier(s->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      layout[i], 0, 0, s->layers);
         post[npost++] = winq_barrier(s->linear, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      layout[i], s->mip, s->layer, s->layers);
      } else if (layout[i] != VK_IMAGE_LAYOUT_UNDEFINED) {
         pre[npre++] =
            winq_barrier(s->image, VK_IMAGE_LAYOUT_UNDEFINED, layout[i], 0, 0, s->layers);
      }
   }

   /* always: orders the previous frame's shadow -> LINEAR copy before this
    * pass writes the shadow again */
   winq_emit_barriers(cmd, npre, pre);
   if (npost) {
      for (uint32_t i = 0; i < count; i++) {
         if (!load[i])
            continue;
         const VkImageCopy region = winq_copy_region(sh[i], area, true);
         vk->CmdCopyImage(handle, sh[i]->linear, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          sh[i]->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      }
      winq_emit_barriers(cmd, npost, post);
   }
}

void
vkr_winq_shadow_begin(struct vkr_command_buffer *cmd, const VkRenderPassBeginInfo *info)
{
   struct vkr_winq_shadow_pass *pass = &cmd->winq_pass;
   pass->count = 0;
   pass->suspending = false;
   if (!info)
      return;
   struct vkr_framebuffer *fb = vkr_framebuffer_from_handle(info->framebuffer);
   struct vkr_render_pass *rp = vkr_render_pass_from_handle(info->renderPass);
   if (!fb || !fb->winq_count || !rp || !rp->winq_valid)
      return;

   bool load[VKR_WINQ_MAX_SHADOW] = { false };
   uint32_t n = 0;
   pass->area = info->renderArea;
   for (uint32_t i = 0; i < fb->winq_count; i++) {
      struct vkr_winq_fb_shadow *s = &fb->winq_shadow[i];
      if (s->index >= rp->winq_count)
         continue;
      const struct vkr_winq_rp_attachment *a = &rp->winq_att[s->index];
      pass->sh[n] = s;
      pass->initial[n] = a->initial;
      pass->final[n] = a->final;
      pass->store[n] = a->store == VK_ATTACHMENT_STORE_OP_STORE;
      load[n] = a->load == VK_ATTACHMENT_LOAD_OP_LOAD &&
                a->initial != VK_IMAGE_LAYOUT_UNDEFINED;
      n++;
   }
   pass->count = n;
   winq_shadow_prepare(cmd, n, pass->sh, pass->initial, load, &pass->area);

   static int begin_lines;
   if (winq_shadow_log(&begin_lines, 8)) {
      fprintf(stderr, "[shadowdbg] begin render pass: %u shadow(s), area %d,%d %ux%u\n", n,
              info->renderArea.offset.x, info->renderArea.offset.y,
              info->renderArea.extent.width, info->renderArea.extent.height);
      fflush(stderr);
   }
}

void
vkr_winq_shadow_end(struct vkr_command_buffer *cmd)
{
   struct vkr_winq_shadow_pass *pass = &cmd->winq_pass;
   const uint32_t count = pass->count;
   pass->count = 0;
   if (!count || pass->suspending)
      return;

   struct vn_device_proc_table *vk = &cmd->device->proc_table;
   VkCommandBuffer handle = cmd->base.handle.command_buffer;
   VkImageMemoryBarrier pre[2 * VKR_WINQ_MAX_SHADOW], post[VKR_WINQ_MAX_SHADOW];
   uint32_t npre = 0, npost = 0, ncopy = 0;

   for (uint32_t i = 0; i < count; i++) {
      const struct vkr_winq_fb_shadow *s = pass->sh[i];
      if (pass->final[i] == VK_IMAGE_LAYOUT_UNDEFINED)
         continue;
      const bool full = pass->area.offset.x == 0 && pass->area.offset.y == 0 &&
                        pass->area.extent.width >= s->extent.width &&
                        pass->area.extent.height >= s->extent.height;
      /* the LINEAR image was never an attachment, so it is still in the
       * layout it had at begin */
      const VkImageLayout from = full ? VK_IMAGE_LAYOUT_UNDEFINED : pass->initial[i];
      if (!pass->store[i]) {
         /* not stored (DONT_CARE / NONE): leave the LINEAR contents, only do
          * the render pass's layout change */
         if (pass->final[i] != pass->initial[i])
            pre[npre++] = winq_barrier(s->linear, pass->initial[i], pass->final[i], s->mip,
                                       s->layer, s->layers);
         continue;
      }
      ncopy++;
      pre[npre++] = winq_barrier(s->image, pass->final[i],
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 0, s->layers);
      pre[npre++] = winq_barrier(s->linear, from, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 s->mip, s->layer, s->layers);
      post[npost++] = winq_barrier(s->linear, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   pass->final[i], s->mip, s->layer, s->layers);
   }
   if (!npre)
      return;

   winq_emit_barriers(cmd, npre, pre);
   for (uint32_t i = 0; i < count; i++) {
      if (!pass->store[i] || pass->final[i] == VK_IMAGE_LAYOUT_UNDEFINED)
         continue;
      const struct vkr_winq_fb_shadow *s = pass->sh[i];
      const VkImageCopy region = winq_copy_region(s, &pass->area, false);
      vk->CmdCopyImage(handle, s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->linear,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
   }
   if (npost)
      winq_emit_barriers(cmd, npost, post);

   static int end_lines;
   if (winq_shadow_log(&end_lines, 8)) {
      fprintf(stderr, "[shadowdbg] end: copied %u shadow(s) to LINEAR\n", ncopy);
      fflush(stderr);
   }
}

/* ---- dynamic rendering ----
 * The views come with each vkCmdBeginRendering, so the shadow lives on the
 * LINEAR image view, made on first use. Layouts don't change across dynamic
 * rendering: the LINEAR image stays in the attachment's imageLayout. */

void
vkr_image_view_winq_release(struct vkr_device *dev, struct vkr_image_view *view)
{
   if (!view || !view->winq_shadow)
      return;
   winq_destroy_shadow(dev, view->winq_shadow);
   free(view->winq_shadow);
   view->winq_shadow = NULL;
}

static struct vkr_winq_fb_shadow *
winq_view_shadow(struct vkr_device *dev, struct vkr_image_view *view)
{
   if (view->winq_shadow)
      return view->winq_shadow;
   const struct vkr_winq_view_params *v = &view->winq;
   if (!v->valid || v->img.tiling != VK_IMAGE_TILING_LINEAR ||
       v->img.type != VK_IMAGE_TYPE_2D || v->img.samples != VK_SAMPLE_COUNT_1_BIT ||
       winq_format_is_depth(v->img.format) ||
       !(v->range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) ||
       (v->type != VK_IMAGE_VIEW_TYPE_2D && v->type != VK_IMAGE_VIEW_TYPE_2D_ARRAY))
      return NULL;
   struct vkr_winq_fb_shadow *s = calloc(1, sizeof(*s));
   if (!s)
      return NULL;
   if (!winq_create_shadow(dev, v, 0, s)) {
      free(s);
      return NULL;
   }
   view->winq_shadow = s;
   return s;
}

void
vkr_winq_rendering_begin(struct vkr_command_buffer *cmd, const VkRenderingInfo *info)
{
   struct vkr_winq_shadow_pass *pass = &cmd->winq_pass;
   pass->count = 0;
   pass->suspending = false;
   const int mode = winq_linear_shadow_mode();
   if (!mode || !info || !info->colorAttachmentCount || !info->pColorAttachments)
      return;
   const bool depth = (info->pDepthAttachment && info->pDepthAttachment->imageView) ||
                      (info->pStencilAttachment && info->pStencilAttachment->imageView);
   if (mode == 1 && !depth)
      return;

   bool load[VKR_WINQ_MAX_SHADOW] = { false };
   uint32_t n = 0;
   for (uint32_t i = 0; i < info->colorAttachmentCount && n < VKR_WINQ_MAX_SHADOW; i++) {
      const VkRenderingAttachmentInfo *a = &info->pColorAttachments[i];
      struct vkr_image_view *view = vkr_image_view_from_handle(a->imageView);
      if (!view)
         continue;
      struct vkr_winq_fb_shadow *s = winq_view_shadow(cmd->device, view);
      if (!s)
         continue;
      pass->sh[n] = s;
      pass->color[n] = i;
      pass->initial[n] = a->imageLayout;
      pass->final[n] = a->imageLayout;
      pass->store[n] = a->storeOp == VK_ATTACHMENT_STORE_OP_STORE;
      load[n] = a->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
                a->imageLayout != VK_IMAGE_LAYOUT_UNDEFINED;
      n++;
   }
   if (!n)
      return;
   pass->count = n;
   pass->area = info->renderArea;
   pass->suspending = info->flags & VK_RENDERING_SUSPENDING_BIT;

   /* a resumed pass continues in the shadow as it was left */
   if (!(info->flags & VK_RENDERING_RESUMING_BIT))
      winq_shadow_prepare(cmd, n, pass->sh, pass->initial, load, &pass->area);

   static int lines;
   if (winq_shadow_log(&lines, 8)) {
      fprintf(stderr,
              "[shadowdbg] begin rendering: %u shadow(s), area %d,%d %ux%u flags 0x%x\n", n,
              info->renderArea.offset.x, info->renderArea.offset.y,
              info->renderArea.extent.width, info->renderArea.extent.height, info->flags);
      fflush(stderr);
   }
}

void
vkr_winq_rendering_substitute(struct vkr_command_buffer *cmd, const VkRenderingInfo *info)
{
   const struct vkr_winq_shadow_pass *pass = &cmd->winq_pass;
   VkRenderingAttachmentInfo *atts = (VkRenderingAttachmentInfo *)info->pColorAttachments;
   for (uint32_t i = 0; i < pass->count; i++)
      atts[pass->color[i]].imageView = pass->sh[i]->view;
}
#endif /* _WIN32 */

static void
vkr_dispatch_vkCreateRenderPass(struct vn_dispatch_context *dispatch,
                                struct vn_command_vkCreateRenderPass *args)
{
   ((struct vkr_context *)dispatch->data)->winq_classic_rp = true;
   winq_rp_edit((VkRenderPassCreateInfo *)args->pCreateInfo);
   struct vkr_render_pass *pass = vkr_render_pass_create_and_add(dispatch->data, args);
#ifdef _WIN32
   const VkRenderPassCreateInfo *info = args->pCreateInfo;
   if (pass && info) {
      bool depth = false;
      for (uint32_t i = 0; i < info->subpassCount; i++) {
         const VkAttachmentReference *d = info->pSubpasses[i].pDepthStencilAttachment;
         if (d && d->attachment != VK_ATTACHMENT_UNUSED)
            depth = true;
      }
      winq_rp_store(pass, info->attachmentCount, info->pAttachments, NULL, depth);
   }
#else
   (void)pass;
#endif
}

static void
vkr_dispatch_vkCreateRenderPass2(struct vn_dispatch_context *dispatch,
                                 struct vn_command_vkCreateRenderPass2 *args)
{
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   struct vkr_render_pass *pass = vkr_context_alloc_object(
      ctx, sizeof(*pass), VK_OBJECT_TYPE_RENDER_PASS, args->pRenderPass);
   if (!pass) {
      args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }

   vn_replace_vkCreateRenderPass2_args_handle(args);
   args->ret = vk->CreateRenderPass2(args->device, args->pCreateInfo, NULL,
                                     &pass->base.handle.render_pass);
   if (args->ret != VK_SUCCESS) {
      free(pass);
      return;
   }

#ifdef _WIN32
   {
      const VkRenderPassCreateInfo2 *info = args->pCreateInfo;
      bool depth = false;
      for (uint32_t i = 0; i < info->subpassCount; i++) {
         const VkAttachmentReference2 *d = info->pSubpasses[i].pDepthStencilAttachment;
         if (d && d->attachment != VK_ATTACHMENT_UNUSED)
            depth = true;
      }
      winq_rp_store(pass, info->attachmentCount, NULL, info->pAttachments, depth);
   }
#endif

   vkr_device_add_object(ctx, dev, &pass->base);
}

static void
vkr_dispatch_vkDestroyRenderPass(struct vn_dispatch_context *dispatch,
                                 struct vn_command_vkDestroyRenderPass *args)
{
   vkr_render_pass_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetRenderAreaGranularity(UNUSED struct vn_dispatch_context *dispatch,
                                        struct vn_command_vkGetRenderAreaGranularity *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRenderAreaGranularity_args_handle(args);
   vk->GetRenderAreaGranularity(args->device, args->renderPass, args->pGranularity);
}

static void
vkr_dispatch_vkGetRenderingAreaGranularity(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRenderingAreaGranularity *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRenderingAreaGranularity_args_handle(args);
   vk->GetRenderingAreaGranularity(args->device, args->pRenderingAreaInfo,
                                   args->pGranularity);
}

static void
vkr_dispatch_vkCreateFramebuffer(struct vn_dispatch_context *dispatch,
                                 struct vn_command_vkCreateFramebuffer *args)
{
#ifdef _WIN32
   struct vkr_context *ctx = dispatch->data;
   VkFramebufferCreateInfo *info = (VkFramebufferCreateInfo *)args->pCreateInfo;
   const struct vkr_winq_view_params *views[VKR_WINQ_MAX_SHADOW];
   const uint32_t planned = winq_plan_shadows(info, views);
   if (!planned) {
      vkr_framebuffer_create_and_add(ctx, args);
      return;
   }

   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;
   struct vkr_framebuffer *fb = vkr_context_alloc_object(
      ctx, sizeof(*fb), VK_OBJECT_TYPE_FRAMEBUFFER, args->pFramebuffer);
   if (!fb) {
      args->ret = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }

   vn_replace_vkCreateFramebuffer_args_handle(args);

   VkImageView *attachments = (VkImageView *)info->pAttachments;
   for (uint32_t i = 0; i < info->attachmentCount; i++) {
      if (!views[i])
         continue;
      struct vkr_winq_fb_shadow *s = &fb->winq_shadow[fb->winq_count];
      if (!winq_create_shadow(dev, views[i], i, s))
         continue;
      attachments[i] = s->view;
      fb->winq_count++;
   }

   args->ret = vk->CreateFramebuffer(args->device, info, NULL,
                                     &fb->base.handle.framebuffer);
   if (args->ret != VK_SUCCESS) {
      vkr_framebuffer_winq_release(dev, fb);
      free(fb);
      return;
   }

   vkr_device_add_object(ctx, dev, &fb->base);
#else
   vkr_framebuffer_create_and_add(dispatch->data, args);
#endif
}

static void
vkr_dispatch_vkDestroyFramebuffer(struct vn_dispatch_context *dispatch,
                                  struct vn_command_vkDestroyFramebuffer *args)
{
#ifdef _WIN32
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vkr_framebuffer *fb = vkr_framebuffer_from_handle(args->framebuffer);
   if (!fb)
      return;
   vkr_framebuffer_destroy_driver_handle(ctx, args);
   vkr_framebuffer_winq_release(dev, fb);
   vkr_device_remove_object(ctx, dev, &fb->base);
#else
   vkr_framebuffer_destroy_and_remove(dispatch->data, args);
#endif
}

void
vkr_context_init_render_pass_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateRenderPass = vkr_dispatch_vkCreateRenderPass;
   dispatch->dispatch_vkCreateRenderPass2 = vkr_dispatch_vkCreateRenderPass2;
   dispatch->dispatch_vkDestroyRenderPass = vkr_dispatch_vkDestroyRenderPass;
   dispatch->dispatch_vkGetRenderAreaGranularity =
      vkr_dispatch_vkGetRenderAreaGranularity;
   dispatch->dispatch_vkGetRenderingAreaGranularity =
      vkr_dispatch_vkGetRenderingAreaGranularity;
}

void
vkr_context_init_framebuffer_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateFramebuffer = vkr_dispatch_vkCreateFramebuffer;
   dispatch->dispatch_vkDestroyFramebuffer = vkr_dispatch_vkDestroyFramebuffer;
}
