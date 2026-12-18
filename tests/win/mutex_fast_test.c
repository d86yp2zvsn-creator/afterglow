/* HOS_MUTEX_FAST (host/nn_os_sync.c) without the game: the nn::os mutex and condition variable HLEs with
   host/nn_os_sync.c and host/hos_svc.c (the kernel side: svcArbitrateLock / ArbitrateUnlock / WaitProcessWideKeyAtomic /
   SignalProcessWideKey) linked in, the rest of the host stubbed. Each test thread is a HosThread with its own
   thread-local region and ThreadType in guest memory (TLR+0x1F8 -> ThreadType, its handle at +0x1B0), as hos_thread.c
   sets them up. tests/win/mutex_fast.py runs it with the switch unset and 0 (off) and 1 (on), and with
   HOS_KERNEL_WAITADDR=1 (host/hos_kwait.h: the kernel side's blocked threads wait on a word of their own with
   WaitOnAddress after a short spin, not on an event; the thread stubs below run that header as hos_thread.c does).

   on: the guest's own MutexType / ConditionVariableType hold what a console's would: the word at MutexType+0x18 is the
   owner's handle (bit 30 while a thread waits in the kernel), +0x10 the owner's ThreadType, +8 the nest count; the
   condition variable's word at +4 is 1 while a thread waits; a contended unlock hands the mutex to the waiter of the
   best priority; an HLE object left at a word's address does not stop the kernel side.
   off: the HLE's host objects (the guest structure is left alone); checked where the two differ.
   Both: mutual exclusion under contention, recursion, try-lock, producers and consumers on two condition variables
   (no lost wake-up), timed waits, and the cost lines (ns per uncontended lock + unlock pair, per signal / broadcast with
   no waiter, contended throughput) that the .py compares.
   With HOS_KERNEL_LONG_WAITS=<ms> (and on): the kernel side's long-wait lines (host/hos_svc.c) for a mutex held past the
   limit, a condition variable signaled past it, one signaled at once whose mutex stays held, a timed wait that times
   out, none for a short wait, and the budget (idle condition variable waits cannot use up the mutex lines); checked in
   the log lines (the hos_log stub keeps them).
   mutex_fast_test on|off */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hos_kwait.h"

void imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi(Ctx *c);
void imp__ZN2nn2os13FinalizeMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE(Ctx *c);
void imp__ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE(Ctx *c);
void imp__ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE(Ctx *c);
void imp__ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os26TimedWaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeENS_8TimeSpanE(Ctx *c);
void imp__ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE(Ctx *c);

/* ---- the host, stubbed --------------------------------------------------------------------------------------- */
struct HosThread {
    const char *name;
    HANDLE wake;              /* (hos_thread.c: the auto-reset event the kernel side blocks on) */
    uint32_t handle;
    int prio;
    uint64_t tlr, tt;
    const char *volatile wait;
    volatile uint64_t wait_obj;
    volatile LONG wake_word;  /* (hos_thread.c with HOS_KERNEL_WAITADDR=1: the word it waits on instead) */
};
static _Thread_local HosThread *self_thread;
static HosThread *all[64];   /* (new_thread stops the test past it) */
static volatile LONG nall;
HosThread *hos_self(void) { return self_thread; }
const char *hos_thread_name(HosThread *t) { return t ? t->name : "none"; }
int hos_trace;
uint64_t hos_heap_size, hos_heap_used, hos_total_memory, hos_program_size;
const uint64_t hos_program_id = 0;
#define LOG_KEEP 512
static char log_kept[LOG_KEEP][512];   /* (the lines, for the long-wait checks) */
static volatile LONG log_n;
void hos_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("log: %s\n", line);
    const LONG i = InterlockedIncrement(&log_n) - 1;
    if (i < LOG_KEEP) memcpy(log_kept[i], line, sizeof line);
}
/* the lines from line `from` on that contain every one of the (NULL-ended) pieces */
static int log_count(LONG from, ...) {
    const char *pieces[8];
    int np = 0;
    va_list ap;
    va_start(ap, from);
    for (const char *p; np < 8 && (p = va_arg(ap, const char *)) != NULL;) pieces[np++] = p;
    va_end(ap);
    int n = 0;
    const LONG end = log_n < LOG_KEEP ? log_n : LOG_KEEP;
    for (LONG i = from; i < end; i++) {
        int all = 1;
        for (int k = 0; k < np && all; k++) all = strstr(log_kept[i], pieces[k]) != NULL;
        n += all;
    }
    return n;
}
void hos_log_flush(void) {}
void hos_fatal(Ctx *c, const char *fmt, ...) {
    (void)c;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("FATAL (hos_fatal): %s\n", line);
    fflush(stdout);
    ExitProcess(3);
}
int64_t hos_now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}
uint64_t hos_ticks(void) { return (uint64_t)hos_now_ns(); }
void hos_sleep_ns(int64_t ns) { Sleep((DWORD)((ns + 999999) / 1000000)); }
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
}
int hos_parallel_on(void) { return 0; }
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t o) {
    if (!t) t = self_thread;
    if (t) t->wait_obj = o, t->wait = what;
}
void hos_thread_clear_wait(HosThread *t) {
    if (!t) t = self_thread;
    if (t) t->wait = NULL;
}
const char *hos_thread_get_wait(HosThread *t, uint64_t *o) {
    if (o) *o = t ? t->wait_obj : 0;
    return t ? t->wait : NULL;
}
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) { (void)t; if (cap) buf[0] = 0; }
void hos_threads_dump(void) {}
void hos_vcore_checkpoint(void) {}
int hos_vcore_active;
int hos_vcore_away(void) { return 0; }
int hos_ws_on(void) { return 0; }
void hos_ws_count(int which, int64_t ns) { (void)which, (void)ns; }
void hos_ws_wake(const char *what, int64_t ns) { (void)what, (void)ns; }
void hos_ws_spin(const char *what, int64_t ns, int ok, int64_t iters) { (void)what, (void)ns, (void)ok, (void)iters; }
void hos_ws_spin_lost(const char *what) { (void)what; }
void hos_ws_part(const char *what, int64_t ns) { (void)what, (void)ns; }
void hos_ws_core(HosThread *t, int core) { (void)t, (void)core; }
/* the thread side of the kernel (hos_thread.c): one auto-reset event per thread (HOS_KERNEL_WAITADDR=1: a word of its
   own, host/hos_kwait.h, as hos_thread.c uses it), its priority, handle lookups */
