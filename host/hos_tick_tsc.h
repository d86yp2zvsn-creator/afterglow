/* (afterglow) HOS_TICK_TSC=1: the guest's counter (GetSystemTick, CNTPCT_EL0) from the CPU's time-stamp counter instead
   of QueryPerformanceCounter. Off by default; included by hos_thread.c.

   Used only when the CPU says its counter runs at a constant rate (CPUID 0x80000007 EDX bit 8), Windows' own counter is
   the 10 MHz one (Windows derives it from the same CPU counter then; another rate means it did not trust it) and a sleep
   of the PC can be noticed (the CPU counter may start again at 0 after it). Anything else: today's path.

   The count follows today's path for 2 s, then a line through two pairs of both counters; at 60 s and at 600 s the
   line is drawn again over the longer distance. Once a second one reader compares the line with today's path and leaves it for good
   when they are more than 1 ms apart; a sleep of the PC leaves it too.

   Never backwards, on any thread: the state is an immutable block behind one pointer. A reader takes the pointer, reads
   its counter, and takes the pointer again: if it changed, the read does not count. So a value from an old block was read
   before the new block was there, and every new block starts TSC_MARGIN ticks above the old one at the same moment (the
   margin covers the 100 ns steps of Windows' counter and the time between the pair and the switch). */
#include <intrin.h>
#include <stdint.h>

#define TSC_MARGIN 32u          /* ticks of 32 ns: 1 us */
typedef struct {
    int tsc;                    /* 0: today's path + extra */
    uint64_t t0, v0, mult;      /* ticks = v0 + (tsc - t0) * mult / 2^64 */
    uint64_t extra;
} TscBlock;
static TscBlock tsc_blocks[5];  /* (today's path, the line three times, today's path for good) */
static TscBlock *volatile tsc_cur = &tsc_blocks[0];
static int tsc_nblocks = 1;     /* (by the holder of tsc_busy) */
static volatile LONG tsc_busy, tsc_done;   /* tsc_done: no further change (left for good) */
static volatile uint64_t tsc_next;         /* the CPU counter at the next check */
static uint64_t tsc_first_t, tsc_first_v, tsc_sec;   /* the first pair; about a second of the CPU counter */
static uint64_t (*tsc_slow)(void);         /* today's path, in guest ticks */
static void (*tsc_log)(const char *text, double a, double b);
static volatile LONG tsc_state;            /* 0 not looked at, 1 being looked at, 2 in use, 3 not used */

