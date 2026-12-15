/* Cutscene frame-time cap: while a cutscene is active, loosens the engine's +704 frame-delta cap (in fps) so the
   cutscene clock follows real time; HOS_CUT_MOVIE_SYNC also clears the movie-act +21 bypass byte. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "hos.h"

static uint64_t tick_frame;   /* one per frame-time tick */
static uint64_t arm_frame;    /* tick_frame as of the last Remo update with a non-empty active vector */
static int64_t t0_ns;

static double now_s(void) { return (double)(hos_now_ns() - t0_ns) * 1e-9; }

static int gwin(uint64_t a, uint64_t n) { return a >= 0x80000000ULL && a + n < (1ULL << 39); }
static int gread(uint64_t a, void *dst, size_t n) {
    if (!gwin(a, n)) return 0;
    memcpy(dst, GP(a), n);
    return 1;
}

static int trace_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_CUT_DT_CAP_TRACE");
        on = (e && *e && *e != '0') ? 1 : 0;
    }
    return on;
}

ENTRY_HOOK(0x83fca840) {   /* RemoPlayerImpl::Update: ARG(0)+40 / +48 is the cutscene's active vector */
    const uint64_t rp = ARG(0);
    uint64_t beg = 0, end = 0;
    if (!gread(rp + 40ULL, &beg, 8) || !gread(rp + 48ULL, &end, 8)) return 0;
    if (end <= beg || (end - beg) % 8ULL != 0 || (end - beg) / 8ULL >= 4096ULL) return 0;
    __atomic_store_n(&arm_frame, __atomic_load_n(&tick_frame, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    return 0;
}

ENTRY_HOOK(0x81de0dc0) {   /* frame-time tick: +612 = min(delta, 1/+704), so +704 is written before it is read */
    static int init, have_orig, logged_mode_a, logged_clear21, armed_last = -1;
    static float cap_fps, orig_cap;
    static int movie_sync;
    if (!init) {
        const char *e = getenv("HOS_CUT_DT_CAP_FPS");
        const char *ms = getenv("HOS_CUT_MOVIE_SYNC");
        const float fps = (e && *e) ? (float)atof(e) : 1.0f;   /* default 1 fps: a 1 s ceiling */
        cap_fps = (fps > 0.0f) ? fps : 0.0f;
        if (ms && *ms) movie_sync = (*ms != '0') ? 1 : 0;
        else movie_sync = hos_movie_catchup_enabled();
        init = 1;
        t0_ns = hos_now_ns();
        const char *sfx = movie_sync ? ", movie sync ON" : "";
        if (cap_fps > 0.0f)
            hos_log("cutscene: HOS_CUT_DT_CAP_FPS=%s -> ON (+704 cap <= %.4g fps while cutscene active)%s",
                    (e && *e) ? e : "(unset, default 1)", (double)cap_fps, sfx);
        else
            hos_log("cutscene: HOS_CUT_DT_CAP_FPS=%s -> off (+704 untouched)%s",
                    (e && *e) ? e : "(unset)", sfx);
    }
    if (cap_fps <= 0.0f && !movie_sync) return 0;
    const uint64_t obj = ARG(0);
    if (!gwin(obj + 856ULL, 4)) return 0;
    const uint64_t tf = __atomic_add_fetch(&tick_frame, 1, __ATOMIC_RELAXED);
    const uint64_t af = __atomic_load_n(&arm_frame, __ATOMIC_RELAXED);
    const int armed = (af != 0) && tf >= af && (tf - af) <= 1ULL;
    if (armed && movie_sync) {
        unsigned char b21 = 0, z = 0;
        if (gread(obj + 21ULL, &b21, 1) && b21) {
            memcpy(GP(obj + 21ULL), &z, 1);
            if (trace_on() && !logged_clear21) {
                logged_clear21 = 1;
                float f612 = 0, f616 = 0;
                gread(obj + 612ULL, &f612, 4);
                gread(obj + 616ULL, &f616, 4);
                hos_log("cutscene: cleared +21 (was %u) cf=%llu t=%.3f f612=%.6f f616=%.6f",
                        (unsigned)b21, (unsigned long long)tf, now_s(), (double)f612, (double)f616);
            }
        }
    }
    if (cap_fps <= 0.0f) return 0;
    float f704 = 0, f856 = 0, f612 = 0, f616 = 0;
    if (!gread(obj + 704ULL, &f704, 4) || !gread(obj + 856ULL, &f856, 4)) return 0;
    gread(obj + 612ULL, &f612, 4);
    gread(obj + 616ULL, &f616, 4);
    if (f704 == f856) {          /* the engine's own cutscene mode: never written here */
        if (!logged_mode_a && trace_on()) {
            logged_mode_a = 1;
            hos_log("cutscene: +704 == +856 == %.4f (engine cutscene mode), left alone", (double)f704);
        }
        return 0;
    }
    if (!have_orig) {
        orig_cap = f704;
        have_orig = 1;
        if (trace_on()) hos_log("cutscene: saved +704=%.4f", (double)orig_cap);
    }
    const float armed_cap = (cap_fps < orig_cap) ? cap_fps : orig_cap;   /* never tighten, never reach +856 */
    const float target = (armed && cap_fps > 0.0f) ? armed_cap : orig_cap;
    if (trace_on() && armed != armed_last) {
        hos_log("cutscene: %s (+704 %.4f -> %.4f, cf=%llu af=%llu) t=%.3f f612=%.6f f616=%.6f",
                armed ? "armed" : "disarmed", (double)f704, (double)target,
                (unsigned long long)tf, (unsigned long long)af, now_s(), (double)f612, (double)f616);
    }
    armed_last = armed;
    if (cap_fps > 0.0f && target != f704) memcpy(GP(obj + 704ULL), &target, 4);
    return 0;
}
