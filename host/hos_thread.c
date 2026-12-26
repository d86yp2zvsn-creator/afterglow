/* Guest threads: one host thread each, with its own Ctx, TLS block and thread-local region.

   TPIDR_EL0 (TLS): a 4 KB block per thread, TP in its middle. TOTK's main reads its one thread-local at TP+0x10
   (local-exec, after AArch64's 16-byte TCB); the area below TP is zeroed room for whatever the SDK's musl keeps
   there. TPIDRRO_EL0 (thread-local region): 0x200 bytes; the SDK's nn::os keeps the current ThreadType* at
   +0x1F8, so lifted SDK code that reads it inline finds the same thread the HLE knows. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION   /* (older Windows SDKs lack it: Windows 10 1803 and later take it) */
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#if defined(__aarch64__)
#define _mm_pause() __asm__ __volatile__("yield")   /* (arm64: the spin-wait hint) */
#else
#include <emmintrin.h>
#endif
#ifdef __EMSCRIPTEN__
#include <sched.h>
#include <stdatomic.h>
#include <unistd.h>
#endif
#include "hos_kwait.h"   /* (HOS_KERNEL_WAITADDR=1: hos_thread_wait / hos_thread_wake) */

struct HosThread {
    Ctx ctx;
    uint64_t guest_tt, entry, arg, stack, stack_size, id;
    uint64_t tls_block, tlr;
    int priority, ideal_core;
    uint64_t core_mask;
    uint64_t tls_slots[HOS_TLS_SLOTS];
    char name[48];
    HANDLE handle;
    int started;
    int starting;   /* (1 while another thread is in hos_thread_start wiring this one up: see hos_thread_destroy) */
    /* the kernel side (hos_svc.c): this thread's Horizon handle and the event it blocks on */
    uint32_t kernel_handle;
    HANDLE wake;
    volatile LONG wake_word;   /* (HOS_KERNEL_WAITADDR=1: the word it blocks on instead, host/hos_kwait.h) */
    /* virtual cores (HOS_VCORES): the core held + 1 (0: none), the last one, a better waiter's request, queued */
    int vc_held, vc_last, vc_queued;
    volatile int vc_kick;
    int64_t vc_since;
    CONDITION_VARIABLE vc_cv;
    /* (afterglow) fibers: the context running now (NULL: ctx, the thread's own), the thread's host fiber once it
       switched to a guest fiber */
    Ctx *volatile run_ctx;
    void *host_fiber;
    const char *volatile current_wait;
    uint64_t volatile wait_obj;
    struct HosWs *ws;   /* (HOS_HANDOFF_STATS: made by the thread itself, never freed) */
    int64_t wake_at;    /* (HOS_HANDOFF_STATS: when hos_thread_wake set its event) */
};

/* The SDK's own mutexes (InternalCriticalSection) tag a lock word with the owner's handle, read from
   ThreadType+0x1B0 through TLR+0x1F8 (sdk+0x13186c). Every thread gets a unique handle there. */
#define TT_HANDLE 0x1B0
static volatile LONG next_handle = 0x10000;
uint32_t hos_thread_handle(HosThread *t) { return t->kernel_handle; }

/* nnosInitialize gives the main thread the SDK's own ThreadType (it writes TLR+0x1F8): adopt it, so the HLE and the
   SDK agree on which object is the current thread. */
void hos_thread_adopt_guest(HosThread *t) {
    uint64_t tt = G64(t->tlr + 0x1F8);
    if (tt && tt != t->guest_tt) {
        t->guest_tt = tt;
        G32(tt + TT_HANDLE) = t->kernel_handle;
        G8(tt + 0x40) = 3; /* ThreadState_Started */
    }
}
int hos_thread_prio(HosThread *t) { return t->priority; }

int hos_trace;
#ifndef AFTERGLOW_GAME_LIB
extern const uint64_t hos_thread_start_hook, hos_thread_exit_hook;   /* gen/hos_image.c */
#endif
static _Thread_local HosThread *cur;
static SRWLOCK threads_lock = SRWLOCK_INIT;
static HosThread *threads[1024];
static int nthreads;
static volatile LONG64 next_id = 0x50;

HosThread *hos_self(void) { return cur; }
Ctx *hos_ctx(void) { return cur ? (cur->run_ctx ? cur->run_ctx : &cur->ctx) : NULL; }
Ctx *hos_thread_ctx(HosThread *t) { return t ? (t->run_ctx ? t->run_ctx : &t->ctx) : NULL; }
static void ws_marker(HosThread *t, const char *what);
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t obj) {
    if (!t) t = cur;
    if (t) { t->current_wait = what; t->wait_obj = obj; }
    if (t && t == cur && hos_ws_on()) ws_marker(t, what);
}
void hos_thread_clear_wait(HosThread *t) {
    if (!t) t = cur;
    if (t) { t->current_wait = NULL; t->wait_obj = 0; }
    if (t && t == cur && hos_ws_on()) ws_marker(t, NULL);
}
const char *hos_thread_get_wait(HosThread *t, uint64_t *out_obj) {
    if (!t) return NULL;
    if (out_obj) *out_obj = t->wait_obj;
    return t->current_wait;
}
void hos_threads_dump(void) {
    AcquireSRWLockShared(&threads_lock);
    hos_log("Thread dump (%d threads):", nthreads);
    for (int i = 0; i < nthreads; i++) {
        HosThread *t = threads[i];
        if (!t) continue;
        uint64_t wobj = 0;
        const char *w = hos_thread_get_wait(t, &wobj);
        char bt[256];
        bt[0] = 0;
        hos_thread_backtrace(t, bt, sizeof bt);
        hos_log("  thread %d '%s' (prio %d, core %d, vc_held %d, vc_queued %d): wait=%s (obj=%#llx) %s",
                i, t->name, t->priority, hos_thread_core(t), t->vc_held, t->vc_queued,
                w ? w : "RUNNING", (unsigned long long)wobj, bt);
    }
    ReleaseSRWLockShared(&threads_lock);
}

/* ---- HOS_HANDOFF_STATS=1 (diagnostic): where guest threads block, and how long a hand-off takes ---------------
   Each thread counts its own waits by kind (the wait markers above, hos_ws_begin regions): entries, sleeps, time,
   longest, signal-to-running latency; hos_handoff_report prints them each HOS_PROFILE interval. Only the thread
   writes its counters (relaxed atomics); the reporter keeps the previous values for the deltas. */
#define WS_LD(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WS_ST(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
#define WS_ADD(x, v) WS_ST(x, WS_LD(x) + (v))
#define WS_MAX(x, v) do { if ((v) > WS_LD(x)) WS_ST(x, (v)); } while (0)
enum { WS_KINDS = 24 };
/* (work 2: a spin; ok = found it, okns = time to find it, okh = found within 2 / 5 / 10 us, lost = found it and slept
   anyway. work 3: a part of another wait kind's time, hos_ws_part: listed, not added to the time blocked) */
typedef struct { const char *what; int work; int64_t n, sleeps, ns, max, wn, wns, wmax, ok, iters, okns, okh[3], lost; } WsKind;
typedef struct HosWs {
    WsKind k[WS_KINDS];
    int nk;
    const char *open;                /* the wait or region in progress: k[open_kind], since t0 */
    int open_kind, in_sleep, core;   /* (core: the last number the thread was told + 1) */
    int64_t t0, spun_n, spun_ns, yields, core_q, core_shared;
    /* the reporter's values at the last report */
    int64_t was_n[WS_KINDS], was_sleeps[WS_KINDS], was_ns[WS_KINDS], was_wn[WS_KINDS], was_wns[WS_KINDS];
    int64_t was_ok[WS_KINDS], was_iters[WS_KINDS], was_okns[WS_KINDS], was_okh[WS_KINDS][3], was_lost[WS_KINDS];
    int64_t was_spun_n, was_spun_ns, was_yields, was_core_q, was_core_shared;
} HosWs;
static struct { int64_t n, ns, max; } hws[HWS_COUNT];

