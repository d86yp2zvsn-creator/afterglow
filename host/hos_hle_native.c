// (afterglow) HOS_NATIVE_HOT: the tri-state and the verify comparison for native hot-function kernels. See
// hos_hle_native.h. The kernels are outside the repo; HOS_NATIVE_HOT=off (default) runs the lifted bodies.
#include "hos_hle_native.h"
#include "hos.h"

#include <stdlib.h>
#include <string.h>

static int g_mode = -1;

int hos_native_hot_mode(void) {
    if (g_mode < 0) {
        const char *v = getenv("HOS_NATIVE_HOT");
        if (!v || !*v || !strcmp(v, "off") || !strcmp(v, "0")) g_mode = 0;
        else if (!strcmp(v, "verify")) g_mode = 1;
        else if (!strcmp(v, "on") || !strcmp(v, "1") || !strcmp(v, "yes")) g_mode = 2;
        else { hos_log("hos_native_hot: HOS_NATIVE_HOT=%s is not off|verify|on: off", v); g_mode = 0; }
        hos_log("hos_native_hot: %s", g_mode == 0 ? "off" : g_mode == 1 ? "verify" : "on");
    }
    return g_mode;
}

// (the hot functions are leaves: a verify does not nest on a thread, but the same function runs on several threads at
// once (MainThread, GXRenderThread, the job workers), so the saved result is thread-local)
static _Thread_local GuestContext g_native;
static _Thread_local int g_pending;

// (the ABI contract: the return in x0 and the callee-saved x19-x28, fp, sp and v8-v15's low 64 bits; x1-x18,
// v0-v7, v16-v31 and NZCV are caller-saved, clobbered by a call, and so not compared. fpsr/fpcr are compared: the
// native FP path must set the same exception status, and neither side may change fpcr.)
static void check(const GuestContext *lifted, const GuestContext *native) {
    if (lifted->x[0] != native->x[0]) {
        hos_log("hos_native_hot: MISMATCH x0: lifted %#llx native %#llx",
                (unsigned long long)lifted->x[0], (unsigned long long)native->x[0]);
        abort();
    }
    for (int i = 19; i <= 29; i++)
        if (lifted->x[i] != native->x[i]) {
            hos_log("hos_native_hot: MISMATCH x[%d]: lifted %#llx native %#llx", i,
                    (unsigned long long)lifted->x[i], (unsigned long long)native->x[i]);
            abort();
        }
    if (lifted->x[31] != native->x[31]) {
        hos_log("hos_native_hot: MISMATCH sp: lifted %#llx native %#llx",
                (unsigned long long)lifted->x[31], (unsigned long long)native->x[31]);
        abort();
    }
    for (int i = 8; i <= 15; i++)
        if (lifted->vreg[i][0] != native->vreg[i][0]) {
            hos_log("hos_native_hot: MISMATCH vreg[%d].d0: lifted %#llx native %#llx", i,
                    (unsigned long long)lifted->vreg[i][0], (unsigned long long)native->vreg[i][0]);
            abort();
        }
    if (lifted->fpsr != native->fpsr) {
        hos_log("hos_native_hot: MISMATCH fpsr: lifted %#llx native %#llx",
                (unsigned long long)lifted->fpsr, (unsigned long long)native->fpsr);
        abort();
    }
    if (lifted->fpcr != native->fpcr) {
        hos_log("hos_native_hot: MISMATCH fpcr: lifted %#llx native %#llx",
                (unsigned long long)lifted->fpcr, (unsigned long long)native->fpcr);
        abort();
    }
}

int hos_native_before(Ctx *c, void (*native)(Ctx *)) {
    const int m = hos_native_hot_mode();
    if (m == 0) return 0;
    if (m == 2) {
        native(c);
        return 1;
    }
    g_native = *c;       // the input (both read the same guest memory)
    native(&g_native);   // the native's output
    g_pending = 1;
    return 0;            // the lifted body runs on c, and its result is compared in hos_native_after
}

void hos_native_after(Ctx *c) {
    if (hos_native_hot_mode() != 1 || !g_pending) return;
    g_pending = 0;
    check(c, &g_native);
}