void hos_thread_wait(HosThread *t, int64_t timeout_ns, int *timed_out) {
    if (hos_kw_on()) {
        *timed_out = hos_kw_spin(&t->wake_word, timeout_ns) ? 0 : hos_kw_sleep(&t->wake_word, timeout_ns);
        return;
    }
    const DWORD ms = timeout_ns < 0 ? INFINITE : (DWORD)((timeout_ns + 999999) / 1000000);
    *timed_out = WaitForSingleObject(t->wake, ms) == WAIT_TIMEOUT;
}
void hos_thread_wake(HosThread *t) {
    if (hos_kw_on()) hos_kw_wake(&t->wake_word);
    else SetEvent(t->wake);
}
int hos_thread_prio(HosThread *t) { return t->prio; }
HosThread *hos_thread_by_handle(uint32_t h) {
    for (LONG i = 0; i < nall; i++) if (all[i]->handle == h) return all[i];
    return NULL;
}
Ctx *hos_thread_ctx(HosThread *t) { (void)t; return NULL; }   /* (the long-wait lines' lr: 0 here) */
/* (hos_svc.c's other svcs: never called here) */
void hos_commit_mapped(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
int hos_cores(void) { return 4; }
int hos_ipc_dispatch(uint32_t h, uint32_t cmd, uint8_t *tls) { (void)h, (void)cmd, (void)tls; return 0; }
const char *hos_ipc_service_name(uint32_t h) { (void)h; return "?"; }
void hos_ipc_service_opened(uint32_t h, const char *name) { (void)h, (void)name; }
int hos_query_region(uint64_t addr, uint64_t *base, uint64_t *size) { (void)addr, (void)base, (void)size; return 0; }
void hos_sleep_logged(int64_t ns, uint64_t lr) { (void)ns, (void)lr; }
uint64_t hos_sys_alloc(uint64_t size, uint64_t align) { (void)size, (void)align; return 0; }
void hos_thread_affinity(HosThread *t, int ideal, uint64_t mask) { (void)t, (void)ideal, (void)mask; }
int hos_thread_core(HosThread *t) { (void)t; return 0; }
uint64_t hos_thread_id(HosThread *t) { (void)t; return 0; }
void hos_thread_log_handles(void) {}
uint64_t hos_thread_mask(HosThread *t) { (void)t; return 1; }
int hos_thread_priority(HosThread *t, int set, int value) { (void)t, (void)set, (void)value; return 44; }
void hos_thread_stack(HosThread *t, uint64_t *addr, uint64_t *size) { (void)t; *addr = *size = 0; }
int rx_guest_imported(uint64_t lo, uint64_t hi) { (void)lo, (void)hi; return 0; }

/* ---- checks ---------------------------------------------------------------------------------------------------- */
static int fails;
static void expect(const char *what, int ok, const char *fmt, ...) {
    char detail[300] = "";
    if (!ok && fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof detail, fmt, ap);
        va_end(ap);
    }
    printf("%-4s %s%s%s\n", ok ? "ok" : "FAIL", what, ok ? "" : ": ", detail);
    if (!ok) fails++;
}

/* ---- guest memory: thread blocks (TLR + ThreadType), mutexes, condition variables -------------------------------- */
#define GBASE 0x10000000ull
#define GSIZE (4u << 20)
static uint64_t M(int i) { return GBASE + 0x100000 + (uint64_t)i * 0x40; }
static uint64_t CV(int i) { return GBASE + 0x180000 + (uint64_t)i * 0x40; }
#define WAITERS 0x40000000u
static uint32_t word(uint64_t m) { return __atomic_load_n((uint32_t *)GP(m + 0x18), __ATOMIC_SEQ_CST); }
static uint64_t owner(uint64_t m) { return __atomic_load_n((uint64_t *)GP(m + 0x10), __ATOMIC_SEQ_CST); }
static int32_t nest(uint64_t m) { return (int32_t)__atomic_load_n((uint32_t *)GP(m + 8), __ATOMIC_SEQ_CST); }
static uint32_t cvword(uint64_t cv) { return __atomic_load_n((uint32_t *)GP(cv + 4), __ATOMIC_SEQ_CST); }

static HosThread *new_thread(const char *name, int prio) {
    const LONG i = InterlockedIncrement(&nall) - 1;
    if (i >= (LONG)(sizeof all / sizeof all[0])) { printf("FAILED: more than %d test threads\n", (int)i); exit(2); }
    HosThread *t = (HosThread *)calloc(1, sizeof *t);
    t->name = name;
    t->prio = prio;
    t->wake = CreateEventA(NULL, FALSE, FALSE, NULL);
    t->handle = 0x10001u + (uint32_t)i;
    t->tlr = GBASE + (uint64_t)i * 0x1000;
    t->tt = t->tlr + 0x400;
    G64(t->tlr + 0x1F8) = t->tt;
    G32(t->tt + 0x1B0) = t->handle;
    all[i] = t;
    return t;
}