int hos_ws_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_HANDOFF_STATS"), *p = getenv("HOS_PROFILE");
        const int v = e && atoi(e) != 0;
        if (v && !(p && atoi(p) > 0)) hos_log("HOS_HANDOFF_STATS: printed every HOS_PROFILE=<seconds>, which is not set");
        on = v;
    }
    return on;
}
int hos_parallel_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_PARALLEL");
        const int v = e && atoi(e) != 0;
        if (v) hos_log("threads: HOS_PARALLEL: an unlock wakes one sleeper, a semaphore release n, an autoclear event one");
        on = v;
    }
    return on;
}
static HosWs *ws_self(HosThread *t) {   /* (t: the calling thread) */
    if (!t->ws) __atomic_store_n(&t->ws, (HosWs *)calloc(1, sizeof(HosWs)), __ATOMIC_RELEASE);
    return t->ws;
}
static int ws_kind(HosWs *w, const char *what, int work) {
    for (int i = 0; i < w->nk; i++)
        if (w->k[i].what == what) return i;
    for (int i = 0; i < w->nk; i++)
        if (!strcmp(w->k[i].what, what)) return i;
    if (w->nk == WS_KINDS) return WS_KINDS - 1;   /* (full: the last kind takes the rest) */
    w->k[w->nk].what = what;
    w->k[w->nk].work = work;
    __atomic_store_n(&w->nk, w->nk + 1, __ATOMIC_RELEASE);
    return w->nk - 1;
}
static void ws_close(HosWs *w) {
    if (!w->open) return;
    WsKind *k = &w->k[w->open_kind];
    const int64_t d = hos_now_ns() - w->t0;
    WS_ADD(k->ns, d);
    WS_MAX(k->max, d);
    __atomic_store_n(&w->open, (const char *)NULL, __ATOMIC_RELEASE);
}
static void ws_open(HosWs *w, const char *what, int work) {
    if (w->open) ws_close(w);
    WS_ST(w->open_kind, ws_kind(w, what, work));
    WS_ADD(w->k[w->open_kind].n, 1);
    WS_ST(w->t0, hos_now_ns());
    __atomic_store_n(&w->open, what, __ATOMIC_RELEASE);
}
static void ws_marker(HosThread *t, const char *what) {
    HosWs *w = ws_self(t);
    if (!w) return;
    if (!what) ws_close(w);
    else if (strcmp(what, "SwitchToFiber")) ws_open(w, what, 0);   /* (a fiber switch is not a wait) */
}
void hos_ws_begin(const char *what, int work) {
    HosWs *w = cur && hos_ws_on() ? ws_self(cur) : NULL;
    if (w) ws_open(w, what, work);
}
void hos_ws_end(void) {
    if (cur && hos_ws_on() && cur->ws) ws_close(cur->ws);
}
void hos_ws_wake(const char *what, int64_t lat_ns) {
    HosWs *w = cur && hos_ws_on() ? ws_self(cur) : NULL;
    if (!w || lat_ns < 0) return;
    WsKind *k = &w->k[ws_kind(w, what, 0)];
    WS_ADD(k->wn, 1);
    WS_ADD(k->wns, lat_ns);
    WS_MAX(k->wmax, lat_ns);
}
void hos_ws_spin(const char *what, int64_t ns, int ok, int64_t iters) {
    HosWs *w = cur && hos_ws_on() ? ws_self(cur) : NULL;
    if (!w) return;
    WsKind *k = &w->k[ws_kind(w, what, 2)];
    WS_ADD(k->n, 1);
    WS_ADD(k->ns, ns);
    WS_MAX(k->max, ns);
    WS_ADD(k->ok, ok != 0);
    WS_ADD(k->iters, iters);
    if (ok) {
        static const int64_t within[3] = {2000, 5000, 10000};
        WS_ADD(k->okns, ns);
        for (int i = 0; i < 3; i++)
            if (ns < within[i]) WS_ADD(k->okh[i], 1);
    }
}
void hos_ws_spin_lost(const char *what) {
    HosWs *w = cur && hos_ws_on() ? ws_self(cur) : NULL;
    if (w) WS_ADD(w->k[ws_kind(w, what, 2)].lost, 1);
}
void hos_ws_part(const char *what, int64_t ns) {
    HosWs *w = cur && hos_ws_on() ? ws_self(cur) : NULL;
    if (!w || ns < 0) return;
    WsKind *k = &w->k[ws_kind(w, what, 3)];
    WS_ADD(k->n, 1);
    WS_ADD(k->ns, ns);
    WS_MAX(k->max, ns);
}
void hos_ws_count(int which, int64_t ns) {
    if (which < 0 || which >= HWS_COUNT || !hos_ws_on()) return;
    __atomic_add_fetch(&hws[which].n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&hws[which].ns, ns, __ATOMIC_RELAXED);
    int64_t m = __atomic_load_n(&hws[which].max, __ATOMIC_RELAXED);
    while (ns > m && !__atomic_compare_exchange_n(&hws[which].max, &m, ns, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}
/* "shared": the thread told core k before this one, under 2 ms ago, still holds k and is not blocked, so two threads
   that both believe they are on core k run guest code at once (the console never does that) */
static HosWs *ws_core_last[8];
static int64_t ws_core_at[8];
void hos_ws_core(HosThread *t, int core) {
    HosWs *w = t && t == cur && hos_ws_on() ? ws_self(t) : NULL;
    if (!w) return;
    WS_ADD(w->core_q, 1);
    WS_ST(w->core, core + 1);
    const int64_t now = hos_now_ns();
    HosWs *prev = __atomic_exchange_n(&ws_core_last[core & 7], w, __ATOMIC_ACQ_REL);
    const int64_t at = __atomic_exchange_n(&ws_core_at[core & 7], now, __ATOMIC_RELAXED);
    if (prev && prev != w && now - at < 2000000 && !__atomic_load_n(&prev->open, __ATOMIC_ACQUIRE) &&
        !WS_LD(prev->in_sleep) && WS_LD(prev->core) == core + 1)
        WS_ADD(w->core_shared, 1);
}
/* (hos_cv_sleep / hos_thread_wait: a sleep inside the marked wait, or a wait of its own if none is marked) */
static HosWs *ws_sleep_begin(HosThread *t, const char *unmarked, int *mine) {
    HosWs *w = t && t == cur && hos_ws_on() ? ws_self(t) : NULL;
    *mine = 0;
    if (!w) return NULL;
    if (!w->open) ws_open(w, unmarked, 0), *mine = 1;
    WS_ADD(w->k[w->open_kind].sleeps, 1);
    WS_ST(w->in_sleep, 1);
    return w;
}
static void ws_sleep_end(HosWs *w, int mine) {
    if (!w) return;
    WS_ST(w->in_sleep, 0);
    if (mine) ws_close(w);
}

/* (listed every interval however little they are blocked: MainThread and GXRenderThread, the frame's two threads,
   and any thread whose name starts with an entry of HOS_HANDOFF_THREADS (comma-separated). The other lines are the 32
   most blocked; in the hub and later the network and UI threads fill them and the frame's two dropped out) */
static int ws_always_listed(const char *name) {
    static char extra[256];
    static int got;
    if (!got) {
        const char *v = getenv("HOS_HANDOFF_THREADS");
        if (v) snprintf(extra, sizeof extra, "%s", v);
        got = 1;
    }
    if (!strcmp(name, "MainThread") || !strcmp(name, "GXRenderThread")) return 1;
    for (const char *p = extra; *p;) {
        const char *e = strchr(p, ',');
        const size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n && !strncmp(name, p, n)) return 1;
        p += n + (e != NULL);
    }
    return 0;
}

void hos_handoff_report(double wall_ns) {
    hos_sync_stats_report();
    if (!hos_ws_on() || wall_ns <= 0) return;
    enum { MAXR = 1024, MAXA = 48 };
    static struct { HosThread *t; HosWs *w; int64_t blocked, key; int quiet; } r[MAXR];
    static struct { const char *what; int64_t n, ns, max; } agg[MAXA];
    static int64_t was_n[HWS_COUNT], was_ns[HWS_COUNT];
    int nagg = 0, nr = 0;
    const int64_t now = hos_now_ns();
    char line[1000];
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads && nr < MAXR; i++) {
        HosWs *w = __atomic_load_n(&threads[i]->ws, __ATOMIC_ACQUIRE);
        if (!w) continue;
        const int nk = __atomic_load_n(&w->nk, __ATOMIC_ACQUIRE);
        int64_t b = 0, act = 0;
        for (int k = 0; k < nk; k++) {
            if (!w->k[k].work) b += WS_LD(w->k[k].ns) - w->was_ns[k];
            act += WS_LD(w->k[k].n) - w->was_n[k];
            const int64_t wn = WS_LD(w->k[k].wn) - w->was_wn[k];
            if (!wn) continue;
            int a = 0;
            while (a < nagg && strcmp(agg[a].what, w->k[k].what)) a++;
            if (a == nagg && nagg < MAXA) agg[nagg++] = (__typeof__(agg[0])){w->k[k].what, 0, 0, 0};
            if (a < nagg) {
                agg[a].n += wn;
                agg[a].ns += WS_LD(w->k[k].wns) - w->was_wns[k];
                if (WS_LD(w->k[k].wmax) > agg[a].max) agg[a].max = WS_LD(w->k[k].wmax);
            }
        }
        const char *o = __atomic_load_n(&w->open, __ATOMIC_ACQUIRE);
        const int64_t open_ns = o ? now - WS_LD(w->t0) : 0;
        if (!b && !act && !open_ns && WS_LD(w->core_q) == w->was_core_q) continue;
        r[nr].t = threads[i], r[nr].w = w, r[nr].blocked = b;
        r[nr].key = b + (open_ns < (int64_t)wall_ns ? open_ns : (int64_t)wall_ns);
        /* (quiet: in one wait the whole interval, nothing entered or left. Listed by name only at the end: the game's
           ~40 idle pool threads would otherwise fill the lines before the workers that do wake up) */
        r[nr].quiet = !act && open_ns >= (int64_t)wall_ns;
        nr++;
    }
    for (int i = 0; i < nr; i++)   /* (most blocked first, the quiet ones last) */
        for (int j = i + 1; j < nr; j++)
            if (r[j].quiet < r[i].quiet || (r[j].quiet == r[i].quiet && r[j].key > r[i].key)) {
                __typeof__(r[0]) x = r[i]; r[i] = r[j]; r[j] = x;
            }
    hos_log("handoff: over %.2f s, by thread: time blocked (share of the interval); waits: ms / entries (slept), "
            "longest ms, signal-to-running mean / longest us", wall_ns / 1e9);
    for (int i = 0; i < nr; i++) {
        HosWs *w = r[i].w;
        const int nk = __atomic_load_n(&w->nk, __ATOMIC_ACQUIRE);
        int len = 0;
        if ((i < 32 || ws_always_listed(r[i].t->name)) && !r[i].quiet) {
            const int core = WS_LD(w->core);
            len = snprintf(line, sizeof line, "handoff: %s", r[i].t->name);
            if (core)
                len += snprintf(line + len, sizeof line - len, " [core %d: %lld asks, %lld shared]", core - 1,
                                (long long)(WS_LD(w->core_q) - w->was_core_q),
                                (long long)(WS_LD(w->core_shared) - w->was_core_shared));
            len += snprintf(line + len, sizeof line - len, ": blocked %.1f ms (%.0f%%)", r[i].blocked / 1e6,
                            r[i].blocked * 100.0 / wall_ns);
            const char *o = __atomic_load_n(&w->open, __ATOMIC_ACQUIRE);
            if (o) len += snprintf(line + len, sizeof line - len, ", now in %s for %.0f ms", o, (now - WS_LD(w->t0)) / 1e6);
            int order[WS_KINDS];
            for (int k = 0; k < nk; k++) order[k] = k;
            for (int a = 0; a < nk; a++)
                for (int b = a + 1; b < nk; b++)
                    if (WS_LD(w->k[order[b]].ns) - w->was_ns[order[b]] > WS_LD(w->k[order[a]].ns) - w->was_ns[order[a]]) {
                        const int x = order[a]; order[a] = order[b]; order[b] = x;
                    }
            for (int j = 0; j < nk && j < 8 && len < (int)sizeof line - 160; j++) {
                const int k = order[j];
                WsKind *q = &w->k[k];
                const int64_t n = WS_LD(q->n) - w->was_n[k], ns = WS_LD(q->ns) - w->was_ns[k];
                const int64_t sl = WS_LD(q->sleeps) - w->was_sleeps[k], wn = WS_LD(q->wn) - w->was_wn[k];
                if (!n && !ns && !wn) continue;
                if (q->work == 2) {   /* (a spin: ms / spins (found it: mean us to find it, how many within 2 / 5 /
                                         10 us; lost = found it and slept anyway), longest ms, mean pause loops per spin) */
                    const int64_t ok = WS_LD(q->ok) - w->was_ok[k], it = WS_LD(q->iters) - w->was_iters[k];
                    const int64_t okns = WS_LD(q->okns) - w->was_okns[k], lost = WS_LD(q->lost) - w->was_lost[k];
                    len += snprintf(line + len, sizeof line - len, "; %s [busy] %.2f/%lld (found %lld", q->what, ns / 1e6,
                                    (long long)n, (long long)ok);
                    if (ok)
                        len += snprintf(line + len, sizeof line - len, " in %.1f us, %lld/%lld/%lld within 2/5/10 us",
                                        okns / 1e3 / ok, (long long)(WS_LD(q->okh[0]) - w->was_okh[k][0]),
                                        (long long)(WS_LD(q->okh[1]) - w->was_okh[k][1]),
                                        (long long)(WS_LD(q->okh[2]) - w->was_okh[k][2]));
                    if (lost) len += snprintf(line + len, sizeof line - len, ", lost %lld", (long long)lost);
                    len += snprintf(line + len, sizeof line - len, ") max %.3f loops %.0f", WS_LD(q->max) / 1e6,
                                    n ? (double)it / n : 0.0);
                    continue;
                }
                if (q->work == 3) {   /* (a part of another kind's waits: ms / waits, longest ms) */
                    len += snprintf(line + len, sizeof line - len, "; %s [part] %.1f/%lld max %.1f", q->what, ns / 1e6,
                                    (long long)n, WS_LD(q->max) / 1e6);
                    continue;
                }
                len += snprintf(line + len, sizeof line - len, "; %s%s %.1f/%lld (%lld) max %.1f", q->what,
                                q->work ? " [busy]" : "", ns / 1e6, (long long)n, (long long)sl, WS_LD(q->max) / 1e6);
                if (wn)
                    len += snprintf(line + len, sizeof line - len, " wake %.0f/%.0f", (WS_LD(q->wns) - w->was_wns[k]) / 1e3 / wn,
                                    WS_LD(q->wmax) / 1e3);
            }
            const int64_t sn = WS_LD(w->spun_n) - w->was_spun_n, y = WS_LD(w->yields) - w->was_yields;
            if (sn && len < (int)sizeof line - 80)
                len += snprintf(line + len, sizeof line - len, "; short sleeps spun %.1f ms/%lld",
                                (WS_LD(w->spun_ns) - w->was_spun_ns) / 1e6, (long long)sn);
            if (y && len < (int)sizeof line - 40) len += snprintf(line + len, sizeof line - len, "; yields %lld", (long long)y);
            hos_log("%s", line);
        }
        for (int k = 0; k < nk; k++) {
            WsKind *q = &w->k[k];
            w->was_n[k] = WS_LD(q->n), w->was_sleeps[k] = WS_LD(q->sleeps), w->was_ns[k] = WS_LD(q->ns);
            w->was_wn[k] = WS_LD(q->wn), w->was_wns[k] = WS_LD(q->wns);
            w->was_ok[k] = WS_LD(q->ok), w->was_iters[k] = WS_LD(q->iters);
            w->was_okns[k] = WS_LD(q->okns), w->was_lost[k] = WS_LD(q->lost);
            for (int i = 0; i < 3; i++) w->was_okh[k][i] = WS_LD(q->okh[i]);
            __atomic_store_n(&q->max, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&q->wmax, 0, __ATOMIC_RELAXED);
        }
        w->was_spun_n = WS_LD(w->spun_n), w->was_spun_ns = WS_LD(w->spun_ns), w->was_yields = WS_LD(w->yields);
        w->was_core_q = WS_LD(w->core_q), w->was_core_shared = WS_LD(w->core_shared);
    }
    int len = 0, nquiet = 0;
    for (int i = 0; i < nr; i++) nquiet += r[i].quiet;
    if (nquiet) {
        len = snprintf(line, sizeof line, "handoff: %d threads in one wait the whole interval:", nquiet);
        for (int i = 0, k = 0; i < nr && len < (int)sizeof line - 64; i++)
            if (r[i].quiet) {
                const char *o = __atomic_load_n(&r[i].w->open, __ATOMIC_ACQUIRE);
                len += snprintf(line + len, sizeof line - len, "%s %s (%s)", k++ ? "," : "", r[i].t->name, o ? o : "?");
            }
        hos_log("%s", line);
    }
    /* core numbers in use: which threads were told which */
    len = snprintf(line, sizeof line, "handoff: threads by the core number they were told last:");
    for (int c = 0, first = 1; c < 8; c++) {
        int any = 0;
        for (int i = 0; i < nthreads && len < (int)sizeof line - 64; i++) {
            HosWs *w = __atomic_load_n(&threads[i]->ws, __ATOMIC_ACQUIRE);
            if (!w || WS_LD(w->core) != c + 1) continue;
            if (!any) len += snprintf(line + len, sizeof line - len, "%s core %d:", first ? "" : ";", c);
            len += snprintf(line + len, sizeof line - len, "%s %s", any ? "," : "", threads[i]->name);
            any = 1, first = 0;
        }
    }
    ReleaseSRWLockShared(&threads_lock);
    hos_log("%s", line);
    int64_t dn[HWS_COUNT], dns[HWS_COUNT], mx[HWS_COUNT];
    for (int i = 0; i < HWS_COUNT; i++) {
        const int64_t n = __atomic_load_n(&hws[i].n, __ATOMIC_RELAXED), ns = __atomic_load_n(&hws[i].ns, __ATOMIC_RELAXED);
        dn[i] = n - was_n[i], dns[i] = ns - was_ns[i], was_n[i] = n, was_ns[i] = ns;
        mx[i] = __atomic_exchange_n(&hws[i].max, 0, __ATOMIC_RELAXED);
    }
    hos_log("handoff: kernel klock %lld takes, waited %.2f ms (longest %.3f), held %.2f ms (longest %.3f); %lld kernel "
            "mutex hand-offs to a waiter; mw_lock %lld takes, waited %.2f ms (longest %.3f)",
            (long long)dn[HWS_KLOCK_WAIT], dns[HWS_KLOCK_WAIT] / 1e6, mx[HWS_KLOCK_WAIT] / 1e6, dns[HWS_KLOCK_HOLD] / 1e6,
            mx[HWS_KLOCK_HOLD] / 1e6, (long long)dn[HWS_KERNEL_HANDOFF], (long long)dn[HWS_MWLOCK_WAIT],
            dns[HWS_MWLOCK_WAIT] / 1e6, mx[HWS_MWLOCK_WAIT] / 1e6);
    hos_log("handoff: WaitAny %lld pokes (wake all), %lld wake-ups with nothing ready, %lld re-polls with nothing, %lld "
            "found only by a re-poll; nn::os mutex %lld unlocks woke every sleeper, %lld takes refused (free but owed), "
            "%lld waits refused while free (hand-off rule) %.1f ms (longest %.1f)",
            (long long)dn[HWS_MW_POKE], (long long)dn[HWS_MW_EMPTY_WAKE], (long long)dn[HWS_MW_REPOLL],
            (long long)dn[HWS_MW_FOUND_BY_REPOLL], (long long)dn[HWS_MUTEX_WAKEALL], (long long)dn[HWS_MUTEX_BARRED],
            (long long)dn[HWS_MUTEX_BARRED_WAIT], dns[HWS_MUTEX_BARRED_WAIT] / 1e6, mx[HWS_MUTEX_BARRED_WAIT] / 1e6);
    len = snprintf(line, sizeof line, "handoff: signal to running, all threads (count, mean / longest us):");
    for (int a = 0; a < nagg && len < (int)sizeof line - 96; a++)
        len += snprintf(line + len, sizeof line - len, "%s %s %lld, %.0f / %.0f", a ? ";" : "", agg[a].what,
                        (long long)agg[a].n, agg[a].ns / 1e3 / agg[a].n, agg[a].max / 1e3);
    hos_log("%s", line);
}
uint64_t hos_thread_guest(HosThread *t) { return t->guest_tt; }
uint64_t hos_thread_id(HosThread *t) { return t->id; }
const char *hos_thread_name(HosThread *t) { return t->name; }
uint64_t *hos_tls_slots(HosThread *t) { return t->tls_slots; }
/* The core a thread runs on. Most of TOTK's threads have no ideal core (-2, "use default") and a one-core affinity
   mask, so the mask decides; the engine keys per-core resources (its command memory arenas, for one) on
   GetCurrentCoreNumber, so threads pinned to different cores must report different ones. */
