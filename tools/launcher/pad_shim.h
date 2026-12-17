/* (afterglow) host/hos_sdl.c and host/pad_sdl.c built into the launcher for "Test my controller" (src/padcheck.rs), as the
   game builds them: build.rs gives -DHOS_H (hos.h's game parts left out) and -include this file. What they take
   from the game's host is src/padcheck.rs's. */
#pragma once
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

void hos_log(const char *fmt, ...);   /* (the check's log: "pad check: " and the line) */
int64_t hos_now_ns(void);