/* ---- the HLEs as the game calls them (the calling thread's TLR in the context) ---------------------------------- */
static uint64_t call(void (*fn)(Ctx *), uint64_t a0, uint64_t a1, uint64_t a2) {
    Ctx c;
    memset(&c, 0, sizeof c);
    c.x[0] = a0, c.x[1] = a1, c.x[2] = a2;
    c.tpidrro_el0 = self_thread->tlr;
    fn(&c);
    return c.x[0];
}
static void m_init(uint64_t m, int recursive, int level) {
    call(imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi, m, (uint64_t)recursive, (uint64_t)level);
}
static void m_lock(uint64_t m) { call(imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE, m, 0, 0); }
static void m_unlock(uint64_t m) { call(imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE, m, 0, 0); }
static int m_try(uint64_t m) { return (int)(call(imp__ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE, m, 0, 0) & 1); }
static int m_mine(uint64_t m) {
    return (int)(call(imp__ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE, m, 0, 0) & 1);
}
static void cv_init(uint64_t cv) { call(imp__ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE, cv, 0, 0); }
static void cv_signal(uint64_t cv) { call(imp__ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE, cv, 0, 0); }
static void cv_broadcast(uint64_t cv) {
    call(imp__ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE, cv, 0, 0);
}
static void cv_wait(uint64_t cv, uint64_t m) {
    call(imp__ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE, cv, m, 0);
}
static int cv_timed(uint64_t cv, uint64_t m, int64_t ns) {
    return (int)(call(imp__ZN2nn2os26TimedWaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeENS_8TimeSpanE,
                      cv, m, (uint64_t)ns) & 1);
}

/* ---- threads -------------------------------------------------------------------------------------------------- */
typedef struct Run { HosThread *t; void (*fn)(struct Run *); uint64_t m, cv; volatile LONG done; int64_t v[8]; HANDLE h; } Run;
static DWORD WINAPI run_main(void *p) {
    Run *r = (Run *)p;
    self_thread = r->t;
    r->fn(r);
    InterlockedExchange(&r->done, 1);
    return 0;
}
static Run *start(HosThread *t, void (*fn)(Run *), uint64_t m, uint64_t cv) {
    Run *r = (Run *)calloc(1, sizeof *r);
    r->t = t, r->fn = fn, r->m = m, r->cv = cv;
    r->h = CreateThread(NULL, 0, run_main, r, 0, NULL);
    return r;
}
static int join(Run *r, DWORD ms) {
    const int ok = WaitForSingleObject(r->h, ms) == WAIT_OBJECT_0;
    if (ok) CloseHandle(r->h);
    return ok;
}
/* until cond() holds or 3 s pass */
static int until(int (*cond)(void *), void *arg) {
    for (int i = 0; i < 3000; i++) {
        if (cond(arg)) return 1;
        Sleep(1);
    }
    return cond(arg);
}
static int waiting_in_kernel(void *p) {   /* a thread blocked in the kernel side (its wait marker) */
    HosThread *t = (HosThread *)p;
    const char *w = t->wait;
    return w && (strcmp(w, "svcArbitrateLock") == 0 || strcmp(w, "svcWaitProcessWideKey") == 0);
}
static int asleep_on_host_object(void *p) {   /* (off: the HLE's own wait markers) */
    HosThread *t = (HosThread *)p;
    return t->wait != NULL;
}

static HosThread *th_main, *th_b, *th_c, *th_probe;
static int on;

static void probe_try(Run *r) {   /* another thread's TryLock (given back at once) and IsMutexLockedByCurrentThread */
    r->v[0] = m_try(r->m);
    if (r->v[0]) m_unlock(r->m);
    r->v[1] = m_mine(r->m);
}
static int64_t other_try(uint64_t m, int64_t *mine) {
    Run *r = start(th_probe, probe_try, m, 0);
    join(r, 5000);
    if (mine) *mine = r->v[1];
    return r->v[0];
}

static volatile LONG order_seq;
static void lock_note_unlock(Run *r) {   /* lock, note what the guest structure says at that moment, unlock */
    m_lock(r->m);
    r->v[0] = InterlockedIncrement(&order_seq);
    r->v[1] = word(r->m), r->v[2] = (int64_t)owner(r->m), r->v[3] = nest(r->m);
    Sleep((DWORD)r->v[7]);
    m_unlock(r->m);
}

