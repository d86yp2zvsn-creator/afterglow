#pragma once
// (afterglow) HOS_NATIVE_HOT=off|verify|on: native host implementations of hot lifted leaf functions.
// The kernels themselves, and the game-specific table offsets they read, live outside the repo (<work>/hle_native,
// compiled by AFTERGLOW_EXTRA_HOST_DIR); this header is only the tri-state and the verify comparison, so a clean
// checkout builds the game with the knob off and no kernels.
#include "a64.h"   // Ctx

// 0 off (the lifted body runs), 1 verify (both run, compared), 2 on (the native body runs, the lifted one is skipped).
int hos_native_hot_mode(void);

// A BEFORE hook: returns 0 to run the lifted body, 1 when the native body handled it. In verify mode it runs `native`
// on a copy of the input, keeps the result and returns 0 so the lifted body runs too.
int hos_native_before(Ctx *c, void (*native)(Ctx *));

// An AFTER hook: in verify mode, compares the lifted result in `c` with the saved native result; the first mismatch
// is logged and aborts.
void hos_native_after(Ctx *c);
