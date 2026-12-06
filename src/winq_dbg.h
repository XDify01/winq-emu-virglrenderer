/* WINQ: debug prints, off unless WINQ_VIRGL_DEBUG is set (non-zero). */
#ifndef WINQ_DBG_H
#define WINQ_DBG_H

#include <stdbool.h>
#include <stdlib.h>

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

#endif