/* ---- 1-6: the guest structure, recursion, try-lock, the kernel's waiter bit and hand-off ---------------------- */
static void test_structure(void) {
    const uint64_t m = M(0);
    memset(GP(m), 0xAA, 0x20);
    m_init(m, 1, 5);
    if (on) {
        expect("InitializeMutex: state 1, recursive 1, lock level 5, nest 0, owner 0, word 0 (sdk 0x8a2274b0)",
               G8(m) == 1 && G8(m + 1) == 1 && G32(m + 4) == 5 && nest(m) == 0 && owner(m) == 0 && word(m) == 0,
               "%u %u %u %d %#llx %#x", G8(m), G8(m + 1), G32(m + 4), nest(m), (unsigned long long)owner(m), word(m));
    } else {
        m_lock(m);
        m_unlock(m);
        const uint8_t *b = (const uint8_t *)GP(m);
        int same = 1;
        for (int i = 0; i < 0x20; i++) same &= b[i] == 0xAA;
        expect("off: the HLE leaves the guest's MutexType alone (init, lock, unlock)", same, "bytes changed");
    }
}
static void test_uncontended(void) {
    const uint64_t m = M(1);
    m_init(m, 0, 0);
    m_lock(m);
    if (on)
        expect("a lock: the word is the thread's handle, +0x10 its ThreadType, nest 1",
               word(m) == th_main->handle && owner(m) == th_main->tt && nest(m) == 1, "word %#x owner %#llx nest %d",
               word(m), (unsigned long long)owner(m), nest(m));
    int64_t other_mine = -1;
    const int64_t got = other_try(m, &other_mine);
    expect("held: IsMutexLockedByCurrentThread true for the owner, false for another thread; its TryLock fails",
           m_mine(m) == 1 && other_mine == 0 && got == 0, "mine %d other %lld try %lld", m_mine(m), other_mine, got);
    m_unlock(m);
    if (on)
        expect("its unlock: word 0, owner 0, nest 0", word(m) == 0 && owner(m) == 0 && nest(m) == 0,
               "word %#x owner %#llx nest %d", word(m), (unsigned long long)owner(m), nest(m));
    expect("unlocked: IsMutexLockedByCurrentThread false; another thread's TryLock succeeds",
           m_mine(m) == 0 && other_try(m, NULL) == 1, NULL);
    /* a MutexType nobody initialized (zeroed memory, as a static one): locks and unlocks */
    const uint64_t z = M(12);
    memset(GP(z), 0, 0x20);
    m_lock(z);
    const int held = m_mine(z);
    m_unlock(z);
    expect("a zeroed MutexType (never initialized) locks and unlocks", held && !m_mine(z), NULL);
}
static void test_recursive(void) {
    const uint64_t m = M(2);
    m_init(m, 1, 0);
    m_lock(m);
    m_lock(m);
    if (on) expect("recursive: locked twice, nest 2, the word once", nest(m) == 2 && word(m) == th_main->handle, NULL);
    expect("recursive: held twice, another thread's TryLock fails", other_try(m, NULL) == 0, NULL);
    m_unlock(m);
    expect("recursive: one unlock, still held", m_mine(m) == 1 && other_try(m, NULL) == 0, NULL);
    m_unlock(m);
    expect("recursive: second unlock, free", m_mine(m) == 0 && other_try(m, NULL) == 1, NULL);
    /* a non-recursive mutex the thread holds: TryLock */
    const uint64_t n = M(3);
    m_init(n, 0, 0);
    m_lock(n);
    const int again = m_try(n);
    if (on) {
        expect("non-recursive, held: the owner's TryLock fails (sdk TryEnter: 0 -> handle only)", again == 0, "%d", again);
        /* LockMutex twice: Enter finds its own handle and returns (sdk 0x8a231eec), the nest count is 2 */
        m_lock(n);
        expect("non-recursive, held: the owner's second LockMutex returns at once, nest 2", nest(n) == 2, "%d", nest(n));
        m_unlock(n);
    } else {
        expect("off: the owner's TryLock of its non-recursive mutex succeeds (the HLE's mutexes are all recursive)",
               again == 1, "%d", again);
        if (again) m_unlock(n);
    }
    m_unlock(n);
    expect("non-recursive: free again", m_mine(n) == 0 && other_try(n, NULL) == 1, NULL);
}
static void test_waiter_bit(void) {
    const uint64_t m = M(4);
    m_init(m, 0, 0);
    m_lock(m);
    Run *b = start(th_b, lock_note_unlock, m, 0);
    if (on) {
        expect("contended: the waiter sets bit 30 and sleeps in svcArbitrateLock",
               until(waiting_in_kernel, th_b) && word(m) == (th_main->handle | WAITERS), "word %#x, B waits in %s",
               word(m), th_b->wait ? th_b->wait : "nothing");
    } else {
        expect("off: the waiter sleeps on the host object", until(asleep_on_host_object, th_b), NULL);
    }
    m_unlock(m);
    expect("the unlock lets the waiter in", join(b, 5000), NULL);
    if (on)
        expect("the kernel hands it over: the word is the waiter's handle (no bit 30: nobody else waits), "
               "+0x10 its ThreadType, nest 1",
               (uint32_t)b->v[1] == th_b->handle && (uint64_t)b->v[2] == th_b->tt && b->v[3] == 1,
               "word %#x owner %#llx nest %lld", (unsigned)b->v[1], (unsigned long long)b->v[2], b->v[3]);
}
static void test_priority(void) {
    if (!on) {
        printf("skip the waiters' priority order (off: the HLE wakes its waiters without priorities)\n");
        return;
    }
    const uint64_t m = M(5);
    m_init(m, 0, 0);
    m_lock(m);
    order_seq = 0;
    Run *b = start(th_b, lock_note_unlock, m, 0);     /* priority 44 */
    until(waiting_in_kernel, th_b);
    Run *c = start(th_c, lock_note_unlock, m, 0);     /* priority 30: better */
    c->v[7] = 20;
    const int both = until(waiting_in_kernel, th_c);
    m_unlock(m);
    expect("two waiters", both && join(b, 5000) && join(c, 5000), NULL);
    expect("the unlock hands the mutex to the better priority first (30 before 44)", c->v[0] == 1 && b->v[0] == 2,
           "order: C %lld, B %lld", c->v[0], b->v[0]);
    expect("the first holds it with bit 30 set (the other still waits), the second without",
           (uint32_t)c->v[1] == (th_c->handle | WAITERS) && (uint32_t)b->v[1] == th_b->handle, "C %#x B %#x",
           (unsigned)c->v[1], (unsigned)b->v[1]);
}
/* an HLE object left at the word's address (a host object never finalized, memory reused) */
static void test_stale_object(void) {
    if (!on) return;
    const uint64_t m = M(10);
    call(imp__ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE, m + 0x18, 0, 0);
    expect("(an HLE event now sits at the mutex word's address)", hos_sync_is_host_object(m + 0x18), NULL);
    m_init(m, 0, 0);
    m_lock(m);
    Run *b = start(th_b, lock_note_unlock, m, 0);
    until(waiting_in_kernel, th_b);
    m_unlock(m);
    expect("a contended lock and unlock over it go through the kernel side unstopped", join(b, 5000), NULL);
}