/* HOS_PIN_BY_CORE=1 (experiment): every game thread runs on the host's logical core 2 x its core number (one per
   physical core on SMT machines), so threads the game puts on the same core never run at the same time, as on the
   Switch, where TOTK keeps per-core data without locks (both MacNativeGames and totk-pc-recomp found it relies on
   that); they are still time-sliced at any instruction, not scheduled by priority as Horizon does. */
static void pin_by_core(HosThread *t) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
    static int on = -1;
    if (on < 0) on = getenv("HOS_PIN_BY_CORE") != NULL;
    if (on && t->handle) SetThreadAffinityMask(t->handle, (DWORD_PTR)1 << (2 * hos_thread_core(t)));
#else
    (void)t;
#endif
}
void hos_thread_affinity(HosThread *t, int ideal, uint64_t mask) {
    if (ideal >= 0) t->ideal_core = ideal;
    if (mask) t->core_mask = mask;
    pin_by_core(t);
}
uint64_t hos_thread_mask(HosThread *t) { return t->core_mask; }
void hos_thread_boost(int level) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
    static int off = -1;
    if (off < 0) off = getenv("HOS_NO_PRIORITIES") != NULL;
    if (!off) SetThreadPriority(GetCurrentThread(), level >= 2 ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_ABOVE_NORMAL);
#else
    (void)level;
#endif
}

int hos_cores(void) {
    static int n;
    if (!n) {
        const char *e = getenv("HOS_CORES");
        n = e && atoi(e) >= 1 && atoi(e) <= 8 ? atoi(e) : 6;   /* (afterglow: a Switch 2 application's six) */
        if (!e && hos_game_cores()) n = hos_game_cores();   /* (totk_cores.c: the game set up for more cores) */
    }
    return n;
}
int hos_thread_core(HosThread *t) {
    if (!t) return 0;
    if (t->vc_held) return t->vc_held - 1;   /* (virtual cores: the one it holds) */
    const int n = hos_cores();
    if (t->ideal_core >= 0) return t->ideal_core % n;
    /* the mask's lowest core, wrapped (a thread pinned past the cores there are shares a core number: the extra
       BaseProc executors, totk_cores.c) */
    return t->core_mask ? (int)(__builtin_ctzll(t->core_mask) % (unsigned)n) : 0;
}
void hos_thread_stack(HosThread *t, uint64_t *addr, uint64_t *size) { *addr = t->stack; *size = t->stack_size; }

int hos_thread_priority(HosThread *t, int set, int value) {
    int old = t->priority;
    if (set) t->priority = value;
    return old;
}

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include "win/log_async.h"   /* the async stderr writer: log_queue, log_flush (console or pipe) */
#else
static int log_queue(const char *line) { (void)line; return 0; }
static void log_flush(void) {}
#endif

void hos_log_flush(void) { log_flush(); }

void hos_log(const char *fmt, ...) {
    char buf[1024], line[1100];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    snprintf(line, sizeof line, "[hos %s] %s\n", cur ? cur->name : "host", buf);
    if (hos_crash_on) hos_crash_line(line);   /* (HOS_CRASH_REPORT=1: the last 200 lines, host/win/crash.c) */
    if (log_queue(line)) return;
    fputs(line, stderr);
    fflush(stderr);
}

void hos_fatal(Ctx *c, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!c) c = hos_ctx();
    log_flush();
    fprintf(stderr, "[hos %s] FATAL: %s", cur ? cur->name : "host", buf);
    if (c) fprintf(stderr, " (lr %#llx sp %#llx)", (unsigned long long)c->x[30], (unsigned long long)c->x[31]);
    fprintf(stderr, "\n");
    fflush(stderr);
    void hos_backtrace(void), hos_hostcall_stats(void);
    hos_backtrace();
    hos_hostcall_stats();
    hos_crash_fatal(c, buf);   /* (HOS_CRASH_REPORT=1: afterglow_crash.txt) */
    ExitProcess(3);
}

/* Traps from the lifted code (rt/a64_rt.c): name the thread, then stop. */
void a64_on_trap(Ctx *c, uint64_t pc, uint32_t insn, const char *why) {
    hos_fatal(c, "%s at %#llx (insn %08x)", why, (unsigned long long)pc, insn);
}

static void setup_guest(HosThread *t) {
    t->tls_block = hos_sys_alloc(0x1000, 0x1000);
    t->tlr = hos_sys_alloc(0x200, 0x200);
    G64(t->tlr + 0x1F8) = t->guest_tt;
    t->kernel_handle = (uint32_t)InterlockedIncrement(&next_handle);
    if (t->guest_tt) {
        G32(t->guest_tt + TT_HANDLE) = t->kernel_handle;
        G8(t->guest_tt + 0x40) = t->started ? 3 : 1;
    }
    /* (afterglow) SDK 22's InternalCriticalSection::IsLockedByCurrentThread reads the owner handle from TLR+0x110
       directly (SDK 21: ThreadType+0x1B0 through TLR+0x1F8). Left 0, every free mutex looked held by the caller
       and the first heap lock aborted in pthread_mutex_lock. */
    G32(t->tlr + 0x110) = t->kernel_handle;
    t->wake = CreateEventA(NULL, FALSE, FALSE, NULL);   /* auto-reset: one signal, one wake-up */
    Ctx *c = &t->ctx;
    memset(c, 0, sizeof *c);
    c->tpidr_el0 = t->tls_block + 0x800;
    c->tpidrro_el0 = t->tlr;
    c->thread = t;
}

static void track(HosThread *t) {
    AcquireSRWLockExclusive(&threads_lock);
    if (nthreads < 1024) threads[nthreads++] = t;
    ReleaseSRWLockExclusive(&threads_lock);
}

/* Host handles of every running guest thread, for the profiler (hos_prof.c). */
int hos_thread_handles(HANDLE *out, const char **names, int max) {
    int n = 0;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads && n < max; i++)
        if (threads[i]->handle) { out[n] = threads[i]->handle; names[n] = threads[i]->name; n++; }
    ReleaseSRWLockShared(&threads_lock);
    return n;
}

/* (afterglow) Every guest thread's name and guest registers as of its last call out of lifted code, with its
   frame chain from x29: what each thread of a stalled game waits in (HOS_STATS_AFTER). */
