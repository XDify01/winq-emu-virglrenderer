/*
 * Copyright 2020 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "vkr_pipeline.h"

#include "vkr_pipeline_gen.h"
#include "winq_dbg.h"
#include <stdio.h>
#include <string.h>

/* WINQ_PIPE (see winq_dbg.h): change classic-render-pass graphics pipelines
 * to bisect which pipeline stage faults. The decoded create infos live in
 * the decoder's writable memory, so they are edited in place. */
static void
winq_pipe_edit(struct vn_command_vkCreateGraphicsPipelines *args)
{
   const unsigned flags = winq_pipe_flags();
   if ((!flags && !winq_dbg_enabled()) || !args->pCreateInfos)
      return;
   for (uint32_t i = 0; i < args->createInfoCount; i++) {
      VkGraphicsPipelineCreateInfo *info = (VkGraphicsPipelineCreateInfo *)&args->pCreateInfos[i];
      if (info->renderPass == VK_NULL_HANDLE)
         continue;
      if (winq_dbg_enabled()) {
         char chain[256];
         int n = snprintf(chain, sizeof(chain), "next");
         for (const VkBaseInStructure *p = info->pNext; p && n < 200; p = p->pNext)
            n += snprintf(chain + n, sizeof(chain) - n, " %d", (int)p->sType);
         const VkPipelineVertexInputStateCreateInfo *vi = info->pVertexInputState;
         fprintf(stderr,
                 "[drawdbg] pipeline flags 0x%x stages %u layout %p subpass %u %s | vertex "
                 "bindings %u attribs %u | dynamic %u | tess %d\n",
                 info->flags, info->stageCount, (void *)info->layout, info->subpass, chain,
                 vi ? vi->vertexBindingDescriptionCount : 0,
                 vi ? vi->vertexAttributeDescriptionCount : 0,
                 info->pDynamicState ? info->pDynamicState->dynamicStateCount : 0,
                 info->pTessellationState != NULL);
         for (uint32_t j = 0; j < info->stageCount; j++)
            fprintf(stderr, "[drawdbg]   stage 0x%x flags 0x%x entry %s next %d spec %d\n",
                    info->pStages[j].stage, info->pStages[j].flags,
                    info->pStages[j].pName ? info->pStages[j].pName : "?",
                    info->pStages[j].pNext ? (int)((const VkBaseInStructure *)info->pStages[j].pNext)->sType : 0,
                    info->pStages[j].pSpecializationInfo != NULL);
         fflush(stderr);
      }
      if (!flags)
         continue;
      if ((flags & WINQ_PIPE_DISCARD) && info->pRasterizationState)
         ((VkPipelineRasterizationStateCreateInfo *)info->pRasterizationState)
            ->rasterizerDiscardEnable = VK_TRUE;
      if ((flags & WINQ_PIPE_NOFRAG) && info->pStages) {
         VkPipelineShaderStageCreateInfo *st = (VkPipelineShaderStageCreateInfo *)info->pStages;
         for (uint32_t j = 0; j < info->stageCount; j++) {
            if (st[j].stage != VK_SHADER_STAGE_FRAGMENT_BIT)
               continue;
            st[j] = st[info->stageCount - 1];
            info->stageCount--;
            break;
         }
      }
      if ((flags & WINQ_PIPE_NOCOLOR) && info->pColorBlendState) {
         const VkPipelineColorBlendStateCreateInfo *cb = info->pColorBlendState;
         VkPipelineColorBlendAttachmentState *att =
            (VkPipelineColorBlendAttachmentState *)cb->pAttachments;
         for (uint32_t j = 0; att && j < cb->attachmentCount; j++)
            att[j].colorWriteMask = 0;
      }
      if ((flags & WINQ_PIPE_NODEPTH) && info->pDepthStencilState) {
         VkPipelineDepthStencilStateCreateInfo *ds =
            (VkPipelineDepthStencilStateCreateInfo *)info->pDepthStencilState;
         ds->depthTestEnable = VK_FALSE;
         ds->depthWriteEnable = VK_FALSE;
      }
      static int lines;
      if (lines < 20) {
         lines++;
         fprintf(stderr, "[pipedbg] edited render-pass pipeline: flags 0x%x stages %u\n", flags,
                 info->stageCount);
         fflush(stderr);
      }
   }
}

/* WINQ [dyndbg]: dump dynamic-rendering graphics pipelines (renderPass NULL)
 * before they reach the driver, to find what NVIDIA trips over. */