/* ---- 7: mutual exclusion under contention ---------------------------------------------------------------------- */
static volatile int64_t shared_count;
static volatile LONG inside, overlaps;
#define CONT_THREADS 8
#define CONT_N 100000
static void contend(Run *r) {
    for (int i = 0; i < CONT_N; i++) {
        m_lock(r->m);
        if (InterlockedIncrement(&inside) != 1) InterlockedIncrement(&overlaps);
        shared_count = shared_count + 1;   /* (a plain read-modify-write: only the mutex keeps it whole) */
        InterlockedDecrement(&inside);
        m_unlock(r->m);
    }
}
static void test_contention(void) {
    const uint64_t m = M(6);
    m_init(m, 0, 0);
    shared_count = 0, overlaps = 0;
    static const char *names[CONT_THREADS] = {"W0", "W1", "W2", "W3", "W4", "W5", "W6", "W7"};
    Run *r[CONT_THREADS];
    const int64_t t0 = hos_now_ns();
    for (int i = 0; i < CONT_THREADS; i++) r[i] = start(new_thread(names[i], 40 + i), contend, m, 0);
    int ok = 1;
    for (int i = 0; i < CONT_THREADS; i++) ok &= join(r[i], 120000);
    const double ms = (hos_now_ns() - t0) / 1e6;
    expect("contention: 8 threads x 100000 locked increments end", ok, NULL);
    expect("contention: no two threads inside at once, no increment lost",
           overlaps == 0 && shared_count == (int64_t)CONT_THREADS * CONT_N, "overlaps %ld, count %lld", overlaps,
           (long long)shared_count);
    printf("cost: contended lock + unlock, 8 threads: %.2f M pairs/s (%.0f ms)\n",
           CONT_THREADS * (double)CONT_N / ms / 1000.0, ms);
}

/* ---- 8: producers and consumers on two condition variables ------------------------------------------------------ */
#define RING 16
#define PRODUCERS 4
#define CONSUMERS 4
#define PER_PRODUCER 50000
static int64_t ring[RING];
static int ring_head, ring_len;
static volatile int64_t consumed_sum, consumed_n;
static void ring_put(uint64_t m, uint64_t not_empty, uint64_t not_full, int64_t v) {
    m_lock(m);
    while (ring_len == RING) cv_wait(not_full, m);
    ring[(ring_head + ring_len++) % RING] = v;
    cv_signal(not_empty);
    m_unlock(m);
}
static void producer(Run *r) {
    for (int i = 1; i <= PER_PRODUCER; i++) ring_put(r->m, r->cv, r->cv + 0x40, i);
}
static void consumer(Run *r) {
    const uint64_t m = r->m, not_empty = r->cv, not_full = r->cv + 0x40;
    for (;;) {
        m_lock(m);
        while (ring_len == 0) cv_wait(not_empty, m);
        const int64_t v = ring[ring_head];
        ring_head = (ring_head + 1) % RING, ring_len--;
        cv_broadcast(not_full);   /* (Broadcast here, Signal on the other side: both paths) */
        if (v) consumed_sum += v, consumed_n++;
        m_unlock(m);
        if (!v) return;   /* (0: stop) */
    }
}
static void test_producers_consumers(void) {
    const uint64_t m = M(7), not_empty = CV(0), not_full = CV(0) + 0x40;
    m_init(m, 0, 0);
    cv_init(not_empty);
    cv_init(not_full);
    ring_head = ring_len = 0;
    consumed_sum = consumed_n = 0;
    static const char *pn[PRODUCERS] = {"P0", "P1", "P2", "P3"}, *cn[CONSUMERS] = {"C0", "C1", "C2", "C3"};
    Run *p[PRODUCERS], *c[CONSUMERS];
    const int64_t t0 = hos_now_ns();
    for (int i = 0; i < CONSUMERS; i++) c[i] = start(new_thread(cn[i], 44), consumer, m, not_empty);
    for (int i = 0; i < PRODUCERS; i++) p[i] = start(new_thread(pn[i], 44), producer, m, not_empty);
    int ok = 1;
    for (int i = 0; i < PRODUCERS; i++) ok &= join(p[i], 120000);
    for (int i = 0; i < CONSUMERS; i++) ring_put(m, not_empty, not_full, 0);
    for (int i = 0; i < CONSUMERS; i++) ok &= join(c[i], 120000);
    const double ms = (hos_now_ns() - t0) / 1e6;
    const int64_t want_sum = (int64_t)PRODUCERS * PER_PRODUCER * (PER_PRODUCER + 1) / 2;
    expect("producers / consumers (ring of 16, Signal + Broadcast): every thread ends (no lost wake-up)", ok, NULL);
    expect("producers / consumers: every item consumed once", consumed_n == (int64_t)PRODUCERS * PER_PRODUCER &&
           consumed_sum == want_sum, "n %lld sum %lld", (long long)consumed_n, (long long)consumed_sum);
    if (on)
        expect("afterwards: both condition variable words 0, the mutex free",
               cvword(not_empty) == 0 && cvword(not_full) == 0 && word(m) == 0, "%u %u %#x", cvword(not_empty),
               cvword(not_full), word(m));
    printf("cost: producers / consumers, 200000 items through a ring of 16: %.0f ms\n", ms);
}

