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

#endif