void hos_thread_dump(void) {
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads; i++) {
        const Ctx *c = &threads[i]->ctx;
        char bt[400];
        int n = 0;
        uint64_t fp = c->x[29];
        for (int k = 0; k < 12 && fp && !(fp & 15) && ((fp >= 0x01000000 && fp < 0x07000000) || (fp >= 0x80000000 && fp < HOS_GUEST_SPACE)) && n < (int)sizeof bt - 24; k++) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(GP(fp), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
            n += snprintf(bt + n, sizeof bt - n, " %#llx", (unsigned long long)G64(fp + 8));
            const uint64_t next = G64(fp);
            if (next <= fp) break;
            fp = next;
        }
        bt[n] = 0;
        hos_log("thread %-24s lr %#llx sp %#llx x0 %#llx; frames%s", threads[i]->name, (unsigned long long)c->x[30],
                (unsigned long long)c->x[31], (unsigned long long)c->x[0], bt);
        /* registers (current at the call out), with the text a register (or the word it points to) leads to */
        for (int r = 0; r < 29; r++) {
            uint64_t v = c->x[r], s = 0;
            MEMORY_BASIC_INFORMATION mbi;
            for (int hop = 0; hop < 2; hop++) {
                if (!((v >= 0x01000000 && v < 0x07000000) || (v >= 0x80000000 && v < HOS_GUEST_SPACE - 64))) break;
                if (!VirtualQuery(GP(v), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
                const uint8_t *p = (const uint8_t *)GP(v);
                int k = 0;
                while (k < 48 && p[k] >= 0x20 && p[k] < 0x7f) k++;
                if (k >= 6 && (p[k] == 0 || k == 48)) { s = v; break; }
                v = G64(v);
            }
            if (s) hos_log("thread %s:   x%d %#llx -> \"%.48s\"", threads[i]->name, r, (unsigned long long)c->x[r],
                           (const char *)GP(s));
        }
    }
    ReleaseSRWLockShared(&threads_lock);
}

#if defined(_WIN32)
/* (dt17) for the crash report (win/crash.c, HOS_CRASH_REPORT=1): every guest thread as text: name, what it waits in, its guest
   registers as of its last call out of lifted code, and the return addresses of its frame chain. Report only.
   It must not hang a crash handler: the list's lock is only tried (a crash may hold it; then the list is read without it), the
   threads are not stopped (a stopped thread may hold a lock the report needs), every read of a thread or of guest memory is inside
   a guard, and the work is bounded: 256 threads, 16 frames each, the caller's buffer. No strings from memory, no memory contents. */
static size_t ct_put(char *out, size_t cap, size_t len, const char *fmt, ...) {
    if (len + 1 >= cap) return len;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(out + len, cap - len, fmt, ap);
    va_end(ap);
    if (n <= 0) return len;
    return (size_t)n < cap - len ? len + (size_t)n : cap - 1;
}
static size_t ct_one(char *out, size_t cap, size_t len, int i, const HosThread *crashing) {
    const size_t len0 = len;
    __try {
        const HosThread *t = threads[i];
        if (t) {
            const Ctx *c = t->run_ctx ? t->run_ctx : &t->ctx;
            const char *w = t->current_wait;
            len = ct_put(out, cap, len, "thread %.47s%s: %s%.60s (object %#llx)\n", t->name, t == crashing ? " (the crashing thread)" : "",
                         w ? "waits in " : "running", w ? w : "", (unsigned long long)t->wait_obj);
            for (int r = 0; r < 31; r++)
                len = ct_put(out, cap, len, "%sx%d %#llx%s", r % 4 ? " " : "  ", r, (unsigned long long)c->x[r],
                             r % 4 == 3 || r == 30 ? "\n" : "");
            len = ct_put(out, cap, len, "  sp %#llx; return addresses from the frame chain:", (unsigned long long)c->x[31]);
            uint64_t fp = c->x[29];
            for (int k = 0; k < 16 && fp && !(fp & 15) && ((fp >= 0x01000000 && fp < 0x07000000) || (fp >= 0x80000000 && fp < HOS_GUEST_SPACE - 16)); k++) {
                MEMORY_BASIC_INFORMATION mbi;
                if (!VirtualQuery(GP(fp), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
                len = ct_put(out, cap, len, " %#llx", (unsigned long long)G64(fp + 8));
                const uint64_t next = G64(fp);
                if (next <= fp) break;
                fp = next;
            }
            len = ct_put(out, cap, len, "\n");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        len = ct_put(out, cap, len0, "thread %d: could not be read\n", i);
    }
    return len;
}
size_t hos_thread_crash_text(char *out, size_t cap, const HosThread *crashing) {
    size_t len = 0;
    if (!cap) return 0;
    out[0] = 0;
    const int locked = TryAcquireSRWLockShared(&threads_lock) != 0;
    int n = nthreads;
    if (n < 0) n = 0;
    if (n > 256) n = 256;
    if (!locked) len = ct_put(out, cap, len, "(the thread list's lock was held: read without it)\n");
    for (int i = 0; i < n && len + 1500 < cap; i++) len = ct_one(out, cap, len, i, crashing);
    if (nthreads > n) len = ct_put(out, cap, len, "(%d more threads not listed)\n", nthreads - n);
    if (locked) ReleaseSRWLockShared(&threads_lock);
    return len;
}
#endif

/* HOS_FP_REPORT=1 (debugging): the FPCR / FPSR of the busiest game threads, with the thread stats */
int hos_thread_fp_report(char *out, int cap) {
    int len = 0;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads && len < cap - 64; i++) {
        const char *nm = threads[i]->name;
        if (strstr(nm, "Main") || strstr(nm, "Worker") || strstr(nm, "Executor"))
            len += snprintf(out + len, cap - len, " %s fpcr %llx fpsr %llx;", nm,
                            (unsigned long long)threads[i]->ctx.fpcr, (unsigned long long)threads[i]->ctx.fpsr);
    }
    ReleaseSRWLockShared(&threads_lock);
    return len;
}

HosThread *hos_thread_by_handle(uint32_t h) {
    HosThread *r = NULL;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads; i++)
        if (threads[i]->kernel_handle == h) { r = threads[i]; break; }
    ReleaseSRWLockShared(&threads_lock);
    return r;
}

/* Block on the thread's wake event (the kernel layer's lock must not be held; HOS_KERNEL_WAITADDR=1: on its word). */
void hos_thread_wait(HosThread *t, int64_t timeout_ns, int *timed_out) {
    const int kw = hos_kw_on();
    if (kw && hos_kw_spin(&t->wake_word, timeout_ns)) {   /* (still on its core: a wake-up that came at once) */
        if (hos_ws_on()) __atomic_store_n(&t->wake_at, 0, __ATOMIC_RELAXED);
        *timed_out = 0;
        return;
    }
    DWORD ms = timeout_ns < 0 ? INFINITE : (DWORD)((timeout_ns + 999999) / 1000000);
    int mine;
    HosWs *w = ws_sleep_begin(t, "(kernel wait, no marker)", &mine);
    const int64_t t0 = w ? hos_now_ns() : 0;
    const int away = hos_vcore_away();
    *timed_out = kw ? hos_kw_sleep(&t->wake_word, timeout_ns) : WaitForSingleObject(t->wake, ms) == WAIT_TIMEOUT;
    if (away) hos_vcore_back();
    if (w) {   /* (the wake-up's latency: from SetEvent, or from the wait's start if the event was set before it) */
        const int64_t at = __atomic_exchange_n(&t->wake_at, 0, __ATOMIC_RELAXED);
        if (!*timed_out && at) {
            WsKind *k = &w->k[w->open_kind];
            const int64_t lat = hos_now_ns() - (at > t0 ? at : t0);
            WS_ADD(k->wn, 1);
            WS_ADD(k->wns, lat);
            WS_MAX(k->wmax, lat);
        }
    }
    ws_sleep_end(w, mine);
}
void hos_thread_wake(HosThread *t) {
    if (hos_ws_on()) __atomic_store_n(&t->wake_at, hos_now_ns(), __ATOMIC_RELAXED);
    if (hos_kw_on()) hos_kw_wake(&t->wake_word);
    else SetEvent(t->wake);
}

HosThread *hos_thread_of(uint64_t guest_tt) {
    HosThread *r = NULL;
    AcquireSRWLockShared(&threads_lock);
    for (int i = 0; i < nthreads; i++)
        if (threads[i]->guest_tt == guest_tt) { r = threads[i]; break; }
    ReleaseSRWLockShared(&threads_lock);
    return r;
}

Ctx *hos_boot_main_thread(uint64_t stack_size) {
    HosThread *t = (HosThread *)calloc(1, sizeof *t);
    t->guest_tt = hos_sys_alloc(0x400, 0x10);      /* a ThreadType for the main thread; the SDK never made one */
    t->stack_size = stack_size;
    t->stack = hos_sys_alloc(stack_size, 0x1000);
    t->id = InterlockedIncrement64(&next_id);
    t->priority = 44;                              /* main thread priority in TOTK's NPDM range */
    t->ideal_core = 0;
    t->started = 1;
    snprintf(t->name, sizeof t->name, "MainThread");
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->handle, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);   /* a real handle, for the profiler */
    SetThreadDescription(GetCurrentThread(), L"MainThread");   /* (HOS_SAMPLE finds threads by it) */
    hos_thread_pin(t->handle, t->name);
    setup_guest(t);
    t->ctx.x[31] = (t->stack + stack_size) & ~15ULL;
    cur = t;
    track(t);
    hos_vcore_back();   /* (virtual cores: before any guest code) */
    return &t->ctx;
}

static DWORD WINAPI thread_main(void *p) {
    HosThread *t = (HosThread *)p;
    cur = t;
    Ctx *c = &t->ctx;
    c->x[0] = t->arg;
    c->x[30] = 0;
    c->x[31] = (t->stack + t->stack_size) & ~15ULL;
    A64Fn f = a64_lookup(t->entry);
    if (!f) hos_fatal(c, "thread %s: entry %#llx is not a function", t->name, (unsigned long long)t->entry);
    hos_vcore_back();   /* (virtual cores: before any guest code) */
    if (hos_trace) hos_log("thread start: entry %#llx arg %#llx", (unsigned long long)t->entry, (unsigned long long)t->arg);
    /* What the SDK's own thread entry does before the thread function (see build.py thread_hooks): nnmusl's start
       hook gives the thread its TLS (thread pointer with the DTV at TP+8, every module's TLS block) and leaves the
       thread pointer at TLR+0x1F0. Without it every thread would share one DTV, and so every thread_local. */
    uint64_t hook = hos_thread_start_hook ? G64(hos_thread_start_hook) : 0;
    if (hook) {
        c->x[0] = t->guest_tt;
        a64_icall(c, hook);
        if (G64(t->tlr + 0x1F0)) c->tpidr_el0 = G64(t->tlr + 0x1F0);
        if (hos_trace || getenv("HOS_TLS_TRACE"))
            hos_log("thread %s: TLS hook gave TP %#llx, DTV %#llx; ideal core %d mask %#llx priority %d", t->name,
                    (unsigned long long)c->tpidr_el0, (unsigned long long)G64(c->tpidr_el0 + 8), t->ideal_core,
                    (unsigned long long)t->core_mask, t->priority);
        c->x[31] = (t->stack + t->stack_size) & ~15ULL;
    }
    c->x[0] = t->arg;
    c->x[30] = 0;
    f(c);
    hook = hos_thread_exit_hook ? G64(hos_thread_exit_hook) : 0;
    if (hook) {
        c->x[0] = t->guest_tt;
        a64_icall(c, hook);
    }
    if (hos_trace) hos_log("thread exit");
    hos_vcore_away();
    return 0;
}

HosThread *hos_thread_create(uint64_t guest_tt, uint64_t entry, uint64_t arg, uint64_t stack, uint64_t stack_size,
                             int priority, int core) {
    HosThread *t = (HosThread *)calloc(1, sizeof *t);
    t->guest_tt = guest_tt;
    t->entry = entry;
    t->arg = arg;
    t->stack = stack;
    t->stack_size = stack_size;
    t->priority = priority;
    t->ideal_core = core;
    t->id = InterlockedIncrement64(&next_id);
    snprintf(t->name, sizeof t->name, "Thread_%llx", (unsigned long long)entry);
    setup_guest(t);   /* FPCR starts at 0, as the kernel does it; TOTK sets FZ itself (nnMain+0x474, thread entries) */
    track(t);
    return t;
}

void hos_thread_start(HosThread *t) {
    if (t->started) return;
    __atomic_add_fetch(&t->starting, 1, __ATOMIC_ACQ_REL);   /* (the creator owns the handle until pin_by_core) */
    t->started = 1;
    if (t->guest_tt) G8(t->guest_tt + 0x40) = 3; /* ThreadState_Started */
    /* Host stack: lifted code nests a C call per guest call, so give it plenty. */
    t->handle = CreateThread(NULL, 64 << 20, thread_main, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t->handle) hos_fatal(NULL, "CreateThread failed for %s", t->name);
    if (t->name[0]) {   /* (named before it started: the OS name too, for profilers and HOS_SAMPLE) */
        wchar_t w[48];
        MultiByteToWideChar(CP_UTF8, 0, t->name, -1, w, 48);
        SetThreadDescription(t->handle, w);
    }
    hos_thread_pin(t->handle, t->name);
    pin_by_core(t);
#ifdef __EMSCRIPTEN__
    { void web_thread_named(HANDLE t, const char *name); web_thread_named(t->handle, t->name); }
#endif
    __atomic_sub_fetch(&t->starting, 1, __ATOMIC_ACQ_REL);
}

void hos_thread_join(HosThread *t) {
    if (!t->handle) return;
    const int away = hos_vcore_away();
    hos_thread_set_wait(cur, "hos_thread_join", t->guest_tt);
    /* (EvilOOT, 11-07: a freeze after Load, one thread joining another for good: a join of over 10 s says who joins whom, once) */
    if (WaitForSingleObject(t->handle, 10000) == WAIT_TIMEOUT) {
        HosThread *self = hos_self();
        hos_log("thread %s: joining %s for 10 s", self ? hos_thread_name(self) : "?", t->name);
        WaitForSingleObject(t->handle, INFINITE);
    }
    hos_thread_clear_wait(cur);
    if (away) hos_vcore_back();
}

void hos_thread_destroy(HosThread *t) {
    /* (wait for hos_thread_start to finish wiring the handle, or this frees t under it) */
    while (__atomic_load_n(&t->starting, __ATOMIC_ACQUIRE)) SwitchToThread();
    AcquireSRWLockExclusive(&threads_lock);
    for (int i = 0; i < nthreads; i++)
        if (threads[i] == t) { threads[i] = threads[--nthreads]; break; }
    ReleaseSRWLockExclusive(&threads_lock);
    if (t->handle) CloseHandle(t->handle);
    free(t);
}

void hos_thread_set_name(HosThread *t, const char *name) {
    snprintf(t->name, sizeof t->name, "%s", name);
    if (t->handle) {
        wchar_t w[48];
        MultiByteToWideChar(CP_UTF8, 0, t->name, -1, w, 48);
        SetThreadDescription(t->handle, w);
        hos_thread_pin(t->handle, t->name);
    }
}

/* HOS_PIN=<name part>=<hex mask>,...[,*=<hex mask>] (experiment): host CPU affinity by thread name (game threads as
   they are named or started, host threads as they register); "*" for every other named thread. The first matching
   entry wins. (2026-10-20: the castle's MainThread and ModuleSystem workers each on a physical core of their own, the
   rest elsewhere, was slower than Windows' own scheduling: 63-68 against 69-71 fps.) */
/* HOS_PRIO=<name part>=<level>,... (experiment, same matching): host thread priority, -2 (lowest) to 2 (highest).
   (10-20: MainThread, ModuleSystem workers and BaseProc executors above normal: no change at the castle) */
typedef struct { char pat[40]; long long value; } NameSpec;
static int parse_name_specs(const char *e, NameSpec *out, int max, int base) {
    int n = 0;
    while (e && *e && n < max) {
        const char *eq = strchr(e, '='), *end = strchr(e, ',');
        if (!end) end = e + strlen(e);
        if (!eq || eq > end) break;
        snprintf(out[n].pat, sizeof out[n].pat, "%.*s", (int)(eq - e), e);
        out[n++].value = strtoll(eq + 1, NULL, base);
        e = *end ? end + 1 : end;
    }
    return n;
}
static const NameSpec *match_name_spec(const NameSpec *s, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (strcmp(s[i].pat, "*") ? strstr(name, s[i].pat) != NULL : 1) return &s[i];
    return NULL;
}
/* The physical cores: each one's logical processors and its class, the highest being the performance cores of a hybrid
   processor (all the same on a uniform one) */
typedef struct { uint64_t mask; int cls; } CoreInfo;
#ifdef __linux__
static long sys_long(const char *fmt, int cpu) {   /* (-1: not there) */
    char p[128];
    snprintf(p, sizeof p, fmt, cpu);
    FILE *f = fopen(p, "r");
    long v = -1;
    if (f) {
        if (fscanf(f, "%ld", &v) != 1) v = -1;
        fclose(f);
    }
    return v;
}
static uint64_t sys_cpu_list(const char *path) {   /* ("0-15,17": the first 64) */
    FILE *f = fopen(path, "r");
    uint64_t mask = 0;
    int a, b;
    if (!f) return 0;
    while (fscanf(f, "%d", &a) == 1) {
        int c = fgetc(f);
        b = a;
        if (c == '-') {
            if (fscanf(f, "%d", &b) != 1) break;
            c = fgetc(f);
        }
        for (int i = a; i >= 0 && i <= b && i < 64; i++) mask |= 1ull << i;
        if (c != ',') break;
    }
    fclose(f);
    return mask;
}
/* The first source that tells the cores apart: the kernel's list of an Intel hybrid's P-cores, capacity, top frequency,
   SMT siblings. A core within 10 % of the best counts as one of them (a uniform processor's favoured cores differ by less) */
static void cores_classify(CoreInfo *c, int n) {
    const uint64_t p = sys_cpu_list("/sys/devices/cpu_core/cpus");
    for (int src = 0; src < 4; src++) {
        long v[64], best = 0;
        int known = 1, differ = 0;
        for (int i = 0; i < n; i++) {
            const int cpu = __builtin_ctzll(c[i].mask);
            v[i] = src == 0 ? (p ? (c[i].mask & p) != 0 : -1)
                 : src == 1 ? sys_long("/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu)
                 : src == 2 ? sys_long("/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu)
                            : __builtin_popcountll(c[i].mask);
            if (v[i] < 0) known = 0;
            if (v[i] > best) best = v[i];
        }
        for (int i = 0; i < n && known; i++) differ |= v[i] < best - best / 10;
        if (!differ) continue;
        for (int i = 0; i < n; i++) c[i].cls = v[i] >= best - best / 10;
        return;
    }
}
#endif
static int cores_read(CoreInfo out[64]) {
    int n = 0;
#ifdef _WIN32
    DWORD size = 0;
    PROCESSOR_NUMBER here;
    GetCurrentProcessorNumberEx(&here);   /* (affinity masks are within one group of 64: this thread's) */
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &size);
    char *buf = size ? (char *)malloc(size) : NULL;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(void *)buf, &size))
        for (DWORD at = 0; at < size && n < 64;) {
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (const void *)(buf + at);
            if (!e->Size) break;
            if (e->Relationship == RelationProcessorCore && e->Processor.GroupMask[0].Group == here.Group)
                out[n].mask = (uint64_t)e->Processor.GroupMask[0].Mask, out[n++].cls = e->Processor.EfficiencyClass;
            at += e->Size;
        }
    free(buf);
    if (n) return n;
#endif
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION info[256];
    DWORD len = sizeof info;
    if (!GetLogicalProcessorInformation(info, &len)) return 0;
    for (DWORD i = 0; i < len / sizeof info[0] && n < 64; i++)
        if (info[i].Relationship == RelationProcessorCore && info[i].ProcessorMask)
            out[n].mask = (uint64_t)info[i].ProcessorMask, out[n++].cls = 0;
#ifdef __linux__
    cores_classify(out, n);
#endif
    return n;
}
/* The last physical core (its logical processors' mask; a P-core on a hybrid processor), kept for the Vulkan back end's replay thread (gpu/vk
   vk_replay.cpp pins it there): the game's threads run on the others. The replay is on the frame's critical path
   (MKW waits for the last frame's GPU work before it submits the next), and on a core shared with game threads
   it ran ~1.7x slower than alone. Only on machines with 8+ logical processors when RX_VK_ASYNC or
   RX_VK_SUBMIT_WORKER is enabled (unless HOS_RESERVE_CORE is set explicitly; =0 disables). */
