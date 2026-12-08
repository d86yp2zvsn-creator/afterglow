/* HOS_WAIT_BUCKETS without the game: per-key waiter buckets in host/hos_svc.c.
   tests/win/wait_buckets.cmd builds it with host/hos_svc.c and runs it with buckets off and on. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct HosThread { const char *name; int prio; HANDLE wake, done; uint32_t tag; volatile LONG finished, order; };
static _Thread_local HosThread *cur;
static volatile LONG waiters_set, finished_total;

HosThread *hos_self(void) { return cur; }
const char *hos_thread_name(HosThread *t) { return t ? t->name : "none"; }
int hos_trace;
void hos_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); putchar('\n'); }
void hos_fatal(Ctx *c, const char *fmt, ...) { (void)c; va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); abort(); }
int64_t hos_now_ns(void) {
    static LARGE_INTEGER f; LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}
void hos_sleep_ns(int64_t ns) { Sleep((DWORD)(ns / 1000000)); }
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t o) { (void)t; (void)what; (void)o; InterlockedIncrement(&waiters_set); }
void hos_thread_clear_wait(HosThread *t) { (void)t; }
const char *hos_thread_get_wait(HosThread *t, uint64_t *o) { (void)t; if (o) *o = 0; return NULL; }
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) { (void)t; if (cap) buf[0] = 0; }
void hos_threads_dump(void) {}
void hos_vcore_checkpoint(void) {}
int hos_vcore_active;
void hos_thread_log_handles(void) {}
HosThread *hos_thread_by_handle(uint32_t h) { (void)h; return NULL; }
Ctx *hos_thread_ctx(HosThread *t) { (void)t; return NULL; }
int hos_thread_prio(HosThread *t) { return t ? t->prio : 0; }
int hos_parallel_on(void) { return 0; }
int hos_ws_on(void) { return 0; }
void hos_ws_count(int which, int64_t ns) { (void)which; (void)ns; }
void hos_ws_wake(const char *what, int64_t ns) { (void)what; (void)ns; }
void hos_ws_spin(const char *what, int64_t ns, int ok, int64_t iters) { (void)what; (void)ns; (void)ok; (void)iters; }
void hos_ws_spin_lost(const char *what) { (void)what; }
void hos_ws_part(const char *what, int64_t ns) { (void)what; (void)ns; }
int hos_sync_stats_on(void) { return 0; }
uint64_t hos_sync_rdtsc(void) { return 0; }
void hos_sync_stat(int which, uint64_t cycles) { (void)which; (void)cycles; }
int hos_sync_is_host_object(uint64_t addr) { (void)addr; return 0; }

void hos_thread_wait(HosThread *t, int64_t timeout_ns, int *timed_out) {
    const DWORD ms = timeout_ns < 0 ? INFINITE : (DWORD)((timeout_ns + 999999) / 1000000);
    const DWORD r = WaitForSingleObject(t->wake, ms);
    *timed_out = r != WAIT_OBJECT_0;
}
void hos_thread_wake(HosThread *t) { SetEvent(t->wake); }

static uint64_t MUTEX, KEYS[4];
#define BG 0x10000000ull
#define BS (64u << 10)
static int fails;
static void expect(const char *what, int ok) { printf("%-4s %s\n", ok ? "ok" : "FAIL", what); if (!ok) fails++; }

typedef struct { HosThread th; uint64_t key; int tag; int64_t timeout; } W;
static DWORD WINAPI run(void *p) {
    W *w = (W *)p;
    cur = &w->th;
    int to = 0;
    hos_kernel_wait_key(MUTEX, w->key, (uint32_t)w->tag, w->timeout);
    hos_kernel_arbitrate_unlock(MUTEX);
    if (!to) w->th.order = InterlockedIncrement(&finished_total);
    w->th.finished = 1;
    SetEvent(w->th.done);
    return 0;
}
static W wash[16];
static W *start(int i, const char *name, int prio, uint64_t key, int tag, int64_t timeout) {
    W *w = &wash[i];
    memset(w, 0, sizeof *w);
    w->th.name = name, w->th.prio = prio, w->th.wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    w->th.done = CreateEventA(NULL, FALSE, FALSE, NULL);
    w->key = key, w->tag = tag, w->timeout = timeout;
    CreateThread(NULL, 0, run, w, 0, NULL);
    return w;
}
static int settle(int n) {
    for (int i = 0; i < 500 && InterlockedCompareExchange(&waiters_set, 0, 0) < n; i++) Sleep(1);
    Sleep(30);
    return InterlockedCompareExchange(&waiters_set, 0, 0) >= n;
}
static int done(W *w) { return WaitForSingleObject(w->th.done, 2000) == WAIT_OBJECT_0; }

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2 || (strcmp(argv[1], "0") && strcmp(argv[1], "1"))) {
        fprintf(stderr, "usage: wait_buckets_test 0|1\n"); return 2;
    }
    _putenv_s("HOS_WAIT_BUCKETS", strcmp(argv[1], "1") ? "0" : "1");
    if (!VirtualAlloc(GP(BG), BS, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { puts("no guest memory"); return 2; }
    MUTEX = BG + 0x1000;
    for (int i = 0; i < 4; i++) KEYS[i] = BG + 0x2000 + (uint64_t)i * 0x100;
    for (int i = 0; i < 4; i++) __atomic_store_n((uint32_t *)GP(KEYS[i]), 0, __ATOMIC_SEQ_CST);
    __atomic_store_n((uint32_t *)GP(MUTEX), 0, __ATOMIC_SEQ_CST);

    W *a = start(0, "p30", 30, KEYS[0], 0x30, -1);
    W *b = start(1, "p10a", 10, KEYS[0], 0x10, -1);
    W *c = start(2, "p20", 20, KEYS[0], 0x20, -1);
    W *d = start(3, "p10b", 10, KEYS[0], 0x11, -1);
    expect("waiters registered on one key", settle(4));
    hos_kernel_signal_key(KEYS[0], 1);
    for (int i = 0; i < 500 && !b->th.finished && !d->th.finished; i++) Sleep(1);
    expect("priority 10 wakes before 20/30", b->th.finished || d->th.finished);
    hos_kernel_signal_key(KEYS[0], 1);
    for (int i = 0; i < 500 && !(b->th.finished && d->th.finished); i++) Sleep(1);
    expect("both priority 10 waiters wake", b->th.finished && d->th.finished);
    hos_kernel_signal_key(KEYS[0], 1); done(c);
    hos_kernel_signal_key(KEYS[0], 1); done(a);
    expect("priority 20 then 30", c->th.finished && a->th.finished);

    W *e = start(4, "k1a", 10, KEYS[1], 0x41, -1);
    W *f = start(5, "k1b", 20, KEYS[1], 0x42, -1);
    W *g = start(6, "k2", 5, KEYS[2], 0x51, 20);
    Sleep(100);
    hos_kernel_signal_key(KEYS[0], 1);
    Sleep(30);
    expect("key 0 signal does not wake key 1", !e->th.finished && !f->th.finished);
    hos_kernel_signal_key(KEYS[1], 0);
    expect("broadcast wakes key 1", done(e) && done(f));
    expect("timeout waiter ends", done(g));
    expect("no lost wake on broadcast", e->th.finished && f->th.finished);

    for (int i = 0; i < 7; i++) { if (wash[i].th.wake) CloseHandle(wash[i].th.wake); if (wash[i].th.done) CloseHandle(wash[i].th.done); }
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
