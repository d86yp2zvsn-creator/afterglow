/* host/nvn_dlss_standin.h without the game: the knob, the ratio table, and nvnDlssNetworkBuilderGetOptimalSettings'
   sizes (optimal, minimum, maximum) against the render sizes the emulator measured with the console's driver. Also the
   shape of the copy record that stands in for nvnCommandBufferEvaluateDlss (host/nvn_native.c fills it): the flags and
   regions gpu/vk/vk_xfer.cpp copy_t2t needs to take its scaled linear blit and its stand-in checks.

   Build and run from the repo root (tests\win\dlss_standin.cmd does both):
     clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -O2 -g0 -Ihost
       tests/win/dlss_standin_test.c -fuse-ld=lld -o <folder>\dlss_standin_test.exe
     <folder>\dlss_standin_test.exe
   Prints PASS / FAIL per check and exits 0 only when all pass. Builds on Linux too (cc -Ihost ... -lm). */
#include "nvn_dlss_standin.h"
#include "../gpu/render/rx_nvn.h"
#include <stdio.h>
#include <string.h>

static int failed, checks;
static void check(int ok, const char *what) {
    checks++;
    if (!ok) failed++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

/* the scaled branch of copy_t2t (gpu/vk/vk_xfer.cpp) is taken when the regions differ in size; linear when asked (colour) */
static int t2t_scaled_linear(const nvn_p_copy_tt *r) {
    const int same = r->sr.width == r->dr.width && r->sr.height == r->dr.height && r->sr.depth == r->dr.depth;
    return !same && (r->flags & NVN_COPY_FLAGS_LINEAR_FILTER_BIT);
}

int main(void) {
    char what[300];

    /* ---- the knobs ---- */
    check(!dlss_standin_on_text(NULL) && !dlss_standin_on_text("") && !dlss_standin_on_text("0"), "knob: unset, empty and 0 are off");
    check(dlss_standin_on_text("1") && dlss_standin_on_text("2"), "knob: 1 (and another number) is on");
    check(dlss_standin_ratio_text(NULL) == 0 && dlss_standin_ratio_text("0.05") == 0 && dlss_standin_ratio_text("1.5") == 0,
          "ratio override: unset or outside 0.1..1 is no override");
    check(dlss_standin_ratio_text("0.5") == 0.5 && dlss_standin_ratio_text("1") == 1.0, "ratio override: 0.5 and 1 are taken");

    /* ---- the table: NVIDIA's DLSS modes per axis, in NGX order ---- */
    check(dlss_standin_method_ratio(0) == 0.5, "method 0 (Performance): 1/2");
    check(fabs(dlss_standin_method_ratio(1) - 1.0 / sqrt(3.0)) < 1e-12, "method 1 (Balanced): 1/sqrt(3)");
    check(fabs(dlss_standin_method_ratio(2) - 2.0 / 3.0) < 1e-12, "method 2 (Quality): 2/3");
    check(fabs(dlss_standin_method_ratio(3) - 1.0 / 3.0) < 1e-12 && dlss_standin_method_ratio(4) == 0.77 &&
              dlss_standin_method_ratio(5) == 1.0,
          "methods 3, 4, 5 (Ultra Performance, Ultra Quality, DLAA): 1/3, 0.77, 1");
    check(dlss_standin_method_ratio(-1) == 0 && dlss_standin_method_ratio(6) == 0, "an unknown method is not in the table");
    check(dlss_standin_ratio(9, 0) == dlss_standin_method_ratio(1), "an unknown method answers as Balanced");
    check(dlss_standin_ratio(1, 0.5) == 0.5, "the override replaces the table");

    /* ---- sizes against the emulator's measurements (its DLSS input with the console's driver, Balanced): the game's
       render size must lie in [minimum, maximum] (its Evaluate refuses anything else) and near the optimal size ---- */
    static const struct { int ow, oh, rw, rh; } measured[] = {
        {1920, 1080, 1108, 624}, {2880, 1620, 1662, 936}, {5760, 3240, 3324, 1872},
    };
    for (size_t i = 0; i < sizeof measured / sizeof *measured; i++) {
        int w, h, nw, nh, xw, xh;
        dlss_standin_optimal_ratio(measured[i].ow, measured[i].oh, dlss_standin_ratio(1, 0), &w, &h, &nw, &nh, &xw, &xh);
        snprintf(what, sizeof what, "Balanced %dx%d: optimal %dx%d, range %dx%d..%dx%d holds the emulator's %dx%d",
                 measured[i].ow, measured[i].oh, w, h, nw, nh, xw, xh, measured[i].rw, measured[i].rh);
        check(nw <= measured[i].rw && measured[i].rw <= xw && nh <= measured[i].rh && measured[i].rh <= xh &&
                  abs(w - measured[i].rw) <= 2 && abs(h - measured[i].rh) <= 2,
              what);
        snprintf(what, sizeof what, "Balanced %dx%d: the maximum is at most 8 pixels (about 1%%) above the optimal size",
                 measured[i].ow, measured[i].oh);
        check(xw - w <= DLSS_STANDIN_SLACK && xh - h <= DLSS_STANDIN_SLACK && (double)xw / w < 1.01 && (double)xh / h < 1.02,
              what);
    }
    {
        int w, h, nw, nh, xw, xh;
        dlss_standin_optimal_ratio(1920, 1080, dlss_standin_ratio(1, 0), &w, &h, &nw, &nh, &xw, &xh);
        check(w == 1109 && h == 624 && nw == 1101 && nh == 616 && xw == 1117 && xh == 632,
              "Balanced 1920x1080: optimal 1109x624, minimum 1101x616, maximum 1117x632 (outputs in the game's order)");
        dlss_standin_optimal_ratio(1920, 1080, dlss_standin_ratio(0, 0), &w, &h, NULL, NULL, NULL, NULL);
        check(w == 960 && h == 540, "Performance 1920x1080: 960x540 (null outputs are left alone)");
        dlss_standin_optimal_ratio(1920, 1080, dlss_standin_ratio(2, 0), &w, &h, NULL, NULL, NULL, NULL);
        check(w == 1280 && h == 720, "Quality 1920x1080: 1280x720");
        dlss_standin_optimal_ratio(2560, 1440, dlss_standin_ratio(5, 0), &w, &h, &nw, &nh, &xw, &xh);
        check(w == 2560 && h == 1440 && xw == 2560 && xh == 1440 && nw == 2552 && nh == 1432,
              "DLAA 2560x1440: the output size, the maximum clamped to the output");
        dlss_standin_optimal_ratio(0, 1080, 0.5, &w, &h, &nw, &nh, &xw, &xh);
        check(w == 0 && nw == 0 && xw == 0 && h == 540, "an output of 0 gives 0 on that axis");
        dlss_standin_optimal_ratio(4, 4, 0.1, &w, &h, &nw, &nh, &xw, &xh);
        check(w == 1 && h == 1 && nw == 1 && xw == 4, "a tiny output: never 0, the range within 1..output");
    }
    {   /* every method and a spread of sizes: 1 <= minimum <= optimal <= maximum <= output */
        int ok = 1;
        for (int m = 0; m <= 5; m++)
            for (int o = 1; o <= 4096; o += 37) {
                int w, h, nw, nh, xw, xh;
                dlss_standin_optimal_ratio(o, o, dlss_standin_ratio(m, 0), &w, &h, &nw, &nh, &xw, &xh);
                if (!(1 <= nw && nw <= w && w <= xw && xw <= o) || h != w || nh != nw || xh != xw) ok = 0;
            }
        check(ok, "every method: 1 <= minimum <= optimal <= maximum <= output");
    }

    /* ---- the Evaluate record host/nvn_native.c makes (NOP_COPY_T2T), as agreed: what copy_t2t needs ---- */
    check((NVN_COPY_FLAGS_AG_DLSS_STANDIN & 0x1f) == 0 && NVN_COPY_FLAGS_AG_DLSS_STANDIN > 0,
          "the stand-in flag is none of NVN's copy flags (they end at 0x10)");
    {
        nvn_tex in, out;
        memset(&in, 0, sizeof in), memset(&out, 0, sizeof out);
        in.d.width = 1920, in.d.height = 1080, in.d.format = NVN_FORMAT_R11G11B10F;
        out.d.width = 1920, out.d.height = 1080, out.d.format = NVN_FORMAT_R11G11B10F;
        int w, h;
        dlss_standin_optimal_ratio(1920, 1080, dlss_standin_ratio(1, 0), &w, &h, NULL, NULL, NULL, NULL);
        nvn_p_copy_tt r;
        memset(&r, 0, sizeof r);
        r.src = &in, r.dst = &out;
        r.sr = (NVNcopyRegion){0, 0, 0, w, h, 1};          /* InputColorSubrectangleBase, InputSubrectangleSize */
        r.dr = (NVNcopyRegion){0, 0, 0, 1920, 1080, 1};    /* OutputSubrectangleBase, SetOutputResolution */
        r.flags = NVN_COPY_FLAGS_LINEAR_FILTER_BIT | NVN_COPY_FLAGS_AG_DLSS_STANDIN;
        check(t2t_scaled_linear(&r), "record: optimal-size input into the output takes copy_t2t's scaled linear blit");
        check(!r.has_sv && !r.has_dv, "record: no views (the game passes none)");
        check((r.flags & NVN_COPY_FLAGS_AG_DLSS_STANDIN) != 0, "record: the stand-in flag turns on copy_t2t's checks and log line");
    }

    printf("%s: %d of %d checks passed\n", failed ? "FAIL" : "PASS", checks - failed, checks);
    return failed ? 1 : 0;
}