uint64_t hos_reserved_cpus(void) {
    static uint64_t cached_mask = ~0ull;
    const uint64_t cached = __atomic_load_n(&cached_mask, __ATOMIC_ACQUIRE);
    if (cached != ~0ull) return cached;
    uint64_t mask = 0;
    const char *rc = getenv("HOS_RESERVE_CORE");
    if (rc) {
        if (!atoi(rc)) goto done;
    } else {
        const char *as = getenv("RX_VK_ASYNC"), *sw = getenv("RX_VK_SUBMIT_WORKER");
        const int has_worker = (as && atoi(as) != 0) || (sw && atoi(sw) != 0);
        if (!has_worker) goto done;
    }
    CoreInfo cores[64];
    const int n = cores_read(cores);
    int logical = 0, best = 0, last = 0, top = 0;
    for (int i = 0; i < n; i++) {
        logical += __builtin_popcountll(cores[i].mask);
        if (cores[i].cls > cores[best].cls || (cores[i].cls == cores[best].cls && cores[i].mask > cores[best].mask)) best = i;
        if (cores[i].mask > cores[last].mask) last = i;
    }
    for (int i = 0; i < n; i++) top += cores[i].cls == cores[best].cls;
    /* (a low-end hybrid's 2 P-cores would lose half their class to the replay: keep the last core there) */
    if (logical >= 8) mask = top >= 4 ? cores[best].mask : cores[last].mask;
done:
    __atomic_store_n(&cached_mask, mask, __ATOMIC_RELEASE);
    return mask;
}

void hos_thread_pin(void *h, const char *name) {
    const uint64_t reserved = hos_reserved_cpus();
    if (reserved) {
        DWORD_PTR proc = 0, sys = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
        if ((uint64_t)proc & ~reserved) SetThreadAffinityMask(h, (DWORD_PTR)((uint64_t)proc & ~reserved));
    }
    static NameSpec pins[24], prios[24];
    static int npins = -1, nprios;
    static SRWLOCK lk = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lk);
    if (npins < 0) {
        npins = parse_name_specs(getenv("HOS_PIN"), pins, 24, 16);
        nprios = parse_name_specs(getenv("HOS_PRIO"), prios, 24, 10);
    }
    ReleaseSRWLockExclusive(&lk);
    const NameSpec *p = match_name_spec(pins, npins, name);
    if (p && p->value) SetThreadAffinityMask(h, (DWORD_PTR)p->value);
    static const int levels[5] = {THREAD_PRIORITY_LOWEST, THREAD_PRIORITY_BELOW_NORMAL, THREAD_PRIORITY_NORMAL,
                                  THREAD_PRIORITY_ABOVE_NORMAL, THREAD_PRIORITY_HIGHEST};
    if ((p = match_name_spec(prios, nprios, name)) && p->value >= -2 && p->value <= 2)
        SetThreadPriority(h, levels[p->value + 2]);
    else if (strstr(name, "OptimizeChange") && !getenv("HOS_OCB_NORMAL")) {
        /* (OoT's OptimizeChangeBank (guest priority 27, a background thread) walks every placed object of the
           area by name, again and again (Kokiri: ~344 names, ~250k lookups a second). On the console it only gets the
           time nothing more important wants; at the host's normal priority it took the renderer's and the driver's
           cores and the frame waited (Kokiri, RX 6600 + 5600G: 17-20 fps; lowest: 21-28). HOS_OCB_NORMAL=1: as before) */
        SetThreadPriority(h, THREAD_PRIORITY_LOWEST);
    }
}

/* ---- time ------------------------------------------------------------------------------------------------ */
uint64_t hos_ticks(void) { return recomp_cntpct(NULL); }
/* Count at HOS_TICK_HZ (31.25 MHz) by default; overrides a64_rt.c's weak hook (HOS_TICK_31M=0: 19.2 MHz as before) */
static int tick_31m(void) {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_ACQUIRE);
    if (v < 0) {
        const char *e = getenv("HOS_TICK_31M");
        v = !e || atoi(e) != 0;
        __atomic_store_n(&on, v, __ATOMIC_RELEASE);
    }
    return v;
}
uint64_t a64_cntpct_host(void);
/* (afterglow) The guest's counter straight from the host counter, by multiply-shift as a64_rt.c's own CNTPCT does:
   a host tick that is a whole number of ns (100 on Windows' 10 MHz counter) makes ns = ticks * rate exactly, and the
   tick conversion below is the same integer either way, so hos_now_ns and its conversion of the absolute count are
   not on this path. A counter whose tick is not whole ns keeps that path, exact to the ns. */
static int64_t  hos_cntpct_base_q;    /* (host ticks at the first read; 0: not set) */
static uint64_t hos_cntpct_ns_tick;   /* (ns in one host tick; 0: not read yet, ~0: not a whole number) */
static uint64_t cntpct_qpc(void) {
    uint64_t nt = __atomic_load_n(&hos_cntpct_ns_tick, __ATOMIC_ACQUIRE);
    if (__builtin_expect(!nt, 0)) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        const uint64_t freq = (uint64_t)f.QuadPart;
        nt = freq && 1000000000ULL % freq == 0 ? 1000000000ULL / freq : ~0ULL;
        __atomic_store_n(&hos_cntpct_ns_tick, nt, __ATOMIC_RELEASE);
    }
    if (__builtin_expect(nt != ~0ULL, 1)) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const uint64_t q = (uint64_t)now.QuadPart;
        int64_t b = __atomic_load_n(&hos_cntpct_base_q, __ATOMIC_ACQUIRE), zero = 0;
        if (__builtin_expect(!b, 0)) {
            if (!__atomic_compare_exchange_n(&hos_cntpct_base_q, &zero, (int64_t)q, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                b = zero;
            else
                b = (int64_t)q;
        }
        /* (a read racing the first one can predate the base: 0, not a wrapped count) */
        const uint64_t d = b && q > (uint64_t)b ? (q - (uint64_t)b) * nt : 0;
        return tick_31m() ? d / (1000000000ULL / HOS_TICK_HZ) : d * 192ULL / 10000ULL;
    }
    const int64_t ns = hos_now_ns();
    static int64_t base;
    int64_t b = __atomic_load_n(&base, __ATOMIC_ACQUIRE), zero = 0;
    if (!b && !__atomic_compare_exchange_n(&base, &zero, ns, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) b = zero;
    /* (a read racing the first one can predate the base: 0, not a wrapped count) */
    const uint64_t d = b && ns > b ? (uint64_t)(ns - b) : 0;
    return tick_31m() ? d / (1000000000ULL / HOS_TICK_HZ) : d * 192ULL / 10000ULL;
}

/* (afterglow) HOS_TICK_TSC=1: the same count from the CPU's own counter (hos_tick_tsc.h: when it is used, and why it
   never runs backwards). Not with a lift made with AG_LIFT_CNTPCT_INLINE, which reads Windows' counter itself. */
#if defined(_WIN32) && defined(__x86_64__)
#include "hos_tick_tsc.h"
static void tick_tsc_log(const char *text, double a, double b) { hos_log("HOS_TICK_TSC: %s %.6g %.6g", text, a, b); }
uint64_t a64_cntpct_host(void) {
    static volatile LONG on = -1;
    LONG v = on;
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("HOS_TICK_TSC");
        on = v = e && atoi(e) != 0;
    }
    if (__builtin_expect(!v, 1)) return cntpct_qpc();
    if (__builtin_expect(tsc_state != 2, 0) && !tsc_start(cntpct_qpc, tick_31m() ? HOS_TICK_HZ : 19200000, tick_tsc_log))
        return cntpct_qpc();
    return tsc_ticks();
}
#else
uint64_t a64_cntpct_host(void) { return cntpct_qpc(); }
#endif

