/* host/vi_pace.h without the game (tests/win/vi_pace.py): the pacing rate's source (HOS_VSYNC_HZ, then Lichii's
   EDEN_NX2_VSYNC_HZ, then the Insert menu, then 60), the fps10 switch test, and the "Dusk fps10:" line from synthetic
   present times. Prints the lines it made (vi_pace.py checks their format) and exits 1 on a failed check. */
#include "vi_pace.h"
#include <stdio.h>

static int fails;
static void expect(const char *what, int ok) {
    printf("%-4s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) fails++;
}

static void rate(const char *what, const char *hos, const char *nx2, int menu, int from, int hz, int clamped) {
    const ViRate r = vi_rate_env(hos, nx2, menu);
    char line[256];
    snprintf(line, sizeof line, "%s: from %s, %d Hz%s (got %s, %d Hz%s)", what, vi_rate_name(from), hz,
             clamped ? " clamped" : "", vi_rate_name(r.from), r.hz, r.clamped ? " clamped" : "");
    expect(line, r.from == from && r.hz == hz && r.clamped == clamped);
}

/* presents every `step_ns`, with every `slow_every`-th interval `slow_ns` instead (0: none), until `lines` lines came;
   prints them and returns the last one's numbers through sscanf */
static int run(const char *what, int64_t step_ns, int slow_every, int64_t slow_ns, int lines, double *fps, double *avg,
               double *low, double *p99, double *worst, unsigned *frames, double *window) {
    static ViFps10 w;
    memset(&w, 0, sizeof w);
    int64_t t = 5000000000LL;   /* (any start: the clock is the caller's) */
    int got = 0, k = 0;
    char line[256], last[256] = "";
    while (got < lines && k < 10000000) {
        if (vi_fps10_add(&w, t, line, sizeof line)) {
            printf("%s: %s\n", what, line);
            strcpy(last, line);
            got++;
        }
        k++;
        t += slow_every && k % slow_every == 0 ? slow_ns : step_ns;
    }
    double presents;
    return sscanf(last, "Dusk fps10: fps=%lf frame_ms_avg=%lf (= %lf presents/s) 1%%_low=%lf fps (p99 %lf ms) worst_ms=%lf "
                  "speed=100%% frames=%u window=%lf s", fps, avg, &presents, low, p99, worst, frames, window) == 8 &&
           got == lines;
}

int main(void) {
    rate("nothing set", NULL, NULL, 0, VI_RATE_DEFAULT, 0, 0);
    rate("menu knob only", NULL, NULL, 1, VI_RATE_MENU, 0, 0);
    rate("HOS_VSYNC_HZ=90 wins over EDEN_NX2_VSYNC_HZ=240 and the menu", "90", "240", 1, VI_RATE_HOS, 90, 0);
    rate("an empty HOS_VSYNC_HZ still wins (held at 30, as before)", "", "240", 0, VI_RATE_HOS, 30, 1);
    rate("HOS_VSYNC_HZ=10 held at 30", "10", NULL, 0, VI_RATE_HOS, 30, 1);
    rate("HOS_VSYNC_HZ=500 held at 240", "500", NULL, 0, VI_RATE_HOS, 240, 1);
    rate("EDEN_NX2_VSYNC_HZ=240 (v4600)", NULL, "240", 0, VI_RATE_NX2, 240, 0);
    rate("EDEN_NX2_VSYNC_HZ=240 wins over the menu (as in Lichii)", NULL, "240", 1, VI_RATE_NX2, 240, 0);
    rate("EDEN_NX2_VSYNC_HZ=144", NULL, "144", 0, VI_RATE_NX2, 144, 0);
    rate("an empty EDEN_NX2_VSYNC_HZ is unset (menu)", NULL, "", 1, VI_RATE_MENU, 0, 0);
    rate("an empty EDEN_NX2_VSYNC_HZ is unset (60)", NULL, "", 0, VI_RATE_DEFAULT, 0, 0);
    rate("EDEN_NX2_VSYNC_HZ=1000 held at 240", NULL, "1000", 0, VI_RATE_NX2, 240, 1);
    rate("EDEN_NX2_VSYNC_HZ=0 held at 30", NULL, "0", 0, VI_RATE_NX2, 30, 1);
    rate("EDEN_NX2_VSYNC_HZ=abc held at 30", NULL, "abc", 0, VI_RATE_NX2, 30, 1);
    {
        const ViRate r = vi_rate_env(NULL, "1000", 0);
        expect("the asked value is kept for the log (1000)", r.asked == 1000);
    }

    expect("fps10 off: nothing set", !vi_fps10_on(NULL, NULL));
    expect("fps10 on: DUSK_FPS_LOG=1 (client_env.cmd)", vi_fps10_on("1", NULL));
    expect("fps10 on: EDEN_NX2_DUSK_FPS_LOG=1 (nx2_switches.txt)", vi_fps10_on(NULL, "1"));
    expect("fps10 off: both 0", !vi_fps10_on("0", "0"));
    expect("fps10 off: 2 (Lichii tests for '1')", !vi_fps10_on("2", NULL));
    expect("fps10 off: empty", !vi_fps10_on("", ""));

    double fps, avg, low, p99, worst, window;
    unsigned frames;
    /* 60 Hz steady: 600 intervals in 10 s */
    expect("60 Hz: two lines parsed", run("60 Hz", 16666667, 0, 0, 2, &fps, &avg, &low, &p99, &worst, &frames, &window));
    expect("60 Hz: fps 60.0", fps > 59.9 && fps < 60.1);
    expect("60 Hz: frame_ms_avg 16.67", avg > 16.66 && avg < 16.68);
    expect("60 Hz: 1%_low 60.0 and p99 16.67", low > 59.9 && low < 60.1 && p99 > 16.66 && p99 < 16.68);
    expect("60 Hz: worst 16.7", worst > 16.6 && worst < 16.8);
    expect("60 Hz: 600 frames in a 10.0 s window", frames == 600 && window >= 10.0 && window < 10.02);
    /* 240 Hz with every 50th interval 20 ms (2 % slow): p99 = 20 ms, 1%_low = 50 */
    expect("240 Hz + 2% at 20 ms: two lines parsed",
           run("240 Hz", 4166667, 50, 20000000, 2, &fps, &avg, &low, &p99, &worst, &frames, &window));
    expect("240 Hz + 2% at 20 ms: p99 20.00, 1%_low 50.0", p99 > 19.99 && p99 < 20.01 && low > 49.9 && low < 50.1);
    expect("240 Hz + 2% at 20 ms: worst 20.0", worst > 19.9 && worst < 20.1);
    expect("240 Hz + 2% at 20 ms: mean between 4.17 and 20", avg > 4.4 && avg < 4.5);
    expect("240 Hz + 2% at 20 ms: fps = 1000 / mean", fps > 1000.0 / avg - 1 && fps < 1000.0 / avg + 1);
    /* 1000 Hz: 10000 intervals in a window, more than VI_FPS10_KEEP: mean and worst count all, the 1%_low the kept */
    expect("1000 Hz: one line parsed", run("1000 Hz", 1000000, 0, 0, 1, &fps, &avg, &low, &p99, &worst, &frames, &window));
    expect("1000 Hz: 10000 frames (more than kept), fps 1000", frames == 10000 && fps > 999 && fps < 1001);
    /* a 6 s stall (a load) in a 60 Hz run: the worst counts it, the window ends at the first present past 10 s */
    expect("stall: one line parsed",
           run("stall", 16666667, 300, 6000000000LL, 1, &fps, &avg, &low, &p99, &worst, &frames, &window));
    expect("stall: worst 6000.0", worst > 5999.9 && worst < 6000.1);

    printf("vi_pace_test: %s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
