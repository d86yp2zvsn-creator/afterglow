/* HOS_SEMA_TIMED (host/nn_os_sync.c) without the game: the TimedAcquireSemaphore / GetCurrentSemaphoreCount hooks on
   the host's semaphore, with host/nn_os_sync.c linked in and the rest of the host stubbed. tests/win/sema_timed.cmd
   builds it and runs it with the knob on and off.
   sema_timed_test on|off */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the HLEs the test drives (host/nn_os_sync.c) and the two address hooks */
void imp__ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii(Ctx *c);
void imp__ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi(Ctx *c);
void imp__ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE(Ctx *c);
void imp__ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE(Ctx *c);
int hos_sema_timed_acquire(Ctx *A64_NOESC c);
int hos_sema_count(Ctx *A64_NOESC c);

/* ---- the host, stubbed ---------------------------------------------------------------------------------------- */
int hos_trace;
static volatile LONG logs;
void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    InterlockedIncrement(&logs);
}
int64_t hos_now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}
void hos_sleep_ns(int64_t ns) { Sleep((DWORD)(ns / 1000000)); }
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
}
int hos_parallel_on(void) { return 0; }
HosThread *hos_self(void) { return NULL; }
const char *hos_thread_name(HosThread *t) { (void)t; return "test"; }
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t o) { (void)t; (void)what; (void)o; }
void hos_thread_clear_wait(HosThread *t) { (void)t; }
const char *hos_thread_get_wait(HosThread *t, uint64_t *o) { (void)t; if (o) *o = 0; return NULL; }
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) { (void)t; if (cap) buf[0] = 0; }
void hos_threads_dump(void) {}
void hos_vcore_checkpoint(void) {}
int hos_vcore_active;
int hos_ws_on(void) { return 0; }
void hos_ws_count(int which, int64_t ns) { (void)which; (void)ns; }
void hos_ws_wake(const char *what, int64_t ns) { (void)what; (void)ns; }
void hos_ws_spin(const char *what, int64_t ns, int ok, int64_t iters) { (void)what; (void)ns; (void)ok; (void)iters; }
void hos_ws_spin_lost(const char *what) { (void)what; }
void hos_ws_part(const char *what, int64_t ns) { (void)what; (void)ns; }

/* HOS_MUTEX_FAST's kernel side (hos_svc.c) and its fatal: the switch is off in this test */
void hos_fatal(Ctx *c, const char *fmt, ...) { (void)c; fprintf(stderr, "fatal: %s\n", fmt); abort(); }
uint32_t hos_kernel_arbitrate_lock(uint32_t owner, uint64_t mutex, uint32_t tag) {
    (void)owner; (void)mutex; (void)tag; return 0;
}
uint32_t hos_kernel_arbitrate_unlock(uint64_t mutex) { (void)mutex; return 0; }
uint32_t hos_kernel_wait_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout_ns) {
    (void)mutex; (void)key; (void)tag; (void)timeout_ns; return 0;
}
void hos_kernel_signal_key(uint64_t key, int32_t count) { (void)key; (void)count; }

/* ---- checks ---------------------------------------------------------------------------------------------------- */
static int fails;
static void expect(const char *what, int ok, const char *fmt, ...) {
    char detail[256] = "";
    if (!ok && fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof detail, fmt, ap);
        va_end(ap);
    }
    printf("%-4s %s%s%s\n", ok ? "ok" : "FAIL", what, ok ? "" : ": ", detail);
    if (!ok) fails++;
}

/* guest semaphores: the HLE keys them by address alone, nothing reads the memory */
static uint64_t sema_at(int i) { return 0x100000000ULL + (uint64_t)i * 0x40; }

