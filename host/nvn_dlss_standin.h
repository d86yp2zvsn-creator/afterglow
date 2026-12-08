/* (afterglow) The DLSS stand-in's sizes (HOS_DLSS_STANDIN=1, off by default): DLSS that succeeds, as on the console and
   in the emulator, with a plain upscale in place of the network.

   Why: the game always turns DLSS on (every retail console has it) and sizes its match views from the network's
   optimal render size. Without DLSS (the default here, host/nvn_native.c dlss_unavailable) the network setup fails, the
   upscaler manager keeps render scale 1.0, and the match views come out larger than the game's own GPU heaps were made
   for. In the emulator the game's own NVN driver answers, the setup succeeds, and the emulator runs the network (or FSR
   3.1 in its place).

   This header gives host/nvn_native.c (which owns the procs and records nvnCommandBufferEvaluateDlss as a scaled
   linear texture copy, NOP_COPY_T2T; gpu/vk/vk_xfer.cpp copy_t2t replays it, NVN_COPY_FLAGS_AG_DLSS_STANDIN marks it):
   - dlss_standin_on(): the knob;
   - dlss_standin_optimal(): nvnDlssNetworkBuilderGetOptimalSettings' six sizes, in the game's order (optimal, minimum,
     maximum), for the output size (SetOutputResolution) and the method (SetMethod) the game set.

   The ratios. NVN's DLSS builder has no quality setting: the method (0, 1, 2; the game's own setting 3, 5, 6) picks it.
   The ratios per axis are NVIDIA's DLSS modes: Performance 1/2 (4x the pixels), Balanced 1/sqrt(3) (3x the pixels;
   NVIDIA's guide rounds it to 58%), Quality 2/3 (2.25x), and, never seen from this game, Ultra Performance 1/3, Ultra
   Quality 0.77, DLAA 1. Method order 0 Performance, 1 Balanced, 2 Quality is NVIDIA's own (NGX: MaxPerf, Balanced,
   MaxQuality). The emulator measured Balanced with the console's driver: the owner's Lichii logs ("NVIDIA DLSS
   (Streamline)" lines, its DLSS input) show the game rendering 1108x624 for a 1920x1080 output, 1662x936 for 2880x1620
   and 3324x1872 for 5760x3240: 0.577 of the output on each axis, every time; the game's setting that leads to method 1
   is the one that renders at a fixed scale, which fits that constant size.

   The range. The game renders at one scale for both axes (its upscaler manager averages optimal / output over the two
   axes) and rounds the size itself, and its Evaluate refuses an input outside [minimum, maximum] (code reading, H4). The
   emulator's sizes sit up to 1.5 pixels from output / sqrt(3). The console's dynamic-resolution range is not known, so
   minimum and maximum are the optimal size -/+ DLSS_STANDIN_SLACK pixels: the game renders at the optimal size, never
   meaningfully larger than on the console, and its rounding stays inside the range.
   HOS_DLSS_STANDIN_RATIO=<0.1..1> replaces the table (a test knob). */
#pragma once
#include <math.h>
#include <stdlib.h>

enum { DLSS_STANDIN_SLACK = 8 };   /* pixels either side of the optimal size: the range the game's rounding may land in */

/* the knob's value from its text: on for "1" (and any other number but 0) */
static inline int dlss_standin_on_text(const char *v) { return v && *v && atoi(v) != 0; }
static inline int dlss_standin_on(void) {
    static int v = -1;
    if (v < 0) v = dlss_standin_on_text(getenv("HOS_DLSS_STANDIN"));
    return v;
}

/* HOS_DLSS_STANDIN_RATIO's value from its text: 0 when absent or outside 0.1..1 */
static inline double dlss_standin_ratio_text(const char *v) {
    if (!v || !*v) return 0;
    const double r = atof(v);
    return r >= 0.1 && r <= 1.0 ? r : 0;
}

/* the ratio per axis for an NVN DLSS method; 0 for a method the table does not know */
static inline double dlss_standin_method_ratio(int method) {
    switch (method) {
    case 0: return 0.5;                     /* Performance */
    case 1: return 0.57735026918962576;     /* Balanced: 1 / sqrt(3) */
    case 2: return 2.0 / 3.0;               /* Quality */
    case 3: return 1.0 / 3.0;               /* Ultra Performance */
    case 4: return 0.77;                    /* Ultra Quality */
    case 5: return 1.0;                     /* DLAA */
    default: return 0;
    }
}

/* the ratio the stand-in answers with: the override (ratio_override > 0), else the method's, else Balanced (the game's
   own mode in the emulator's logs) */
static inline double dlss_standin_ratio(int method, double ratio_override) {
    if (ratio_override > 0) return ratio_override;
    const double r = dlss_standin_method_ratio(method);
    return r > 0 ? r : dlss_standin_method_ratio(1);
}

static inline int dlss_standin_clamp(long v, int out) { return v < 1 ? 1 : v > out ? out : (int)v; }

/* one axis: optimal = round(out * ratio), minimum / maximum = optimal -/+ the slack, each within 1..out (all 0 for an
   output of 0, which sends the game to its own failure exit) */
static inline void dlss_standin_axis(int out, double ratio, int *opt, int *min, int *max) {
    if (out <= 0) {
        *opt = *min = *max = 0;
        return;
    }
    const long o = lround((double)out * ratio);
    *opt = dlss_standin_clamp(o, out);
    *min = dlss_standin_clamp(o - DLSS_STANDIN_SLACK, out);
    *max = dlss_standin_clamp(o + DLSS_STANDIN_SLACK, out);
}

/* nvnDlssNetworkBuilderGetOptimalSettings' sizes in the game's order: optimal, minimum, maximum (any pointer may be null) */
static inline void dlss_standin_optimal_ratio(int out_w, int out_h, double ratio, int *opt_w, int *opt_h, int *min_w,
                                              int *min_h, int *max_w, int *max_h) {
    int ow, oh, nw, nh, xw, xh;
    dlss_standin_axis(out_w, ratio, &ow, &nw, &xw);
    dlss_standin_axis(out_h, ratio, &oh, &nh, &xh);
    if (opt_w) *opt_w = ow;
    if (opt_h) *opt_h = oh;
    if (min_w) *min_w = nw;
    if (min_h) *min_h = nh;
    if (max_w) *max_w = xw;
    if (max_h) *max_h = xh;
}
static inline void dlss_standin_optimal(int out_w, int out_h, int method, int *opt_w, int *opt_h, int *min_w, int *min_h,
                                        int *max_w, int *max_h) {
    static double override_ratio = -1;
    if (override_ratio < 0) override_ratio = dlss_standin_ratio_text(getenv("HOS_DLSS_STANDIN_RATIO"));
    dlss_standin_optimal_ratio(out_w, out_h, dlss_standin_ratio(method, override_ratio), opt_w, opt_h, min_w, min_h, max_w,
                               max_h);
}