/* (after every load before it, and before every load after it) */
static inline uint64_t tsc_now(void) {
    unsigned aux;
    const uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
}
static inline uint64_t tsc_line(const TscBlock *b, uint64_t t) {
    return b->v0 + ((int64_t)(t - b->t0) > 0 ? __umulh(t - b->t0, b->mult) : 0);
}
/* both counters at one moment: the closest of some tries; 0: every try was interrupted */
static int tsc_pair(uint64_t *t, uint64_t *v) {
    uint64_t best = ~0ull;
    for (int i = 0; i < 12; i++) {
        const uint64_t a = tsc_now(), s = tsc_slow(), b = tsc_now();
        if (b - a < best) best = b - a, *t = a + (b - a) / 2, *v = s;
    }
    return best < (tsc_sec ? tsc_sec : 3000000000ull) / 1000000;   /* 1 us: the pair is right to half of it */
}
/* (with tsc_busy held) */
static void tsc_publish(const TscBlock *b) {
    TscBlock *n = &tsc_blocks[tsc_nblocks++];
    *n = *b;
    __atomic_store_n(&tsc_cur, n, __ATOMIC_SEQ_CST);
}
static void tsc_leave(const char *why, double a, double b) {   /* (with tsc_busy held) */
    const TscBlock *c = tsc_cur;
    if (tsc_done) return;
    if (c->tsc) {
        TscBlock n = {0};
        /* (Windows' counter first: an interruption between the two makes extra larger, never too small) */
        const uint64_t slow = tsc_slow(), line = tsc_line(c, tsc_now());
        n.extra = (line > slow ? line - slow : 0) + TSC_MARGIN;
        tsc_publish(&n);
    }
    tsc_done = 1;
    tsc_next = ~0ull;
    if (tsc_log) tsc_log(why, a, b);
}
static void tsc_lock(void) { while (InterlockedExchange(&tsc_busy, 1)) Sleep(0); }
static ULONG CALLBACK tsc_on_power(void *ctx, ULONG type, void *setting) {
    (void)ctx; (void)setting;
    if (type == 4 /* PBT_APMSUSPEND */) {
        tsc_lock();
        tsc_leave("the PC goes to sleep: back on Windows' counter", 0, 0);
        InterlockedExchange(&tsc_busy, 0);
    }
    return 0;
}
static int tsc_power_notice(void) {
    static struct { ULONG(CALLBACK *fn)(void *, ULONG, void *); void *ctx; } how = {tsc_on_power, NULL};
    static void *handle;
    typedef DWORD(WINAPI *Reg)(DWORD, HANDLE, void **);
    HMODULE m = LoadLibraryA("powrprof.dll");
    Reg reg = m ? (Reg)(void *)GetProcAddress(m, "PowerRegisterSuspendResumeNotification") : NULL;
    return reg && reg(2 /* DEVICE_NOTIFY_CALLBACK */, (HANDLE)&how, &handle) == ERROR_SUCCESS;
}
/* 1 when the CPU counter may be used; slow: today's path, hz: its rate */
static int tsc_start(uint64_t (*slow)(void), uint64_t hz, void (*log)(const char *, double, double)) {
    if (tsc_state >= 2) return tsc_state == 2;
    if (InterlockedCompareExchange(&tsc_state, 1, 0) != 0) return 0;   /* (another thread looks: today's path meanwhile) */
    int r[4];
    LARGE_INTEGER f;
    tsc_slow = slow;
    tsc_log = log;
    const char *no = NULL;
    __cpuid(r, 0x80000000);
    if ((unsigned)r[0] < 0x80000007u) no = "not used: the CPU does not say its counter is constant";
    else {
        __cpuid(r, 0x80000007);
        if (!(r[3] >> 8 & 1)) no = "not used: the CPU's counter is not constant";
    }
    if (!no) {
        __cpuid(r, 0x80000001);
        if (!(r[3] >> 27 & 1)) no = "not used: no RDTSCP";
    }
    QueryPerformanceFrequency(&f);
    if (!no && f.QuadPart != 10000000) no = "not used: Windows' counter is not its 10 MHz one";
    if (!no && hz != 31250000) no = "not used: the guest's counter is not at 31.25 MHz";
    if (!no && !tsc_pair(&tsc_first_t, &tsc_first_v)) no = "not used: the two counters could not be read together";
    if (!no && !tsc_power_notice()) no = "not used: a sleep of the PC would not be noticed";
    if (no) {
        if (log) log(no, (double)f.QuadPart, 0);
        InterlockedExchange(&tsc_state, 3);
        return 0;
    }
    tsc_next = 0;   /* (the first reads find it due: tsc_maintain waits for the 2 s by today's path) */
    InterlockedExchange(&tsc_state, 2);
    return 1;
}
/* one reader at a time, the others go on; never waits */
static __declspec(noinline) void tsc_maintain(void) {
    if (tsc_done || InterlockedExchange(&tsc_busy, 1)) return;
    uint64_t t, v;
    const TscBlock *c = tsc_cur;
    if (tsc_done) goto out;
    if (!tsc_sec) {                       /* (how fast the CPU counter is, roughly: from the first 10 ms) */
        const uint64_t now = tsc_slow();
        if (now - tsc_first_v < 312500) goto out;
        tsc_sec = (uint64_t)((double)(tsc_now() - tsc_first_t) * 31250000.0 / (double)(now - tsc_first_v));
        tsc_next = tsc_first_t + 2 * tsc_sec;
        goto out;
    }
    if (tsc_now() < tsc_next) goto out;
    if (!tsc_pair(&t, &v)) { tsc_next = tsc_now() + tsc_sec / 100; goto out; }
    if (v <= tsc_first_v || t <= tsc_first_t) { tsc_leave("left: the counters do not run together", 0, 0); goto out; }
    const double s = (double)(v - tsc_first_v) / 31250000.0;
    if (c->tsc) {
        const double off = ((double)(int64_t)(tsc_line(c, t) - v)) * 0.032;   /* us */
        if (off > 1000 || off < -1000) { tsc_leave("left: away from Windows' counter by (us, after s)", off, s); goto out; }
    }
    if (!c->tsc || (tsc_nblocks == 2 && s >= 60) || (tsc_nblocks == 3 && s >= 600)) {
        TscBlock n = {0};
        n.tsc = 1;
        n.mult = (uint64_t)(((unsigned __int128)(v - tsc_first_v) << 64) / (t - tsc_first_t));
        n.t0 = t;
        const uint64_t had = c->tsc ? tsc_line(c, t) : v + c->extra;
        n.v0 = (had > v ? had : v) + TSC_MARGIN;
        tsc_publish(&n);
        if (tsc_log) tsc_log(tsc_nblocks == 2 ? "in use: the CPU's counter (MHz, after s)" : "measured again (MHz, after s)",
                             (double)(t - tsc_first_t) / s / 1e6, s);
    }
    tsc_next = t + tsc_sec;
out:
    InterlockedExchange(&tsc_busy, 0);
}
static inline uint64_t tsc_ticks(void) {
    for (;;) {
        const TscBlock *b = __atomic_load_n(&tsc_cur, __ATOMIC_ACQUIRE);
        uint64_t t, v;
        if (b->tsc) {
            t = tsc_now();
            v = tsc_line(b, t);
        } else {
            v = tsc_slow() + b->extra;
            t = tsc_now();
        }
        if (__builtin_expect(__atomic_load_n(&tsc_cur, __ATOMIC_ACQUIRE) != b, 0)) continue;
        if (__builtin_expect(t >= tsc_next, 0)) tsc_maintain();
        return v;
    }
}