/* ---- 9-10: timed waits, the condition variable's word ------------------------------------------------------------ */
static void signal_later(Run *r) {
    Sleep(20);
    m_lock(r->m);
    cv_signal(r->cv);
    m_unlock(r->m);
}
static void held_check(const char *when, uint64_t m) {
    char what[200];
    snprintf(what, sizeof what, "%s: the mutex is held again%s", when, on ? " (word, owner, nest 1)" : "");
    expect(what, m_mine(m) == 1 && (!on || (word(m) == th_main->handle && owner(m) == th_main->tt && nest(m) == 1)),
           "mine %d word %#x nest %d", m_mine(m), word(m), nest(m));
}
static void test_timed(void) {
    const uint64_t m = M(8), cv = CV(2);
    m_init(m, 0, 0);
    cv_init(cv);
    m_lock(m);
    int64_t t0 = hos_now_ns();
    int r = cv_timed(cv, m, 50000000);
    double ms = (hos_now_ns() - t0) / 1e6;
    expect("TimedWait 50 ms, no signal: timed out (0) after about 50 ms", r == 0 && ms >= 40 && ms < 1000,
           "%d after %.1f ms", r, ms);
    held_check("after the timeout", m);
    Run *s = start(th_b, signal_later, m, cv);
    t0 = hos_now_ns();
    r = cv_timed(cv, m, 5000000000ll);
    ms = (hos_now_ns() - t0) / 1e6;
    expect("TimedWait 5 s, signaled after 20 ms: no timeout (1), early", r == 1 && ms < 2000, "%d after %.1f ms", r, ms);
    held_check("after the signal", m);
    m_unlock(m);
    join(s, 5000);
    m_lock(m);
    t0 = hos_now_ns();
    r = cv_timed(cv, m, 0);
    ms = (hos_now_ns() - t0) / 1e6;
    expect("TimedWait 0: timed out at once", r == 0 && ms < 50, "%d after %.1f ms", r, ms);
    held_check("after TimedWait 0", m);
    r = cv_timed(cv, m, -5);
    expect("TimedWait below 0: timed out at once", r == 0, "%d", r);
    held_check("after TimedWait below 0", m);
    m_unlock(m);
}
static void wait_once(Run *r) {
    m_lock(r->m);
    cv_wait(r->cv, r->m);
    r->v[1] = word(r->m), r->v[2] = nest(r->m);
    m_unlock(r->m);
}
static void test_cv_word(void) {
    if (!on) return;
    const uint64_t m = M(9), cv = CV(3);
    m_init(m, 0, 0);
    cv_init(cv);
    cv_broadcast(cv);
    cv_signal(cv);
    expect("Signal / Broadcast with no waiter: the word stays 0", cvword(cv) == 0, "%u", cvword(cv));
    Run *w = start(th_b, wait_once, m, cv);
    const int waits = until(waiting_in_kernel, th_b);
    expect("a waiter: the condition variable's word is 1, the mutex let go (word 0)",
           waits && cvword(cv) == 1 && word(m) == 0, "waits %d cv %u mutex %#x", waits, cvword(cv), word(m));
    m_lock(m);
    cv_signal(cv);
    expect("Signal while the signaler holds the mutex: the waiter moves to the mutex (bit 30), the word back to 0",
           cvword(cv) == 0 && word(m) == (th_main->handle | WAITERS), "cv %u mutex %#x", cvword(cv), word(m));
    m_unlock(m);
    expect("the unlock hands the mutex to the woken waiter", join(w, 5000) && (uint32_t)w->v[1] == th_b->handle &&
           w->v[2] == 1, "word %#x nest %lld", (unsigned)w->v[1], w->v[2]);
}

