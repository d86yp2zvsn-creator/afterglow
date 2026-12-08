/* AFTERGLOW_VERSION: which build this is. scripts/build.py writes afterglow_version.h (branch, commit and the lift's gen
   stamp, the same as <exe>.build.json "gen") into the work's sa/build; a -D on the command line wins; else "unknown". */
#ifndef HOS_VERSION_H
#define HOS_VERSION_H
#if !defined(AFTERGLOW_VERSION) && defined(__has_include)
#if __has_include("afterglow_version.h")
#include "afterglow_version.h"
#endif
#endif
#ifndef AFTERGLOW_VERSION
#define AFTERGLOW_VERSION "unknown"
#endif
#endif