static void
winq_chain(char *buf, size_t n, const void *next)
{
   int o = snprintf(buf, n, "next");
   for (const VkBaseInStructure *p = next; p && o < (int)n - 16; p = p->pNext)
      o += snprintf(buf + o, n - o, " %d", (int)p->sType);
}

static mtx_t winq_dyn_mutex;

static void
winq_dyn_seen_init(void)
{
   mtx_init(&winq_dyn_mutex, mtx_plain);
}

static bool
winq_dyn_pipe_dump(const struct vkr_context *ctx,
                   const struct vn_command_vkCreateGraphicsPipelines *args)
{
   /* per-context cap, so other apps' pipelines can't use up the log */
   static struct { uint32_t ctx_id; int count; } seen[64];
   static once_flag seen_once = ONCE_FLAG_INIT;
   bool dumped = false;
   if (!winq_dbg_enabled() || !args->pCreateInfos)
      return false;
   call_once(&seen_once, winq_dyn_seen_init);
   int *pipes_p = NULL;
   mtx_lock(&winq_dyn_mutex);
   for (unsigned k = 0; k < 64; k++) {
      if (seen[k].ctx_id == ctx->ctx_id || !seen[k].ctx_id) {
         seen[k].ctx_id = ctx->ctx_id;
         pipes_p = &seen[k].count;
         break;
      }
   }
   mtx_unlock(&winq_dyn_mutex);
   if (!pipes_p || *pipes_p >= 8)
      return false;
   int pipes = *pipes_p;
   for (uint32_t i = 0; i < args->createInfoCount && pipes < 8; i++) {
      const VkGraphicsPipelineCreateInfo *info = &args->pCreateInfos[i];
      /* skip graphics-pipeline-library parts (DXVK etc.); only whole
       * dynamic-rendering pipelines are of interest */
      if (info->renderPass != VK_NULL_HANDLE ||
          vkr_find_struct(info->pNext,
                          VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) ||
          (info->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR))
         continue;
      pipes++;
      *pipes_p = pipes;
      dumped = true;
      char c[256];
      winq_chain(c, sizeof(c), info->pNext);
      fprintf(stderr,
              "[dyndbg] ctx %u pipeline %u/%u flags 0x%x stages %u layout %p base %p/%d %s\n",
              ctx->ctx_id, i,
              args->createInfoCount, info->flags, info->stageCount, (void *)info->layout,
              (void *)info->basePipelineHandle, info->basePipelineIndex, c);
      const VkPipelineRenderingCreateInfo *r =
         vkr_find_struct(info->pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
      if (r) {
         fprintf(stderr, "[dyndbg]   rendering: viewMask 0x%x colors %u (%p):", r->viewMask,
                 r->colorAttachmentCount, (const void *)r->pColorAttachmentFormats);
         for (uint32_t j = 0; r->pColorAttachmentFormats && j < r->colorAttachmentCount; j++)
            fprintf(stderr, " %d", (int)r->pColorAttachmentFormats[j]);
         fprintf(stderr, " depth %d stencil %d\n", (int)r->depthAttachmentFormat,
                 (int)r->stencilAttachmentFormat);
      } else {
         fprintf(stderr, "[dyndbg]   no VkPipelineRenderingCreateInfo\n");
      }
      for (uint32_t j = 0; info->pStages && j < info->stageCount; j++) {
         const VkPipelineShaderStageCreateInfo *st = &info->pStages[j];
         winq_chain(c, sizeof(c), st->pNext);
         fprintf(stderr, "[dyndbg]   stage 0x%x flags 0x%x module %p entry %s spec %p %s\n",
                 st->stage, st->flags, (void *)st->module, st->pName ? st->pName : "(null)",
                 (const void *)st->pSpecializationInfo, c);
      }
      const VkPipelineVertexInputStateCreateInfo *vi = info->pVertexInputState;
      const VkPipelineInputAssemblyStateCreateInfo *ia = info->pInputAssemblyState;
      const VkPipelineViewportStateCreateInfo *vp = info->pViewportState;
      const VkPipelineRasterizationStateCreateInfo *rs = info->pRasterizationState;
      const VkPipelineMultisampleStateCreateInfo *ms = info->pMultisampleState;
      const VkPipelineDepthStencilStateCreateInfo *ds = info->pDepthStencilState;
      const VkPipelineColorBlendStateCreateInfo *cb = info->pColorBlendState;
      const VkPipelineDynamicStateCreateInfo *dy = info->pDynamicState;
      fprintf(stderr,
              "[dyndbg]   vi %p (%u bind %u attr) ia %p (topo %d) tess %p vp %p (%u/%p "
              "%u/%p)\n",
              (const void *)vi, vi ? vi->vertexBindingDescriptionCount : 0,
              vi ? vi->vertexAttributeDescriptionCount : 0, (const void *)ia,
              ia ? (int)ia->topology : -1, (const void *)info->pTessellationState,
              (const void *)vp, vp ? vp->viewportCount : 0,
              vp ? (const void *)vp->pViewports : NULL, vp ? vp->scissorCount : 0,
              vp ? (const void *)vp->pScissors : NULL);
      if (rs) {
         winq_chain(c, sizeof(c), rs->pNext);
         fprintf(stderr, "[dyndbg]   rs discard %u poly %d cull 0x%x front %d %s\n",
                 rs->rasterizerDiscardEnable, (int)rs->polygonMode, rs->cullMode,
                 (int)rs->frontFace, c);
      }
      fprintf(stderr, "[dyndbg]   ms %p samples %d mask %p | ds %p", (const void *)ms,
              ms ? (int)ms->rasterizationSamples : 0, ms ? (const void *)ms->pSampleMask : NULL,
              (const void *)ds);
      if (ds)
         fprintf(stderr, " (test %u write %u op %d stencil %u)", ds->depthTestEnable,
                 ds->depthWriteEnable, (int)ds->depthCompareOp, ds->stencilTestEnable);
      fprintf(stderr, "\n");
      if (cb) {
         winq_chain(c, sizeof(c), cb->pNext);
         fprintf(stderr, "[dyndbg]   cb flags 0x%x logicOp %u attachments %u (%p) %s\n",
                 cb->flags, cb->logicOpEnable, cb->attachmentCount,
                 (const void *)cb->pAttachments, c);
      } else {
         fprintf(stderr, "[dyndbg]   cb (null)\n");
      }
      if (dy) {
         fprintf(stderr, "[dyndbg]   dynamic %u:", dy->dynamicStateCount);
         for (uint32_t j = 0; dy->pDynamicStates && j < dy->dynamicStateCount; j++)
            fprintf(stderr, " %d", (int)dy->pDynamicStates[j]);
         fprintf(stderr, "\n");
      }
      if (r && cb && cb->attachmentCount != r->colorAttachmentCount &&
          !(rs && rs->rasterizerDiscardEnable))
         fprintf(stderr, "[dyndbg]   MISMATCH: blend attachments %u vs colour formats %u\n",
                 cb->attachmentCount, r->colorAttachmentCount);
      fflush(stderr);
   }
   return dumped;
}

static void
vkr_dispatch_vkCreateShaderModule(struct vn_dispatch_context *dispatch,
                                  struct vn_command_vkCreateShaderModule *args)
{
   struct vkr_context *ctx = dispatch->data;

   /* Reject invalid codeSize.
    *
    * VkShaderModuleCreateInfo is unique in the Vulkan API (as of 2023-08-22).
    * Except in rare cases, (see the `altlen` attribute in vk.xml), for each
    * typed non-void array in Vulkan, the api specifies the array length as the
    * count of array elements. But VkShaderModuleCreateInfo has a typed array
    * (uint32_t *pCode) whose length (codeSize) is specified in bytes, not as
    * a count of uint32_t.
    *
    * Also, the Vulkan 1.3.261 spec seems confused about the size of `pCode`.
    * The spec says "codeSize is the size, in bytes, of the code pointed to by
    * pCode", and then later says "pCode must be a valid pointer to an array of
    * codeSize/4 uint32_t values".
    *
    * (FWIW, VkShaderCreateInfoEXT learned from this mistake and declared the
    * array to be typeless, `void *pCode`).
    *
    * The venus encoder/decoder believes the array size is `4 * (codeSize / 4)`
    * because the vk.xml says so. For example, if codeSize is 259, then venus
    * encodes/decodes only 256 bytes. But the native driver may try to read all
    * 259 bytes, leading to out-of-bound access. Prevent the oob access by
    * validating codeSize here.
    */
   if (args->pCreateInfo->codeSize % 4 != 0) {
      vkr_context_set_fatal(ctx);
      return;
   }

   struct vkr_shader_module *mod = vkr_shader_module_create_and_add(dispatch->data, args);
   if (winq_dbg_enabled()) {
      static int lines;
      if (lines < 256) {
         lines++;
         fprintf(stderr, "[dyndbg] ctx %u shader module %zu bytes -> %p ret %d\n", ctx->ctx_id,
                 (size_t)args->pCreateInfo->codeSize, (void *)mod, (int)args->ret);
         fflush(stderr);
      }
   }
}

static void
vkr_dispatch_vkDestroyShaderModule(struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkDestroyShaderModule *args)
{
   vkr_shader_module_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreatePipelineLayout(struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkCreatePipelineLayout *args)
{
   vkr_pipeline_layout_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyPipelineLayout(struct vn_dispatch_context *dispatch,
                                     struct vn_command_vkDestroyPipelineLayout *args)
{
   vkr_pipeline_layout_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreatePipelineCache(struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkCreatePipelineCache *args)
{
   vkr_pipeline_cache_create_and_add(dispatch->data, args);
}

static void
vkr_dispatch_vkDestroyPipelineCache(struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkDestroyPipelineCache *args)
{
   vkr_pipeline_cache_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkGetPipelineCacheData(UNUSED struct vn_dispatch_context *dispatch,
                                    struct vn_command_vkGetPipelineCacheData *args)
{
   TRACE_FUNC();
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetPipelineCacheData_args_handle(args);
   args->ret = vk->GetPipelineCacheData(args->device, args->pipelineCache,
                                        args->pDataSize, args->pData);
}

static void
vkr_dispatch_vkMergePipelineCaches(UNUSED struct vn_dispatch_context *dispatch,
                                   struct vn_command_vkMergePipelineCaches *args)
{
   TRACE_FUNC();
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkMergePipelineCaches_args_handle(args);
   args->ret = vk->MergePipelineCaches(args->device, args->dstCache, args->srcCacheCount,
                                       args->pSrcCaches);
}

/* A whole graphics pipeline whose shader stage has no module, no inline
 * VkShaderModuleCreateInfo and no module identifier is invalid, and the
 * NVIDIA driver crashes the whole process on it. Fail the call instead. */
static bool
winq_pipeline_stages_valid(const struct vn_command_vkCreateGraphicsPipelines *args)
{
   for (uint32_t i = 0; args->pCreateInfos && i < args->createInfoCount; i++) {
      const VkGraphicsPipelineCreateInfo *info = &args->pCreateInfos[i];
      if (info->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR)
         continue;
      for (uint32_t j = 0; info->pStages && j < info->stageCount; j++) {
         const VkPipelineShaderStageCreateInfo *st = &info->pStages[j];
         if (st->module != VK_NULL_HANDLE ||
             vkr_find_struct(st->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) ||
             vkr_find_struct(
                st->pNext,
                VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT))
            continue;
         static int lines;
         if (lines < 20) {
            lines++;
            fprintf(stderr,
                    "[pipedbg] pipeline %u stage 0x%x has no shader module; failing "
                    "vkCreateGraphicsPipelines (guest app passed VK_NULL_HANDLE?)\n",
                    i, st->stage);
            fflush(stderr);
         }
         return false;
      }
   }
   return true;
}

static void
vkr_dispatch_vkCreateGraphicsPipelines(struct vn_dispatch_context *dispatch,
                                       struct vn_command_vkCreateGraphicsPipelines *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct object_array arr;

   winq_pipe_edit(args);
   const bool dyn_dumped = winq_dyn_pipe_dump(ctx, args);
   if (!winq_pipeline_stages_valid(args)) {
      memset(args->pPipelines, 0, args->createInfoCount * sizeof(args->pPipelines[0]));
      args->ret = VK_ERROR_INVALID_SHADER_NV;
      return;
   }
   if (vkr_graphics_pipeline_create_array(ctx, args, &arr) < VK_SUCCESS) {
      if (dyn_dumped) {
         fprintf(stderr, "[dyndbg]   create failed (%d)\n", (int)args->ret);
         fflush(stderr);
      }
      return;
   }
   if (dyn_dumped) {
      fprintf(stderr, "[dyndbg]   created (%d)\n", (int)args->ret);
      fflush(stderr);
   }

   vkr_pipeline_add_array(ctx, dev, &arr, args->pPipelines);
}

static void
vkr_dispatch_vkCreateComputePipelines(struct vn_dispatch_context *dispatch,
                                      struct vn_command_vkCreateComputePipelines *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct object_array arr;

   if (vkr_compute_pipeline_create_array(ctx, args, &arr) < VK_SUCCESS)
      return;

   vkr_pipeline_add_array(ctx, dev, &arr, args->pPipelines);
}

static void
vkr_dispatch_vkDestroyPipeline(struct vn_dispatch_context *dispatch,
                               struct vn_command_vkDestroyPipeline *args)
{
   vkr_pipeline_destroy_and_remove(dispatch->data, args);
}

static void
vkr_dispatch_vkCreateRayTracingPipelinesKHR(
   struct vn_dispatch_context *dispatch,
   struct vn_command_vkCreateRayTracingPipelinesKHR *args)
{
   TRACE_FUNC();
   struct vkr_context *ctx = dispatch->data;
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct object_array arr;

   if (vkr_ray_tracing_pipeline_create_array(ctx, args, &arr) < VK_SUCCESS)
      return;

   vkr_pipeline_add_array(ctx, dev, &arr, args->pPipelines);
}

static void
vkr_dispatch_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR_args_handle(args);
   args->ret = vk->GetRayTracingCaptureReplayShaderGroupHandlesKHR(
      args->device, args->pipeline, args->firstGroup, args->groupCount, args->dataSize,
      args->pData);
}

static void
vkr_dispatch_vkGetRayTracingShaderGroupHandlesKHR(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRayTracingShaderGroupHandlesKHR *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRayTracingShaderGroupHandlesKHR_args_handle(args);
   args->ret = vk->GetRayTracingShaderGroupHandlesKHR(args->device, args->pipeline,
                                                      args->firstGroup, args->groupCount,
                                                      args->dataSize, args->pData);
}

static void
vkr_dispatch_vkGetRayTracingShaderGroupStackSizeKHR(
   UNUSED struct vn_dispatch_context *dispatch,
   struct vn_command_vkGetRayTracingShaderGroupStackSizeKHR *args)
{
   struct vkr_device *dev = vkr_device_from_handle(args->device);
   struct vn_device_proc_table *vk = &dev->proc_table;

   vn_replace_vkGetRayTracingShaderGroupStackSizeKHR_args_handle(args);
   args->ret = vk->GetRayTracingShaderGroupStackSizeKHR(args->device, args->pipeline,
                                                        args->group, args->groupShader);
}

void
vkr_context_init_shader_module_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateShaderModule = vkr_dispatch_vkCreateShaderModule;
   dispatch->dispatch_vkDestroyShaderModule = vkr_dispatch_vkDestroyShaderModule;
}

void
vkr_context_init_pipeline_layout_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreatePipelineLayout = vkr_dispatch_vkCreatePipelineLayout;
   dispatch->dispatch_vkDestroyPipelineLayout = vkr_dispatch_vkDestroyPipelineLayout;
}

void
vkr_context_init_pipeline_cache_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreatePipelineCache = vkr_dispatch_vkCreatePipelineCache;
   dispatch->dispatch_vkDestroyPipelineCache = vkr_dispatch_vkDestroyPipelineCache;
   dispatch->dispatch_vkGetPipelineCacheData = vkr_dispatch_vkGetPipelineCacheData;
   dispatch->dispatch_vkMergePipelineCaches = vkr_dispatch_vkMergePipelineCaches;
}

void
vkr_context_init_pipeline_dispatch(struct vkr_context *ctx)
{
   struct vn_dispatch_context *dispatch = &ctx->dispatch;

   dispatch->dispatch_vkCreateGraphicsPipelines = vkr_dispatch_vkCreateGraphicsPipelines;
   dispatch->dispatch_vkCreateComputePipelines = vkr_dispatch_vkCreateComputePipelines;
   dispatch->dispatch_vkDestroyPipeline = vkr_dispatch_vkDestroyPipeline;

   /* VK_KHR_ray_tracing_pipeline */
   dispatch->dispatch_vkCreateRayTracingPipelinesKHR =
      vkr_dispatch_vkCreateRayTracingPipelinesKHR;
   dispatch->dispatch_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR =
      vkr_dispatch_vkGetRayTracingCaptureReplayShaderGroupHandlesKHR;
   dispatch->dispatch_vkGetRayTracingShaderGroupHandlesKHR =
      vkr_dispatch_vkGetRayTracingShaderGroupHandlesKHR;
   dispatch->dispatch_vkGetRayTracingShaderGroupStackSizeKHR =
      vkr_dispatch_vkGetRayTracingShaderGroupStackSizeKHR;
}