int64_t hos_now_ns(void) {
    static LARGE_INTEGER freq;
    static int64_t ns_per_tick;
    LARGE_INTEGER now;
    if (!freq.QuadPart) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        ns_per_tick = 1000000000LL % f.QuadPart == 0 ? 1000000000LL / f.QuadPart : 0;
        freq = f;
    }
    QueryPerformanceCounter(&now);
    if (ns_per_tick) return (int64_t)now.QuadPart * ns_per_tick;
    return (int64_t)((now.QuadPart / freq.QuadPart) * 1000000000LL + (now.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
}

static void sleep_ns(int64_t ns);
/* (virtual cores: a sleep gives the core up, SleepThread(0) offers it to a waiter as good) */
void hos_sleep_ns(int64_t ns) {
    HosWs *w = cur && hos_ws_on() ? ws_self(cur) : NULL;
    if (ns <= 0) {
        if (w) WS_ADD(w->yields, 1);
        hos_vcore_yield();
        SwitchToThread();
        return;
    }
    if (w) WS_ST(w->in_sleep, 1);
    const int away = hos_vcore_away();
    sleep_ns(ns);
    if (away) hos_vcore_back();
    if (w) WS_ST(w->in_sleep, 0);
}
static void sleep_ns(int64_t ns) {
    /* A high-resolution waitable timer (one per thread) sleeps to within ~0.5 ms without spinning; Sleep() rounds to
       the timer resolution, so without one the last millisecond is spun (threads that sleep in short steps, the
       vibration thread for one, used 15% of a core spinning). */
    static _Thread_local HANDLE timer;
    static _Thread_local int tried;
    int64_t until = hos_now_ns() + ns;
#ifdef __EMSCRIPTEN__
    /* The web has no high-resolution timer, and its clock is a call into JavaScript: spinning to the deadline below
       burned ~0.8 of a core across TOTK's sleeping threads (cores its game, render and WebGPU threads needed). A
       timed wait (a futex: Atomics.wait) to `slack` before the time, then the rest spun; slack follows how late the
       waits wake (HOS_WEB_SPIN_SLEEP=1: spun, as before). */
    static int web_spin = -1;
    if (web_spin < 0) web_spin = getenv("HOS_WEB_SPIN_SLEEP") != NULL;
    static _Atomic int64_t slack = 300000;
    const int64_t s = atomic_load_explicit(&slack, memory_order_relaxed);
    if (!web_spin && ns > s + 50000) {
        const int64_t want = until - s;
        usleep((useconds_t)((want - hos_now_ns()) / 1000));
        const int64_t late = hos_now_ns() - want;
        int64_t next = s + (late + 25000 - s) / 8;
        next = next < 50000 ? 50000 : next > 2000000 ? 2000000 : next;
        atomic_store_explicit(&slack, next, memory_order_relaxed);
    }
    while (hos_now_ns() < until) sched_yield();
    return;
#endif
    /* Under a millisecond: yielded away until the time (the timer's ~0.5 ms granularity made TOTK's 20 us waits for
       its job workers 25x longer, ~2000 a second on the frame's critical path). HOS_SHORT_SLEEP_TIMER=1: as before */
    static int short_timer = -1;
    if (short_timer < 0) short_timer = getenv("HOS_SHORT_SLEEP_TIMER") != NULL;
    if (ns < 1000000 && !short_timer) {
        while (hos_now_ns() < until)
            if (!SwitchToThread()) YieldProcessor();
        if (cur && cur->ws && hos_ws_on()) {   /* (HOS_HANDOFF_STATS: the time spun) */
            WS_ADD(cur->ws->spun_n, 1);
            WS_ADD(cur->ws->spun_ns, hos_now_ns() - (until - ns));
        }
        return;
    }
    if (!tried) {
        tried = 1;
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(ns / 100 > 0 ? ns / 100 : 1);   /* relative, 100 ns units */
        if (SetWaitableTimerEx(timer, &due, 0, NULL, NULL, NULL, 0)) {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    if (ns > 2000000) Sleep((DWORD)((ns - 1000000) / 1000000));
    while (hos_now_ns() < until) SwitchToThread();
}

/* ---- nn::os threads -------------------------------------------------------------------------------------- */
static HosThread *thread_arg(Ctx *c, uint64_t tt) {
    HosThread *t = hos_thread_of(tt);
    if (!t) hos_fatal(c, "unknown nn::os::ThreadType %#llx", (unsigned long long)tt);
    return t;
}

/* nn::os::CreateThread(ThreadType*, void (*)(void*), void* arg, void* stack, unsigned long size, int prio) */
HLE(_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi) {
    HOS_TRACE_CALL("CreateThread");
    hos_thread_create(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), (int)ARG(5), -2);
    RET(0);
}

/* nn::os::CreateThread(ThreadType*, void (*)(void*), void* arg, void* stack, unsigned long size, int prio,
   int idealCore) (afterglow: OoT's Porter thread pool uses this overload; left to the guest SDK it reached
   ThreadManagerImplByHorizon::MapAliasStack, which needs svcMapMemory, and aborted) */
HLE(_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mii) {
    HOS_TRACE_CALL("CreateThread");
    hos_thread_create(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), (int)ARG(5), (int)ARG(6));
    RET(0);
}

HLE(_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE) {
    HOS_TRACE_CALL("StartThread");
    hos_thread_start(thread_arg(c, ARG(0)));
}

HLE(_ZN2nn2os10WaitThreadEPNS0_10ThreadTypeE) {
    HOS_TRACE_CALL("WaitThread");
    hos_thread_join(thread_arg(c, ARG(0)));
}

HLE(_ZN2nn2os13DestroyThreadEPNS0_10ThreadTypeE) {
    HOS_TRACE_CALL("DestroyThread");
    HosThread *t = thread_arg(c, ARG(0));
    hos_thread_join(t);
    hos_thread_destroy(t);
}

HLE(_ZN2nn2os13SetThreadNameEPNS0_10ThreadTypeEPKc) {
    HosThread *t = thread_arg(c, ARG(0));
    hos_thread_set_name(t, ARG(1) ? (const char *)GP(ARG(1)) : "");
    if (hos_trace) hos_log("SetThreadName %s", t->name);
}

HLE(_ZN2nn2os16GetCurrentThreadEv) { RET(cur->guest_tt); }
HLE(_ZN2nn2os11GetThreadIdEPKNS0_10ThreadTypeE) { RET(thread_arg(c, ARG(0))->id); }
HLE(_ZN2nn2os17GetThreadPriorityEPKNS0_10ThreadTypeE) { RET((uint32_t)hos_thread_priority(thread_arg(c, ARG(0)), 0, 0)); }
HLE(_ZN2nn2os20ChangeThreadPriorityEPNS0_10ThreadTypeEi) {
    RET((uint32_t)hos_thread_priority(thread_arg(c, ARG(0)), 1, (int)ARG(1)));
}

/* nn::os::SetThreadCoreMask(ThreadType*, int idealCore, unsigned long mask) */
HLE(_ZN2nn2os17SetThreadCoreMaskEPNS0_10ThreadTypeEim) {
    HosThread *t = thread_arg(c, ARG(0));
    hos_thread_affinity(t, (int)ARG(1), ARG(2));
}

HLE(_ZN2nn2os20GetCurrentCoreNumberEv) {
    const int core = hos_thread_core(cur);
    hos_ws_core(cur, core);
    RET((uint32_t)core);
}
HLE(_ZN2nn2os26GetThreadAvailableCoreMaskEv) { RET((1u << hos_cores()) - 1); }   /* cores 0-2: what an application gets */

HLE(_ZN2nn2os19GetCurrentStackInfoEPmS1_) {
    if (ARG(0)) G64(ARG(0)) = cur->stack;
    if (ARG(1)) G64(ARG(1)) = cur->stack_size;
}

HLE(_ZN2nn2os11YieldThreadEv) {
    const uint64_t _hs0 = hos_sync_stats_on() ? hos_sync_rdtsc() : 0;
    if (cur && hos_ws_on()) { HosWs *w = ws_self(cur); if (w) WS_ADD(w->yields, 1); }
    hos_vcore_yield();
    SwitchToThread();
    if (_hs0) hos_sync_stat(HSS_YIELD, hos_sync_rdtsc() - _hs0);
}
/* HOS_SLEEP_LOG=1 (diagnostic): guest sleeps by caller (LR) every 5 s: count, asked, slept */
void hos_sleep_logged(int64_t ns, uint64_t lr) {
    /* HOS_POLL_SLEEP_NS=<ns> (experiment): a guest sleep of up to 100 us lasts at most that long. TOTK's job system
       waits for its workers by sleeping 20 us and looking again (~90 times a frame at the castle, on MainThread and
       the workers): a shorter step notices the job's end sooner (the loop looks again; nothing else changes).
       Measured 2026-10-21 (castle, 2000 ns, 3 rounds): no change. */
    static int64_t poll_cap = -1;
    if (poll_cap < 0) {
        const char *e = getenv("HOS_POLL_SLEEP_NS");
        poll_cap = e ? atoll(e) : 0;
    }
    if (poll_cap && ns > poll_cap && ns <= 100000) ns = poll_cap;
    hos_thread_set_wait(cur, "SleepThread", (uint64_t)ns);
    static int on = -1;
    if (on < 0) on = getenv("HOS_SLEEP_LOG") != NULL;
    if (!on) { hos_sleep_ns(ns); hos_thread_clear_wait(cur); return; }
    const int64_t t0 = hos_now_ns();
    hos_sleep_ns(ns);
    hos_thread_clear_wait(cur);
    const int64_t took = hos_now_ns() - t0;
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { uint64_t lr; int64_t n, asked, slept; } tab[64];
    static int64_t last;
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 64 && tab[i].lr && tab[i].lr != lr) i++;
    if (i < 64) {
        tab[i].lr = lr;
        tab[i].n++;
        tab[i].asked += ns > 0 ? ns : 0;
        tab[i].slept += took;
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 64 && tab[k].lr; k++)
            if (tab[k].n)
                hos_log("sleep: lr %#llx: %lld calls, asked %.2f ms, slept %.2f ms (%.1f us each)",
                        (unsigned long long)tab[k].lr, (long long)tab[k].n, tab[k].asked / 1e6, tab[k].slept / 1e6,
                        tab[k].slept / 1e3 / tab[k].n);
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
}

/* (afterglow) OoT's present waits for its frame's GPU work by polling an NVN event, sleeping ~1.6 ms between looks
   (0x80590500: `while (nvnEventGetValue(e) != 1) SleepThread(...)`, ~3.5 sleeps a frame, 2 ms each on Windows): the
   frame noticed the GPU's signal late, ~7 ms of the 25 ms frame asleep on its critical path. The GPU writes the event
   into guest memory itself, so the sleep looks at it between yields (its virtual core given up) and ends once it is
   1, at the latest when the asked time is up. Only where the poll is nvnEventGetValue. HOS_PRESENT_POLL=1 (an
   experiment: no fps change measured, and it keeps a core busy while it looks) */