/* ---- the cost lines: one thread, nobody else ------------------------------------------------------------------- */
#define CHURN 3000000
static double best_ns(int what, uint64_t m, uint64_t cv) {
    double best = 1e18;
    Ctx c;
    memset(&c, 0, sizeof c);
    c.tpidrro_el0 = self_thread->tlr;
    for (int round = 0; round < 3; round++) {
        const int64_t t0 = hos_now_ns();
        for (int i = 0; i < CHURN; i++) {
            switch (what) {
            case 0:
                c.x[0] = m, imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE(&c);
                c.x[0] = m, imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE(&c);
                break;
            case 1:
                c.x[0] = m, imp__ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE(&c);
                c.x[0] = m, imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE(&c);
                break;
            case 2: c.x[0] = cv, imp__ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE(&c); break;
            case 3: c.x[0] = cv, imp__ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE(&c); break;
            }
        }
        const double ns = (double)(hos_now_ns() - t0) / CHURN;
        if (ns < best) best = ns;
    }
    return best;
}
/* ---- 11: HOS_KERNEL_LONG_WAITS (host/hos_svc.c): the kernel side's long waits, logged with the owner and the end -- */
#define LW_FLOOD 16
static volatile LONG lw_gen;   /* (wait_rounds: the round, under the mutex) */
static void wait_rounds(Run *r) {   /* 4 condition variable waits, each ended by the main thread's broadcast */
    for (int k = 0; k < 4; k++) {
        m_lock(r->m);
        const LONG seen = lw_gen;
        r->v[2] = k + 1;   /* (read by the main thread under the mutex: this thread is in its wait) */
        while (lw_gen == seen) cv_wait(r->cv, r->m);
        m_unlock(r->m);
    }
}
static int64_t lw_timed_ms;   /* (timed_once's wait, set before the thread starts) */
static void timed_once(Run *r) {
    m_lock(r->m);
    r->v[0] = cv_timed(r->cv, r->m, lw_timed_ms * 1000000);
    m_unlock(r->m);
}
static void test_long_waits(void) {
    const char *e = getenv("HOS_KERNEL_LONG_WAITS");
    if (!on || !e) return;
    const int lim = atoi(e);
    if (lim < 20) { expect("HOS_KERNEL_LONG_WAITS: the test needs a limit of 20 ms or more", 0, "%s", e); return; }
    char a[64], b[96], c[96];
    snprintf(a, sizeof a, "blocked %d ms", lim);
    expect("HOS_KERNEL_LONG_WAITS: its line, once",
           log_count(0, "(HOS_KERNEL_LONG_WAITS; 64 pairs of lines for mutex waits, 64 for condition variable", NULL) == 1,
           "%d", log_count(0, "(HOS_KERNEL_LONG_WAITS", NULL));

    /* a mutex held past the limit: the waiter's line names the owner, the end names who handed it over, and the
       kernel's waiter table is dumped */
    uint64_t m = M(16);
    m_init(m, 0, 0);
    m_lock(m);
    HosThread *t1 = new_thread("LW1", 44);
    LONG from = log_n;
    Run *r = start(t1, lock_note_unlock, m, 0);
    until(waiting_in_kernel, t1);
    Sleep((DWORD)(lim * 3));
    m_unlock(m);
    expect("long lock: the waiter gets the mutex", join(r, 5000), NULL);
    snprintf(b, sizeof b, "on mutex %#llx = %#x", (unsigned long long)(m + 0x18), 0x40000000u | th_main->handle);
    snprintf(c, sizeof c, "held by MainThread, handle %#x", th_main->handle);
    expect("long lock: 'wait: LW1 blocked <limit> ms in svcArbitrateLock on mutex <word> = <owner | bit 30> (held by "
           "MainThread ...; 0 other waiters'", log_count(from, "wait: LW1 ", a, "in svcArbitrateLock", b, c,
                                                         "0 other waiters", NULL) == 1, NULL);
    snprintf(b, sizeof b, "svcArbitrateLock on mutex %#llx came after", (unsigned long long)(m + 0x18));
    expect("long lock: its end, handed over by MainThread",
           log_count(from, "wait: LW1's ", b, "handed over by MainThread", NULL) == 1, NULL);
    expect("long lock: the kernel's waiter table dumped with LW1 in it",
           log_count(from, "kernel: 1 threads waiting", NULL) == 1 && log_count(from, "kernel:   LW1 (tag", NULL) == 1, NULL);

    /* a condition variable signaled past the limit (its mutex free meanwhile) */
    m = M(17);
    uint64_t cv = CV(8);
    m_init(m, 0, 0);
    cv_init(cv);
    HosThread *t2 = new_thread("LW2", 44);
    from = log_n;
    r = start(t2, wait_once, m, cv);
    until(waiting_in_kernel, t2);
    Sleep((DWORD)(lim * 3));
    m_lock(m);
    cv_signal(cv);
    m_unlock(m);
    expect("long cv wait: the waiter wakes", join(r, 5000), NULL);
    snprintf(b, sizeof b, "on key %#llx = 0x1", (unsigned long long)(cv + 4));
    snprintf(c, sizeof c, "mutex %#llx = 0 held by nobody (free)", (unsigned long long)(m + 0x18));
    expect("long cv wait: 'wait: LW2 blocked <limit> ms in svcWaitProcessWideKey on key <word> = 0x1 (mutex <word> = 0 "
           "held by nobody (free)'", log_count(from, "wait: LW2 ", a, "in svcWaitProcessWideKey", b, c, NULL) == 1, NULL);
    snprintf(b, sizeof b, "svcWaitProcessWideKey on key %#llx came after", (unsigned long long)(cv + 4));
    expect("long cv wait: its end, signaled by MainThread, the mutex handed over by MainThread",
           log_count(from, "wait: LW2's ", b, "signaled by MainThread, its mutex handed over by MainThread", NULL) == 1,
           NULL);
    expect("long cv wait: no table dump (a condition variable wait is not a held mutex)",
           log_count(from, "kernel: ", "threads waiting", NULL) == 0, NULL);

    /* signaled at once, but its mutex stays held past the limit */
    m = M(18), cv = CV(9);
    m_init(m, 0, 0);
    cv_init(cv);
    HosThread *t3 = new_thread("LW3", 44);
    from = log_n;
    r = start(t3, wait_once, m, cv);
    until(waiting_in_kernel, t3);
    m_lock(m);
    cv_signal(cv);
    Sleep((DWORD)(lim * 3));
    m_unlock(m);
    expect("signaled, mutex held: the waiter wakes", join(r, 5000), NULL);
    snprintf(b, sizeof b, "key %#llx signaled by MainThread, now waits for mutex %#llx = %#x", (unsigned long long)(cv + 4),
             (unsigned long long)(m + 0x18), 0x40000000u | th_main->handle);
    snprintf(c, sizeof c, "held by MainThread, handle %#x", th_main->handle);
    expect("signaled, mutex held: 'wait: LW3 blocked <limit> ms in svcWaitProcessWideKey: key <word> signaled by "
           "MainThread, now waits for mutex <word> = <owner | bit 30> (held by MainThread'",
           log_count(from, "wait: LW3 ", a, b, c, NULL) == 1, NULL);
    expect("signaled, mutex held: its end, and a table dump",
           log_count(from, "wait: LW3's ", "came after", "its mutex handed over by MainThread", NULL) == 1 &&
               log_count(from, "kernel:   LW3 (tag", NULL) == 1, NULL);

    /* a timed wait past the limit that times out */
    m = M(19), cv = CV(10);
    m_init(m, 0, 0);
    cv_init(cv);
    HosThread *t4 = new_thread("LW4", 44);
    from = log_n;
    lw_timed_ms = lim * 4;
    r = start(t4, timed_once, m, cv);
    expect("timed wait: it ends", join(r, 5000), NULL);
    expect("timed wait: TimedWait timed out (0)", r->v[0] == 0, "%lld", (long long)r->v[0]);
    snprintf(b, sizeof b, "svcWaitProcessWideKey on %#llx timed out after", (unsigned long long)(cv + 4));
    expect("timed wait: a line at the limit and 'timed out after' at the end",
           log_count(from, "wait: LW4 ", a, "in svcWaitProcessWideKey", NULL) == 1 &&
               log_count(from, "wait: LW4's ", b, NULL) == 1, NULL);

    /* a short wait: no line */
    m = M(20), cv = CV(11);
    m_init(m, 0, 0);
    cv_init(cv);
    HosThread *t5 = new_thread("LW5", 44);
    from = log_n;
    r = start(t5, wait_once, m, cv);
    until(waiting_in_kernel, t5);
    Sleep((DWORD)(lim / 5));
    m_lock(m);
    cv_signal(cv);
    m_unlock(m);
    expect("short wait: the waiter wakes", join(r, 5000), NULL);
    expect("short wait: no long-wait line", log_count(from, "wait: LW5", NULL) == 0, NULL);

    /* the budget: idle threads' long condition variable waits (the game's pool) use up their 64 pairs, a mutex wait
       after them is still logged, a further condition variable wait is not */
    m = M(21), cv = CV(12);
    m_init(m, 0, 0);
    cv_init(cv);
    static char names[LW_FLOOD][8];
    Run *fl[LW_FLOOD];
    lw_gen = 0;
    from = log_n;
    const int before = log_count(0, " ms in svcWaitProcessWideKey on key", NULL) + log_count(0, " ms in svcWaitForAddress", NULL);
    for (int i = 0; i < LW_FLOOD; i++) {
        snprintf(names[i], sizeof names[i], "LWF%02d", i);
        fl[i] = start(new_thread(names[i], 44), wait_rounds, m, cv);
    }
    for (int round = 0; round < 4; round++) {
        for (int ready = 0; !ready;) {   /* every flood thread has set its flag under the mutex, so is in its wait */
            m_lock(m);
            ready = 1;
            for (int i = 0; i < LW_FLOOD; i++) ready &= fl[i]->v[2] == round + 1;
            m_unlock(m);
            if (!ready) Sleep(1);
        }
        Sleep((DWORD)(lim * 3 / 2));
        m_lock(m);
        lw_gen++;
        cv_broadcast(cv);
        m_unlock(m);
    }
    int joined = 1;
    for (int i = 0; i < LW_FLOOD; i++) joined &= join(fl[i], 5000);
    expect("budget: the flood threads end", joined, NULL);
    const int flood = log_count(from, "wait: LWF", a, "in svcWaitProcessWideKey on key", NULL);
    expect("budget: the condition variable lines stop at 64 pairs (the flood gets what LW2 / LW4 and the rest left)",
           before + flood == 64, "%d before, %d in the flood", before, flood);
    expect("budget: 4 lines at most per thread", log_count(from, "wait: LWF00 ", a, NULL) <= 4, NULL);

    m = M(22);
    m_init(m, 0, 0);
    m_lock(m);
    HosThread *t6 = new_thread("LW6", 44);
    from = log_n;
    r = start(t6, lock_note_unlock, m, 0);
    until(waiting_in_kernel, t6);
    Sleep((DWORD)(lim * 3));
    m_unlock(m);
    expect("budget: LW6 gets the mutex", join(r, 5000), NULL);
    expect("budget: a mutex wait after the flood is still logged, with its end",
           log_count(from, "wait: LW6 ", a, "in svcArbitrateLock", NULL) == 1 &&
               log_count(from, "wait: LW6's ", "handed over by MainThread", NULL) == 1, NULL);

    m = M(23), cv = CV(13);
    m_init(m, 0, 0);
    cv_init(cv);
    HosThread *t7 = new_thread("LW7", 44);
    from = log_n;
    r = start(t7, wait_once, m, cv);
    until(waiting_in_kernel, t7);
    Sleep((DWORD)(lim * 3));
    m_lock(m);
    cv_signal(cv);
    m_unlock(m);
    expect("budget: LW7 wakes", join(r, 5000), NULL);
    expect("budget: a condition variable wait after the 64 pairs: no line", log_count(from, "wait: LW7", NULL) == 0, NULL);
}