static void sema_init(uint64_t s, int initial, int max) {
    Ctx c = {0};
    c.x[0] = s, c.x[1] = (uint64_t)initial, c.x[2] = (uint64_t)max;
    imp__ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii(&c);
}
static void sema_release(uint64_t s, int n) {
    Ctx c = {0};
    c.x[0] = s, c.x[1] = (uint64_t)n;
    imp__ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi(&c);
}
static void sema_acquire(uint64_t s) {
    Ctx c = {0};
    c.x[0] = s;
    imp__ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE(&c);
}
static int sema_try(uint64_t s) {
    Ctx c = {0};
    c.x[0] = s;
    imp__ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE(&c);
    return (int)c.x[0];
}
/* the hooked call as the lift makes it: the hook's answer, or -1 when it left the call to the lifted body */
static int timed(uint64_t s, int64_t ns) {
    Ctx c = {0};
    c.x[0] = s, c.x[1] = (uint64_t)ns;
    return hos_sema_timed_acquire(&c) ? (int)c.x[0] : -1;
}
static int count(uint64_t s) {
    Ctx c = {0};
    c.x[0] = s;   /* (bit 32 set: the answer must clear the upper half) */
    if (!hos_sema_count(&c)) return -1;
    return c.x[0] >> 32 ? -2 : (int)(uint32_t)c.x[0];
}

/* one waiter: the timed acquire on another thread, timed */
typedef struct { uint64_t s; int64_t timeout, done_ns; int got; } Waiter;
static DWORD WINAPI waiter_main(void *p) {
    Waiter *w = (Waiter *)p;
    w->got = timed(w->s, w->timeout);
    w->done_ns = hos_now_ns();
    return 0;
}

/* a job pool as Wwise's (moodycamel LightweightSemaphore): each worker waits 33 ms at a time and takes jobs */
#define POOL 4
#define JOBS 300
static uint64_t pool_sema;
static volatile LONG pool_taken, pool_stop, pool_timeouts;
static int64_t pool_post_ns[JOBS], pool_take_ns[JOBS];
static volatile LONG pool_next;
static DWORD WINAPI pool_main(void *p) {
    (void)p;
    while (!pool_stop) {
        const int r = timed(pool_sema, 33000000);
        if (r == 1) {
            const LONG k = InterlockedIncrement(&pool_next) - 1;
            if (k < JOBS) pool_take_ns[k] = hos_now_ns();
            InterlockedIncrement(&pool_taken);
        } else if (r == 0) {
            InterlockedIncrement(&pool_timeouts);
        }
    }
    return 0;
}