static int present_poll(Ctx *c, int64_t ns) {
    static int on = -1;
    static uint64_t fn_ok, fn_bad;
    if (on < 0) on = getenv("HOS_PRESENT_POLL") && atoi(getenv("HOS_PRESENT_POLL")) != 0;
    if (!on || c->x[30] != 0x80590520 || ns <= 0 || ns > 20000000) return 0;
    const uint64_t fp = G64(c->x[24]);
    if (fp != fn_ok) {
        if (fp == fn_bad) return 0;
        const char *hos_hostcall_name(uint64_t addr);
        const char *n = hos_hostcall_name(fp);
        if (!n || strcmp(n, "nvnEventGetValue")) { fn_bad = fp; return 0; }
        fn_ok = fp;
        hos_log("sleep: OoT's present poll looks at its event between yields (HOS_PRESENT_POLL)");
    }
    int hos_nvn_event_value(uint64_t guest_event, uint32_t *v);
    const uint64_t ev = c->x[23] + (uint64_t)G32(c->x[22] + 0x164) * 64;
    uint32_t v = 0;
    if (!hos_nvn_event_value(ev, &v)) return 0;
    const int away = hos_vcore_away();
    const int64_t end = hos_now_ns() + ns;
    while (v != 1 && hos_now_ns() < end) {
        SwitchToThread();
        for (int i = 0; i < 64; i++) _mm_pause();
        hos_nvn_event_value(ev, &v);
    }
    if (away) hos_vcore_back();
    return 1;
}
HLE(_ZN2nn2os11SleepThreadENS_8TimeSpanE) {
    if (present_poll(c, (int64_t)ARG(0))) return;
    if (c->x[30] == 0x80590520 && getenv("HOS_SLEEP_LOG")) {   /* (afterglow, diagnostic: OoT's present poll) */
        static int logged;
        if (logged++ < 3) {
            const char *hos_hostcall_name(uint64_t addr);
            const uint64_t fp = G64(c->x[24]), sync = c->x[23] + (uint64_t)G32(c->x[22] + 0x164) * 64;
            const char *n = hos_hostcall_name(fp);
            hos_log("sleep: OoT's present poll: fn %#llx (%s), arg %#llx, sleep %lld ns", (unsigned long long)fp,
                    n ? n : "guest code", (unsigned long long)sync, (long long)ARG(0));
        }
    }
    hos_sleep_logged((int64_t)ARG(0), c->x[30]);
}

/* ---- TLS slots --------------------------------------------------------------------------------------------- */
static volatile LONG slot_used[HOS_TLS_SLOTS];

/* nn::os::AllocateTlsSlot(TlsSlot*, void (*)(unsigned long)) -> Result */
HLE(_ZN2nn2os15AllocateTlsSlotEPNS0_7TlsSlotEPFvmE) {
    for (int i = 0; i < HOS_TLS_SLOTS; i++) {
        if (!InterlockedCompareExchange(&slot_used[i], 1, 0)) {
            G32(ARG(0)) = (uint32_t)i;
            RET(0);
            return;
        }
    }
    RET(0x2C01);   /* os::ResultOutOfResource */
}

HLE(_ZN2nn2os11FreeTlsSlotENS0_7TlsSlotE) { if ((uint32_t)ARG(0) < HOS_TLS_SLOTS) slot_used[(uint32_t)ARG(0)] = 0; }
HLE(_ZN2nn2os11GetTlsValueENS0_7TlsSlotE) { RET((uint32_t)ARG(0) < HOS_TLS_SLOTS ? cur->tls_slots[(uint32_t)ARG(0)] : 0); }
HLE(_ZN2nn2os11SetTlsValueENS0_7TlsSlotEm) { if ((uint32_t)ARG(0) < HOS_TLS_SLOTS) cur->tls_slots[(uint32_t)ARG(0)] = ARG(1); }

/* ---- ticks ------------------------------------------------------------------------------------------------- */
volatile uint64_t hos_gfx_module;
/* HOS_TICK_LOG=1 (diagnostic): who reads the clock, by caller (LR), every 5 s */
static void tick_log(uint64_t lr) {
    static CRITICAL_SECTION cs; static volatile LONG once; static uint64_t lrs[512]; static uint32_t counts[512]; static int64_t next;
    if (!InterlockedExchange(&once, 1)) InitializeCriticalSection(&cs);
    EnterCriticalSection(&cs);
    for (int i = (int)((lr >> 2) * 2654435761u >> 8) & 511, n = 0; n < 512; n++, i = (i + 1) & 511)
        if (!lrs[i] || lrs[i] == lr) { lrs[i] = lr; counts[i]++; break; }
    const int64_t now = hos_now_ns();
    if (now > next) {
        next = now + 5000000000LL;
        char line[1500]; int n = 0;
        for (int k = 0; k < 40 && n < 1400; k++) {
            int best = -1;
            for (int i = 0; i < 512; i++) if (counts[i] && (best < 0 || counts[i] > counts[best])) best = i;
            if (best < 0) break;
            n += snprintf(line + n, sizeof line - n, " %llx:%u", (unsigned long long)lrs[best], counts[best]);
            counts[best] = 0;
        }
        memset(counts, 0, sizeof counts);
        hos_log("tick readers in 5 s:%s", line);
    }
    LeaveCriticalSection(&cs);
}
HLE(_ZN2nn2os13GetSystemTickEv) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_TICK_LOG") != NULL;
    if (on) tick_log(c->x[30]);
    /* (afterglow) The graphics module: x19 at its frame-end clock read (main+0x346c770 is after the bl), for nn_vi.c's
       real-time step */
    if (c->x[30] == 0x8348c770) hos_gfx_module = c->x[19];
    RET(hos_ticks());
}
HLE(_ZN2nn2os22GetSystemTickFrequencyEv) { RET(HOS_TICK_HZ); }
/* (afterglow) At the counter's own rate, HOS_TICK_HZ (31.25 MHz: 32 ns a tick). These converted at the Switch 1's
   19.2 MHz (ticks = ns * 12 / 625) while GetSystemTick counts 31.25 MHz, so a tick span came out 1.63x too long: OoT's
   present slept 1.63 ms for its 1 ms poll step (0x80590500: SleepThread(ConvertToTimeSpan(frequency / 1000))), and
   any of its timing through these was off by as much. HOS_TICK_CONVERT_192=1: as before (ignored with HOS_TICK_31M) */
static int tick_convert_192(void) {
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_ACQUIRE);
    if (v >= 0) return v;
    const int want = getenv("HOS_TICK_CONVERT_192") != NULL;
    v = want && !tick_31m();
    int expected = -1;
    if (__atomic_compare_exchange_n(&on, &expected, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (want && !v) hos_log("time: HOS_TICK_CONVERT_192 ignored: HOS_TICK_31M counts at the converted rate");
        return v;
    }
    return expected;
}
HLE(_ZN2nn2os13ConvertToTickENS_8TimeSpanE) {
    int64_t ns = (int64_t)ARG(0);
    if (tick_convert_192()) { RET((ns / 625) * 12 + (ns % 625) * 12 / 625); return; }
    RET(ns / (int64_t)(1000000000ULL / HOS_TICK_HZ));
}
HLE(_ZN2nn2os17ConvertToTimeSpanENS0_4TickE) {
    int64_t t = (int64_t)ARG(0);
    if (tick_convert_192()) { RET((t / 12) * 625 + (t % 12) * 625 / 12); return; }
    RET(t * (int64_t)(1000000000ULL / HOS_TICK_HZ));
}

/* ---- fibers (afterglow: nn::async's FiberTaskCoordinator, on OoT's nn.npln threads) ----------------------------
   A guest fiber is a Win32 fiber with its own guest context: the lifted frames on its host stack keep using that
   context wherever it runs, so a fiber may resume on another thread. Switching in, it takes the running thread's
   identity (TLS registers, host thread object); the thread's own context stays in HosThread.ctx. The fiber function
   returns the FiberType to switch to next (nn::os semantics). */
typedef struct HosFiber {
    Ctx ctx;   /* (first: a context's fiber is found from its address) */
    uint64_t ft, fn, arg, stack, size;
    void *host;
    int started, done;
    struct HosFiber *next;
} HosFiber;
static SRWLOCK fibers_lock = SRWLOCK_INIT;
static HosFiber *fibers;

static HosFiber *fiber_of_ft(uint64_t ft) {
    AcquireSRWLockShared(&fibers_lock);
    HosFiber *f = fibers;
    while (f && f->ft != ft) f = f->next;
    ReleaseSRWLockShared(&fibers_lock);
    return f;
}
static HosFiber *fiber_of_ctx(Ctx *c) {
    AcquireSRWLockShared(&fibers_lock);
    HosFiber *f = fibers;
    while (f && &f->ctx != c) f = f->next;
    ReleaseSRWLockShared(&fibers_lock);
    return f;
}
static void fiber_switch(Ctx *from, HosFiber *to);

static void WINAPI fiber_main(void *p) {
    HosFiber *f = (HosFiber *)p;
    Ctx *c = &f->ctx;
    c->x[0] = f->arg;
    c->x[30] = 0;
    c->x[31] = (f->stack + f->size) & ~15ULL;
    a64_icall(c, f->fn);   /* FiberType* (*)(void*) */
    const uint64_t next = c->x[0];
    f->done = 1;
    HosFiber *to = next ? fiber_of_ft(next) : NULL;   /* (NULL: back to the thread's own context, as nn::os does) */
    if (next && !to) hos_fatal(c, "fiber %#llx returned %#llx: not an initialized fiber", (unsigned long long)f->ft,
                               (unsigned long long)next);
    fiber_switch(c, to);
    hos_fatal(c, "fiber %#llx: switched to after it returned", (unsigned long long)f->ft);
}

/* from: the context calling (the thread's own or a fiber's); to: NULL for the thread's own context */
static void fiber_switch(Ctx *from, HosFiber *to) {
    HosThread *t = cur;
    if (!t->host_fiber) {
        t->host_fiber = ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
        if (!t->host_fiber) hos_fatal(from, "ConvertThreadToFiber failed (%lu)", GetLastError());
    }
    Ctx *dst = to ? &to->ctx : &t->ctx;
    if (dst == from) return;
    if (to) {
        if (to->done) hos_fatal(from, "SwitchToFiber(%#llx): that fiber has returned", (unsigned long long)to->ft);
        if (!to->started) {   /* the thread's state it inherits: FPCR, then the identity below */
            to->started = 1;
            to->ctx.fpcr = from->fpcr;
            to->ctx.fpsr = from->fpsr;
        }
    }
    /* the running thread's identity, whoever ran this context last */
    dst->tpidr_el0 = t->ctx.tpidr_el0;
    dst->tpidrro_el0 = t->ctx.tpidrro_el0;
    dst->thread = t->ctx.thread;
    if (from->poll) dst->poll = 1;   /* (a pending virtual-core request follows the thread) */
    t->run_ctx = to ? &to->ctx : NULL;
    from->excl_valid = 0;   /* clear exclusive monitor to prevent fiber ABA races */
    hos_thread_set_wait(t, "SwitchToFiber", to ? (uint64_t)to->ft : 0);
    SwitchToFiber(to ? to->host : t->host_fiber);
    hos_thread_clear_wait(t);
    from->excl_valid = 0;
    /* back in `from`, maybe on another thread: take that one's identity (fiber_switch's caller set it already) */
}

/* InitializeFiber(FiberType*, FiberType* (*)(void*), void* arg, void* stack, unsigned long size, int flags) */
HLE(_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi) {
    HosFiber *f = fiber_of_ft(ARG(0));
    if (!f) {
        f = (HosFiber *)calloc(1, sizeof *f);
        f->ft = ARG(0);
        AcquireSRWLockExclusive(&fibers_lock);
        f->next = fibers, fibers = f;
        ReleaseSRWLockExclusive(&fibers_lock);
    } else if (f->host) {
        DeleteFiber(f->host);
    }
    memset(&f->ctx, 0, sizeof f->ctx);
    f->fn = ARG(1), f->arg = ARG(2), f->stack = ARG(3), f->size = ARG(4);
    f->started = f->done = 0;
    f->host = CreateFiberEx(64 << 10, 64 << 20, FIBER_FLAG_FLOAT_SWITCH, fiber_main, f);
    if (!f->host) hos_fatal(c, "CreateFiberEx failed (%lu)", GetLastError());
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 8 || hos_trace)
        hos_log("fiber %#llx: function %#llx arg %#llx stack %#llx+%#llx flags %d", (unsigned long long)f->ft,
                (unsigned long long)f->fn, (unsigned long long)f->arg, (unsigned long long)f->stack,
                (unsigned long long)f->size, (int)ARG(5));
}

HLE(_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE) {
    HosFiber *f = fiber_of_ft(ARG(0));
    if (f && f->host && &f->ctx != c) { DeleteFiber(f->host); f->host = NULL; f->done = 1; }
}