static void costs(void) {
    const uint64_t m = M(11), cv = CV(4);
    m_init(m, 0, 0);
    cv_init(cv);
    static const char *names[4] = {"uncontended LockMutex + UnlockMutex pair", "uncontended TryLockMutex + UnlockMutex pair",
                                   "SignalConditionVariable, no waiter", "BroadcastConditionVariable, no waiter"};
    for (int what = 0; what < 4; what++) {
        const double ns = best_ns(what, m, cv);
        printf("cost: %s: %.1f ns (%.1f M/s)\n", names[what], ns, 1000.0 / ns);
    }
    expect("after the cost loops: the mutex free", m_mine(m) == 0 && other_try(m, NULL) == 1, NULL);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2 || (strcmp(argv[1], "on") && strcmp(argv[1], "off"))) {
        fprintf(stderr, "usage: mutex_fast_test on|off\n");
        return 2;
    }
    on = strcmp(argv[1], "on") == 0;
    if (!VirtualAlloc(GP(GBASE), GSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { puts("no guest memory"); return 2; }
    th_main = new_thread("MainThread", 44);
    th_b = new_thread("B", 44);
    th_c = new_thread("C", 30);
    th_probe = new_thread("probe", 44);
    self_thread = th_main;
    test_structure();
    test_uncontended();
    test_recursive();
    test_waiter_bit();
    test_priority();
    test_stale_object();
    test_long_waits();
    test_producers_consumers();
    test_timed();
    test_cv_word();
    test_contention();
    costs();
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
