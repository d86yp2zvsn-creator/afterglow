/* The crash report (HOS_CRASH_REPORT) is Windows only (host/win/crash.c): testers run the Windows build. */
#include "hos.h"

int hos_crash_on;
void hos_crash_init(const char *build) { (void)build; }
void hos_crash_line(const char *line) { (void)line; }
void hos_crash_fatal(Ctx *c, const char *why) { (void)c; (void)why; }