static void knob_on(void) {
    char why[128];
    const uint64_t a = sema_at(1), b = sema_at(2), d = sema_at(3);

    /* a count there: taken at once, without sleeping */
    sema_init(a, 2, 8);
    int64_t t0 = hos_now_ns();
    int r = timed(a, 33000000);
    int64_t dt = hos_now_ns() - t0;
    expect("a count there is taken at once", r == 1 && dt < 5000000, "result %d after %.2f ms", r, dt / 1e6);
    expect("GetCurrentSemaphoreCount: one left", count(a) == 1, "count %d", count(a));
    expect("the other count with a zero timeout", timed(a, 0) == 1, NULL);
    expect("zero timeout, no count: false at once", timed(a, 0) == 0, NULL);
    expect("negative timeout, no count: false", timed(a, -5) == 0, NULL);
    expect("GetCurrentSemaphoreCount: none left", count(a) == 0, "count %d", count(a));

    /* no count: false after about the timeout */
    t0 = hos_now_ns();
    r = timed(a, 30000000);
    dt = hos_now_ns() - t0;
    expect("no count: false after the timeout", r == 0 && dt >= 29000000 && dt < 250000000, "result %d after %.2f ms", r,
           dt / 1e6);

    /* a release from another thread wakes the waiter long before its timeout (the bug: the lifted body slept on) */
    sema_init(b, 0, 8);
    Waiter w = {b, 2000000000LL, 0, -9};
    HANDLE th = CreateThread(NULL, 0, waiter_main, &w, 0, NULL);
    Sleep(30);
    const int64_t rel = hos_now_ns();
    sema_release(b, 1);
    WaitForSingleObject(th, 5000);
    CloseHandle(th);
    dt = w.done_ns - rel;
    snprintf(why, sizeof why, "a release wakes a 2 s timed wait (%.2f ms after the release)", dt / 1e6);
    expect(why, w.got == 1 && dt >= 0 && dt < 20000000, "result %d after %.2f ms", w.got, dt / 1e6);
    expect("the woken waiter took the count", count(b) == 0 && sema_try(b) == 0, "count %d", count(b));

    /* the count the HLE'd release / try keep is the one the hooks see */
    sema_release(d, 3);
    expect("GetCurrentSemaphoreCount after ReleaseSemaphore(3)", count(d) == 3, "count %d", count(d));
    expect("TryAcquire (HLE), then the count", sema_try(d) == 1 && count(d) == 2, "count %d", count(d));

    /* a job pool: every post is taken soon after it is made, none waits for a worker's 33 ms timeout */
    pool_sema = sema_at(4);
    sema_init(pool_sema, 0, 0x7fffffff);
    HANDLE ths[POOL];
    for (int i = 0; i < POOL; i++) ths[i] = CreateThread(NULL, 0, pool_main, NULL, 0, NULL);
    Sleep(50);
    for (int k = 0; k < JOBS; k++) {
        pool_post_ns[k] = hos_now_ns();
        sema_release(pool_sema, 1);
        Sleep(k % 3 ? 1 : 2);
    }
    const int64_t until = hos_now_ns() + 2000000000LL;
    while (pool_taken < JOBS && hos_now_ns() < until) Sleep(1);
    pool_stop = 1;
    sema_release(pool_sema, POOL);   /* (one each to leave) */
    WaitForMultipleObjects(POOL, ths, TRUE, 5000);
    for (int i = 0; i < POOL; i++) CloseHandle(ths[i]);
    int64_t worst = 0, sum = 0;
    int late = 0;
    for (int k = 0; k < JOBS; k++) {
        const int64_t l = pool_take_ns[k] - pool_post_ns[k];   /* (the k-th take after the k-th post: one at a time) */
        sum += l;
        if (l > worst) worst = l;
        if (l > 25000000) late++;   /* (the lifted body's miss: the 33 ms timeout) */
    }
    snprintf(why, sizeof why, "job pool: %d jobs taken, %.3f ms average after the post, %.2f ms longest", JOBS,
             sum / 1e6 / JOBS, worst / 1e6);
    expect(why, pool_taken >= JOBS && late <= JOBS / 100 && sum / JOBS < 5000000, "%ld taken, %d waited over 25 ms",
           (long)pool_taken, late);
}

static void knob_off(void) {
    const uint64_t a = sema_at(5);
    sema_init(a, 1, 8);
    Ctx c = {0};
    c.x[0] = a, c.x[1] = 1000000;
    expect("knob off: TimedAcquireSemaphore goes to the lifted body", hos_sema_timed_acquire(&c) == 0 && c.x[0] == a,
           "answered, x0 %#llx", (unsigned long long)c.x[0]);
    c.x[0] = a;
    expect("knob off: GetCurrentSemaphoreCount goes to the lifted body", hos_sema_count(&c) == 0 && c.x[0] == a,
           "answered, x0 %#llx", (unsigned long long)c.x[0]);
    expect("knob off: the host count is untouched", sema_try(a) == 1, NULL);
}

