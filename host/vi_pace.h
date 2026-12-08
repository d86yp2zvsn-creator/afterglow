/* vi_pace.h: the pure parts of nn_vi.c's frame pacing (no guest memory, no lift headers, no logging), so that
   tests/win/vi_pace_test.c can check them without the game.

   1. The pacing rate from the environment (vi_rate_env). nn_vi.c paces the native window's presents (and the nn::vi
      vsync thread) at one rate:
        HOS_VSYNC_HZ        the port's own knob (tests), 30-240; wins over everything;
        EDEN_NX2_VSYNC_HZ   (afterglow, cross-play parity) Lichii's switch of the same name, as a channel's
                            nx2_switches.txt sets it (v4600: 240) and AG_PLUGIN_SWITCHES applies it. In Lichii it sets
                            the rate of the vsync event the game starts its frames on (nx2_gsv.h Nx2VsyncRateHz) and
                            wins over the frame rate setting; here it sets the same pacing rate as HOS_VSYNC_HZ, and
                            wins over the Insert menu's FPS limit as in Lichii. Clamped to the port's 30-240 (Lichii
                            only holds it at 1 or more). Unset or empty: no change;
        HOS_FPS_LIMIT_OPT   the Insert menu's FPS limit, read every frame (VI_RATE_MENU);
        otherwise           60 (VI_RATE_DEFAULT).

   2. Lichii's "Dusk fps10:" log line (vi_fps10_add), for EDEN_NX2_DUSK_FPS_LOG=1 or DUSK_FPS_LOG=1 (Lichii reads both;
      v4600's switches file sets the first, its client_env.cmd the second). Lichii's front end writes one line every
      10 s with the game's fps, the mean and 99th-percentile frame interval, the worst interval and the emulation speed;
      the port writes the same line, same fields and format, from its present intervals, so one reading tool reads a
      cross-play match's logs from both. Port differences: fps = presents / window (Lichii averages its status bar's
      samples), speed is always 100% (the port has no emulated speed), and with more than VI_FPS10_KEEP frames in one
      window the 1%_low is taken over the first VI_FPS10_KEEP (mean and worst count all). Off: nothing is kept. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VI_RATE_DEFAULT = -1, VI_RATE_MENU = 0, VI_RATE_HOS = 1, VI_RATE_NX2 = 2 };

typedef struct {
    int from;      /* VI_RATE_*: where the rate comes from */
    int hz;        /* the rate for VI_RATE_HOS / VI_RATE_NX2 (30-240), else 0 */
    long asked;    /* the value the variable held, before the clamp */
    int clamped;   /* 1: asked was outside 30-240 */
} ViRate;

static inline ViRate vi_rate_env(const char *hos_vsync_hz, const char *nx2_vsync_hz, int fps_limit_opt) {
    ViRate r = {VI_RATE_DEFAULT, 0, 0, 0};
    const char *text = NULL;
    if (hos_vsync_hz) {   /* (set at all, as before: an empty HOS_VSYNC_HZ reads 0 and is held at 30) */
        text = hos_vsync_hz;
        r.from = VI_RATE_HOS;
    } else if (nx2_vsync_hz && *nx2_vsync_hz) {
        text = nx2_vsync_hz;
        r.from = VI_RATE_NX2;
    }
    if (!text) {
        r.from = fps_limit_opt ? VI_RATE_MENU : VI_RATE_DEFAULT;
        return r;
    }
    r.asked = strtol(text, NULL, 10);
    r.hz = r.asked < 30 ? 30 : r.asked > 240 ? 240 : (int)r.asked;
    r.clamped = r.hz != r.asked;
    return r;
}

/* the switch's name for a log line */
static inline const char *vi_rate_name(int from) {
    return from == VI_RATE_HOS ? "HOS_VSYNC_HZ" : from == VI_RATE_NX2 ? "EDEN_NX2_VSYNC_HZ" :
           from == VI_RATE_MENU ? "the Insert menu's FPS limit" : "the default";
}

/* EDEN_NX2_DUSK_FPS_LOG=1 or DUSK_FPS_LOG=1 (Lichii's test: the first character is '1') */
static inline int vi_fps10_on(const char *dusk_fps_log, const char *nx2_dusk_fps_log) {
    return (dusk_fps_log && dusk_fps_log[0] == '1') || (nx2_dusk_fps_log && nx2_dusk_fps_log[0] == '1');
}

enum { VI_FPS10_KEEP = 8192 };
#define VI_FPS10_WINDOW_NS 10000000000LL

typedef struct {
    int64_t start;   /* the window's start (ns; 0: no present yet) */
    int64_t last;    /* the last present (ns) */
    uint32_t n;      /* intervals in the window */
    uint32_t kept;   /* of them in v[] */
    double sum_ms, worst_ms;
    float v[VI_FPS10_KEEP];
} ViFps10;

static inline int vi_fps10_cmp(const void *a, const void *b) {
    const float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/* One present at `now` (ns). Returns 1 and writes Lichii's line into `line` when the window reached 10 s with at least
   one interval in it, then starts the next window; else 0. */
static inline int vi_fps10_add(ViFps10 *w, int64_t now, char *line, size_t linen) {
    if (!w->start) {
        w->start = w->last = now;
        return 0;
    }
    const double ms = (double)(now - w->last) / 1e6;
    w->last = now;
    w->n++;
    w->sum_ms += ms;
    if (ms > w->worst_ms) w->worst_ms = ms;
    if (w->kept < VI_FPS10_KEEP) w->v[w->kept++] = (float)ms;
    if (now - w->start < VI_FPS10_WINDOW_NS) return 0;
    const double window_s = (double)(now - w->start) / 1e9, mean = w->sum_ms / w->n;
    size_t i99 = (size_t)w->kept * 99 / 100;
    if (i99 > w->kept - 1) i99 = w->kept - 1;
    qsort(w->v, w->kept, sizeof w->v[0], vi_fps10_cmp);
    const double p99 = w->v[i99];
    snprintf(line, linen,
             "Dusk fps10: fps=%.1f frame_ms_avg=%.2f (= %.1f presents/s) 1%%_low=%.1f fps (p99 %.2f ms) worst_ms=%.1f "
             "speed=100%% frames=%u window=%.1f s",
             w->n / window_s, mean, mean > 0 ? 1000.0 / mean : 0.0, p99 > 0 ? 1000.0 / p99 : 0.0, p99, w->worst_ms,
             w->n, window_s);
    w->start = now;
    w->n = w->kept = 0;
    w->sum_ms = w->worst_ms = 0;
    return 1;
}