HLE(_ZN2nn2os15GetCurrentFiberEv) {
    HosFiber *f = c == &cur->ctx ? NULL : fiber_of_ctx(c);
    RET(f ? f->ft : 0);
}

/* SwitchToFiber(FiberType*): NULL goes back to the thread's own context */
HLE(_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE) {
    HosFiber *to = NULL;
    if (ARG(0) && !(to = fiber_of_ft(ARG(0))))
        hos_fatal(c, "SwitchToFiber(%#llx): not an initialized fiber", (unsigned long long)ARG(0));
    fiber_switch(c, to);
}

/* Every thread's kernel handle (the tag its SDK mutexes hold), for hos_kernel_dump. */
void hos_thread_log_handles(void) {
    AcquireSRWLockShared(&threads_lock);
    /* (lr: the return address of the thread's last call, x0 its first argument: in a wait, which game code waits on
       what; the web has no stack walk) */
    for (int i = 0; i < nthreads; i++)
        hos_log("kernel:   handle %#x = %s: lr %#llx x0 %#llx x19 %#llx x20 %#llx x21 %#llx x22 %#llx",
                threads[i]->kernel_handle, threads[i]->name, (unsigned long long)threads[i]->ctx.x[30],
                (unsigned long long)threads[i]->ctx.x[0], (unsigned long long)threads[i]->ctx.x[19],
                (unsigned long long)threads[i]->ctx.x[20], (unsigned long long)threads[i]->ctx.x[21],
                (unsigned long long)threads[i]->ctx.x[22]);
    ReleaseSRWLockShared(&threads_lock);
}

/* ---- virtual cores (off unless HOS_VCORES=1) -------------------------------------------------------------------
   Horizon runs at most one thread per core, and TOTK keys per-core data (allocators, job queues) by the current core
   number without locks; both MacNativeGames (threads.c) and totk-pc-recomp (runtime/kernel.c, MIT) schedule the game's
   threads on three virtual cores for it. Here a guest thread holds one of hos_cores() cores while it runs guest code
   and gives it up where Horizon would switch threads: in every block (hos_cv_sleep, hos_thread_wait, hos_sleep_ns,
   the NVN waits), at a yield, at exit. A free core goes to the best waiter allowed on it (lower priority value first,
   then the one waiting longest). A waiter better than a holder asks it to give the core up (vc_kick), which it does at
   its next checkpoint (every nn::os call and SVC: hos_vcore_checkpoint), as Horizon would run the better thread at
   once. Guest code with no checkpoint (a spin loop) keeps its core, so a waiter that has waited too long runs anyway
   without one (an "escape", logged with the holders): HOS_VCORE_ESCAPE_US for a better waiter (default 1000),
   HOS_VCORE_ESCAPE_EQ_US otherwise (20000). Every 5 s the log has a "vcores:" line. GetCurrentCoreNumber answers the
   core a thread holds. */
int hos_vcore_active;
#if !defined(__EMSCRIPTEN__)
static SRWLOCK vc_lock = SRWLOCK_INIT;
static HosThread *vc_owner[8];
static HosThread *vc_queue[1024];
static int vc_nq;
static struct { int64_t takes, waits, wait_ns, max_ns, escapes, kicks, yields, since; } vc_st;

int hos_vcores_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_VCORES");
        on = e ? atoi(e) != 0 : 0;   /* off unless HOS_VCORES=1: sleeping threads kept their vcore (P26/P27) */
    }
    __atomic_store_n(&hos_vcore_active, on, __ATOMIC_RELAXED);
    return on;
}
static int vc_cores(void) { return hos_cores() > 8 ? 8 : hos_cores(); }
static unsigned vc_allowed(HosThread *t) {
    const unsigned all = (1u << vc_cores()) - 1;
    unsigned m = (unsigned)(t->core_mask & all);
    if (!m) m = 1u << hos_thread_core(t);
    return m;
}
/* a runs before b */
static int vc_better(HosThread *a, HosThread *b) {
    return a->priority != b->priority ? a->priority < b->priority : a->vc_since < b->vc_since;
}
/* a free core t may run on (its last one, its ideal one, then the lowest), or -1; holding vc_lock */
static int vc_free_for(HosThread *t) {
    const unsigned m = vc_allowed(t);
    if (t->vc_last > 0 && (m >> (t->vc_last - 1) & 1) && !vc_owner[t->vc_last - 1]) return t->vc_last - 1;
    const int ideal = hos_thread_core(t);
    if ((m >> ideal & 1) && !vc_owner[ideal]) return ideal;
    for (int c = 0; c < vc_cores(); c++)
        if ((m >> c & 1) && !vc_owner[c]) return c;
    return -1;
}
static void vc_take(HosThread *t, int c) {
    vc_owner[c] = t;
    t->vc_held = c + 1;
    t->vc_last = c + 1;
    t->vc_kick = 0;
}
static void vc_dequeue(HosThread *t) {
    for (int i = 0; i < vc_nq; i++)
        if (vc_queue[i] == t) {
            vc_queue[i] = vc_queue[--vc_nq];
            break;
        }
    t->vc_queued = 0;
}
/* core c is free: to the best waiter allowed on it; holding vc_lock */
static void vc_grant(int c) {
    HosThread *best = NULL;
    for (int i = 0; i < vc_nq; i++)
        if ((vc_allowed(vc_queue[i]) >> c & 1) && (!best || vc_better(vc_queue[i], best))) best = vc_queue[i];
    if (!best) return;
    vc_dequeue(best);
    vc_take(best, c);
    WakeConditionVariable(&best->vc_cv);
}
static void vc_stats_locked(int64_t now) {
    if (!vc_st.since) vc_st.since = now;
    if (now - vc_st.since < 5000000000LL) return;
    hos_log("vcores: %lld takes, %lld waits (mean %.0f us, longest %.1f ms), %lld kicks, %lld yields, %lld escapes in %.0f s",
            (long long)vc_st.takes, (long long)vc_st.waits, vc_st.waits ? vc_st.wait_ns / 1e3 / vc_st.waits : 0.0,
            vc_st.max_ns / 1e6, (long long)vc_st.kicks, (long long)vc_st.yields, (long long)vc_st.escapes,
            (now - vc_st.since) / 1e9);
    memset(&vc_st, 0, sizeof vc_st);
    vc_st.since = now;
}
static int64_t vc_env_ns(const char *name, int64_t us) {
    const char *e = getenv(name);
    return (e ? atoll(e) : us) * 1000;
}
static void vc_acquire(HosThread *t) {
    static int64_t esc_better = -1, esc_eq, slice;
    if (esc_better < 0) {
        esc_eq = vc_env_ns("HOS_VCORE_ESCAPE_EQ_US", 250000);
        esc_better = vc_env_ns("HOS_VCORE_ESCAPE_US", 250000);
        slice = vc_env_ns("HOS_VCORE_SLICE_US", 2000);
    }
    AcquireSRWLockExclusive(&vc_lock);
    vc_st.takes++;
    int c = vc_free_for(t);
    if (c >= 0) {
        vc_take(t, c);
        ReleaseSRWLockExclusive(&vc_lock);
        return;
    }
    const int64_t t0 = hos_now_ns();
    t->vc_since = t0;
    t->vc_queued = 1;
    if (vc_nq < 1024) vc_queue[vc_nq++] = t;
    vc_st.waits++;
    for (;;) {
        /* the worst holder worse than t on a core t may use gives it up at its next checkpoint; after
           HOS_VCORE_SLICE_US (2000) of waiting, a holder as good as t does too (a time slice: Horizon would leave
           it running, but its threads never run two at once on one core, which the game's per-core data needs). The
           holder sees the request at its next nn::os call or SVC, or at a loop header (the interrupt polls) */
        const unsigned m = vc_allowed(t);
        HosThread *worst = NULL;
        for (int k = 0; k < vc_cores(); k++) {
            HosThread *h = vc_owner[k];
            if ((m >> k & 1) && h && h->priority > t->priority && (!worst || h->priority > worst->priority)) worst = h;
        }
        if (!worst && hos_now_ns() - t0 > slice)
            for (int k = 0; k < vc_cores() && !worst; k++)
                if ((m >> k & 1) && vc_owner[k] && vc_owner[k]->priority == t->priority) worst = vc_owner[k];
        if (worst && !worst->vc_kick) {
            worst->vc_kick = worst->priority > t->priority ? 1 : 2;
            Ctx *rc = worst->run_ctx;   /* (a fiber's context while it runs one) */
            __atomic_store_n(rc ? &rc->poll : &worst->ctx.poll, 1, __ATOMIC_RELAXED);
            vc_st.kicks++;
        }
        SleepConditionVariableSRW(&t->vc_cv, &vc_lock, 1, 0);
        if (t->vc_held) break;   /* granted by a release */
        if ((c = vc_free_for(t)) >= 0) {
            vc_dequeue(t);
            vc_take(t, c);
            break;
        }
        const int64_t waited = hos_now_ns() - t0;
        if (waited > (worst ? esc_better : esc_eq)) {
            vc_dequeue(t);
            vc_st.escapes++;
            static int logged;
            if (logged < 40) {
                logged++;
                char who[256] = "";
                int len = 0;
                for (int k = 0; k < vc_cores() && len < 200; k++)
                    if (m >> k & 1)
                        len += snprintf(who + len, sizeof who - len, " core %d: %s (%d)%s;", k,
                                        vc_owner[k] ? vc_owner[k]->name : "-", vc_owner[k] ? vc_owner[k]->priority : 0,
                                        vc_owner[k] && vc_owner[k]->vc_kick ? " asked" : "");
                hos_log("vcores: %s (priority %d) ran without a core after %.1f ms:%s", t->name, t->priority, waited / 1e6, who);
            }
            break;
        }
    }
    const int64_t waited = hos_now_ns() - t0;
    vc_st.wait_ns += waited;
    if (waited > vc_st.max_ns) vc_st.max_ns = waited;
    vc_stats_locked(hos_now_ns());
    ReleaseSRWLockExclusive(&vc_lock);
}
static void vc_release(HosThread *t) {
    if (!t->vc_held) return;
    AcquireSRWLockExclusive(&vc_lock);
    const int c = t->vc_held - 1;
    vc_owner[c] = NULL;
    t->vc_held = 0;
    t->vc_kick = 0;
    vc_grant(c);
    ReleaseSRWLockExclusive(&vc_lock);
}
/* gives the core to a waiter allowed on it that is better than t (strict) or as good (a yield) */
static void vc_yield(HosThread *t, int strict) {
    if (!t->vc_held) return;
    AcquireSRWLockExclusive(&vc_lock);
    const int c = t->vc_held - 1;
    int any = 0;
    for (int i = 0; i < vc_nq && !any; i++) {
        HosThread *w = vc_queue[i];
        any = (vc_allowed(w) >> c & 1) && (strict ? w->priority < t->priority : w->priority <= t->priority);
    }
    t->vc_kick = 0;
    if (any) vc_st.yields++;
    ReleaseSRWLockExclusive(&vc_lock);
    if (!any) return;
    vc_release(t);
    vc_acquire(t);
}
int hos_vcore_away(void) {
    HosThread *t = cur;
    if (!hos_vcores_on() || !t || !t->vc_held) return 0;
    vc_release(t);
    return 1;
}
void hos_vcore_back(void) {
    HosThread *t = cur;
    if (hos_vcores_on() && t && !t->vc_held) vc_acquire(t);
}
void hos_vcore_checkpoint(void) {
    HosThread *t = cur;
    if (t && t->vc_kick) vc_yield(t, t->vc_kick == 1);
}
void hos_vcore_yield(void) {
    HosThread *t = cur;
    if (hos_vcores_on() && t) vc_yield(t, 0);
}
/* SleepConditionVariableSRW for guest threads: the core given up for the wait; after it the lock is let go while a
   core is taken again (waiting for a core while holding it could stall the thread that will wake the next waiter),
   so callers see a spurious wake-up and look at their condition again, as they do anyway */
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    int mine;
    HosWs *w = ws_sleep_begin(cur, "(condition wait, no marker)", &mine);
    const int away = hos_vcore_away();
    const BOOL r = SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
    if (away) {
        ReleaseSRWLockExclusive((PSRWLOCK)lk);
        hos_vcore_back();
        AcquireSRWLockExclusive((PSRWLOCK)lk);
    }
    ws_sleep_end(w, mine);
    return r;
}
#else
int hos_vcores_on(void) { return 0; }
int hos_vcore_away(void) { return 0; }
void hos_vcore_back(void) {}
void hos_vcore_checkpoint(void) {}
void hos_vcore_yield(void) {}
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
}
#endif
