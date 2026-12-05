/*
 * Copyright 2021 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "proxy_common.h"
#include "winq_dbg.h"

#include <stdarg.h>
#include <stdio.h>

struct proxy_renderer proxy_renderer;

void
proxy_log(const char *fmt, ...)
{
   va_list va;

   va_start(va, fmt);
   virgl_prefixed_logv("proxy", VIRGL_LOG_LEVEL_INFO, fmt, va);
   va_end(va);
   if (winq_dbg_enabled()) {
      va_start(va, fmt);
      fputs("[blobdbg] proxy: ", stderr);
      vfprintf(stderr, fmt, va);
      fputc('\n', stderr);
      fflush(stderr);
      va_end(va);
   }
}
