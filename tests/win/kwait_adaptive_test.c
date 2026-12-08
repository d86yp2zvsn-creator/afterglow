#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
int64_t hos_now_ns(void);
void hos_log(const char *fmt, ...);
#include "hos_kwait.h"
#include <stdio.h>

static int fails;
static void expect(const char* what, int ok) { printf("%-4s %s\n", ok ? "ok" : "FAIL", what); if (!ok) fails++; }
void hos_log(const char* fmt, ...) { (void)fmt; }
int64_t hos_now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}

static volatile LONG w;

int main(void) {
    expect("knob on", hos_kw_on() == 1);
    expect("adaptive enabled", hos_kw_adapt == 1);

    w = 0;
    expect("miss 1 returns to sleep", hos_kw_spin(&w, 4000) == 0);
    const int64_t after1 = hos_kw_adapt_ns;
    expect("miss 1 halves the spin", after1 == 2000);
    expect("miss 2 returns to sleep", hos_kw_spin(&w, 4000) == 0);
    expect("miss 2 reaches the 1 us floor", hos_kw_adapt_ns == 1000);

    w = 0;
    hos_kw_wake(&w);
    expect("pending wake is taken", hos_kw_spin(&w, 2000) == 1);
    expect("adaptive spin stays bounded", hos_kw_adapt_ns >= 1000 && hos_kw_adapt_ns <= 16000);

    w = 0;
    const int64_t t0 = hos_now_ns();
    expect("no wake returns to sleep", hos_kw_spin(&w, 2000) == 0);
    const int64_t dt = hos_now_ns() - t0;
    expect("spin is bounded", dt >= 0 && dt < 200000000);

    w = 0;
    expect("sleep with no wake times out", hos_kw_sleep(&w, 1000) == 1);
    w = 1;
    expect("sleep takes a pending wake", hos_kw_sleep(&w, 1000) == 0);

    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
