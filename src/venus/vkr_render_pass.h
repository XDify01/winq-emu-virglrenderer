/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VKR_RENDER_PASS_H
#define VKR_RENDER_PASS_H

#include "vkr_common.h"

struct vkr_winq_rp_attachment {
   VkFormat format;
   VkSampleCountFlagBits samples;
   VkAttachmentLoadOp load;
   VkAttachmentStoreOp store;
   VkImageLayout initial;
   VkImageLayout final;
};

struct vkr_render_pass {
   struct vkr_object base;
#ifdef _WIN32
   bool winq_valid;
   bool winq_has_depth;
   uint32_t winq_count;
   struct vkr_winq_rp_attachment winq_att[VKR_WINQ_MAX_SHADOW];
#endif
};
VKR_DEFINE_OBJECT_CAST(render_pass, VK_OBJECT_TYPE_RENDER_PASS, VkRenderPass)

struct vkr_winq_fb_shadow {
   uint32_t index; /* framebuffer attachment */
   VkImage linear; /* guest's LINEAR image (host handle) */
   VkImage image;  /* tiled shadow */
   VkDeviceMemory mem;
   VkImageView view;
   VkExtent2D extent;
   uint32_t mip, layer, layers;
};

struct vkr_framebuffer {
   struct vkr_object base;
#ifdef _WIN32
   uint32_t winq_count;
   struct vkr_winq_fb_shadow winq_shadow[VKR_WINQ_MAX_SHADOW];
#endif
};
VKR_DEFINE_OBJECT_CAST(framebuffer, VK_OBJECT_TYPE_FRAMEBUFFER, VkFramebuffer)

void
vkr_context_init_render_pass_dispatch(struct vkr_context *ctx);

void
vkr_context_init_framebuffer_dispatch(struct vkr_context *ctx);

#ifdef _WIN32
struct vkr_command_buffer;

void
vkr_framebuffer_winq_release(struct vkr_device *dev, struct vkr_framebuffer *fb);

/* call before the host vkCmdBeginRenderPass(2), with guest handles */
void
vkr_winq_shadow_begin(struct vkr_command_buffer *cmd, const VkRenderPassBeginInfo *info);

/* call after the host vkCmdEndRenderPass(2) / vkCmdEndRendering */
void
vkr_winq_shadow_end(struct vkr_command_buffer *cmd);

struct vkr_image_view;

void
vkr_image_view_winq_release(struct vkr_device *dev, struct vkr_image_view *view);

/* dynamic rendering: call before handle replacement (guest handles) */
void
vkr_winq_rendering_begin(struct vkr_command_buffer *cmd, const VkRenderingInfo *info);

/* dynamic rendering: call after handle replacement, before the host call */
void
vkr_winq_rendering_substitute(struct vkr_command_buffer *cmd, const VkRenderingInfo *info);
#endif

#endif /* VKR_RENDER_PASS_H */
