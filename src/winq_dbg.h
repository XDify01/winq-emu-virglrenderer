/* WINQ: debug prints, off unless WINQ_VIRGL_DEBUG is set (non-zero). */
#ifndef WINQ_DBG_H
#define WINQ_DBG_H

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static inline bool
winq_dbg_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0) {
      const char *e = getenv("WINQ_VIRGL_DEBUG");
      enabled = e && *e && *e != '0';
   }
   return enabled;
}

/* WINQ: WINQ_EXTERNAL_TILING=optimal makes Venus create shared (exported)
 * images with OPTIMAL tiling and vrend import them into GL with
 * GL_OPTIMAL_TILING_EXT. Default is LINEAR on both sides. Both sides must
 * agree, so they read the same variable. */
static inline bool
winq_external_tiling_optimal(void)
{
   static int optimal = -1;
   if (optimal < 0) {
      const char *e = getenv("WINQ_EXTERNAL_TILING");
      optimal = e && (e[0] == 'o' || e[0] == 'O');
   }
   return optimal;
}

/* WINQ_LINEAR_COLOR=1: create plain 2D colour images LINEAR on the host
 * when the GPU allows it, so images shared between guest contexts without
 * external-memory create info (D3D11 shared textures) get one layout on
 * both sides. A diagnostic switch. */
static inline bool
winq_linear_color(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("WINQ_LINEAR_COLOR");
      on = e && *e && *e != '0';
   }
   return on;
}

/* WINQ: WINQ_IMAGE_EXTERNAL picks which images the host creates as
 * external (OPAQUE_WIN32) when the guest chained no
 * VkExternalMemoryImageCreateInfo. 0 = none, 1 = images with ALIAS_BIT
 * (swapchain images that alias another context's memory), 2 = every
 * single-sample 2D color image. Any value other than "alias"/"all"/"1"/"2"
 * means none. */
static inline int
winq_image_external_mode(void)
{
   static int mode = -1;
   if (mode < 0) {
      const char *e = getenv("WINQ_IMAGE_EXTERNAL");
      if (!e || !*e)
         mode = 0;
      else if (!strcmp(e, "all") || !strcmp(e, "2"))
         mode = 2;
      else if (!strcmp(e, "alias") || !strcmp(e, "1"))
         mode = 1;
      else if (!strcmp(e, "texture") || !strcmp(e, "3"))
         mode = 3;
      else
         mode = 0;
   }
   return mode;
}

/* WINQ: WINQ_CMD_TRACE=1 keeps the last Venus commands each context
 * decoded and prints them when that context's device is lost.
 * WINQ_SUBMIT_SYNC=1 waits (up to 2 s) after every queue submit so a
 * device loss is pinned to the submit that caused it. */
static inline bool
winq_cmd_trace_enabled(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("WINQ_CMD_TRACE");
      on = e && *e && *e != '0';
   }
   return on;
}

static inline bool
winq_submit_sync_enabled(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("WINQ_SUBMIT_SYNC");
      on = e && *e && *e != '0';
   }
   return on;
}

/* WINQ: log every Vulkan call that reports VK_ERROR_DEVICE_LOST (-4), with
 * the context and GPU, so the first loss can be told from the fallout. */
#include <stdio.h>
static inline void
winq_log_lost(const char *what, int result, unsigned ctx_id, const char *ctx_name,
              const char *gpu)
{
   static int count;
   if (result != -4 || !winq_dbg_enabled() || count >= 50)
      return;
   count++;
   fprintf(stderr, "[lostdbg] %s -> VK_ERROR_DEVICE_LOST ctx %u (%s) gpu \"%s\"\n", what,
           ctx_id, ctx_name ? ctx_name : "?", gpu ? gpu : "?");
   fflush(stderr);
}

/* WINQ: WINQ_SUBMIT_DEBUG=1 logs every guest queue submit (counts only). */
static inline bool
winq_submit_dbg_enabled(void)
{
   static int enabled = -1;
   if (enabled < 0) {
      const char *e = getenv("WINQ_SUBMIT_DEBUG");
      enabled = e && *e && *e != '0';
   }
   return enabled;
}


/* WINQ_SKIP: bisect a device loss by dropping GPU work.
 *   draw: drop vkCmdDraw/DrawIndexed of 36 vertices, 1 instance (vkcube's cube)
 *   rp:   drop whole render passes whose render area is 500x500 (vkcube's window)
 */
static inline int
winq_skip_mode(void)
{
   static int mode = -1;
   if (mode < 0) {
      const char *e = getenv("WINQ_SKIP");
      mode = 0;
      if (e && !strcmp(e, "draw"))
         mode = 1;
      else if (e && !strcmp(e, "rp"))
         mode = 2;
      else if (e && !strcmp(e, "desc"))
         mode = 3;
   }
   return mode;
}

/* WINQ_DEPTH_DEVICE_ONLY=1: keep OPTIMAL depth/stencil images off
 * host-visible memory types (those get a forced OPAQUE_WIN32 export). */
static inline bool
winq_depth_device_only_enabled(void)
{
   static int on = -1;
   if (on < 0) {
      const char *e = getenv("WINQ_DEPTH_DEVICE_ONLY");
      on = e && *e && *e != '0';
   }
   return on;
}


/* WINQ_PIPE: comma list applied to graphics pipelines that use a classic
 * VkRenderPass (vkcube; DXVK uses dynamic rendering):
 *   discard  rasterizer discard (vertex stage only)
 *   nofrag   drop the fragment shader
 *   nocolor  color write mask 0
 *   nodepth  depth test and depth write off
 */
#define WINQ_PIPE_DISCARD 1u
#define WINQ_PIPE_NOFRAG 2u
#define WINQ_PIPE_NOCOLOR 4u
#define WINQ_PIPE_NODEPTH 8u
static inline unsigned
winq_pipe_flags(void)
{
   static int flags = -1;
   if (flags < 0) {
      const char *e = getenv("WINQ_PIPE");
      flags = 0;
      if (e) {
         if (strstr(e, "discard"))
            flags |= WINQ_PIPE_DISCARD;
         if (strstr(e, "nofrag"))
            flags |= WINQ_PIPE_NOFRAG;
         if (strstr(e, "nocolor"))
            flags |= WINQ_PIPE_NOCOLOR;
         if (strstr(e, "nodepth"))
            flags |= WINQ_PIPE_NODEPTH;
      }
   }
   return (unsigned)flags;
}


/* WINQ_LINEAR_SHADOW: NVIDIA faults when a render pass draws to a LINEAR
 * colour attachment while a tiled depth attachment is bound (same hardware
 * rule NVK works around).  The framebuffer gets a tiled shadow of each LINEAR
 * colour attachment and the render pass copies to and from it.
 * Default 1 (only render passes with depth); 0 off; "all" every render pass
 * with a LINEAR colour attachment. */
static inline int
winq_linear_shadow_mode(void)
{
   static int mode = -1;
   if (mode < 0) {
      const char *e = getenv("WINQ_LINEAR_SHADOW");
      if (!e || !*e)
         mode = 1;
      else if (!strcmp(e, "all") || !strcmp(e, "2"))
         mode = 2;
      else
         mode = *e != '0';
   }
   return mode;
}

#endif