#define SF_N 20000
static uint64_t sf_sem;
static volatile LONG sf_done;
static DWORD WINAPI sf_worker(void *p) {
    (void)p;
    for (;;) {
        sema_acquire(sf_sem);
        if (InterlockedIncrement(&sf_done) >= SF_N) {
            sema_release(sf_sem, 1);
            return 0;
        }
    }
}
static void sem_fast_checks(void) {
    const uint64_t a = sema_at(20);
    sema_init(a, 1, 2);
    sema_acquire(a);
    expect("fast: acquired the only count", sema_try(a) == 0, NULL);
    sema_release(a, 5);   /* capped at max 2 */
    const int t1 = sema_try(a), t2 = sema_try(a), t3 = sema_try(a);
    expect("fast: release caps at max", t1 == 1 && t2 == 1 && t3 == 0, "%d %d %d", t1, t2, t3);

    sf_sem = sema_at(21);
    sema_init(sf_sem, 0, SF_N);
    HANDLE th[4];
    for (int i = 0; i < 4; i++) th[i] = CreateThread(NULL, 0, sf_worker, NULL, 0, NULL);
    for (int i = 0; i < SF_N; i++) sema_release(sf_sem, 1);
    const int64_t until = hos_now_ns() + 5000000000LL;
    while (sf_done < SF_N && hos_now_ns() < until) Sleep(1);
    sema_release(sf_sem, 4);   /* let every worker leave */
    WaitForMultipleObjects(4, th, TRUE, 5000);
    for (int i = 0; i < 4; i++) CloseHandle(th[i]);
    expect("fast: 1P4C semaphore stress, no lost count", sf_done >= SF_N, "done %ld", (long)sf_done);
}

/* Pool rounds stressing fast-path release/acquire interleaving so a missed sleeper hangs. */
#define HP_WORKERS 5
static volatile LONG hp_rounds, hp_stop, hp_quit;
static DWORD WINAPI hp_worker(void *p) {
    const uint64_t own = sema_at(31 + (int)(intptr_t)p);
    for (;;) {
        sema_acquire(own);
        if (hp_quit) return 0;
        for (volatile int i = 0; i < (hp_rounds * 7 & 255); i++) {}
        sema_release(sema_at(30), 1);
    }
}
static DWORD WINAPI hp_main(void *p) {
    (void)p;
    while (!hp_stop) {
        for (int i = 0; i < HP_WORKERS; i++) sema_release(sema_at(31 + i), 1);
        for (volatile int i = 0; i < (hp_rounds * 13 & 1023); i++) {}
        for (int i = 0; i < HP_WORKERS; i++) sema_acquire(sema_at(30));
        InterlockedIncrement(&hp_rounds);
    }
    hp_quit = 1;
    for (int i = 0; i < HP_WORKERS; i++) sema_release(sema_at(31 + i), 1);
    return 0;
}
static void sem_rounds_check(void) {
    HANDLE th[HP_WORKERS + 1];
    char what[96];
    for (int i = 0; i <= HP_WORKERS; i++) sema_init(sema_at(30 + i), 0, 1000);
    for (int i = 0; i < HP_WORKERS; i++) th[i] = CreateThread(NULL, 0, hp_worker, (void *)(intptr_t)i, 0, NULL);
    th[HP_WORKERS] = CreateThread(NULL, 0, hp_main, NULL, 0, NULL);
    int stuck = 0;
    LONG seen = -1;
    for (int t = 0; t < 3 && !stuck && hp_rounds < 3000000; t++) {
        Sleep(1000);
        stuck = hp_rounds == seen;
        seen = hp_rounds;
    }
    hp_stop = 1;
    snprintf(what, sizeof what, "a pool's rounds never miss a wake-up (%ld rounds)", (long)hp_rounds);
    expect(what, !stuck && WaitForMultipleObjects(HP_WORKERS + 1, th, TRUE, 5000) != WAIT_TIMEOUT, "no round for 1 s: a sleeper was missed");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2 || (strcmp(argv[1], "on") && strcmp(argv[1], "off"))) {
        fprintf(stderr, "usage: sema_timed_test on|off  (as HOS_SEMA_TIMED is set)\n");
        return 2;
    }
    const char *sf = getenv("HOS_SEM_EVENT_FAST");
    const int fast_on = sf && *sf && strcmp(sf, "0") != 0;
    sem_fast_checks();
    if (fast_on) sem_rounds_check();
    if (!strcmp(argv[1], "on")) knob_on();
    else knob_off();
    const long want_logs = 1 + fast_on;
    expect("one log line per knob", logs == want_logs, "%ld lines (want %ld)", (long)logs, want_logs);
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
