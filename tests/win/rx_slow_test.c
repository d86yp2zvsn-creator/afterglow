/* host/rx_slow.h (HOS_RX_SLOW_CALL_MS) without the game: tests/win/rx_slow.py runs this with the switch unset, 0, junk
   and 100. Argument: the limit in ms the run expects (0 = off). A fake clock, thread and log stand in for host/hos.h. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct HosThread { const char *name; } HosThread;
static int64_t fake_now = 1000000000;   /* ns */
static int clock_reads;
static HosThread *running;
static char lines[400][200];
static int nlines;

int64_t hos_now_ns(void) { clock_reads++; return fake_now; }
HosThread *hos_self(void) { return running; }
const char *hos_thread_name(HosThread *t) { return t ? t->name : "?"; }
void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (nlines < 400) vsnprintf(lines[nlines], sizeof lines[0], fmt, ap);
    nlines++;
    va_end(ap);
}

#include "rx_slow.h"

static int fails;
static void expect(const char *what, int ok) {
    printf("%-4s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) fails++;
}
/* one call of <ms> on thread <t> */
static void call(HosThread *t, const char *what, int64_t ms) {
    running = t;
    const int64_t t0 = rx_slow_begin();
    fake_now += ms * 1000000;
    rx_slow_end(what, t0);
    running = NULL;
}

int main(int argc, char **argv) {
    const long limit_ms = argc > 1 ? atol(argv[1]) : 0;
    HosThread main_thread = {"MainThread"}, render = {"GXRenderThread"};
    char want[256];

    if (!limit_ms) {
        call(&main_thread, "a texture release (TextureFinalize, or Initialize again)", 5000);
        call(&render, "a submit (replayed on this thread unless RX_VK_ASYNC)", 3600);
        expect("off: nothing is logged, even a 5 s call", nlines == 0);
        expect("off: the clock is never read", clock_reads == 0);
        expect("off: begin answers 0", rx_slow_begin() == 0);
        return fails ? 1 : 0;
    }

    /* the first call reads the switch and logs it once */
    call(&main_thread, "FenceSync (a queue's fence value)", 0);
    snprintf(want, sizeof want, "rx: renderer calls of game threads that take over %ld ms are logged", limit_ms);
    expect("on: the switch is logged once, with its limit", nlines == 1 && strstr(lines[0], want) != NULL);
    call(&render, "a present", 0);
    expect("on: a short call logs nothing", nlines == 1);

    call(&main_thread, "a texture release (TextureFinalize, or Initialize again)", limit_ms - 1);
    expect("on: a call just under the limit logs nothing", nlines == 1);

    call(&main_thread, "a texture release (TextureFinalize, or Initialize again)", 3612);
    snprintf(want, sizeof want, "rx: MainThread spent 3612.0 ms in a texture release (TextureFinalize, or Initialize again)");
    expect("on: a 3612 ms call names the thread, the time and the call", nlines == 2 && !strcmp(lines[1], want));
    if (nlines >= 2 && strcmp(lines[1], want)) printf("     got: %s\n", lines[1]);

    call(&render, "a submit (replayed on this thread unless RX_VK_ASYNC)", limit_ms);
    expect("on: a call of exactly the limit is logged", nlines == 3 && strstr(lines[2], "GXRenderThread spent") != NULL);

    call(NULL, "a submit (replayed on this thread unless RX_VK_ASYNC)", 5000);
    expect("on: a host thread's long call (no game thread) is not logged", nlines == 3);

    for (int i = 0; i < 400; i++) call(&main_thread, "WriteTexels", 2 * limit_ms);
    expect("on: at most 300 call lines (+ the switch line)", nlines == 1 + RX_SLOW_LINES);
    expect("on: the 300th says it is the last", nlines >= 1 + RX_SLOW_LINES &&
                                                strstr(lines[RX_SLOW_LINES], "(the last of these lines)") != NULL);
    expect("on: two clock reads per call", clock_reads == 2 * (2 + 1 + 1 + 1 + 1 + 400));
    return fails ? 1 : 0;
}
